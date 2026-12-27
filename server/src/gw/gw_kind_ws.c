/* The "websocket" connector kind: values in and out over WebSocket.
 *
 * mode "client": the connector connects to an external WebSocket server
 * (libwebsockets client on its own service thread), sends its on_connect
 * messages after every connect and pings every ping_interval_s. A lost
 * connection is reported to the runtime, which reconnects with backoff and
 * holds writes in the offline queue meanwhile.
 *
 * mode "server": peers connect to the gateway at /api/v1/connectors/{id}/ws
 * with the inbound_token (header X-Hub-Token or query token); their messages
 * are inbound values and writes are broadcast to all of them.
 *
 * Addresses are channels: '/'-separated levels, + and # wildcards in sources
 * (as MQTT topics). A JSON message is routed by the string at topic_pointer
 * (default /topic); its value is at value_pointer, or follows the envelope rules
 * ({"value", "quality", "timestamp"}). Raw messages, and messages without a
 * channel, go to the channel "" (address "<id>:"). */
#define _GNU_SOURCE
#include <libwebsockets.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gw_conns.h"
#include "gw_http.h"
#include "gw_mqtt.h"

#define CLIENT_PROTOCOL "gw-ws-client"
#define MAX_MESSAGE (gw_limits.ws_max_message_bytes)

typedef struct {
    uint64_t key;
    char *pattern;
    bool message; /* format "message": {payload (base64 of the text), retain: false} for bridges */
} wsub;

typedef struct qmsg {
    char *buf; /* LWS_PRE headroom, then text */
    size_t len;
    struct qmsg *next;
} qmsg;

typedef struct wsd wsd;

typedef struct {
    char *id;
    gw_wsconn *wc;
} peer;

struct wsd {
    gw_conn_ctx *x;
    char *id;
    bool server;
    bool raw;
    char *topic_pointer, *value_pointer;
    size_t max_queue;
    pthread_mutex_t mu; /* subs, queue, client state */
    wsub *subs;
    size_t nsubs;
    /* client mode */
    cJSON *config;
    struct lws_context *ctx;
    struct lws *wsi;
    pthread_t thread;
    bool thread_started;
    volatile bool stop;
    bool connected, failed, closing;
    char *conn_error;
    pthread_cond_t cv;
    qmsg *qh, *qt;
    size_t qn;
    gw_sb frag;
    lws_retry_bo_t retry;
    char *auth_header;
    /* server mode (guarded by the registry lock) */
    char *token;
    int max_clients;
    peer **peers;
    size_t npeers;
    wsd *next;
};

/* Running server-mode connectors, by id. */
static pthread_mutex_t g_reg_mu = PTHREAD_MUTEX_INITIALIZER;
static wsd *g_servers;

static wsd *server_find(const char *id) {
    for (wsd *d = g_servers; d; d = d->next)
        if (!strcmp(d->id, id)) return d;
    return NULL;
}

/* ---------------------------------------------------------------- config */

static bool is_server(const cJSON *config) { return gw_str_eq(gw_json_str(config, "mode", "client"), "server"); }

static unsigned caps(const cJSON *config) {
    unsigned c = GW_CAP_SUBSCRIBE | GW_CAP_PUBLISH | GW_CAP_WRITE;
    if (!config || is_server(config)) c |= GW_CAP_INBOUND;
    return c;
}

static void add_err(cJSON *errs, const char *pointer, const char *msg) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer);
    cJSON_AddStringToObject(e, "message", msg);
    cJSON_AddItemToArray(errs, e);
}

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    if (is_server(config)) {
        if (!*gw_json_str(config, "inbound_token", "")) add_err(errs, "/inbound_token", "inbound_token is required in server mode");
        return errs;
    }
    if (!*gw_json_str(config, "url", "")) {
        add_err(errs, "/url", "url is required in client mode");
        return errs;
    }
    const cJSON *auth = cJSON_GetObjectItem(config, "auth");
    const char *t = gw_json_str(auth, "type", "none");
    if (!strcmp(t, "bearer") && !*gw_json_str(auth, "token", "")) add_err(errs, "/auth/token", "token is required for bearer auth");
    if (!strcmp(t, "basic") && !*gw_json_str(auth, "username", ""))
        add_err(errs, "/auth/username", "username is required for basic auth");
    const cJSON *tls = cJSON_GetObjectItem(config, "tls");
    if (!gw_json_str(tls, "client_cert", NULL) != !gw_json_str(tls, "client_key", NULL))
        add_err(errs, "/tls/client_cert", "client_cert and client_key go together");
    return errs;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    if (!*address) return true; /* the channel of raw messages */
    const char *why = gw_mqtt_check_topic(address, role == GW_ADDR_SOURCE);
    return why ? gw_invalid_address(err, address, "%s", why) : true;
}

static bool chan_matches(const char *pattern, const char *channel) {
    if (!*pattern || !*channel) return !strcmp(pattern, channel);
    return gw_mqtt_matches(pattern, channel);
}

static bool matches(const cJSON *config, const char *pattern, const char *address) {
    return chan_matches(pattern, address);
}

static gw_strv wildcard_parts(const cJSON *config, const char *pattern, const char *address) {
    gw_strv out = {0};
    if (*pattern && gw_mqtt_has_wildcards(pattern)) gw_mqtt_wildcard_parts(pattern, address, &out);
    return out;
}

static bool has_wildcards(const cJSON *config, const char *address) { return gw_mqtt_has_wildcards(address); }

/* --------------------------------------------------------------- messages */

/* Route one received message to the matching subscriptions. channel: forced
 * channel (inbound path) or NULL to read it from the message. */
static void handle_message(wsd *d, const char *text, size_t len, const char *channel) {
    cJSON *doc = NULL;
    char *chan = NULL;
    char *why = NULL;
    if (!d->raw) {
        doc = cJSON_ParseWithLength(text, len);
        if (!doc) {
            char shown[41];
            size_t n = len < 40 ? len : 40, k = 0;
            for (size_t i = 0; i < n; i++) shown[k++] = (text[i] >= 32 && text[i] < 127) ? text[i] : '?';
            shown[k] = 0;
            why = gw_printf("message is not JSON: '%s'", shown);
        }
    }
    if (channel) {
        chan = strdup(channel);
    } else if (doc) {
        const cJSON *t = gw_json_pointer(doc, d->topic_pointer);
        chan = strdup(cJSON_IsString(t) ? t->valuestring : "");
    } else {
        chan = strdup("");
    }
    pthread_mutex_lock(&d->mu);
    for (size_t i = 0; i < d->nsubs; i++) {
        wsub *s = &d->subs[i];
        if (!chan_matches(s->pattern, chan)) continue;
        if (s->message) {
            cJSON *m = cJSON_CreateObject();
            const cJSON *node = doc && d->value_pointer ? gw_json_pointer(doc, d->value_pointer) : NULL;
            char *part = node ? gw_json_print(node) : NULL; /* the value part, as the bridge decodes it */
            char *b = part ? gw_base64_encode((const uint8_t *)part, strlen(part), false)
                           : gw_base64_encode((const uint8_t *)text, len, false);
            free(part);
            cJSON_AddStringToObject(m, "payload", b);
            free(b);
            cJSON_AddFalseToObject(m, "retain");
            cJSON_AddNullToObject(m, "response_topic");
            cJSON_AddNullToObject(m, "correlation_data");
            cJSON_AddObjectToObject(m, "user_properties");
            gw_value mv;
            gw_value_init(&mv, m, GW_Q_GOOD);
            gw_conn_deliver(d->x, s->key, chan, &mv);
            continue;
        }
        if (why) {
            gw_conn_deliver_error(d->x, s->key, chan, "%s", why);
            continue;
        }
        gw_value v;
        if (d->raw) {
            char *str = strndup(text, len);
            gw_value_init(&v, cJSON_CreateString(str), GW_Q_GOOD);
            free(str);
        } else if (d->value_pointer) {
            const cJSON *node = gw_json_pointer(doc, d->value_pointer);
            if (!node) {
                gw_conn_deliver_error(d->x, s->key, chan, "pointer %s not found in the message", d->value_pointer);
                continue;
            }
            gw_value_init(&v, cJSON_Duplicate(node, true), GW_Q_GOOD);
        } else {
            gw_err err = {0};
            if (!gw_value_from_json(cJSON_Duplicate(doc, true), &v, &err)) {
                gw_conn_deliver_error(d->x, s->key, chan, "%s", err.message ? err.message : "invalid value");
                gw_err_clear(&err);
                continue;
            }
        }
        gw_conn_deliver(d->x, s->key, chan, &v);
    }
    pthread_mutex_unlock(&d->mu);
    cJSON_Delete(doc);
    free(chan);
    free(why);
}

static char *encode(wsd *d, const char *channel, const gw_value *v) {
    if (d->raw)
        return cJSON_IsString(v->value) ? strdup(v->value->valuestring) : v->value ? gw_json_print(v->value) : strdup("null");
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "topic", channel);
    cJSON_AddItemToObject(o, "value", v->value ? cJSON_Duplicate(v->value, true) : cJSON_CreateNull());
    cJSON_AddStringToObject(o, "quality", gw_quality_name(v->quality));
    char ts[32];
    int64_t t = v->source_ts ? v->source_ts : v->server_ts ? v->server_ts : gw_now_ms();
    cJSON_AddStringToObject(o, "timestamp", gw_ts_format(t, ts));
    if (v->quality != GW_Q_GOOD && v->status_detail) cJSON_AddStringToObject(o, "status", v->status_detail);
    char *s = gw_json_print(o);
    cJSON_Delete(o);
    return s;
}

/* ----------------------------------------------------------- client mode */

static void queue_push(wsd *d, const char *text, size_t len, bool front) {
    /* d->mu held */
    qmsg *m = malloc(sizeof *m);
    m->buf = malloc(LWS_PRE + len + 1);
    memcpy(m->buf + LWS_PRE, text, len);
    m->len = len;
    m->next = NULL;
    if (front) {
        m->next = d->qh;
        d->qh = m;
        if (!d->qt) d->qt = m;
    } else {
        if (d->qt) d->qt->next = m;
        else d->qh = m;
        d->qt = m;
    }
    d->qn++;
    while (d->qn > d->max_queue) { /* oldest dropped */
        qmsg *o = d->qh;
        d->qh = o->next;
        if (!d->qh) d->qt = NULL;
        d->qn--;
        free(o->buf);
        free(o);
    }
}

static void queue_clear(wsd *d) {
    while (d->qh) {
        qmsg *n = d->qh->next;
        free(d->qh->buf);
        free(d->qh);
        d->qh = n;
    }
    d->qt = NULL;
    d->qn = 0;
}

static void send_on_connect(wsd *d) {
    /* d->mu held: on_connect goes ahead of anything already queued */
    const cJSON *oc = cJSON_GetObjectItem(d->config, "on_connect");
    int n = cJSON_GetArraySize(oc);
    for (int i = n - 1; i >= 0; i--) {
        const cJSON *m = cJSON_GetArrayItem(oc, i);
        char *s = cJSON_IsString(m) ? strdup(m->valuestring) : gw_json_print(m);
        queue_push(d, s, strlen(s), true);
        free(s);
    }
}

static int client_cb(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len) {
    struct lws_context *ctx = lws_get_context(wsi);
    wsd *d = ctx ? lws_context_user(ctx) : NULL;
    if (!d) return 0;
    switch (reason) {
    case LWS_CALLBACK_CLIENT_APPEND_HANDSHAKE_HEADER: {
        unsigned char **p = in, *end = *p + len;
        const cJSON *h;
        cJSON_ArrayForEach(h, cJSON_GetObjectItem(d->config, "headers")) {
            if (!cJSON_IsString(h)) continue;
            char nm[128];
            snprintf(nm, sizeof nm, "%s:", h->string);
            if (lws_add_http_header_by_name(wsi, (const unsigned char *)nm, (const unsigned char *)h->valuestring,
                                            (int)strlen(h->valuestring), p, end))
                return -1;
        }
        if (d->auth_header &&
            lws_add_http_header_by_token(wsi, WSI_TOKEN_HTTP_AUTHORIZATION, (const unsigned char *)d->auth_header,
                                         (int)strlen(d->auth_header), p, end))
            return -1;
        break;
    }
    case LWS_CALLBACK_CLIENT_ESTABLISHED:
        pthread_mutex_lock(&d->mu);
        d->connected = true;
        send_on_connect(d);
        pthread_cond_broadcast(&d->cv);
        pthread_mutex_unlock(&d->mu);
        lws_callback_on_writable(wsi);
        break;
    case LWS_CALLBACK_CLIENT_CONNECTION_ERROR: {
        char *msg = gw_printf("%s", in && len ? (const char *)in : "connection failed");
        pthread_mutex_lock(&d->mu);
        bool was = d->connected;
        d->wsi = NULL;
        d->connected = false;
        if (!was) {
            d->failed = true;
            free(d->conn_error);
            d->conn_error = msg;
            msg = NULL;
            pthread_cond_broadcast(&d->cv);
        }
        bool report = was && !d->closing;
        pthread_mutex_unlock(&d->mu);
        if (report) gw_conn_lost(d->x, "%s", msg);
        free(msg);
        break;
    }
    case LWS_CALLBACK_CLIENT_CLOSED: {
        pthread_mutex_lock(&d->mu);
        bool report = d->connected && !d->closing;
        d->connected = false;
        d->wsi = NULL;
        pthread_cond_broadcast(&d->cv);
        pthread_mutex_unlock(&d->mu);
        if (report) gw_conn_lost(d->x, "the server closed the connection");
        break;
    }
    case LWS_CALLBACK_CLIENT_RECEIVE:
        gw_sb_addn(&d->frag, in, len);
        if (d->frag.len > MAX_MESSAGE) return -1;
        if (lws_is_final_fragment(wsi) && !lws_remaining_packet_payload(wsi)) {
            handle_message(d, d->frag.buf ? d->frag.buf : "", d->frag.len, NULL);
            gw_sb_free(&d->frag);
        }
        break;
    case LWS_CALLBACK_CLIENT_WRITEABLE: {
        pthread_mutex_lock(&d->mu);
        qmsg *m = d->qh;
        if (m) {
            d->qh = m->next;
            if (!d->qh) d->qt = NULL;
            d->qn--;
        }
        bool more = d->qh != NULL;
        pthread_mutex_unlock(&d->mu);
        if (m) {
            int n = lws_write(wsi, (unsigned char *)m->buf + LWS_PRE, m->len, LWS_WRITE_TEXT);
            free(m->buf);
            free(m);
            if (n < 0) return -1;
        }
        if (more) lws_callback_on_writable(wsi);
        break;
    }
    case LWS_CALLBACK_EVENT_WAIT_CANCELLED:
        pthread_mutex_lock(&d->mu);
        if (d->wsi && d->connected && d->qh) lws_callback_on_writable(d->wsi);
        pthread_mutex_unlock(&d->mu);
        break;
    default:
        break;
    }
    (void)user;
    return 0;
}

static const struct lws_protocols CLIENT_PROTOCOLS[] = {
    {CLIENT_PROTOCOL, client_cb, 0, 65536, 0, NULL, 0},
    LWS_PROTOCOL_LIST_TERM,
};

static void *service(void *arg) {
    wsd *d = arg;
    while (!d->stop) lws_service(d->ctx, 0);
    return NULL;
}

static bool client_start(wsd *d, gw_err *err) {
    const cJSON *config = d->config;
    const cJSON *tls = cJSON_GetObjectItem(config, "tls");
    const char *url = gw_json_str(config, "url", "");
    bool wss = gw_starts_with(url, "wss://");
    const cJSON *auth = cJSON_GetObjectItem(config, "auth");
    const char *atype = gw_json_str(auth, "type", "none");
    if (!strcmp(atype, "bearer")) {
        d->auth_header = gw_printf("Bearer %s", gw_json_str(auth, "token", ""));
    } else if (!strcmp(atype, "basic")) {
        char *up = gw_printf("%s:%s", gw_json_str(auth, "username", ""), gw_json_str(auth, "password", ""));
        char *b = gw_base64_encode((const uint8_t *)up, strlen(up), false);
        d->auth_header = gw_printf("Basic %s", b);
        free(up);
        free(b);
    }
    struct lws_context_creation_info info;
    memset(&info, 0, sizeof info);
    info.port = CONTEXT_PORT_NO_LISTEN;
    info.protocols = CLIENT_PROTOCOLS;
    info.user = d;
    info.options = wss ? LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT : 0;
    if (wss) {
        info.client_ssl_ca_filepath = gw_json_str(tls, "ca_file", NULL);
        info.client_ssl_cert_filepath = gw_json_str(tls, "client_cert", NULL);
        info.client_ssl_private_key_filepath = gw_json_str(tls, "client_key", NULL);
    }
    d->ctx = lws_create_context(&info);
    if (!d->ctx) return gw_fail(err, GW_E_PERMANENT, 0, "cannot set up the WebSocket client (TLS files?)");

    char *copy = strdup(url);
    const char *prot = NULL, *address = NULL, *path = NULL;
    int port = 0;
    if (lws_parse_uri(copy, &prot, &address, &port, &path)) {
        free(copy);
        return gw_fail(err, GW_E_PERMANENT, 0, "url %s cannot be parsed", url);
    }
    char *fullpath = gw_printf("/%s", path ? path : "");
    int ping = (int)gw_json_num(config, "ping_interval_s", 30);
    if (ping > 0) {
        d->retry.secs_since_valid_ping = (uint16_t)ping;
        d->retry.secs_since_valid_hangup = (uint16_t)(ping * 2 + 5);
    }
    struct lws_client_connect_info ci;
    memset(&ci, 0, sizeof ci);
    ci.context = d->ctx;
    ci.address = address;
    ci.port = port;
    ci.path = fullpath;
    ci.host = address;
    ci.origin = address;
    ci.local_protocol_name = CLIENT_PROTOCOL;
    ci.protocol = gw_json_str(config, "subprotocol", NULL);
    ci.pwsi = &d->wsi;
    if (ping > 0) ci.retry_and_idle_policy = &d->retry;
    if (wss) {
        ci.ssl_connection = LCCSCF_USE_SSL;
        if (gw_json_bool(tls, "insecure_skip_verify", false))
            ci.ssl_connection |= LCCSCF_ALLOW_SELFSIGNED | LCCSCF_SKIP_SERVER_CERT_HOSTNAME_CHECK | LCCSCF_ALLOW_EXPIRED |
                                 LCCSCF_ALLOW_INSECURE;
    }
    pthread_mutex_lock(&d->mu);
    struct lws *w = lws_client_connect_via_info(&ci);
    pthread_mutex_unlock(&d->mu);
    free(fullpath);
    free(copy);
    if (!w && !d->failed) return gw_fail(err, GW_E_IO, 0, "cannot connect to %s", url);
    d->thread_started = pthread_create(&d->thread, NULL, service, d) == 0;
    /* wait for the handshake */
    struct timespec until;
    clock_gettime(CLOCK_REALTIME, &until);
    until.tv_sec += (time_t)gw_json_num(config, "connect_timeout_s", 10);
    pthread_mutex_lock(&d->mu);
    while (!d->connected && !d->failed)
        if (pthread_cond_timedwait(&d->cv, &d->mu, &until)) break;
    bool ok = d->connected;
    char *why = d->conn_error ? strdup(d->conn_error) : strdup("the handshake timed out");
    pthread_mutex_unlock(&d->mu);
    if (!ok) gw_fail(err, GW_E_IO, 0, "cannot connect to %s: %s", url, why);
    free(why);
    return ok;
}

static void client_stop(wsd *d) {
    pthread_mutex_lock(&d->mu);
    d->closing = true;
    pthread_mutex_unlock(&d->mu);
    if (d->ctx) {
        d->stop = true;
        lws_cancel_service(d->ctx);
        if (d->thread_started) pthread_join(d->thread, NULL);
        lws_context_destroy(d->ctx);
    }
}

/* ----------------------------------------------------------- server mode */

static int srv_accept(gw_gateway *gw, gw_req *req, void **ctx_out) {
    /* /api/v1/connectors/{id}/ws */
    const char *path = gw_req_path(req) + strlen("/api/v1/connectors/");
    size_t n = strlen(path) - strlen("/ws");
    char *id = strndup(path, n);
    gw_conn *c = strchr(id, '/') ? NULL : gw_conn_find(gw, id);
    if (!c || strcmp(gw_conn_kind_name(c), "websocket") || !is_server(gw_conn_config(c))) {
        free(id);
        return 404;
    }
    const char *token = gw_req_header(req, "x-hub-token");
    if (!token) token = gw_req_query(req, "token");
    pthread_mutex_lock(&g_reg_mu);
    wsd *d = server_find(id);
    int status = !d                                                  ? 503
                 : !token || !gw_consttime_eq(token, d->token)      ? 401
                 : (int)d->npeers >= d->max_clients                 ? 503
                                                                    : 0;
    pthread_mutex_unlock(&g_reg_mu);
    if (status) {
        free(id);
        return status;
    }
    peer *p = calloc(1, sizeof *p);
    p->id = id;
    *ctx_out = p;
    return 0;
}

static void srv_open(gw_gateway *gw, gw_wsconn *wc, void *ctx) {
    peer *p = ctx;
    p->wc = wc;
    pthread_mutex_lock(&g_reg_mu);
    wsd *d = server_find(p->id);
    if (d) {
        d->peers = realloc(d->peers, (d->npeers + 1) * sizeof *d->peers);
        d->peers[d->npeers++] = p;
    } else {
        gw_ws_close(wc, 1001, "connector stopped");
    }
    pthread_mutex_unlock(&g_reg_mu);
}

static void srv_message(gw_gateway *gw, gw_wsconn *wc, void *ctx, const char *text, size_t len) {
    peer *p = ctx;
    pthread_mutex_lock(&g_reg_mu);
    wsd *d = server_find(p->id);
    if (d) handle_message(d, text, len, NULL);
    pthread_mutex_unlock(&g_reg_mu);
}

static void srv_closed(gw_gateway *gw, gw_wsconn *wc, void *ctx) {
    peer *p = ctx;
    pthread_mutex_lock(&g_reg_mu);
    wsd *d = server_find(p->id);
    for (size_t i = 0; d && i < d->npeers; i++)
        if (d->peers[i] == p) {
            d->peers[i] = d->peers[--d->npeers];
            break;
        }
    pthread_mutex_unlock(&g_reg_mu);
    free(p->id);
    free(p);
}

const gw_ws_handler gw_kind_ws_server_handler = {srv_accept, srv_open, srv_message, srv_closed};

/* --------------------------------------------------------------- lifecycle */

static void wsd_free(wsd *d) {
    queue_clear(d);
    for (size_t i = 0; i < d->nsubs; i++) free(d->subs[i].pattern);
    free(d->subs);
    free(d->peers);
    gw_sb_free(&d->frag);
    free(d->conn_error);
    free(d->auth_header);
    free(d->token);
    free(d->topic_pointer);
    free(d->value_pointer);
    free(d->id);
    cJSON_Delete(d->config);
    pthread_mutex_destroy(&d->mu);
    pthread_cond_destroy(&d->cv);
    free(d);
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    wsd *d = calloc(1, sizeof *d);
    d->x = x;
    d->id = strdup(gw_conn_ctx_id(x));
    d->config = cJSON_Duplicate(config, true);
    d->server = is_server(config);
    d->raw = gw_str_eq(gw_json_str(config, "format", "json"), "raw");
    d->topic_pointer = strdup(gw_json_str(config, "topic_pointer", "/topic"));
    const char *vp = gw_json_str(config, "value_pointer", NULL);
    d->value_pointer = vp ? strdup(vp) : NULL;
    d->max_queue = (size_t)gw_json_num(config, "max_queue", 10000);
    pthread_mutex_init(&d->mu, NULL);
    pthread_cond_init(&d->cv, NULL);
    if (d->server) {
        d->token = strdup(gw_json_str(config, "inbound_token", ""));
        d->max_clients = (int)gw_json_num(config, "max_clients", 32);
        pthread_mutex_lock(&g_reg_mu);
        d->next = g_servers;
        g_servers = d;
        pthread_mutex_unlock(&g_reg_mu);
        return d;
    }
    if (!client_start(d, err)) {
        client_stop(d);
        wsd_free(d);
        return NULL;
    }
    return d;
}

static void stop(void *arg) {
    wsd *d = arg;
    if (d->server) {
        pthread_mutex_lock(&g_reg_mu);
        for (wsd **pp = &g_servers; *pp; pp = &(*pp)->next)
            if (*pp == d) {
                *pp = d->next;
                break;
            }
        for (size_t i = 0; i < d->npeers; i++) gw_ws_close(d->peers[i]->wc, 1001, "connector stopped");
        d->npeers = 0;
        pthread_mutex_unlock(&g_reg_mu);
    } else {
        client_stop(d);
    }
    wsd_free(d);
}

/* ------------------------------------------------------------- operations */

static bool subscribe(void *arg, uint64_t key, const char *address, const cJSON *options, gw_err *err) {
    wsd *d = arg;
    pthread_mutex_lock(&d->mu);
    d->subs = realloc(d->subs, (d->nsubs + 1) * sizeof *d->subs);
    d->subs[d->nsubs++] = (wsub){key, strdup(address), gw_str_eq(gw_json_str(options, "format", NULL), "message")};
    pthread_mutex_unlock(&d->mu);
    return true;
}

static void unsubscribe(void *arg, uint64_t key) {
    wsd *d = arg;
    pthread_mutex_lock(&d->mu);
    for (size_t i = 0; i < d->nsubs; i++)
        if (d->subs[i].key == key) {
            free(d->subs[i].pattern);
            d->subs[i] = d->subs[--d->nsubs];
            break;
        }
    pthread_mutex_unlock(&d->mu);
}

static bool write_value(void *arg, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    wsd *d = arg;
    char *msg;
    if (gw_str_eq(gw_json_str(options, "format", NULL), "bytes")) { /* bridges: the text as is */
        const char *b64 = cJSON_IsObject(v->value) ? gw_json_str(v->value, "b64", NULL) : NULL;
        size_t n = 0;
        uint8_t *raw = b64 ? gw_base64_decode(b64, &n, false) : NULL;
        if (raw) {
            msg = gw_bytes_str((const char *)raw, n);
            free(raw);
        } else {
            msg = cJSON_IsString(v->value) ? strdup(v->value->valuestring) : v->value ? gw_json_print(v->value) : strdup("");
        }
    } else {
        msg = encode(d, address, v);
    }
    size_t len = strlen(msg);
    bool ok = true;
    if (d->server) {
        pthread_mutex_lock(&g_reg_mu);
        for (size_t i = 0; i < d->npeers; i++) gw_ws_send_lossy(d->peers[i]->wc, msg, len);
        pthread_mutex_unlock(&g_reg_mu);
    } else {
        pthread_mutex_lock(&d->mu);
        if (!d->connected) {
            ok = gw_fail(err, GW_E_IO, 0, "not connected");
        } else {
            queue_push(d, msg, len, false);
        }
        pthread_mutex_unlock(&d->mu);
        if (ok) lws_cancel_service(d->ctx);
    }
    free(msg);
    return ok;
}

/* POST /api/v1/connectors/{id}/inbound/{channel}: one message, as if a peer sent it. */
static bool inbound(void *arg, const char *path, const cJSON *body, const cJSON *headers, gw_err *err) {
    wsd *d = arg;
    if (!d->server) return gw_fail(err, "capability_not_supported", 409, "inbound needs mode server");
    const char *token = gw_json_str(headers, "x-hub-token", NULL);
    if (!token || !gw_consttime_eq(token, d->token)) return gw_fail(err, "unauthorized", 401, "invalid X-Hub-Token");
    char *text = cJSON_IsString(body) && d->raw ? strdup(body->valuestring) : gw_json_print(body);
    while (path && *path == '/') path++; /* the runtime passes "/<path>" */
    handle_message(d, text, strlen(text), path && *path ? path : NULL);
    free(text);
    return true;
}

const gw_conn_kind gw_kind_websocket = {
    .kind = "websocket",
    .offline_queue_key = "max_queue",
    .offline_queue_default = 10000,
    .caps = caps,
    .empty_address_ok = true,
    .check_config = check_config,
    .validate_address = validate_address,
    .matches = matches,
    .wildcard_parts = wildcard_parts,
    .has_wildcards = has_wildcards,
    .start = start,
    .stop = stop,
    .write = write_value,
    .subscribe = subscribe,
    .unsubscribe = unsubscribe,
    .inbound = inbound,
};
