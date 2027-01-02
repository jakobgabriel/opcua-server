/* End-to-end tests of the opcua-server binary: every bridge direction against
 * real peers (Mosquitto for MQTT and Sparkplug B, a WebSocket client, an OPC UA
 * client, the REST API).
 *
 *   test_e2e [path/to/opcua-server]
 *
 * $E2E_ONLY=<part of a scenario name> runs a subset; $E2E_THROUGHPUT_S sets the
 * length of the 1000 changes/s check (default 5, 0 skips it); $E2E_START_TIMEOUT_MS
 * how long a server may take to start (default 10000, e.g. 60000 under valgrind).
 *
 * Each scenario writes a configuration, starts the binary on free ports and
 * plays the peers. A Mosquitto broker is started from $MOSQUITTO, or found on
 * the PATH or in /usr/sbin; without one the MQTT and Sparkplug scenarios are
 * skipped (exit 77 when nothing ran). */
#define _GNU_SOURCE
#include <math.h>
#include <arpa/inet.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <modbus.h>
#include <mosquitto.h>
#include <mqtt_protocol.h>
#include <netinet/in.h>
#include <open62541/client.h>
#include <open62541/client_config_default.h>
#include <open62541/client_highlevel.h>
#include <open62541/client_subscriptions.h>
#include <open62541/plugin/log_stdout.h>
#include <open62541/plugin/pki_default.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <sys/mman.h>
#include <unistd.h>

#include "snap7_peer.h"
#include "gw_conns.h"
#include "gw_uaconv.h"
#include "gw_sp_codec.h"
#include "gw_test.h"
#include "gw_util.h"

#ifndef OPCUA_SERVER_BIN
#define OPCUA_SERVER_BIN "./opcua-server"
#endif

#define TOKEN "admintoken"
#define WS_TOKEN "peertoken-0123456789abcdef"

static const char *server_bin = OPCUA_SERVER_BIN;
static char workdir[256];
static int mq_tls_port;
static bool have_tls_broker;
static int base_port, ua_port, http_port, mq_port, mb_port, s7_port, s7plus_port, ads_port, ads_udp_port, fins_port, cip_port, melsec_port, keyence_port, panasonic_port, bacnet_port, pccc_port, saia_port;
static pid_t broker_pid, server_pid;
static bool have_broker;
static int scenario_no;

static int64_t now_ms(void) { return gw_mono_ms(); }
static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

/* Re-evaluates cond every 50 ms until it holds or ms passed; the value of cond after. */
#define WAIT_FOR(cond, ms)                                                   \
    ({                                                                       \
        int64_t _end = now_ms() + (ms);                                      \
        bool _ok;                                                            \
        while (!(_ok = (cond)) && now_ms() < _end) sleep_ms(50);             \
        _ok;                                                                 \
    })

#undef CHECKM /* here every check is a line of the log */
#define CHECKM(cond, ...)                                       \
    do {                                                        \
        gw_t_checks++;                                          \
        bool _c = (cond);                                       \
        fprintf(stderr, "  %s ", _c ? "ok  " : "FAIL");         \
        fprintf(stderr, __VA_ARGS__);                           \
        fprintf(stderr, "\n");                                  \
        if (!_c) gw_t_failed++;                                 \
    } while (0)

/* ------------------------------------------------------------------ processes */

static pid_t spawn(char *const argv[], const char *log) {
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
        }
        execv(argv[0], argv);
        _exit(127);
    }
    return pid;
}

static void stop(pid_t *pid) {
    if (*pid <= 0) return;
    kill(*pid, SIGTERM);
    for (int i = 0; i < 50 && waitpid(*pid, NULL, WNOHANG) == 0; i++) sleep_ms(100);
    kill(*pid, SIGKILL);
    waitpid(*pid, NULL, 0);
    *pid = 0;
}

static bool port_open(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool ok = connect(fd, (struct sockaddr *)&a, sizeof a) == 0;
    close(fd);
    return ok;
}

/* A POST without Content-Length (`curl -X POST`) is answered and the connection closed: a next request
 * on it would be taken for a body and never answered. */
static bool bodyless_post_closes(const char *path) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)http_port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timeval tv = {.tv_sec = 10};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char rq[300], buf[2048];
    int n = snprintf(rq, sizeof rq, "POST /api/v1%s HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer " TOKEN "\r\n\r\n", path);
    ssize_t k = -1;
    size_t have = 0;
    if (connect(fd, (struct sockaddr *)&a, sizeof a) == 0 && write(fd, rq, (size_t)n) == n)
        while ((k = recv(fd, buf + have, sizeof buf - 1 - have, 0)) > 0) have += (size_t)k;
    buf[have] = 0;
    close(fd);
    return k == 0 && strstr(buf, " 200 ") && strstr(buf, "connection: close");
}

static const char *find_mosquitto(void) {
    const char *env = getenv("MOSQUITTO");
    if (env && access(env, X_OK) == 0) return env;
    static const char *const CANDIDATES[] = {"/usr/sbin/mosquitto", "/usr/bin/mosquitto", "/usr/local/sbin/mosquitto",
                                             "/usr/local/bin/mosquitto"};
    for (size_t i = 0; i < sizeof CANDIDATES / sizeof *CANDIDATES; i++)
        if (access(CANDIDATES[i], X_OK) == 0) return CANDIDATES[i];
    return NULL;
}

static bool start_broker(void) {
    const char *bin = find_mosquitto();
    if (!bin) return false;
    char conf[300], log[300];
    snprintf(conf, sizeof conf, "%s/mosquitto.conf", workdir);
    snprintf(log, sizeof log, "%s/mosquitto.log", workdir);
    FILE *f = fopen(conf, "w");
    fprintf(f, "listener %d 127.0.0.1\nallow_anonymous true\npersistence false\n", mq_port);
    /* a TLS listener with a test CA, and a second CA the broker's certificate is not from */
    char cmd[2048];
    snprintf(cmd, sizeof cmd,
             "cd %s && for ca in ca other; do openssl req -x509 -newkey rsa:2048 -nodes -days 2 -subj /CN=$ca-e2e "
             "-keyout $ca.key -out $ca.crt; done && openssl req -newkey rsa:2048 -nodes -subj /CN=127.0.0.1 -keyout "
             "broker.key -out broker.csr && printf 'subjectAltName=IP:127.0.0.1\\n' > san.ext && openssl x509 -req -in "
             "broker.csr -CA ca.crt -CAkey ca.key -CAcreateserial -days 2 -extfile san.ext -out broker.crt "
             /* Mosquitto started as root reads them as the mosquitto user */
             "&& chmod 644 ca.crt other.crt broker.crt broker.key && chmod 711 %s",
             workdir, workdir);
    char *quiet = gw_printf("(%s) >/dev/null 2>&1", cmd);
    if (system(quiet) == 0) {
        fprintf(f, "listener %d 127.0.0.1\ncafile %s/ca.crt\ncertfile %s/broker.crt\nkeyfile %s/broker.key\n", mq_tls_port,
                workdir, workdir, workdir);
        have_tls_broker = true;
    }
    free(quiet);
    fclose(f);
    char *argv[] = {(char *)bin, "-c", conf, NULL};
    broker_pid = spawn(argv, log);
    return WAIT_FOR(port_open(mq_port) && (!have_tls_broker || port_open(mq_tls_port)), 5000);
}

/* Writes the configuration (printf-style; %1$d UA port, %2$d HTTP port, %3$d broker port) and starts the server. */
static bool start_server(const char *fmt) {
    scenario_no++;
    char path[300], log[300];
    snprintf(path, sizeof path, "%s/config%d.json", workdir, scenario_no);
    snprintf(log, sizeof log, "%s/server%d.log", workdir, scenario_no);
    FILE *f = fopen(path, "w");
    fprintf(f, fmt, ua_port, http_port, mq_port);
    fclose(f);
    char *argv[] = {(char *)server_bin, "--config", path, NULL};
    server_pid = spawn(argv, log);
    const char *wait = getenv("E2E_START_TIMEOUT_MS"); /* longer under valgrind */
    bool ok = WAIT_FOR(port_open(http_port) && port_open(ua_port), wait ? atoi(wait) : 10000);
    if (!ok) fprintf(stderr, "  server did not start, see %s\n", log);
    sleep_ms(500); /* bridges set up */
    return ok;
}

/* ------------------------------------------------------------------ REST */

typedef struct {
    char *data;
    size_t len;
} buf;

static size_t on_body(char *p, size_t s, size_t n, void *ud) {
    buf *b = ud;
    b->data = realloc(b->data, b->len + s * n + 1);
    memcpy(b->data + b->len, p, s * n);
    b->len += s * n;
    b->data[b->len] = 0;
    return s * n;
}

/* status code; *out (if given) the parsed body or NULL; the body sent as content_type */
static const char *api_token = TOKEN; /* changed by tests of roles and scopes */
static long api_ct(const char *method, const char *path, const char *body, const char *content_type, cJSON **out) {
    CURL *c = curl_easy_init();
    char url[512], ct[128];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/api/v1%s", http_port, path);
    snprintf(ct, sizeof ct, "Content-Type: %s", content_type);
    char au[128];
    snprintf(au, sizeof au, "Authorization: Bearer %s", api_token);
    struct curl_slist *h = curl_slist_append(NULL, au);
    h = curl_slist_append(h, ct);
    buf b = {0};
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_NOPROXY, "*");
    if (body) curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    long status = 0;
    if (curl_easy_perform(c) == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);
    if (out) *out = b.data ? cJSON_Parse(b.data) : NULL;
    free(b.data);
    return status;
}

static long api(const char *method, const char *path, const char *body, cJSON **out) {
    return api_ct(method, path, body, "application/json", out);
}

static char *url_escape(const char *s) {
    gw_sb sb = {0};
    for (; *s; s++)
        if (*s == '/') gw_sb_add(&sb, "%2F");
        else if (*s == ' ') gw_sb_add(&sb, "%20");
        else gw_sb_addc(&sb, *s);
    return gw_sb_take(&sb);
}

/* The tag as JSON or NULL (caller frees). */
static cJSON *tag(const char *name) {
    char *e = url_escape(name), *p = gw_printf("/tags/%s", e);
    cJSON *t = NULL;
    long s = api("GET", p, NULL, &t);
    free(e);
    free(p);
    if (s != 200) {
        cJSON_Delete(t);
        return NULL;
    }
    return t;
}

static bool tag_exists(const char *name) {
    cJSON *t = tag(name);
    cJSON_Delete(t);
    return t != NULL;
}

static double tag_num(const char *name) {
    cJSON *t = tag(name);
    double v = cJSON_IsNumber(cJSON_GetObjectItem(t, "value")) ? cJSON_GetObjectItem(t, "value")->valuedouble : -1e300;
    cJSON_Delete(t);
    return v;
}

static bool tag_field_is(const char *name, const char *field, const char *want) {
    cJSON *t = tag(name);
    bool ok = gw_str_eq(gw_json_str(t, field, NULL), want);
    cJSON_Delete(t);
    return ok;
}

static bool tag_value_json(const char *name, const char *json) {
    cJSON *t = tag(name), *w = cJSON_Parse(json);
    bool ok = t && cJSON_Compare(cJSON_GetObjectItem(t, "value"), w, true);
    cJSON_Delete(t);
    cJSON_Delete(w);
    return ok;
}

static void put_value(const char *name, const char *json) {
    char *e = url_escape(name), *p = gw_printf("/tags/%s/value", e), *body = gw_printf("{\"value\":%s}", json);
    api("PUT", p, body, NULL);
    free(e);
    free(p);
    free(body);
}

static double bridge_num(const char *id, const char *field) {
    char *p = gw_printf("/bridges/%s", id);
    cJSON *b = NULL;
    api("GET", p, NULL, &b);
    double v = gw_json_num(b, field, -1);
    cJSON_Delete(b);
    free(p);
    return v;
}

/* ------------------------------------------------------------------ OPC UA client */

static UA_Client *ua_connect(void) {
    UA_ClientConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.logging = UA_Log_Stdout_new(UA_LOGLEVEL_ERROR);
    UA_ClientConfig_setDefault(&cfg);
    UA_Client *c = UA_Client_newWithConfig(&cfg);
    char url[64];
    snprintf(url, sizeof url, "opc.tcp://127.0.0.1:%d", ua_port);
    if (UA_Client_connect(c, url) != UA_STATUSCODE_GOOD) {
        UA_Client_delete(c);
        return NULL;
    }
    return c;
}

static UA_UInt16 ua_ns(UA_Client *c, const char *uri) {
    UA_String u = UA_STRING((char *)uri);
    UA_UInt16 idx = 0;
    UA_Client_NamespaceGetIndex(c, &u, &idx);
    return idx;
}

static bool ua_read_double(UA_Client *c, UA_UInt16 ns, const char *id, double *out) {
    UA_Variant v;
    UA_Variant_init(&v);
    bool ok = UA_Client_readValueAttribute(c, UA_NODEID_STRING(ns, (char *)id), &v) == UA_STATUSCODE_GOOD &&
              UA_Variant_hasScalarType(&v, &UA_TYPES[UA_TYPES_DOUBLE]);
    if (ok) *out = *(UA_Double *)v.data;
    UA_Variant_clear(&v);
    return ok;
}

static bool ua_read_string(UA_Client *c, UA_UInt16 ns, const char *id, char **out) {
    UA_Variant v;
    UA_Variant_init(&v);
    bool ok = UA_Client_readValueAttribute(c, UA_NODEID_STRING(ns, (char *)id), &v) == UA_STATUSCODE_GOOD &&
              UA_Variant_hasScalarType(&v, &UA_TYPES[UA_TYPES_STRING]);
    if (ok) *out = gw_bytes_str((const char *)((UA_String *)v.data)->data, ((UA_String *)v.data)->length);
    UA_Variant_clear(&v);
    return ok;
}

static UA_StatusCode ua_write_double(UA_Client *c, UA_UInt16 ns, const char *id, double d) {
    UA_Variant v;
    UA_Variant_setScalar(&v, &d, &UA_TYPES[UA_TYPES_DOUBLE]);
    return UA_Client_writeValueAttribute(c, UA_NODEID_STRING(ns, (char *)id), &v);
}

static UA_StatusCode ua_write_uint16(UA_Client *c, UA_UInt16 ns, const char *id, UA_UInt16 x) {
    UA_Variant v;
    UA_Variant_setScalar(&v, &x, &UA_TYPES[UA_TYPES_UINT16]);
    return UA_Client_writeValueAttribute(c, UA_NODEID_STRING(ns, (char *)id), &v);
}

/* Calls method:<path> on folder:<folder> with one double; *out the first Boolean output. */
static UA_StatusCode ua_call1(UA_Client *c, UA_UInt16 ns, const char *folder, const char *method, double arg, bool *out) {
    char *obj = gw_printf("folder:%s", folder), *m = gw_printf("method:%s", method);
    UA_Variant in;
    UA_Variant_setScalar(&in, &arg, &UA_TYPES[UA_TYPES_DOUBLE]);
    size_t n = 0;
    UA_Variant *outs = NULL;
    UA_StatusCode st = UA_Client_call(c, UA_NODEID_STRING(ns, obj), UA_NODEID_STRING(ns, m), 1, &in, &n, &outs);
    if (st == UA_STATUSCODE_GOOD && n && out && UA_Variant_hasScalarType(&outs[0], &UA_TYPES[UA_TYPES_BOOLEAN]))
        *out = *(UA_Boolean *)outs[0].data;
    UA_Array_delete(outs, n, &UA_TYPES[UA_TYPES_VARIANT]);
    free(obj);
    free(m);
    return st;
}

/* ------------------------------------------------------------------ MQTT peer */

typedef struct {
    int64_t at;
    char *topic;
    uint8_t *payload;
    int len;
    bool retain;
    char *corr; /* MQTT 5 correlation data */
} msg;

typedef struct peer peer;
typedef void (*peer_hook)(peer *p, const msg *m);
struct peer {
    struct mosquitto *m;
    pthread_mutex_t mu;
    msg *v;
    size_t n, cap;
    peer_hook hook;
};

static void on_message(struct mosquitto *mo, void *ud, const struct mosquitto_message *mm, const mosquitto_property *props) {
    (void)mo;
    peer *p = ud;
    msg m = {now_ms(), strdup(mm->topic), malloc((size_t)mm->payloadlen + 1), mm->payloadlen, mm->retain, NULL};
    if (mm->payloadlen) memcpy(m.payload, mm->payload, (size_t)mm->payloadlen); /* empty: payload is NULL */
    m.payload[mm->payloadlen] = 0;
    void *cd = NULL;
    uint16_t cdl = 0;
    if (props && mosquitto_property_read_binary(props, MQTT_PROP_CORRELATION_DATA, &cd, &cdl, false)) {
        m.corr = strndup(cd, cdl);
        free(cd);
    }
    if (p->hook) p->hook(p, &m);
    pthread_mutex_lock(&p->mu);
    if (p->n == p->cap) p->v = realloc(p->v, (p->cap = p->cap ? 2 * p->cap : 64) * sizeof *p->v);
    p->v[p->n++] = m;
    pthread_mutex_unlock(&p->mu);
}

static peer *peer_new(const char *id, peer_hook hook, const char *const *subs) {
    peer *p = calloc(1, sizeof *p);
    pthread_mutex_init(&p->mu, NULL);
    p->hook = hook;
    p->m = mosquitto_new(id, true, p);
    mosquitto_int_option(p->m, MOSQ_OPT_PROTOCOL_VERSION, MQTT_PROTOCOL_V5);
    mosquitto_message_v5_callback_set(p->m, on_message);
    if (mosquitto_connect_bind_v5(p->m, "127.0.0.1", mq_port, 30, NULL, NULL) != MOSQ_ERR_SUCCESS) return p;
    for (; subs && *subs; subs++) mosquitto_subscribe_v5(p->m, NULL, *subs, 1, 0, NULL);
    mosquitto_loop_start(p->m);
    sleep_ms(300);
    return p;
}

static void peer_free(peer *p) {
    mosquitto_disconnect(p->m);
    mosquitto_loop_stop(p->m, false);
    mosquitto_destroy(p->m);
    for (size_t i = 0; i < p->n; i++) {
        free(p->v[i].topic);
        free(p->v[i].payload);
        free(p->v[i].corr);
    }
    free(p->v);
    pthread_mutex_destroy(&p->mu);
    free(p);
}

static void pub(peer *p, const char *topic, const void *data, int len, bool retain) {
    mosquitto_publish_v5(p->m, NULL, topic, len, data, 1, retain, NULL);
}
static void pubs(peer *p, const char *topic, const char *text) { pub(p, topic, text, (int)strlen(text), false); }

typedef bool (*msg_pred)(const msg *m, const void *arg);

/* A copy of the first message since `since` on `topic` satisfying pred (NULL: any), within ms. */
static bool wait_msg(peer *p, const char *topic, int64_t since, msg_pred pred, const void *arg, int ms, msg *out) {
    int64_t end = now_ms() + ms;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        for (size_t i = 0; i < p->n; i++) {
            msg *m = &p->v[i];
            if (m->at < since || strcmp(m->topic, topic) || (pred && !pred(m, arg))) continue;
            if (out) {
                *out = *m;
                out->topic = strdup(m->topic);
                out->payload = malloc((size_t)m->len + 1);
                memcpy(out->payload, m->payload, (size_t)m->len + 1);
                out->corr = gw_strdup(m->corr);
            }
            pthread_mutex_unlock(&p->mu);
            return true;
        }
        pthread_mutex_unlock(&p->mu);
        if (now_ms() >= end) return false;
        sleep_ms(50);
    }
}

static int count_msgs(peer *p, const char *topic, int64_t since) {
    int n = 0;
    pthread_mutex_lock(&p->mu);
    for (size_t i = 0; i < p->n; i++) n += p->v[i].at >= since && !strcmp(p->v[i].topic, topic);
    pthread_mutex_unlock(&p->mu);
    return n;
}

static void msg_clear(msg *m) {
    free(m->topic);
    free(m->payload);
    free(m->corr);
    memset(m, 0, sizeof *m);
}

static bool payload_is(const msg *m, const void *arg) { return !strcmp((const char *)m->payload, arg); }
static bool payload_has(const msg *m, const void *arg) { return strstr((const char *)m->payload, arg) != NULL; }
static bool json_field_num(const msg *m, const void *arg) { /* arg "field=value" */
    const char *a = arg, *eq = strchr(a, '=');
    char *field = strndup(a, (size_t)(eq - a));
    cJSON *j = cJSON_Parse((const char *)m->payload);
    bool ok = cJSON_IsNumber(cJSON_GetObjectItem(j, field)) && gw_json_num(j, field, 0) == atof(eq + 1);
    cJSON_Delete(j);
    free(field);
    return ok;
}

/* ------------------------------------------------------------------ WebSocket client */

typedef struct {
    int fd;
    pthread_t th;
    pthread_mutex_t mu;
    cJSON *msgs; /* array of received messages {at, doc} */
    bool stop;
} wsc;

static bool read_full(int fd, void *b, size_t n) {
    uint8_t *p = b;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) return false;
        p += r;
        n -= (size_t)r;
    }
    return true;
}

static void *ws_reader(void *arg) {
    wsc *w = arg;
    while (!w->stop) {
        uint8_t h[2];
        if (!read_full(w->fd, h, 2)) break;
        uint64_t len = h[1] & 0x7f;
        if (len == 126) {
            uint8_t e[2];
            if (!read_full(w->fd, e, 2)) break;
            len = (uint64_t)e[0] << 8 | e[1];
        } else if (len == 127) {
            uint8_t e[8];
            if (!read_full(w->fd, e, 8)) break;
            len = 0;
            for (int i = 0; i < 8; i++) len = len << 8 | e[i];
        }
        char *data = malloc(len + 1);
        if (!read_full(w->fd, data, len)) {
            free(data);
            break;
        }
        data[len] = 0;
        if ((h[0] & 0x0f) == 1) {
            cJSON *doc = cJSON_Parse(data);
            if (doc) {
                cJSON *e = cJSON_CreateObject();
                cJSON_AddNumberToObject(e, "at", (double)now_ms());
                cJSON_AddItemToObject(e, "doc", doc);
                pthread_mutex_lock(&w->mu);
                cJSON_AddItemToArray(w->msgs, e);
                pthread_mutex_unlock(&w->mu);
            }
        } else if ((h[0] & 0x0f) == 8) {
            free(data);
            break;
        }
        free(data);
    }
    return NULL;
}

static wsc *ws_open(const char *path) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)http_port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof a)) {
        close(fd);
        return NULL;
    }
    char req[512];
    int n = snprintf(req, sizeof req,
                     "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n",
                     path, http_port);
    if (write(fd, req, (size_t)n) != n) {
        close(fd);
        return NULL;
    }
    char resp[1024];
    size_t got = 0;
    while (got < sizeof resp - 1 && read(fd, resp + got, 1) == 1) {
        got++;
        resp[got] = 0;
        if (got >= 4 && !memcmp(resp + got - 4, "\r\n\r\n", 4)) break;
    }
    if (!strstr(resp, " 101 ")) {
        close(fd);
        return NULL;
    }
    wsc *w = calloc(1, sizeof *w);
    w->fd = fd;
    w->msgs = cJSON_CreateArray();
    pthread_mutex_init(&w->mu, NULL);
    pthread_create(&w->th, NULL, ws_reader, w);
    return w;
}

static void ws_send(wsc *w, const char *text) {
    size_t len = strlen(text), hl = 2;
    uint8_t h[14] = {0x81};
    if (len < 126) {
        h[1] = 0x80 | (uint8_t)len;
    } else {
        h[1] = 0x80 | 126;
        h[2] = (uint8_t)(len >> 8);
        h[3] = (uint8_t)len;
        hl = 4;
    }
    uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    memcpy(h + hl, mask, 4);
    hl += 4;
    uint8_t *frame = malloc(hl + len);
    memcpy(frame, h, hl);
    for (size_t i = 0; i < len; i++) frame[hl + i] = (uint8_t)text[i] ^ mask[i % 4];
    if (write(w->fd, frame, hl + len) < 0) perror("ws write");
    free(frame);
}

static void ws_close(wsc *w) {
    w->stop = true;
    shutdown(w->fd, SHUT_RDWR);
    pthread_join(w->th, NULL);
    close(w->fd);
    cJSON_Delete(w->msgs);
    pthread_mutex_destroy(&w->mu);
    free(w);
}

/* A copy of the first message since `since` whose "topic" is topic and that has key=want_json (NULL: any). */
static cJSON *ws_wait(wsc *w, const char *topic, int64_t since, const char *key, const char *want_json, int ms) {
    cJSON *want = want_json ? cJSON_Parse(want_json) : NULL, *found = NULL;
    int64_t end = now_ms() + ms;
    while (!found) {
        pthread_mutex_lock(&w->mu);
        cJSON *e;
        cJSON_ArrayForEach(e, w->msgs) {
            const cJSON *d = cJSON_GetObjectItem(e, "doc");
            if (gw_json_num(e, "at", 0) < (double)since || !gw_str_eq(gw_json_str(d, "topic", NULL), topic)) continue;
            if (want && !cJSON_Compare(cJSON_GetObjectItem(d, key), want, true)) continue;
            found = cJSON_Duplicate(d, true);
            break;
        }
        pthread_mutex_unlock(&w->mu);
        if (found || now_ms() >= end) break;
        sleep_ms(50);
    }
    cJSON_Delete(want);
    return found;
}

/* ------------------------------------------------------------------ Sparkplug helpers */

typedef struct {
    char name[128];
    uint64_t alias;
    bool has_alias;
    int datatype;
} sp_known;

static sp_known known[256];
static size_t nknown;

static void sp_learn(const gw_sp_payload *p) {
    for (size_t i = 0; i < p->n && nknown < 256; i++)
        if (p->m[i].name) {
            sp_known *k = &known[nknown++];
            snprintf(k->name, sizeof k->name, "%s", p->m[i].name);
            k->has_alias = p->m[i].has_alias;
            k->alias = p->m[i].alias;
            k->datatype = p->m[i].datatype;
        }
}

static int sp_lookup(void *ctx, const char *name, bool has_alias, uint64_t alias) {
    (void)ctx;
    for (size_t i = nknown; i-- > 0;)
        if ((name && !strcmp(known[i].name, name)) || (!name && has_alias && known[i].has_alias && known[i].alias == alias))
            return known[i].datatype;
    return -1;
}

static const char *sp_name_of(const gw_sp_metric *m) {
    if (m->name) return m->name;
    for (size_t i = nknown; i-- > 0;)
        if (known[i].has_alias && known[i].alias == m->alias) return known[i].name;
    return "?";
}

static bool sp_decode_msg(const msg *m, gw_sp_payload *p) { return gw_sp_decode(m->payload, (size_t)m->len, sp_lookup, NULL, p); }

/* The metric `name` of a payload, or NULL. */
static const gw_sp_metric *sp_metric(const gw_sp_payload *p, const char *name) {
    for (size_t i = 0; i < p->n; i++)
        if (!strcmp(sp_name_of(&p->m[i]), name)) return &p->m[i];
    return NULL;
}

static bool sp_has_metric(const msg *m, const void *name) {
    gw_sp_payload p;
    if (!sp_decode_msg(m, &p)) return false;
    bool ok = sp_metric(&p, name) != NULL;
    gw_sp_payload_clear(&p);
    return ok;
}

static bool sp_lacks_metric(const msg *m, const void *name) { return !sp_has_metric(m, name); }

static bool sp_metric_num(const msg *m, const void *arg) { /* "name=value" */
    const char *a = arg, *eq = strrchr(a, '=');
    char *name = strndup(a, (size_t)(eq - a));
    gw_sp_payload p;
    bool ok = false;
    if (sp_decode_msg(m, &p)) {
        const gw_sp_metric *mm = sp_metric(&p, name);
        ok = mm && cJSON_IsNumber(mm->value) && mm->value->valuedouble == atof(eq + 1);
        gw_sp_payload_clear(&p);
    }
    free(name);
    return ok;
}

static void sp_publish(peer *pr, const char *topic, const gw_sp_out *m, size_t n, int seq) {
    size_t len;
    char *why = NULL;
    uint8_t *data = gw_sp_encode(m, n, seq, 0, &len, &why);
    if (!data) {
        fprintf(stderr, "encode failed: %s\n", why);
        free(why);
        return;
    }
    pub(pr, topic, data, (int)len, false);
    free(data);
}

/* ================================================================== scenarios */

static const char *const HUB_HEAD =
    "{\"endpoint\":{\"port\":%1$d},\"security\":{\"policies\":[\"None\"]},\"auth\":{\"anonymous\":true},";
#define HUB_AUTH "\"listen\":\"127.0.0.1:%2$d\",\"auth\":{\"tokens\":[{\"name\":\"admin\",\"role\":\"admin\",\"token\":\"" TOKEN "\"}]},"

static char *cfg(const char *rest) { return gw_printf("%s%s", HUB_HEAD, rest); }

/* ---- mqtt-to-opcua */

static void responder(peer *p, const msg *m) {
    if (strcmp(m->topic, "cmd/start")) return;
    cJSON *req = cJSON_Parse((const char *)m->payload);
    double speed = gw_json_num(cJSON_GetObjectItem(req, "args"), "speed", 0);
    char *reply = NULL, *id = gw_json_print(cJSON_GetObjectItem(req, "id"));
    if (speed < 0) reply = gw_printf("{\"id\":%s,\"status\":\"BadOutOfRange\"}", id);
    else if (speed != 99) reply = gw_printf("{\"id\":%s,\"status\":\"Good\",\"outputs\":{\"ok\":true}}", id);
    free(id);
    if (reply) pubs(p, "cmd/start/reply", reply);
    free(reply);
    cJSON_Delete(req);
}

static void test_mqtt_to_opcua(void) {
    char *c = cfg("\"demo\":{\"methods\":false,\"events\":false},\"hub\":{" HUB_AUTH
                  "\"connectors\":[{\"id\":\"mq\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\",\"reconnect\":{\"initial_ms\":200}}}],"
                  "\"bridges\":[{\"id\":\"min\",\"type\":\"mqtt-to-opcua\","
                  "\"source\":{\"connector\":\"mq\",\"topics\":[\"plant/#\",{\"filter\":\"ext/+\",\"extract\":\"/data/v\"}],\"exclude\":[\"plant/secret\"],"
                  "\"types\":{\"plant/*/count\":\"int32\"}},"
                  "\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"plant/*\"],\"topic_suffix\":\"/set\"},\"stale_after_s\":2,"
                  "\"commands\":[{\"name\":\"Line1/Start\",\"request_topic\":\"cmd/start\",\"response_topic\":\"cmd/start/reply\",\"timeout_ms\":800,"
                  "\"inputs\":[{\"name\":\"speed\",\"datatype\":\"double\"}],\"outputs\":[{\"name\":\"ok\",\"datatype\":\"bool\"}]}]}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    const char *subs[] = {"plant/#", "cmd/#", NULL};
    peer *p = peer_new("e2e-min", responder, subs);
    pubs(p, "plant/line1/temp", "21.5");
    pubs(p, "plant/line1/count", "7");
    pubs(p, "plant/line1/state", "{\"value\":\"run\",\"quality\":\"uncertain\"}");
    pubs(p, "plant/line1/label", "hello world");
    pubs(p, "plant/secret", "1");
    pubs(p, "ext/a", "{\"data\":{\"v\":true}}");
    CHECKM(WAIT_FOR(tag_num("MQTT/plant/line1/temp") == 21.5, 4000), "JSON number -> double tag");
    /* the messages arrive in order per topic only: wait for each one */
    CHECKM(WAIT_FOR(tag_field_is("MQTT/plant/line1/count", "datatype", "int32"), 3000), "types glob -> int32");
    CHECKM(WAIT_FOR(tag_field_is("MQTT/plant/line1/label", "datatype", "string"), 3000), "raw text -> string");
    CHECKM(WAIT_FOR(tag_field_is("MQTT/plant/line1/state", "quality", "uncertain"), 3000), "envelope quality");
    CHECKM(WAIT_FOR(tag_value_json("MQTT/ext/a", "true"), 3000), "extract pointer");
    CHECKM(!tag_exists("MQTT/plant/secret"), "exclude");
    pubs(p, "plant/line1/count", "not a number");
    sleep_ms(300);
    CHECKM(tag_num("MQTT/plant/line1/count") == 7, "non-convertible value dropped");

    UA_Client *ua = ua_connect();
    CHECKM(ua != NULL, "OPC UA client connects");
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        double d = 0;
        CHECKM(ua_read_double(ua, ns, "MQTT/plant/line1/temp", &d) && d == 21.5, "OPC UA read %g", d);
        int64_t t = now_ms();
        CHECKM(ua_write_double(ua, ns, "MQTT/plant/line1/temp", 30.25) == UA_STATUSCODE_GOOD, "OPC UA write");
        CHECKM(wait_msg(p, "plant/line1/temp/set", t, payload_is, "30.25", 3000, NULL), "write-back published on /set");
        bool ok = false;
        UA_StatusCode st = ua_call1(ua, ns, "MQTT/Line1", "MQTT/Line1/Start", 12.5, &ok);
        CHECKM(st == UA_STATUSCODE_GOOD && ok, "command -> outputs (%s)", UA_StatusCode_name(st));
        st = ua_call1(ua, ns, "MQTT/Line1", "MQTT/Line1/Start", -1, NULL);
        CHECKM(st == UA_STATUSCODE_BADOUTOFRANGE, "reply status mapped (%s)", UA_StatusCode_name(st));
        st = ua_call1(ua, ns, "MQTT/Line1", "MQTT/Line1/Start", 99, NULL);
        CHECKM(st == UA_STATUSCODE_BADTIMEOUT, "no reply -> BadTimeout (%s)", UA_StatusCode_name(st));
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    CHECKM(WAIT_FOR(tag_field_is("MQTT/plant/line1/state", "quality", "uncertain") &&
                        tag_field_is("MQTT/plant/line1/label", "quality", "uncertain"), 4000),
           "stale_after_s -> uncertain");
    pubs(p, "plant/line1/label", "again");
    CHECKM(WAIT_FOR(tag_field_is("MQTT/plant/line1/label", "quality", "good"), 2000), "fresh value -> good");
    CHECKM(api("DELETE", "/bridges/min", NULL, NULL) == 409, "config bridge not deletable");
    long s = api("POST", "/bridges",
                 "{\"id\":\"dyn\",\"type\":\"mqtt-to-opcua\",\"source\":{\"connector\":\"mq\",\"topics\":[\"dyn/#\"]},\"target\":{\"root\":\"Dyn\"}}", NULL);
    CHECKM(s == 201, "API bridge created (%ld)", s);
    sleep_ms(300);
    pubs(p, "dyn/x", "1.5");
    CHECKM(WAIT_FOR(tag_num("Dyn/dyn/x") == 1.5, 3000), "API bridge creates the tag");
    s = api("DELETE", "/bridges/dyn", NULL, NULL);
    CHECKM((s == 200 || s == 204) && WAIT_FOR(!tag_exists("Dyn/dyn/x"), 2000), "deleting the bridge removes its tags");
    s = api("POST", "/bridges", "{\"id\":\"bad\",\"type\":\"websocket-to-opcua\",\"source\":{\"connector\":\"mq\",\"topics\":[\"#\"]}}", NULL);
    CHECKM(s == 422, "websocket bridge on an mqtt connector refused (%ld)", s);
    peer_free(p);
    stop(&server_pid);
}

static bool connector_state_is(const char *id, const char *want);

/* ---- opcua-to-mqtt: the first value of every tag is forwarded, also one that comes in with the
 * answer to the subscription */

#define FIRST_N 2000

static void test_first_values(void) {
    char *c = cfg("\"demo\":{\"methods\":false,\"events\":false},\"hub\":{" HUB_AUTH
                  "\"connectors\":[{\"id\":\"mq\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\",\"reconnect\":{\"initial_ms\":200}}},"
                  "{\"id\":\"loop\",\"kind\":\"opcua\",\"config\":{\"endpoint_url\":\"opc.tcp://127.0.0.1:%1$d\",\"publishing_interval_ms\":10}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    int made = 0;
    for (int i = 0; i < FIRST_N; i++) {
        char *t = gw_printf("{\"name\":\"First/T%04d\",\"datatype\":\"int32\"}", i);
        char *path = gw_printf("/tags/First%%2FT%04d/value", i), *v = gw_printf("{\"value\":%d}", i + 1);
        made += api("POST", "/tags", t, NULL) == 201 && api("PUT", path, v, NULL) == 200;
        free(t);
        free(path);
        free(v);
    }
    CHECKM(made == FIRST_N, "%d tags", made);
    CHECKM(WAIT_FOR(connector_state_is("loop", "running") && connector_state_is("mq", "running"), 5000), "connectors run");
    long st = api("POST", "/bridges",
                  "{\"id\":\"first\",\"type\":\"opcua-to-mqtt\",\"source\":{\"connector\":\"loop\","
                  "\"roots\":[\"nsu=urn:opcua-server:hub;s=folder:First\"]},\"target\":{\"connector\":\"mq\",\"prefix\":\"first\"},"
                  "\"options\":{\"metadata\":false}}", NULL);
    CHECKM(st == 201, "bridge created (%ld)", st);
    /* counted here and not at the broker, which drops what a slow subscriber does not fetch */
    CHECKM(WAIT_FOR(bridge_num("first", "forwarded") >= FIRST_N, 20000), "every first value is forwarded (%g)",
           bridge_num("first", "forwarded"));
    stop(&server_pid);
}

/* ---- modbus: a libmodbus TCP server (one client at a time) in a thread */

typedef struct {
    modbus_t *ctx;
    modbus_mapping_t *map;
    pthread_mutex_t mu;
    pthread_t th;
    int listen_fd;
    volatile bool stop;
    volatile bool mute; /* receive requests, answer none */
    bool running;
    int requests[256];  /* per unit id */
    volatile int hole;  /* a holding register the device does not have; 0: none */
    volatile int slow_ms; /* a device that takes this long for each answer */
    struct { int fn, at, v; } seen[1024]; /* the requests in their order (v: of a single write) */
    int nseen;
} mb_server;

static void *mb_server_run(void *arg) {
    mb_server *s = arg;
    uint8_t q[MODBUS_TCP_MAX_ADU_LENGTH];
    while (!s->stop) {
        struct pollfd pf = {.fd = s->listen_fd, .events = POLLIN};
        if (poll(&pf, 1, 100) <= 0) continue;
        if (modbus_tcp_accept(s->ctx, &s->listen_fd) < 0) continue;
        modbus_set_indication_timeout(s->ctx, 0, 100000);
        while (!s->stop) {
            int rc = modbus_receive(s->ctx, q);
            if (rc == 0) continue;
            if (rc < 0) {
                if (errno == ETIMEDOUT) continue;
                break;
            }
            pthread_mutex_lock(&s->mu);
            s->requests[q[modbus_get_header_length(s->ctx) - 1]]++;
            pthread_mutex_unlock(&s->mu);
            if (s->mute) continue;
            if (s->slow_ms) sleep_ms(s->slow_ms);
            pthread_mutex_lock(&s->mu);
            const uint8_t *pdu = q + modbus_get_header_length(s->ctx);
            int at = pdu[1] << 8 | pdu[2], cnt = pdu[3] << 8 | pdu[4];
            if (s->nseen < 1024) {
                s->seen[s->nseen].fn = pdu[0];
                s->seen[s->nseen].at = at;
                s->seen[s->nseen++].v = pdu[0] == 5 ? cnt == 0xFF00 : cnt;
            }
            if (s->hole && pdu[0] == 3 && at <= s->hole && s->hole < at + cnt)
                modbus_reply_exception(s->ctx, q, MODBUS_EXCEPTION_ILLEGAL_DATA_ADDRESS);
            else modbus_reply(s->ctx, q, rc, s->map);
            pthread_mutex_unlock(&s->mu);
        }
        modbus_close(s->ctx);
    }
    return NULL;
}

static bool mb_server_start(mb_server *s) {
    s->ctx = modbus_new_tcp("127.0.0.1", mb_port);
    s->listen_fd = modbus_tcp_listen(s->ctx, 1);
    if (s->listen_fd < 0) {
        modbus_free(s->ctx);
        return false;
    }
    s->stop = false;
    s->running = pthread_create(&s->th, NULL, mb_server_run, s) == 0;
    return s->running;
}

static void mb_server_stop(mb_server *s) {
    if (!s->running) return;
    s->stop = true;
    pthread_join(s->th, NULL);
    close(s->listen_fd);
    modbus_free(s->ctx);
    s->running = false;
}

static uint16_t mb_hr(mb_server *s, int i) {
    pthread_mutex_lock(&s->mu);
    uint16_t v = s->map->tab_registers[i];
    pthread_mutex_unlock(&s->mu);
    return v;
}

static void mb_set_hr(mb_server *s, int i, uint16_t v) {
    pthread_mutex_lock(&s->mu);
    s->map->tab_registers[i] = v;
    pthread_mutex_unlock(&s->mu);
}

static uint8_t mb_coil(mb_server *s, int i) {
    pthread_mutex_lock(&s->mu);
    uint8_t v = s->map->tab_bits[i];
    pthread_mutex_unlock(&s->mu);
    return v;
}

/* The quality and value of item i of a connector read. */
static bool read_item_is(cJSON *res, int i, const char *quality, const char *value_json) {
    cJSON *it = cJSON_GetArrayItem(cJSON_GetObjectItem(res, "items"), i);
    if (!gw_str_eq(gw_json_str(it, "quality", NULL), quality)) return false;
    if (!value_json) return true;
    cJSON *w = cJSON_Parse(value_json);
    bool ok = cJSON_Compare(cJSON_GetObjectItem(it, "value"), w, true);
    cJSON_Delete(w);
    return ok;
}

static void test_modbus(void) {
    mb_server srv = {.map = modbus_mapping_new(100, 100, 100, 100)};
    pthread_mutex_init(&srv.mu, NULL);
    uint16_t *hr = srv.map->tab_registers;
    hr[0] = 1234;
    hr[10] = 0x41AC; /* 21.5f, abcd */
    hr[11] = 0x0000;
    hr[20] = 0xFFFB; /* -5 as int32, cdab */
    hr[21] = 0xFFFF;
    hr[30] = 0x4142; /* "ABCDE" */
    hr[31] = 0x4344;
    hr[32] = 0x4500;
    srv.map->tab_bits[3] = 1;
    srv.map->tab_input_bits[1] = 1;
    srv.map->tab_input_registers[5] = 777;
    bool listening = mb_server_start(&srv);
    CHECKM(listening, "Modbus test server listens on %d", mb_port);
    if (!listening) {
        modbus_mapping_free(srv.map);
        return;
    }
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"tags\":[{\"name\":\"MB/Speed\",\"datatype\":\"double\"},{\"name\":\"MB/Count\",\"datatype\":\"int32\"},"
        "{\"name\":\"MB/Run\",\"datatype\":\"bool\"},{\"name\":\"MB/Label\",\"datatype\":\"string\"},"
        "{\"name\":\"MB/Raw\",\"datatype\":\"int32\"},{\"name\":\"MB/Setpoint\",\"datatype\":\"double\"}],"
        "\"connectors\":[{\"id\":\"mb\",\"kind\":\"modbus\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
        "\"timeout_ms\":300,\"poll_interval_ms\":100,\"reconnect_after_timeouts\":4,\"max_in_flight\":8,"
        "\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}}],"
        "\"routes\":[{\"id\":\"speed\",\"source\":\"mb:1/hr/10:float32\",\"target\":\"tag:MB/Speed\",\"poll_interval_ms\":100},"
        "{\"id\":\"count\",\"source\":\"mb:hr/20:int32:cdab\",\"target\":\"tag:MB/Count\",\"poll_interval_ms\":100,\"source_loss\":\"bad\"},"
        "{\"id\":\"run\",\"source\":\"mb:1/coil/3\",\"target\":\"tag:MB/Run\",\"poll_interval_ms\":100},"
        "{\"id\":\"label\",\"source\":\"mb:1/hr/30:string5\",\"target\":\"tag:MB/Label\",\"source_loss\":\"keep\"},"
        "{\"id\":\"raw\",\"source\":\"mb:1/ir/5\",\"target\":\"tag:MB/Raw\"},"
        "{\"id\":\"sp\",\"source\":\"tag:MB/Setpoint\",\"target\":\"mb:1/hr/40:float32:cdab\"}]}}",
        HUB_AUTH, mb_port);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("mb", "running"), 5000), "modbus connector connects");
    CHECKM(WAIT_FOR(tag_num("MB/Speed") == 21.5, 4000), "hr float32 abcd -> tag (%g)", tag_num("MB/Speed"));
    CHECKM(WAIT_FOR(tag_num("MB/Count") == -5, 2000), "hr int32 cdab -> tag");
    CHECKM(WAIT_FOR(tag_value_json("MB/Run", "true"), 2000), "coil -> bool tag");
    CHECKM(WAIT_FOR(tag_value_json("MB/Label", "\"ABCDE\""), 2000), "hr string5 -> string tag");
    CHECKM(WAIT_FOR(tag_num("MB/Raw") == 777, 2000), "input register -> tag (connector poll_interval_ms)");
    mb_set_hr(&srv, 10, 0x41F0); /* 30.0f */
    CHECKM(WAIT_FOR(tag_num("MB/Speed") == 30, 2000), "a changed register is polled into the tag");

    cJSON *res = NULL;
    long st = api("POST", "/connectors/mb/read",
                  "{\"addresses\":[\"1/hr/0\",\"1/hr/1\",\"1/di/1\",\"1/hr/98\",\"1/hr/99\",\"1/hr/100\",\"1/hr/500\"]}", &res);
    CHECKM(st == 200, "batched read (%ld)", st);
    CHECKM(read_item_is(res, 0, "good", "1234") && read_item_is(res, 1, "good", "0"), "adjacent registers in one batch");
    CHECKM(read_item_is(res, 2, "good", "true"), "discrete input");
    CHECKM(read_item_is(res, 3, "good", "0") && read_item_is(res, 4, "good", "0") && read_item_is(res, 5, "bad", NULL),
           "an exception in a batch fails only the bad address");
    CHECKM(read_item_is(res, 6, "bad", NULL), "illegal address -> bad quality");
    cJSON_Delete(res);
    /* 20 addresses 2 apart: 20 requests, 8 in flight, each reply matched to its request */
    for (int i = 60; i < 100; i += 2) mb_set_hr(&srv, i, (uint16_t)(i * 3));
    gw_sb sb = {0};
    gw_sb_add(&sb, "{\"addresses\":[");
    for (int i = 60; i < 100; i += 2) gw_sb_addf(&sb, "%s\"1/hr/%d\"", i > 60 ? "," : "", i);
    gw_sb_add(&sb, "]}");
    char *many = gw_sb_take(&sb);
    st = api("POST", "/connectors/mb/read", many, &res);
    free(many);
    bool all = st == 200;
    for (int i = 60, k = 0; i < 100 && all; i += 2, k++) {
        char want[16];
        snprintf(want, sizeof want, "%d", i * 3);
        all = read_item_is(res, k, "good", want);
    }
    CHECKM(all, "20 requests, 8 in flight: every value from its own reply (%ld)", st);
    cJSON_Delete(res);
    st = api("POST", "/connectors/mb/read", "{\"addresses\":[\"1/hr/1:bool\"]}", NULL);
    CHECKM(st == 422, "invalid address refused (%ld)", st);
    st = api("POST", "/connectors/mb/read", "{\"addresses\":[\"250/hr/1\"]}", NULL);
    CHECKM(st == 422, "TCP unit 250 refused (%ld)", st);
    st = api("POST", "/connectors/mb/read", "{\"addresses\":[\"255/hr/0\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "1234"), "TCP unit 255 accepted (%ld)", st);
    cJSON_Delete(res);

    /* the device's services as methods, register bits, auto in flight */
    {
        cJSON *r = NULL, *o;
        st = api("POST", "/connectors/mb/call", "{\"method\":\"report_server_id\"}", &r);
        o = cJSON_GetObjectItem(r, "outputs");
        CHECKM(st == 200 && cJSON_IsTrue(cJSON_GetObjectItem(o, "run")) && cJSON_GetObjectItem(o, "data"),
               "report_server_id (17): running (%ld)", st);
        cJSON_Delete(r), r = NULL;
        mb_set_hr(&srv, 70, 0x12);
        st = api("POST", "/connectors/mb/call", "{\"method\":\"mask_write_register\",\"args\":[\"hr/70\",242,37]}", NULL);
        CHECKM(st == 200 && mb_hr(&srv, 70) == 0x17, "mask_write_register (22): the example of the specification (%ld, %04x)",
               st, mb_hr(&srv, 70));
        st = api("POST", "/connectors/mb/call",
                 "{\"method\":\"read_write_registers\",\"args\":{\"read\":\"hr/0\",\"count\":2,\"write\":\"hr/72\",\"values\":[5,6]}}",
                 &r);
        o = cJSON_GetObjectItem(cJSON_GetObjectItem(r, "outputs"), "values");
        CHECKM(st == 200 && cJSON_GetArraySize(o) == 2 && cJSON_GetArrayItem(o, 0)->valueint == 1234 &&
                   mb_hr(&srv, 72) == 5 && mb_hr(&srv, 73) == 6,
               "read_write_registers (23) (%ld)", st);
        cJSON_Delete(r), r = NULL;
        st = api("POST", "/connectors/mb/call", "{\"method\":\"read_device_identification\"}", NULL);
        CHECKM(st == 502, "read_device_identification: the libmodbus server has no function 43 -> 502 (%ld)", st);
        st = api("POST", "/connectors/mb/call", "{\"method\":\"raw_request\",\"args\":{\"function\":8}}", NULL);
        CHECKM(st == 403, "raw_request needs allow_raw_requests (%ld)", st);
        st = api("POST", "/connectors/mb/call", "{\"method\":\"nope\"}", NULL);
        CHECKM(st == 422, "unknown method (%ld)", st);
        st = api("POST", "/connectors/mb/call", "{\"method\":\"mask_write_register\",\"args\":[\"ir/70\",1,2]}", NULL);
        CHECKM(st == 422, "mask_write_register on an input register (%ld)", st);
        mb_set_hr(&srv, 74, 0x8001);
        st = api("POST", "/connectors/mb/write", "{\"address\":\"hr/74.3\",\"value\":true}", NULL);
        CHECKM(st == 200 && mb_hr(&srv, 74) == 0x8009, "register bit write: function 22, the other bits kept (%04x)",
               mb_hr(&srv, 74));
        st = api("POST", "/connectors/mb/read", "{\"addresses\":[\"hr/74.3\",\"hr/74.1\",\"hr/74.15\"]}", &r);
        CHECKM(st == 200 && read_item_is(r, 0, "good", "true") && read_item_is(r, 1, "good", "false") &&
                   read_item_is(r, 2, "good", "true"),
               "register bits read (%ld)", st);
        cJSON_Delete(r), r = NULL;
        st = api("POST", "/connectors/mb/write", "{\"address\":\"hr/74.0\",\"value\":false}", NULL);
        CHECKM(st == 200 && mb_hr(&srv, 74) == 0x8008, "register bit cleared (%04x)", mb_hr(&srv, 74));
        st = api("POST", "/connectors/mb/read", "{\"addresses\":[\"hr/74.16\"]}", NULL);
        CHECKM(st == 422, "bit 16 refused (%ld)", st);
        st = api("POST", "/connectors/mb/call", "{\"method\":\"in_flight\"}", &r);
        o = cJSON_GetObjectItem(r, "outputs");
        CHECKM(st == 200 && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(o, "mode")), "fixed") &&
                   cJSON_GetObjectItem(o, "level")->valueint == 8,
               "in_flight: fixed at 8 (%ld)", st);
        cJSON_Delete(r), r = NULL;

        st = api("PATCH", "/connectors/mb", "{\"config\":{\"max_in_flight\":\"auto\",\"allow_raw_requests\":true}}", NULL);
        CHECKM(st == 200, "max_in_flight auto (%ld)", st);
        CHECKM(WAIT_FOR(connector_state_is("mb", "running"), 5000), "reconnected");
        gw_sb q = {0};
        gw_sb_add(&q, "{\"addresses\":[");
        for (int i = 60; i < 100; i += 2) gw_sb_addf(&q, "%s\"1/hr/%d\"", i > 60 ? "," : "", i);
        gw_sb_add(&q, "]}");
        char *body20 = gw_sb_take(&q);
        bool good = true;
        for (int k = 0; k < 40 && good; k++) {
            st = api("POST", "/connectors/mb/read", body20, &r);
            good = st == 200 && read_item_is(r, 19, "good", "294");
            cJSON_Delete(r), r = NULL;
        }
        free(body20);
        st = api("POST", "/connectors/mb/call", "{\"method\":\"in_flight\"}", &r);
        o = cJSON_GetObjectItem(r, "outputs");
        CHECKM(good && st == 200 && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(o, "mode")), "auto") &&
                   cJSON_GetObjectItem(o, "level")->valueint >= 8,
               "auto: up to %d in flight while every reply is good", cJSON_GetObjectItem(o, "level") ? cJSON_GetObjectItem(o, "level")->valueint : -1);
        cJSON_Delete(r), r = NULL;
        st = api("POST", "/connectors/mb/call", "{\"method\":\"raw_request\",\"args\":{\"function\":17}}", &r);
        const char *rep = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "outputs"), "reply"));
        CHECKM(st == 200 && rep && *rep, "raw_request 17 (%ld)", st);
        cJSON_Delete(r), r = NULL;
        st = api("POST", "/connectors/mb/call", "{\"method\":\"raw_request\",\"args\":{\"function\":3,\"data\":\"AAAAAQ==\"}}", NULL);
        CHECKM(st == 422, "raw_request: functions with their own fields refused (%ld)", st);
        st = api("POST", "/connectors/mb/call", "{\"method\":\"raw_request\",\"args\":{\"function\":8,\"data\":\"AAASNA==\"}}", NULL);
        CHECKM(st == 502, "raw_request 8: the libmodbus server answers exception 1 -> 502 (%ld)", st);
    }

    put_value("MB/Setpoint", "12.5");
    CHECKM(WAIT_FOR(mb_hr(&srv, 40) == 0x0000 && mb_hr(&srv, 41) == 0x4148, 3000),
           "tag write -> FC16 float32 cdab (%04x %04x)", mb_hr(&srv, 40), mb_hr(&srv, 41));
    st = api("POST", "/connectors/mb/write", "{\"address\":\"1/coil/5\",\"value\":true}", NULL);
    CHECKM(st == 200 && mb_coil(&srv, 5) == 1, "API write coil (%ld)", st);
    st = api("POST", "/connectors/mb/write", "{\"address\":\"hr/50:int16\",\"value\":-300}", NULL);
    CHECKM(st == 200 && mb_hr(&srv, 50) == (uint16_t)-300, "API write int16 (FC6)");
    st = api("POST", "/connectors/mb/write", "{\"address\":\"hr/50:int16\",\"value\":40000}", NULL);
    CHECKM(st == 422, "out-of-range value refused (%ld)", st);
    st = api("POST", "/connectors/mb/write", "{\"address\":\"1/ir/5\",\"value\":1}", NULL);
    CHECKM(st == 422, "input register is not writable (%ld)", st);
    st = api("POST", "/routes", "{\"id\":\"bad\",\"source\":\"tag:MB/Speed\",\"target\":\"mb:1/di/2\"}", NULL);
    CHECKM(st == 422, "route into a discrete input refused (%ld)", st);
    st = api("POST", "/connectors/mb/write", "{\"address\":\"1/hr/500\",\"value\":1}", NULL);
    CHECKM(st == 502, "exception on write -> 502 (%ld)", st);
    CHECKM(connector_state_is("mb", "running"), "an exception does not drop the connection");

    srv.mute = true; /* connection open, no answers */
    CHECKM(WAIT_FOR(connector_state_is("mb", "degraded"), 3000), "timeouts -> degraded");
    CHECKM(WAIT_FOR(tag_field_is("MB/Speed", "quality", "bad"), 3000), "timed-out values are bad");
    CHECKM(WAIT_FOR(connector_state_is("mb", "reconnecting"), 4000), "4 timeouts in a row -> reconnect");
    srv.mute = false;
    CHECKM(WAIT_FOR(connector_state_is("mb", "running"), 5000), "answers again -> running");
    CHECKM(WAIT_FOR(tag_field_is("MB/Speed", "quality", "good"), 3000), "values good again");
    {
        /* the timeouts came at a level above one: the ceiling went down and outlived the reconnect */
        cJSON *r = NULL;
        long cs = api("POST", "/connectors/mb/call", "{\"method\":\"in_flight\"}", &r);
        cJSON *o = cJSON_GetObjectItem(r, "outputs");
        int ceil = cJSON_GetObjectItem(o, "ceiling") ? cJSON_GetObjectItem(o, "ceiling")->valueint : -1;
        CHECKM(cs == 200 && ceil >= 1 && ceil < 16, "auto: the ceiling learned from the timeouts survives the reconnect (%d)",
               ceil);
        cJSON_Delete(r);
    }

    mb_server_stop(&srv);
    CHECKM(WAIT_FOR(!connector_state_is("mb", "running"), 4000), "server gone -> connector reconnects");
    CHECKM(WAIT_FOR(tag_field_is("MB/Speed", "quality", "uncertain"), 3000), "source lost -> last value uncertain");
    CHECKM(tag_field_is("MB/Speed", "status_detail", "UncertainLastUsableValue") && tag_num("MB/Speed") == 30,
           "... as UncertainLastUsableValue, the value kept");
    CHECKM(WAIT_FOR(tag_field_is("MB/Count", "quality", "bad"), 3000) &&
               tag_field_is("MB/Count", "status_detail", "BadCommunicationError"),
           "source_loss bad -> BadCommunicationError");
    CHECKM(tag_field_is("MB/Label", "quality", "good"), "source_loss keep -> stays good");
    st = api("POST", "/connectors/mb/write", "{\"address\":\"1/hr/60\",\"value\":1}", NULL);
    CHECKM(st == 503, "writes while reconnecting fail with 503 (%ld)", st);
    mb_set_hr(&srv, 10, 0x4120); /* 10.0f */
    CHECKM(mb_server_start(&srv), "Modbus test server restarts");
    CHECKM(WAIT_FOR(connector_state_is("mb", "running"), 5000), "connector reconnects");
    CHECKM(WAIT_FOR(tag_num("MB/Speed") == 10, 3000), "polling resumes");
    CHECKM(WAIT_FOR(tag_field_is("MB/Count", "quality", "good"), 3000), "an unchanged value is good again");
    stop(&server_pid);
out:
    mb_server_stop(&srv);
    modbus_mapping_free(srv.map);
    pthread_mutex_destroy(&srv.mu);
}

static int mb_requests(mb_server *s, int unit) {
    pthread_mutex_lock(&s->mu);
    int n = s->requests[unit];
    pthread_mutex_unlock(&s->mu);
    return n;
}

/* modbus-to-opcua: declared points as tags, one batched poll, scaling, write-back. */
static void test_modbus_bridge(void) {
    mb_server srv = {.map = modbus_mapping_new(100, 100, 100, 100)};
    pthread_mutex_init(&srv.mu, NULL);
    uint16_t *hr = srv.map->tab_registers;
    hr[0] = 215;    /* Zone1/Temp, scale 0.1 -> 21.5 */
    hr[1] = 200;    /* Zone1/Setpoint -> 20.0 */
    hr[2] = 0x4148; /* Speed 12.5f */
    hr[3] = 0;
    hr[10] = 7;     /* Fast/Counter on unit 2 */
    srv.map->tab_input_bits[0] = 1;
    bool listening = mb_server_start(&srv);
    CHECKM(listening, "Modbus test server listens");
    if (!listening) {
        modbus_mapping_free(srv.map);
        return;
    }
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"connectors\":[{\"id\":\"mb\",\"kind\":\"modbus\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
        "\"timeout_ms\":300,\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}}],"
        "\"bridges\":[{\"id\":\"press\",\"type\":\"modbus-to-opcua\",\"source\":{\"connector\":\"mb\",\"poll_interval_ms\":60000,"
        "\"points\":[{\"name\":\"Zone1/Temp\",\"address\":\"hr/0\",\"scale\":0.1,\"unit\":\"degC\",\"description\":\"melt\"},"
        "{\"name\":\"Zone1/Setpoint\",\"address\":\"hr/1\",\"scale\":0.1,\"writable\":true},"
        "{\"name\":\"Speed\",\"address\":\"hr/2:float32\"},"
        "{\"name\":\"Running\",\"address\":\"coil/0\",\"writable\":true},"
        "{\"name\":\"Alarm\",\"address\":\"di/0\"},"
        "{\"name\":\"Missing\",\"address\":\"hr/500\"}]}},"
        "{\"id\":\"fast\",\"type\":\"modbus-to-opcua\",\"source\":{\"connector\":\"mb\",\"poll_interval_ms\":100,"
        "\"points\":[{\"name\":\"Counter\",\"address\":\"2/hr/10\"}]},\"target\":{\"root\":\"Fast\",\"name_template\":\"{root}/{name}\"}}]}}",
        HUB_AUTH, mb_port);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(tag_num("Modbus/mb/Zone1/Temp") == 21.5, 4000), "scaled register -> tag (%g)", tag_num("Modbus/mb/Zone1/Temp"));
    CHECKM(tag_field_is("Modbus/mb/Zone1/Temp", "datatype", "double") && tag_field_is("Modbus/mb/Zone1/Temp", "unit", "degC") &&
               tag_field_is("Modbus/mb/Zone1/Temp", "access", "read"),
           "scaled point: double, unit, read-only");
    CHECKM(tag_num("Modbus/mb/Speed") == 12.5 && tag_field_is("Modbus/mb/Speed", "datatype", "float"), "float32 -> float tag");
    CHECKM(tag_value_json("Modbus/mb/Running", "false") && tag_field_is("Modbus/mb/Running", "access", "readwrite"),
           "writable coil -> readwrite bool tag");
    CHECKM(tag_value_json("Modbus/mb/Alarm", "true"), "discrete input -> bool tag");
    CHECKM(tag_field_is("Modbus/mb/Missing", "quality", "bad"), "illegal address -> bad tag");
    CHECKM(WAIT_FOR(tag_num("Fast/Counter") == 7, 2000), "second bridge, own template and unit");
    srv.map->tab_registers[10] = 8;
    CHECKM(WAIT_FOR(tag_num("Fast/Counter") == 8, 2000), "polled every poll_interval_ms");
    /* one poll of six points: hr 0-3 in one request, coil, di, and hr/500 on its own = 4 */
    sleep_ms(300);
    int n1 = mb_requests(&srv, 1);
    CHECKM(n1 > 0 && n1 % 4 == 0 && n1 <= 8, "six points read with 4 requests per poll (%d in total)", n1);

    UA_Client *ua = ua_connect();
    CHECKM(ua != NULL, "OPC UA client connects");
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        hr[0] = 230;
        CHECKM(ua_write_double(ua, ns, "Modbus/mb/Zone1/Setpoint", 22.5) == UA_STATUSCODE_GOOD, "OPC UA write to a point");
        CHECKM(WAIT_FOR(mb_hr(&srv, 1) == 225, 3000), "write-back unscaled into hr/1 (%d)", mb_hr(&srv, 1));
        CHECKM(WAIT_FOR(tag_num("Modbus/mb/Zone1/Temp") == 23, 3000), "a write re-polls the points");
        CHECKM(ua_write_double(ua, ns, "Modbus/mb/Zone1/Temp", 1) != UA_STATUSCODE_GOOD, "read-only point refuses writes");
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    long st = api("PUT", "/tags/Modbus%2Fmb%2FRunning/value", "{\"value\":true}", NULL);
    CHECKM((st == 200 || st == 202 || st == 204) && WAIT_FOR(mb_coil(&srv, 0) == 1, 3000), "REST tag write -> coil (%ld)", st);

    st = api("POST", "/bridges", "{\"id\":\"b1\",\"type\":\"modbus-to-opcua\",\"source\":{\"connector\":\"mb\",\"points\":[{\"name\":\"X\",\"address\":\"di/1\",\"writable\":true}]}}", NULL);
    CHECKM(st == 422, "writable discrete input refused (%ld)", st);
    st = api("POST", "/bridges", "{\"id\":\"b2\",\"type\":\"modbus-to-opcua\",\"source\":{\"connector\":\"mb\",\"points\":[{\"name\":\"X\",\"address\":\"hr/1\"},{\"name\":\"X\",\"address\":\"hr/2\"}]}}", NULL);
    CHECKM(st == 422, "duplicate point names refused (%ld)", st);
    st = api("POST", "/bridges", "{\"id\":\"b3\",\"type\":\"modbus-to-opcua\",\"source\":{\"connector\":\"mb\",\"points\":[{\"name\":\"X\",\"address\":\"hr/1:string4\",\"scale\":2}]}}", NULL);
    CHECKM(st == 422, "scaled string refused (%ld)", st);
    st = api("POST", "/bridges", "{\"id\":\"b4\",\"type\":\"modbus-to-opcua\",\"source\":{\"connector\":\"mb\",\"points\":[{\"name\":\"X\",\"address\":\"hr/x\"}]}}", NULL);
    CHECKM(st == 422, "invalid address refused (%ld)", st);

    mb_server_stop(&srv);
    CHECKM(WAIT_FOR(tag_field_is("Fast/Counter", "quality", "uncertain"), 4000), "connection lost -> tags uncertain");
    srv.map->tab_registers[10] = 9;
    CHECKM(mb_server_start(&srv), "Modbus test server restarts");
    CHECKM(WAIT_FOR(tag_num("Fast/Counter") == 9 && tag_field_is("Fast/Counter", "quality", "good"), 5000), "back -> good values");
    stop(&server_pid);
out:
    mb_server_stop(&srv);
    modbus_mapping_free(srv.map);
    pthread_mutex_destroy(&srv.mu);
}

/* ---- modbus RTU: the test serves unit 1 on the master side of a pty; the
 * gateway opens the slave side as its serial device. */

typedef struct {
    modbus_t *ctx;
    modbus_mapping_t *map;
    pthread_mutex_t mu;
    pthread_t th;
    int master;
    volatile bool stop;
} rtu_server;

static void *rtu_server_run(void *arg) {
    rtu_server *s = arg;
    uint8_t q[MODBUS_RTU_MAX_ADU_LENGTH];
    while (!s->stop) {
        int rc = modbus_receive(s->ctx, q);
        if (rc == 0) continue; /* another unit's request */
        if (rc < 0) {
            if (errno != ETIMEDOUT) sleep_ms(50); /* EIO while the slave side is closed */
            modbus_flush(s->ctx);
            continue;
        }
        pthread_mutex_lock(&s->mu);
        modbus_reply(s->ctx, q, rc, s->map);
        pthread_mutex_unlock(&s->mu);
    }
    return NULL;
}

static void test_modbus_rtu(void) {
    rtu_server srv = {.map = modbus_mapping_new(10, 10, 10, 10)};
    pthread_mutex_init(&srv.mu, NULL);
    srv.map->tab_registers[0] = 0x41AC; /* 21.5f */
    srv.map->tab_registers[1] = 0;
    srv.master = posix_openpt(O_RDWR | O_NOCTTY);
    bool ok = srv.master >= 0 && grantpt(srv.master) == 0 && unlockpt(srv.master) == 0;
    const char *dev = ok ? ptsname(srv.master) : NULL;
    CHECKM(dev != NULL, "pty for the serial line (%s)", dev ? dev : "none");
    if (!dev) {
        modbus_mapping_free(srv.map);
        return;
    }
    char devpath[128];
    snprintf(devpath, sizeof devpath, "%s", dev);
    srv.ctx = modbus_new_rtu("/dev/null", 19200, 'E', 8, 1); /* only the framing is used; the fd is the pty */
    modbus_set_socket(srv.ctx, srv.master);
    modbus_set_slave(srv.ctx, 1);
    modbus_set_indication_timeout(srv.ctx, 0, 100000);
    /* after a request for another unit libmodbus waits for that unit's reply; keep that
     * wait shorter than the gateway's timeout, as on a bus where that unit is silent */
    modbus_set_response_timeout(srv.ctx, 0, 50000);
    if (getenv("MB_DEBUG")) modbus_set_debug(srv.ctx, TRUE);
    pthread_create(&srv.th, NULL, rtu_server_run, &srv);
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"tags\":[{\"name\":\"RTU/Temp\",\"datatype\":\"double\"}],"
        "\"connectors\":[{\"id\":\"rtu\",\"kind\":\"modbus\",\"config\":{\"mode\":\"rtu\",\"device\":\"%s\","
        "\"baud\":19200,\"parity\":\"even\",\"timeout_ms\":300,\"poll_interval_ms\":100}}],"
        "\"routes\":[{\"id\":\"t\",\"source\":\"rtu:1/hr/0:float32\",\"target\":\"tag:RTU/Temp\"}]}}",
        HUB_AUTH, devpath);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (up) {
        CHECKM(WAIT_FOR(tag_num("RTU/Temp") == 21.5, 4000), "RTU read -> tag (%g)", tag_num("RTU/Temp"));
        long st = api("POST", "/connectors/rtu/write", "{\"address\":\"1/hr/2:uint32\",\"value\":305419896}", NULL);
        pthread_mutex_lock(&srv.mu);
        bool w = srv.map->tab_registers[2] == 0x1234 && srv.map->tab_registers[3] == 0x5678;
        pthread_mutex_unlock(&srv.mu);
        CHECKM(st == 200 && w, "RTU write FC16 (%ld)", st);
        st = api("POST", "/connectors/rtu/write", "{\"address\":\"0/hr/5\",\"value\":42}", NULL);
        CHECKM(st == 200 && WAIT_FOR(srv.map->tab_registers[5] == 42, 2000), "RTU broadcast write to unit 0 (%ld)", st);
        cJSON *res = NULL;
        st = api("POST", "/connectors/rtu/read", "{\"addresses\":[\"7/hr/0\",\"1/hr/0\"]}", &res);
        CHECKM(st == 200 && read_item_is(res, 0, "bad", NULL) && read_item_is(res, 1, "good", NULL),
               "a silent unit times out without failing the bus (%ld)", st);
        cJSON_Delete(res);
        CHECKM(WAIT_FOR(connector_state_is("rtu", "running"), 3000), "one timeout on RTU does not reconnect");
        st = api("POST", "/connectors/rtu/read", "{\"addresses\":[\"0/hr/0\"]}", NULL);
        CHECKM(st == 422, "reading the broadcast unit refused (%ld)", st);
        stop(&server_pid);
    }
    srv.stop = true;
    pthread_join(srv.th, NULL);
    modbus_free(srv.ctx); /* does not close the fd */
    close(srv.master);
    modbus_mapping_free(srv.map);
    pthread_mutex_destroy(&srv.mu);
}

/* ---- opcua-to-mqtt */

/* Routes from a subscription source: the broker goes away and comes back. */
/* ---- s7: a snap7 server (an emulated S7 CPU) in a child process, its memory
 * shared with the test. Stopping it is a SIGKILL, like a PLC that loses power
 * (snap7's own Srv_Stop can leave a connection accepted during the stop). */

typedef struct {
    uint8_t db1[64], db2[16], db3[2048], mk[16], pa[8], pe[8];
    volatile int cpu;     /* S7_CPU_RUN / S7_CPU_STOP, applied by the child */
    volatile int started; /* 1 listening, -1 failed */
} s7_mem;

typedef struct {
    const gw_snap7_api *api;
    s7_mem *m;
    pid_t pid;
} s7_server;

static bool s7_server_start(s7_server *s) {
    s->m->started = 0;
    pid_t pid = fork();
    if (pid < 0) return false;
    if (pid == 0) {
        const gw_snap7_api *api = s->api;
        uint16_t port = (uint16_t)s7_port;
        s7obj srv = api->Srv_Create();
        api->Srv_SetParam(srv, S7P_LOCAL_PORT, &port);
        api->Srv_RegisterArea(srv, S7SRV_DB, 1, s->m->db1, sizeof s->m->db1);
        api->Srv_RegisterArea(srv, S7SRV_DB, 2, s->m->db2, sizeof s->m->db2);
        api->Srv_RegisterArea(srv, S7SRV_DB, 3, s->m->db3, sizeof s->m->db3);
        api->Srv_RegisterArea(srv, S7SRV_MK, 0, s->m->mk, sizeof s->m->mk);
        api->Srv_RegisterArea(srv, S7SRV_PA, 0, s->m->pa, sizeof s->m->pa);
        api->Srv_RegisterArea(srv, S7SRV_PE, 0, s->m->pe, sizeof s->m->pe);
        int rc = api->Srv_StartTo(srv, "127.0.0.1");
        s->m->started = rc ? -1 : 1;
        if (rc) _exit(1);
        for (;;) {
            api->Srv_SetCpuStatus(srv, s->m->cpu);
            usleep(20000);
        }
    }
    int64_t until = now_ms() + 3000;
    while (!s->m->started && now_ms() < until) sleep_ms(10);
    if (s->m->started != 1) {
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        return false;
    }
    s->pid = pid;
    return true;
}

static void s7_server_stop(s7_server *s) {
    if (s->pid <= 0) return;
    kill(s->pid, SIGKILL);
    waitpid(s->pid, NULL, 0);
    s->pid = 0;
}

static void s7_poke(s7_server *s, uint8_t *at, const void *bytes, size_t n) {
    (void)s;
    memcpy(at, bytes, n);
}

/* How often text is in the log of the running server */
static size_t log_count(const char *text) {
    char path[300];
    snprintf(path, sizeof path, "%s/server%d.log", workdir, scenario_no);
    FILE *f = fopen(path, "r");
    char *line = NULL;
    size_t cap = 0, n = 0;
    while (f && getline(&line, &cap, f) > 0) n += strstr(line, text) != NULL;
    free(line);
    if (f) fclose(f);
    return n;
}

static double connector_num(const char *id, const char *field) {
    char p[128];
    snprintf(p, sizeof p, "/connectors/%s/status", id);
    cJSON *o = NULL;
    api("GET", p, NULL, &o);
    double v = gw_json_num(o, field, -1);
    cJSON_Delete(o);
    return v;
}

/* An address the PLC refuses, polled by a route, ends up in quarantine */
static bool refusal_is_quarantined(const char *conn, const char *address) {
    double before = connector_num(conn, "quarantined");
    api("POST", "/tags", "{\"name\":\"Refused\",\"datatype\":\"json\"}", NULL);
    char *r = gw_printf("{\"id\":\"refused\",\"source\":\"%s:%s\",\"target\":\"tag:Refused\",\"mode\":\"poll\",\"poll_interval_ms\":50}",
                        conn, address);
    bool ok = api("POST", "/routes", r, NULL) == 201 && WAIT_FOR(connector_num(conn, "quarantined") == before + 1, 3000);
    free(r);
    api("DELETE", "/routes/refused", NULL, NULL);
    api("DELETE", "/tags/Refused", NULL, NULL);
    return ok;
}

/* One wrong address among 1000 must not cost requests in every poll: it is left out, the others are
 * not joined across it, and a read or an answer ends the quarantine. Modbus, where the requests are
 * counted; then S7 with a data block that does not exist and one that ends too early. */
/* The single writes the device got since the last call, as "r1=5 c0=1 ..." (r: register, c: coil) and
 * "read" for a read of register 50 alone. The bridge's polls, also those after a write, are left out.
 * The caller frees it. */
static char *mb_seen(mb_server *s) {
    gw_sb sb = {0};
    gw_sb_add(&sb, "");
    pthread_mutex_lock(&s->mu);
    for (int i = 0; i < s->nseen; i++) {
        const char *sep = sb.len ? " " : "";
        if (s->seen[i].fn == 5 || s->seen[i].fn == 6)
            gw_sb_addf(&sb, "%s%c%d=%d", sep, s->seen[i].fn == 5 ? 'c' : 'r', s->seen[i].at, s->seen[i].v);
        else if (s->seen[i].at == 50) gw_sb_addf(&sb, "%sread", sep);
    }
    s->nseen = 0;
    pthread_mutex_unlock(&s->mu);
    return gw_sb_take(&sb);
}

static void put_tag(const char *tag, const char *value) {
    char *p = gw_printf("/tags/Modbus/mb/%s/value", tag), *b = gw_printf("{\"value\":%s}", value);
    api("PUT", p, b, NULL);
    free(p);
    free(b);
}

typedef struct {
    const char *path, *body;
    long st;
    cJSON *res;
    pthread_t th;
} api_bg;

static void *api_bg_run(void *arg) {
    api_bg *a = arg;
    a->st = api("POST", a->path, a->body, &a->res);
    return NULL;
}

/* While the device is busy for 400 ms a read comes, then a write: which one it gets first. */
static char *read_then_write(mb_server *srv, const char *value) {
    free(mb_seen(srv));
    srv->slow_ms = 400;
    put_tag("Busy", value);
    sleep_ms(100);
    api_bg r = {.path = "/connectors/mb/read", .body = "{\"addresses\":[\"hr/50\"]}"};
    pthread_create(&r.th, NULL, api_bg_run, &r);
    sleep_ms(100);
    put_tag("Speed", value);
    pthread_join(r.th, NULL);
    cJSON_Delete(r.res);
    WAIT_FOR(mb_hr(srv, 1) == atoi(value), 3000);
    srv->slow_ms = 0;
    return mb_seen(srv);
}

static void test_write_burst(void) {
    mb_server srv = {.map = modbus_mapping_new(10, 10, 100, 10)};
    pthread_mutex_init(&srv.mu, NULL);
    CHECKM(mb_server_start(&srv), "Modbus test server listens");
    static const char *const CONN = "\"kind\":\"modbus\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"timeout_ms\":2000%s}";
    char *mb = gw_printf(CONN, mb_port, "");
    char *body = gw_printf("\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s\"connectors\":[{\"id\":\"mb\",%s}],"
                           "\"bridges\":[{\"id\":\"line\",\"type\":\"modbus-to-opcua\",\"source\":{\"connector\":\"mb\",\"poll_interval_ms\":600000,"
                           "\"points\":[{\"name\":\"Speed\",\"address\":\"hr/1\",\"writable\":true},{\"name\":\"Busy\",\"address\":\"hr/2\",\"writable\":true},"
                           "{\"name\":\"Cmd\",\"address\":\"hr/3\",\"writable\":true},{\"name\":\"Start\",\"address\":\"coil/0\",\"writable\":true}]}}]}}",
                           HUB_AUTH, mb);
    char *c = cfg(body), *s, v[32];
    free(body);
    free(mb);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(tag_field_is("Modbus/mb/Speed", "quality", "good"), 5000), "it is polled");
    /* as before: every write in its order */
    free(mb_seen(&srv));
    srv.slow_ms = 20;
    gw_sb all = {0};
    for (int i = 10; i < 20; i++) {
        snprintf(v, sizeof v, "%d", i);
        put_tag("Speed", v);
        gw_sb_addf(&all, "%sr1=%d", i > 10 ? " " : "", i);
    }
    CHECKM(WAIT_FOR(mb_hr(&srv, 1) == 19, 3000), "ten writes arrive");
    s = mb_seen(&srv);
    char *want = gw_sb_take(&all);
    CHECKM(!strcmp(s, want) && connector_num("mb", "writes_coalesced") == 0, "without coalesce all of them do (%s)", s);
    free(s);
    free(want);
    s = read_then_write(&srv, "21");
    CHECKM(!strcmp(s, "r2=21 read r1=21"), "fair: in the order of arrival (%s)", s);
    free(s);

    mb = gw_printf(CONN, mb_port, ",\"writes\":{\"coalesce\":true,\"priority\":\"writes\",\"ordered\":[\"hr/3\"]}");
    body = gw_printf("{%s}", mb);
    double since = connector_num("mb", "values_in");
    long st = api("PUT", "/connectors/mb", body, NULL);
    free(mb);
    free(body);
    CHECKM(st == 200 && connector_state_is("mb", "running") && connector_num("mb", "values_in") == since, "the setting changes without a reconnect (%ld)", st);
    /* a slider: 100 writes while the device takes 20 ms for each */
    srv.slow_ms = 20;
    int64_t t0 = now_ms();
    for (int i = 0; i < 100; i++) {
        snprintf(v, sizeof v, "%d", 100 + i);
        put_tag("Speed", v);
    }
    int took = (int)(now_ms() - t0);
    CHECKM(WAIT_FOR(mb_hr(&srv, 1) == 199, 3000), "a burst ends with its last value");
    sleep_ms(100);
    s = mb_seen(&srv);
    int n = 1;
    for (const char *p = s; *p; p++) n += *p == ' ';
    CHECKM(n <= took / 20 + 2, "100 writes in %d ms are %d for a device that takes 20 ms", took, n);
    CHECKM(connector_num("mb", "writes_coalesced") == 100 - n, "the status counts the others");
    free(s);
    /* pushbuttons, and a setpoint before each of them */
    srv.slow_ms = 50;
    put_tag("Busy", "5");
    for (int i = 0; i < 3; i++) {
        snprintf(v, sizeof v, "%d", 300 + i);
        put_tag("Speed", "299");
        put_tag("Speed", v);
        put_tag("Start", "true");
        put_tag("Start", "false");
    }
    put_tag("Cmd", "7");
    put_tag("Cmd", "8");
    CHECKM(WAIT_FOR(mb_hr(&srv, 3) == 8, 3000), "the last command arrives");
    s = mb_seen(&srv);
    CHECKM(!strcmp(s, "r2=5 r1=300 c0=1 c0=0 r1=301 c0=1 c0=0 r1=302 c0=1 c0=0 r3=7 r3=8"),
           "every pulse and command arrives, each with the setpoint before it (%s)", s);
    free(s);
    /* the caller of a write that was not made is told, and the audit says so */
    srv.slow_ms = 400;
    put_tag("Busy", "6");
    sleep_ms(100);
    api_bg w = {.path = "/connectors/mb/write", .body = "{\"address\":\"hr/1\",\"value\":400}"};
    pthread_create(&w.th, NULL, api_bg_run, &w);
    sleep_ms(100);
    put_tag("Speed", "401");
    pthread_join(w.th, NULL);
    CHECKM(w.st == 200 && cJSON_IsTrue(cJSON_GetObjectItem(w.res, "superseded")), "a replaced write says so (%ld)", w.st);
    cJSON_Delete(w.res);
    CHECKM(WAIT_FOR(mb_hr(&srv, 1) == 401, 3000), "and the newer one arrives");
    s = mb_seen(&srv);
    CHECKM(!strcmp(s, "r2=6 r1=401"), "alone (%s)", s);
    free(s);
    cJSON *a = NULL;
    api("GET", "/audit/writes?address=hr/1&result=superseded&limit=1", NULL, &a);
    const cJSON *rec = cJSON_GetArrayItem(cJSON_GetObjectItem(a, "items"), 0);
    CHECKM(gw_json_num(rec, "value", 0) == 400, "the audit has it as superseded");
    cJSON_Delete(a);
    s = read_then_write(&srv, "22");
    CHECKM(!strcmp(s, "r2=22 r1=22 read"), "priority writes: before the read that waits (%s)", s);
    free(s);
    st = api("PATCH", "/connectors/mb", "{\"config\":{\"writes\":{\"priority\":\"first\"}}}", NULL);
    CHECKM(st == 422, "an unknown priority is refused (%ld)", st);
    stop(&server_pid);
out:
    mb_server_stop(&srv);
    modbus_mapping_free(srv.map);
    pthread_mutex_destroy(&srv.mu);
}

/* One field of a rate group in the status of bridge "line"; -1: no such group. */
static double rate_num(const char *rate, const char *field) {
    cJSON *res = NULL;
    api("GET", "/bridges/line", NULL, &res);
    double v = -1;
    const cJSON *g;
    cJSON_ArrayForEach(g, cJSON_GetObjectItem(res, "polling"))
        if (gw_str_eq(gw_json_str(g, "rate", ""), rate)) v = gw_json_num(g, field, -2);
    cJSON_Delete(res);
    return v;
}

static void test_poll_rates(void) {
    mb_server srv = {.map = modbus_mapping_new(10, 10, 4000, 10), .slow_ms = 10};
    pthread_mutex_init(&srv.mu, NULL);
    CHECKM(mb_server_start(&srv), "Modbus test server listens");
    gw_sb sb = {0};
    gw_sb_addf(&sb, "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s\"connectors\":["
               "{\"id\":\"mb\",\"kind\":\"modbus\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"timeout_ms\":2000}}],"
               "\"bridges\":[{\"id\":\"line\",\"type\":\"modbus-to-opcua\",\"source\":{\"connector\":\"mb\",\"poll_interval_ms\":1000,"
               "\"rates\":{\"fast\":100,\"slow\":600000,\"never\":5000},\"points\":["
               "{\"name\":\"Normal\",\"address\":\"hr/1\"},{\"name\":\"Fast\",\"address\":\"hr/2\",\"rate\":\"fast\"},"
               "{\"name\":\"Set\",\"address\":\"hr/3\",\"rate\":\"slow\",\"writable\":true,\"scale\":0.5}",
               HUB_AUTH, mb_port);
    /* 1500 slow registers, each alone in its request: 15 s for a device that takes 10 ms */
    for (int i = 0; i < 1500; i++) gw_sb_addf(&sb, ",{\"name\":\"S%d\",\"address\":\"hr/%d\",\"rate\":\"slow\"}", i, 10 + 2 * i);
    gw_sb_add(&sb, "]}}]}}");
    char *body = gw_sb_take(&sb), *c = cfg(body);
    free(body);
    mb_set_hr(&srv, 10 + 2 * 1499, 9);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(tag_num("Modbus/mb/Fast") == 0 && rate_num("fast", "points") == 1, 5000), "it polls");
    CHECKM(rate_num("slow", "points") == 1501 && rate_num("default", "points") == 1 && rate_num("never", "polls") == 0,
           "the status has the points of each rate");
    double b0 = rate_num("fast", "polls");
    sleep_ms(3000);
    double busy = rate_num("fast", "polls") - b0;
    CHECKM(tag_num("Modbus/mb/S1499") != 9 && busy >= 8, "while the slow group is read, the fast one is polled (%d times in 3 s)", (int)busy);
    CHECKM(WAIT_FOR(tag_num("Modbus/mb/S1499") == 9, 40000), "the whole slow group is read");
    CHECKM(rate_num("slow", "polls") == 1, "in one poll");
    double f0 = rate_num("fast", "polls"), d0 = rate_num("default", "polls");
    sleep_ms(3000);
    double f = rate_num("fast", "polls") - f0, d = rate_num("default", "polls") - d0;
    CHECKM(f >= 20 && f <= 32 && d >= 2 && d <= 4 && rate_num("slow", "polls") == 1,
           "in 3 s: 100 ms polled %d times, 1000 ms %d times, 600 s not again", (int)f, (int)d);
    /* a written slow point is read back now, alone, not in ten minutes */
    int r0 = mb_requests(&srv, 1);
    put_tag("Set", "21");
    CHECKM(WAIT_FOR(mb_hr(&srv, 3) == 42, 3000), "a write arrives, scaled");
    mb_set_hr(&srv, 3, 44); /* the PLC limits it */
    put_tag("Set", "21");
    CHECKM(WAIT_FOR(mb_hr(&srv, 3) == 42, 3000) && WAIT_FOR(tag_num("Modbus/mb/Set") == 21, 3000), "and is read back");
    CHECKM(rate_num("slow", "polls") == 1 && mb_requests(&srv, 1) - r0 < 60, "without a poll of its group (%d requests)", mb_requests(&srv, 1) - r0);
    /* the device gets slower than the fast rate */
    srv.slow_ms = 250;
    CHECKM(WAIT_FOR(rate_num("fast", "overruns") >= 3, 5000), "polls that take longer than their rate are counted");
    CHECKM(WAIT_FOR(rate_num("fast", "last_ms") >= 200, 3000), "with the time they take");
    srv.slow_ms = 0;
    long st = api("PUT", "/bridges/line", "{\"type\":\"modbus-to-opcua\",\"source\":{\"connector\":\"mb\",\"rates\":{\"fast\":100},"
                  "\"points\":[{\"name\":\"A\",\"address\":\"hr/1\",\"rate\":\"fats\"}]}}", NULL);
    CHECKM(st == 422, "a rate that is not defined is refused (%ld)", st);
    st = api("PUT", "/bridges/line", "{\"type\":\"modbus-to-opcua\",\"source\":{\"connector\":\"mb\",\"rates\":{\"fast\":100},"
             "\"points\":[{\"name\":\"A\",\"address\":\"hr/1\",\"rate\":\"fast\"}]}}", NULL);
    CHECKM(st == 200 && WAIT_FOR(rate_num("fast", "polls") > 3 && rate_num("default", "polls") == -1, 3000),
           "a bridge whose points all have a rate polls nothing else (%ld)", st);
    stop(&server_pid);
out:
    mb_server_stop(&srv);
    modbus_mapping_free(srv.map);
    pthread_mutex_destroy(&srv.mu);
}

static void test_quarantine(void) {
    const char *why = NULL;
    s7_server plc = {.api = gw_snap7(&why)};
    if (plc.api) {
        plc.m = mmap(NULL, sizeof *plc.m, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        plc.m->cpu = S7_CPU_RUN;
        CHECKM(s7_server_start(&plc), "snap7 test server listens");
    } else fprintf(stderr, "SKIP the S7 part of test_quarantine: %s\n", why);
    mb_server srv = {.map = modbus_mapping_new(10, 10, 1000, 10), .hole = 500};
    pthread_mutex_init(&srv.mu, NULL);
    CHECKM(mb_server_start(&srv), "Modbus test server listens");
    gw_sb sb = {0};
    gw_sb_addf(&sb, "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s\"connectors\":["
               "{\"id\":\"mb\",\"kind\":\"modbus\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"max_gap\":4,\"timeout_ms\":1000}},"
               "{\"id\":\"plc\",\"kind\":\"s7\",\"enabled\":%s,\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"cpu_state_check_ms\":100}}],"
               "\"bridges\":[{\"id\":\"many\",\"type\":\"modbus-to-opcua\",\"source\":{\"connector\":\"mb\",\"poll_interval_ms\":100,\"points\":[",
               HUB_AUTH, mb_port, plc.api ? "true" : "false", s7_port);
    for (int i = 0; i < 1000; i++) gw_sb_addf(&sb, "%s{\"name\":\"R%d\",\"address\":\"hr/%d\"}", i ? "," : "", i, i);
    gw_sb_add(&sb, "]}},{\"id\":\"dbs\",\"type\":\"s7-to-opcua\",\"source\":{\"connector\":\"plc\",\"poll_interval_ms\":100,\"points\":[");
    for (int i = 0; i < 998; i++) gw_sb_addf(&sb, "{\"name\":\"W%d\",\"address\":\"DB3.DBW%d\"},", i, 2 * i + 52);
    gw_sb_add(&sb, "{\"name\":\"Past\",\"address\":\"DB3.DBW2050\"},{\"name\":\"NoDb\",\"address\":\"DB9.DBW0\"}]}}]}}");
    char *body = gw_sb_take(&sb), *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_num("mb", "quarantined") == 1, 8000), "one address is quarantined");
    CHECKM(tag_field_is("Modbus/mb/R500", "quality", "bad"), "its value is bad");
    sleep_ms(300); /* a second refusal of the joined neighbours would show here */
    int r0 = mb_requests(&srv, 1);
    int64_t t0 = now_ms();
    sleep_ms(1500);
    int n = mb_requests(&srv, 1) - r0, polls = (int)((now_ms() - t0) / 100) + 2;
    /* 999 registers, at most 125 in a request: 8 requests a poll, as many as without the bad address; read
     * one by one it would be more than 130 */
    CHECKM(n >= 8 * 3 && n <= 8 * polls, "8 requests per poll, none for the bad address (%d in at most %d polls)", n, polls);
    mb_set_hr(&srv, 499, 77);
    mb_set_hr(&srv, 501, 78);
    CHECKM(WAIT_FOR(tag_num("Modbus/mb/R499") == 77 && tag_num("Modbus/mb/R501") == 78, 3000), "its neighbours keep updating");
    cJSON *res = NULL;
    api("GET", "/connectors/mb/status", NULL, &res);
    const cJSON *q = cJSON_GetArrayItem(cJSON_GetObjectItem(res, "quarantined_addresses"), 0);
    CHECKM(gw_str_eq(gw_json_str(q, "address", ""), "hr/500") && gw_json_str(q, "reason", NULL) && gw_json_str(q, "retry_at", NULL),
           "the status names it");
    cJSON_Delete(res);
    res = NULL;
    /* the device has it now: a read asks, and its answer ends the quarantine */
    srv.hole = 0;
    mb_set_hr(&srv, 500, 5);
    long st = api("POST", "/connectors/mb/read", "{\"addresses\":[\"hr/500\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "5"), "a read over the API asks the device (%ld)", st);
    cJSON_Delete(res);
    CHECKM(connector_num("mb", "quarantined") == 0 && WAIT_FOR(tag_num("Modbus/mb/R500") == 5, 3000), "and the polls have it again");
    /* a register nobody asked for is missing between two (unit 2, max_gap 4): refused once, not again */
    srv.hole = 601;
    for (int i = 0; i < 3; i++) {
        int m0 = mb_requests(&srv, 2);
        res = NULL;
        api("POST", "/connectors/mb/read", "{\"addresses\":[\"2/hr/600\",\"2/hr/602\",\"2/hr/603\"]}", &res);
        CHECKM(read_item_is(res, 0, "good", "0") && read_item_is(res, 1, "good", "0"), "the registers around a gap are good");
        cJSON_Delete(res);
        int m = mb_requests(&srv, 2) - m0;
        CHECKM(i ? m == 2 : m == 4, "read %d around a missing register: %d requests", i + 1, m);
    }
    if (!plc.api) goto done;
    CHECKM(WAIT_FOR(connector_num("plc", "quarantined") == 2, 5000), "S7: both wrong addresses are quarantined (%g)",
           connector_num("plc", "quarantined"));
    CHECKM(tag_field_is("S7/plc/NoDb", "quality", "bad") && tag_field_is("S7/plc/Past", "quality", "bad"), "S7: they are bad");
    s7_poke(&plc, plc.m->db3 + 52 + 2 * 997, (uint8_t[]){0, 42}, 2);
    CHECKM(WAIT_FOR(tag_num("S7/plc/W997") == 42, 3000), "S7: the others keep updating");
    /* STOP and RUN again, as after a download: asked again at once (and refused again) */
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 3000), "S7: running");
    size_t before = log_count("refused, left out of the polls");
    plc.m->cpu = S7_CPU_STOP;
    CHECKM(WAIT_FOR(connector_state_is("plc", "degraded"), 3000), "S7: STOP is seen");
    plc.m->cpu = S7_CPU_RUN;
    CHECKM(WAIT_FOR(log_count("refused, left out of the polls") > before, 4000), "S7: a restart ends the quarantine");
done:
    stop(&server_pid);
out:
    mb_server_stop(&srv);
    modbus_mapping_free(srv.map);
    pthread_mutex_destroy(&srv.mu);
    if (plc.api) {
        s7_server_stop(&plc);
        munmap(plc.m, sizeof *plc.m);
    }
}

static void test_s7(void) {
    const char *why = NULL;
    s7_server srv = {.api = gw_snap7(&why)};
    if (!srv.api) {
        fprintf(stderr, "SKIP test_s7: %s\n", why);
        return;
    }
    srv.m = mmap(NULL, sizeof *srv.m, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (srv.m == MAP_FAILED) return;
    srv.m->cpu = S7_CPU_RUN;
    memcpy(srv.m->db1 + 0, (uint8_t[]){0x41, 0xAC, 0, 0}, 4);          /* DBD0 real 21.5 */
    memcpy(srv.m->db1 + 4, (uint8_t[]){0xFF, 0xFB}, 2);                /* DBW4 int -5 */
    srv.m->db1[6] = 0x02;                                              /* DBX6.1 */
    memcpy(srv.m->db1 + 8, (uint8_t[]){10, 5, 'P', 'u', 'm', 'p', '1'}, 7); /* DBB8 string[10] */
    memcpy(srv.m->db1 + 20, (uint8_t[]){0x07, 0xE8, 2, 29, 5, 13, 45, 30, 0x07, 0x54, 0xD4, 0xC0}, 12); /* DTL */
    srv.m->mk[0] = 0x01;                                               /* M0.0 */
    /* DB3: UDT_Motor (26 bytes, TIA source) back to back, UDT_Valve (explicit layout) at 1600 */
    for (int i = 0; i < 60; i++) {
        uint8_t *m = srv.m->db3 + 26 * i;
        memcpy(m, (uint8_t[]){0x41, 0xAC, 0, 0}, 4); /* speed 21.5 */
        m[4] = i % 2 ? 0x02 : 0x01;                  /* running / fault */
        m[6] = 0, m[7] = (uint8_t)i;                 /* count */
        memcpy(m + 8, (uint8_t[]){16, 2, 'M', (uint8_t)('0' + i % 10)}, 4);
    }
    memcpy(srv.m->db3 + 1600, (uint8_t[]){0x01, 0, 0, 42}, 4);
    char udt_path[64];
    snprintf(udt_path, sizeof udt_path, "/tmp/opcua-e2e-%d.udt", (int)getpid());
    FILE *uf = fopen(udt_path, "w");
    if (uf) {
        fputs("TYPE \"UDT_Motor\"\nVERSION : 0.1\n   STRUCT\n      speed : Real;\n      running : Bool;\n"
              "      fault : Bool;\n      count : Int := 5;   // counts\n      name : String[16];\n   END_STRUCT;\n\nEND_TYPE\n",
              uf);
        fclose(uf);
    }
    bool listening = s7_server_start(&srv);
    CHECKM(listening, "snap7 test server listens on %d", s7_port);
    if (!listening) {
        unlink(udt_path);
        munmap(srv.m, sizeof *srv.m);
        return;
    }
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"tags\":[{\"name\":\"S7/Temp\",\"datatype\":\"double\"},{\"name\":\"S7/Count\",\"datatype\":\"int16\"},"
        "{\"name\":\"S7/Run\",\"datatype\":\"bool\"},{\"name\":\"S7/Name\",\"datatype\":\"string\"},"
        "{\"name\":\"S7/Flag\",\"datatype\":\"bool\"},{\"name\":\"S7/Stamp\",\"datatype\":\"datetime\"},"
        "{\"name\":\"S7/Setpoint\",\"datatype\":\"double\"},{\"name\":\"S7/Motor\",\"datatype\":\"json\"}],"
        "\"connectors\":[{\"id\":\"plc\",\"kind\":\"s7\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
        "\"rack\":0,\"slot\":2,\"timeout_ms\":500,\"poll_interval_ms\":100,\"cpu_state_check_ms\":200,"
        "\"reconnect\":{\"initial_ms\":200,\"max_ms\":400},\"udts\":{\"files\":[\"%s\"],\"types\":{\"UDT_Valve\":"
        "{\"members\":[{\"name\":\"open\",\"type\":\"bool\",\"offset\":0.0},{\"name\":\"pos\",\"type\":\"int\",\"offset\":2}]}}}}}],"
        "\"routes\":[{\"id\":\"temp\",\"source\":\"plc:DB1.DBD0:real\",\"target\":\"tag:S7/Temp\"},"
        "{\"id\":\"count\",\"source\":\"plc:DB1.DBW4:int\",\"target\":\"tag:S7/Count\",\"source_loss\":\"bad\"},"
        "{\"id\":\"run\",\"source\":\"plc:DB1.DBX6.1\",\"target\":\"tag:S7/Run\"},"
        "{\"id\":\"name\",\"source\":\"plc:DB1.DBB8:string[10]\",\"target\":\"tag:S7/Name\"},"
        "{\"id\":\"flag\",\"source\":\"plc:M0.0\",\"target\":\"tag:S7/Flag\"},"
        "{\"id\":\"stamp\",\"source\":\"plc:DB1.DBB20:dtl\",\"target\":\"tag:S7/Stamp\"},"
        "{\"id\":\"motor\",\"source\":\"plc:DB3.DBB26:UDT_Motor\",\"target\":\"tag:S7/Motor\"},"
        "{\"id\":\"sp\",\"source\":\"tag:S7/Setpoint\",\"target\":\"plc:DB2.DBD0:real\"}]}}",
        HUB_AUTH, s7_port, udt_path);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 5000), "s7 connector connects");
    CHECKM(WAIT_FOR(tag_num("S7/Temp") == 21.5, 4000), "DBD0 real -> tag (%g)", tag_num("S7/Temp"));
    CHECKM(WAIT_FOR(tag_num("S7/Count") == -5, 2000), "DBW4 int -> tag");
    CHECKM(WAIT_FOR(tag_value_json("S7/Run", "true"), 2000), "DBX6.1 -> bool tag");
    CHECKM(WAIT_FOR(tag_value_json("S7/Name", "\"Pump1\""), 2000), "STRING[10] -> string tag");
    CHECKM(WAIT_FOR(tag_value_json("S7/Flag", "true"), 2000), "M0.0 -> bool tag");
    CHECKM(WAIT_FOR(tag_value_json("S7/Stamp", "\"2024-02-29T13:45:30.123Z\""), 2000), "DTL -> datetime tag");
    s7_poke(&srv, srv.m->db1, (uint8_t[]){0x41, 0xF0, 0, 0}, 4); /* 30.0 */
    CHECKM(WAIT_FOR(tag_num("S7/Temp") == 30, 2000), "a changed value is polled into the tag");

    cJSON *res = NULL;
    long st = api("POST", "/connectors/plc/read",
                  "{\"addresses\":[\"DB1.DBW4:int\",\"DB1.DBD0:real\",\"DB99.DBW0\",\"DB1.DBB62:int\",\"QB0\",\"DB1.DBB8:string[10]\","
                  "\"MW0\",\"DB2.DBW100\",\"DB1.DBX6.1\",\"DB1.DBX6.0\"]}",
                  &res);
    CHECKM(st == 200, "batched read (%ld)", st);
    CHECKM(read_item_is(res, 0, "good", "-5") && read_item_is(res, 1, "good", "30") && read_item_is(res, 5, "good", "\"Pump1\""),
           "nearby addresses in one range");
    CHECKM(read_item_is(res, 2, "bad", NULL), "an unknown data block -> bad");
    CHECKM(read_item_is(res, 3, "good", "0") && read_item_is(res, 4, "good", "0") && read_item_is(res, 6, "good", "256"),
           "the other ranges of the request are good");
    CHECKM(read_item_is(res, 7, "bad", NULL), "past the end of a data block -> bad");
    CHECKM(read_item_is(res, 8, "good", "true") && read_item_is(res, 9, "good", "false"), "bits of the same byte");
    cJSON_Delete(res);
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"DB1.DBW0:real\"]}", NULL);
    CHECKM(st == 422, "invalid address refused (%ld)", st);
    st = api("GET", "/connectors/plc/node?address=DB1.DBD0:real", NULL, &res);
    CHECKM(st == 200 && gw_json_num(res, "size", 0) == 4 && !strcmp(gw_json_str(res, "datatype", ""), "float") &&
               !strcmp(gw_json_str(cJSON_GetObjectItem(res, "cpu"), "state", ""), "run"),
           "describe: the address and the CPU (%ld)", st);
    cJSON_Delete(res);
    st = api("GET", "/connectors/plc/browse", NULL, &res);
    char *br = res ? cJSON_PrintUnformatted(res) : NULL;
    CHECKM(st == 200 && br && strstr(br, "\"DB1.DBB0\"") && strstr(br, "\"MB0\""), "browse lists data blocks and areas (%ld)", st);
    free(br);
    cJSON_Delete(res);
    st = api("GET", "/connectors/plc/browse?limit=2", NULL, &res);
    CHECKM(st == 200 && cJSON_GetArraySize(cJSON_GetObjectItem(res, "items")) == 2 && gw_json_num(res, "total", 0) == 6 &&
               gw_json_num(res, "next_offset", -1) == 2,
           "browse pages: limit, total, next_offset (%ld)", st);
    cJSON_Delete(res);
    st = api("GET", "/connectors/plc/browse?offset=5&limit=2", NULL, &res);
    CHECKM(st == 200 && cJSON_GetArraySize(cJSON_GetObjectItem(res, "items")) == 1 &&
               cJSON_IsNull(cJSON_GetObjectItem(res, "next_offset")),
           "browse: the last page (%ld)", st);
    cJSON_Delete(res);
    st = api("GET", "/connectors/plc/browse?filter=db2", NULL, &res);
    br = res ? cJSON_PrintUnformatted(cJSON_GetObjectItem(res, "items")) : NULL;
    CHECKM(st == 200 && gw_json_num(res, "total", 0) == 1 && br && strstr(br, "\"DB2.DBB0\""), "browse filter (%ld)", st);
    free(br);
    cJSON_Delete(res);
    st = api("GET", "/connectors/plc/browse?limit=x", NULL, NULL);
    CHECKM(st == 400, "browse: bad limit -> 400 (%ld)", st);
    st = api("GET", "/connectors/plc/node?address=DB1.DBB0", NULL, &res);
    CHECKM(st == 200 && gw_json_num(res, "db_size", 0) > 0, "describe: the size of a data block (%ld, %g)", st,
           gw_json_num(res, "db_size", 0));
    cJSON_Delete(res);

    put_value("S7/Setpoint", "12.5");
    CHECKM(WAIT_FOR(srv.m->db2[0] == 0x41 && srv.m->db2[1] == 0x48, 3000), "tag write -> DB2.DBD0 real (%02x %02x)", srv.m->db2[0],
           srv.m->db2[1]);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"DB1.DBX6.3\",\"value\":true}", NULL);
    CHECKM(st == 200 && srv.m->db1[6] == 0x0A, "API write of one bit keeps the others (%ld, %02x)", st, srv.m->db1[6]);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"DB1.DBB40:string[8]\",\"value\":\"abc\"}", NULL);
    CHECKM(st == 200 && srv.m->db1[40] == 8 && srv.m->db1[41] == 3 && srv.m->db1[42] == 'a', "API write STRING[8] (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"QW2:int\",\"value\":-300}", NULL);
    CHECKM(st == 200 && srv.m->pa[2] == 0xFE && srv.m->pa[3] == 0xD4, "API write QW2 (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"DB1.DBW4:int\",\"value\":40000}", NULL);
    CHECKM(st == 422, "out-of-range value refused (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"I0.0\",\"value\":true}", NULL);
    CHECKM(st == 422, "inputs are not writable (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"DB99.DBW0\",\"value\":1}", NULL);
    CHECKM(st == 502, "a write the PLC refuses -> 502 (%ld)", st);
    CHECKM(connector_state_is("plc", "running"), "a refused item does not drop the connection");

    /* s7-to-opcua: declared points as bridge tags, scaled, with write-back */
    st = api("POST", "/bridges",
             "{\"id\":\"pts\",\"type\":\"s7-to-opcua\",\"source\":{\"connector\":\"plc\",\"poll_interval_ms\":100,"
             "\"points\":[{\"name\":\"Temp\",\"address\":\"DB1.DBD0:real\",\"unit\":\"degC\"},"
             "{\"name\":\"Count\",\"address\":\"DB1.DBW4:int\",\"scale\":0.5},"
             "{\"name\":\"Flag\",\"address\":\"M0.0\"},"
             "{\"name\":\"Stamp\",\"address\":\"DB1.DBB20:dtl\"},"
             "{\"name\":\"Setpoint\",\"address\":\"DB2.DBD4:real\",\"writable\":true},"
             "{\"name\":\"Steps\",\"address\":\"DB2.DBW8:int\",\"scale\":0.1,\"writable\":true},"
             "{\"name\":\"Missing\",\"address\":\"DB99.DBW0\"}]}}",
             NULL);
    CHECKM(st == 201 || st == 200, "s7-to-opcua bridge created (%ld)", st);
    CHECKM(WAIT_FOR(tag_num("S7/plc/Temp") == 30, 4000) && tag_field_is("S7/plc/Temp", "datatype", "float") &&
               tag_field_is("S7/plc/Temp", "unit", "degC"),
           "bridge: real -> float tag with unit (%g)", tag_num("S7/plc/Temp"));
    CHECKM(WAIT_FOR(tag_num("S7/plc/Count") == -2.5, 2000) && tag_field_is("S7/plc/Count", "datatype", "double"),
           "bridge: scaled int -> double");
    CHECKM(WAIT_FOR(tag_value_json("S7/plc/Flag", "true"), 2000), "bridge: M0.0 -> bool");
    CHECKM(WAIT_FOR(tag_field_is("S7/plc/Stamp", "datatype", "datetime"), 2000), "bridge: dtl -> datetime");
    CHECKM(WAIT_FOR(tag_field_is("S7/plc/Missing", "quality", "bad"), 2000), "bridge: unknown data block -> bad point");
    st = api("PUT", "/tags/S7%2Fplc%2FSetpoint/value", "{\"value\":7.5}", NULL);
    CHECKM((st == 200 || st == 202 || st == 204) && WAIT_FOR(srv.m->db2[4] == 0x40 && srv.m->db2[5] == 0xF0, 3000),
           "bridge: tag write -> DB2.DBD4 (%ld)", st);
    st = api("PUT", "/tags/S7%2Fplc%2FSteps/value", "{\"value\":12.34}", NULL);
    CHECKM((st == 200 || st == 202 || st == 204) && WAIT_FOR(srv.m->db2[8] == 0 && srv.m->db2[9] == 123, 3000),
           "bridge: scaled write-back rounds to the int (%ld, %d)", st, srv.m->db2[9]);
    st = api("POST", "/bridges",
             "{\"id\":\"pts2\",\"type\":\"s7-to-opcua\",\"source\":{\"connector\":\"plc\","
             "\"points\":[{\"name\":\"X\",\"address\":\"I0.0\",\"writable\":true}]}}",
             NULL);
    CHECKM(st == 422, "bridge: writable input refused (%ld)", st);
    st = api("POST", "/bridges",
             "{\"id\":\"pts3\",\"type\":\"s7-to-opcua\",\"source\":{\"connector\":\"plc\","
             "\"points\":[{\"name\":\"X\",\"address\":\"DB1.DBB8:string[10]\",\"scale\":2}]}}",
             NULL);
    CHECKM(st == 422, "bridge: scaled string refused (%ld)", st);

    /* UDTs and arrays: one range each, a JSON value */
    CHECKM(WAIT_FOR(tag_value_json("S7/Motor", "{\"speed\":21.5,\"running\":false,\"fault\":true,\"count\":1,\"name\":\"M1\"}"),
                    3000),
           "route: UDT (from a TIA source) -> json tag");
    st = api("POST", "/connectors/plc/read",
             "{\"addresses\":[\"DB3.DBB0:UDT_Motor\",\"DB3.DBB0:UDT_Motor[60]\",\"DB3.DBB1600:UDT_Valve\",\"DB3.DBB26:real[2]\","
             "\"DB3.DBX4.0:bool[10]\",\"DB3.DBB2040:UDT_Motor[2]\",\"DB3.DBB6:int\"]}",
             &res);
    cJSON *arr = cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(res, "items"), 1), "value");
    CHECKM(st == 200 && read_item_is(res, 0, "good", "{\"speed\":21.5,\"running\":true,\"fault\":false,\"count\":0,\"name\":\"M0\"}"),
           "read a UDT (%ld)", st);
    CHECKM(read_item_is(res, 1, "good", NULL) && cJSON_GetArraySize(arr) == 60 &&
               gw_json_num(cJSON_GetArrayItem(arr, 59), "count", 0) == 59 &&
               !strcmp(gw_json_str(cJSON_GetArrayItem(arr, 59), "name", ""), "M9"),
           "an array of 60 UDTs (1560 bytes, more than a PDU) in one value");
    CHECKM(read_item_is(res, 2, "good", "{\"open\":true,\"pos\":42}"), "an explicit layout");
    cJSON *reals = cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(res, "items"), 3), "value");
    CHECKM(read_item_is(res, 3, "good", NULL) && cJSON_GetArraySize(reals) == 2 &&
               cJSON_GetArrayItem(reals, 0)->valuedouble == 21.5,
           "an elementary array");
    CHECKM(read_item_is(res, 4, "good", "[true,false,false,false,false,false,false,false,false,false]"), "a bool array");
    CHECKM(read_item_is(res, 5, "bad", NULL), "a UDT array past the end of the data block -> bad");
    CHECKM(read_item_is(res, 6, "good", "0"), "single members stay addressable");
    cJSON_Delete(res);
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"DB3.DBB0:UDT_Pump\"]}", NULL);
    CHECKM(st == 422, "an unknown UDT is an invalid address (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"DB3.DBB0:UDT_Motor\",\"value\":{}}", NULL);
    CHECKM(st == 422, "whole UDT writes are refused (%ld)", st);
    st = api("GET", "/connectors/plc/node?address=DB3.DBB26:UDT_Motor", NULL, &res);
    br = res ? cJSON_PrintUnformatted(cJSON_GetObjectItem(res, "members")) : NULL;
    CHECKM(st == 200 && gw_json_num(res, "size", 0) == 26 && !strcmp(gw_json_str(res, "datatype", ""), "json") && br &&
               strstr(br, "\"DB3.DBB32:int\"") && strstr(br, "\"DB3.DBX30.1\""),
           "describe: the UDT's members with their addresses (%ld)", st);
    free(br);
    cJSON_Delete(res);
    st = api("POST", "/bridges",
             "{\"id\":\"udt\",\"type\":\"s7-to-opcua\",\"source\":{\"connector\":\"plc\",\"poll_interval_ms\":100,"
             "\"points\":[{\"name\":\"Motor2\",\"address\":\"DB3.DBB52:UDT_Motor\"},{\"name\":\"Speeds\",\"address\":\"DB3.DBB0:real[1]\"}]}}",
             NULL);
    CHECKM(st == 201 || st == 200, "bridge with UDT points (%ld)", st);
    CHECKM(WAIT_FOR(tag_field_is("S7/plc/Motor2", "datatype", "json") &&
                        tag_value_json("S7/plc/Motor2", "{\"speed\":21.5,\"running\":true,\"fault\":false,\"count\":2,\"name\":\"M2\"}"),
                    3000),
           "bridge: UDT point -> json tag");
    CHECKM(WAIT_FOR(tag_value_json("S7/plc/Speeds", "[21.5]"), 2000), "bridge: array point -> json tag");
    st = api("POST", "/bridges",
             "{\"id\":\"udt2\",\"type\":\"s7-to-opcua\",\"source\":{\"connector\":\"plc\","
             "\"points\":[{\"name\":\"X\",\"address\":\"DB3.DBB0:UDT_Motor\",\"writable\":true}]}}",
             NULL);
    CHECKM(st == 422, "bridge: a writable UDT point is refused (%ld)", st);
    st = api("POST", "/bridges",
             "{\"id\":\"udt3\",\"type\":\"s7-to-opcua\",\"source\":{\"connector\":\"plc\","
             "\"points\":[{\"name\":\"X\",\"address\":\"DB3.DBB0:UDT_Nope\"}]}}",
             NULL);
    CHECKM(st == 422, "bridge: an unknown UDT is refused (%ld)", st);
    {
        UA_Client *u2 = ua_connect();
        char *text = NULL;
        if (u2) {
            UA_UInt16 ns = ua_ns(u2, "urn:opcua-server:hub");
            /* the server writes OPC UA values in batches (write_batch_ms): wait for the node */
            CHECKM(WAIT_FOR((free(text), text = NULL, ua_read_string(u2, ns, "S7/plc/Motor2", &text) && text &&
                                                          strstr(text, "\"count\":2")),
                            2000),
                   "OPC UA: the UDT is a String variable holding JSON (%s)", text ? text : "-");
            free(text);
            UA_Client_disconnect(u2);
            UA_Client_delete(u2);
        }
    }
    api("DELETE", "/bridges/udt", NULL, NULL);

    /* UDTs over REST: declared, changed and removed while the connector keeps its connection */
    cJSON *stat0 = NULL;
    api("GET", "/connectors/plc/status", NULL, &stat0);
    char *since0 = strdup(gw_json_str(stat0, "since", ""));
    cJSON_Delete(stat0);
    st = api("GET", "/connectors/plc/udts", NULL, &res);
    br = res ? cJSON_PrintUnformatted(res) : NULL;
    CHECKM(st == 200 && cJSON_GetArraySize(cJSON_GetObjectItem(res, "items")) == 2 && br &&
               strstr(br, "{\"name\":\"UDT_Motor\",\"size\":26,\"origin\":\"file\"") && strstr(br, "\"origin\":\"layout\""),
           "GET udts lists the file and layout UDTs (%ld %s)", st, br ? br : "");
    free(br);
    cJSON_Delete(res);
    st = api_ct("PUT", "/connectors/plc/udts/UDT_Pair",
                "TYPE \"UDT_Pair\"\nVERSION : 0.1\n   STRUCT\n      a : Int;\n      b : Int;\n   END_STRUCT;\nEND_TYPE\n",
                "text/plain", &res);
    CHECKM(st == 201 && gw_json_num(res, "size", 0) == 4 && !strcmp(gw_json_str(res, "origin", ""), "source"),
           "PUT a TIA source as text (%ld)", st);
    cJSON_Delete(res);
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"DB3.DBB0:UDT_Pair\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "{\"a\":16812,\"b\":0}"), "the new UDT reads at once (%ld)", st);
    cJSON_Delete(res);
    st = api("GET", "/connectors/plc/udts/UDT_Pair", NULL, &res);
    br = res ? cJSON_PrintUnformatted(res) : NULL;
    CHECKM(st == 200 && br && strstr(br, "{\"name\":\"b\",\"type\":\"int\",\"offset\":2}") && strstr(br, "\"source\":\"TYPE"),
           "GET one UDT: members with offsets, and its source (%ld)", st);
    free(br);
    cJSON_Delete(res);
    st = api("PUT", "/connectors/plc/udts/UDT_Pair",
             "{\"members\":[{\"name\":\"a\",\"type\":\"int\",\"offset\":2},{\"name\":\"hi\",\"type\":\"byte\",\"offset\":0}]}", &res);
    CHECKM(st == 200 && !strcmp(gw_json_str(res, "origin", ""), "layout"), "PUT replaces it with a layout (%ld)", st);
    cJSON_Delete(res);
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"DB3.DBB0:UDT_Pair\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "{\"a\":0,\"hi\":65}"), "the changed layout reads at once");
    cJSON_Delete(res);
    st = api_ct("PUT", "/connectors/plc/udts/UDT_Bad", "TYPE \"UDT_Bad\"\nSTRUCT\n  x : Int\n  y : Int;\nEND_STRUCT;\nEND_TYPE\n",
                "text/plain", &res);
    br = res ? cJSON_PrintUnformatted(res) : NULL;
    CHECKM(st == 422 && br && strstr(br, "sources/UDT_Bad:4"), "a source with a mistake: 422 with the line (%ld %s)", st, br ? br : "");
    free(br);
    cJSON_Delete(res);
    st = api_ct("PUT", "/connectors/plc/udts/UDT_Other", "TYPE \"UDT_X\"\nSTRUCT\n  x : Int;\nEND_STRUCT;\nEND_TYPE\n",
                "text/plain", NULL);
    CHECKM(st == 422, "a source must declare the UDT it is put as (%ld)", st);
    st = api("PUT", "/connectors/plc/udts/UDT_Motor", "{\"members\":[{\"name\":\"x\",\"type\":\"int\"}]}", NULL);
    CHECKM(st == 422, "a UDT declared in a file cannot be declared again (%ld)", st);
    st = api("DELETE", "/connectors/plc/udts/UDT_Motor", NULL, &res);
    CHECKM(st == 409, "DELETE of a UDT from a file -> 409 (%ld)", st);
    cJSON_Delete(res);
    st = api("POST", "/routes", "{\"id\":\"pair\",\"source\":\"plc:DB3.DBB0:UDT_Pair\",\"target\":\"tag:S7/Motor\"}", NULL);
    CHECKM(st == 201 || st == 200, "a route uses the new UDT (%ld)", st);
    st = api("DELETE", "/connectors/plc/udts/UDT_Pair", NULL, &res);
    br = res ? cJSON_PrintUnformatted(res) : NULL;
    CHECKM(st == 409 && br && strstr(br, "route 'pair'"), "DELETE of a UDT a route uses -> 409 naming it (%ld %s)", st, br ? br : "");
    free(br);
    cJSON_Delete(res);
    api("DELETE", "/routes/pair", NULL, NULL);
    st = api("DELETE", "/connectors/plc/udts/UDT_Pair", NULL, NULL);
    CHECKM(st == 204, "DELETE once unused (%ld)", st);
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"DB3.DBB0:UDT_Pair\"]}", NULL);
    CHECKM(st == 422, "a deleted UDT is unknown again (%ld)", st);
    st = api("DELETE", "/connectors/plc/udts/UDT_Pair", NULL, NULL);
    CHECKM(st == 404, "DELETE again -> 404 (%ld)", st);
    st = api("GET", "/connectors/plc/nothing", NULL, NULL);
    CHECKM(st == 404, "an unknown connector resource -> 404 (%ld)", st);
    api("GET", "/connectors/plc/status", NULL, &stat0);
    CHECKM(!strcmp(gw_json_str(stat0, "since", ""), since0) && !strcmp(gw_json_str(stat0, "state", ""), "running"),
           "UDT changes did not reconnect the PLC (since %s -> %s)", since0, gw_json_str(stat0, "since", ""));
    free(since0);
    cJSON_Delete(stat0);
    st = api("GET", "/connectors/plc", NULL, &res);
    CHECKM(st == 200 && !cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetObjectItem(res, "config"), "udts"), "sources"),
           "the connector config holds what is declared (%ld)", st);
    cJSON_Delete(res);

    /* expand: a UDT or array point as one typed variable per member */
    st = api_ct("PUT", "/connectors/plc/udts/UDT_Pair",
                "TYPE \"UDT_Pair\"\nSTRUCT\n  a : Int;\n  b : Int;\nEND_STRUCT;\nEND_TYPE\n", "text/plain", NULL);
    CHECKM(st == 201, "UDT_Pair again (%ld)", st);
    st = api("POST", "/bridges",
             "{\"id\":\"exp\",\"type\":\"s7-to-opcua\",\"source\":{\"connector\":\"plc\",\"poll_interval_ms\":100,"
             "\"points\":[{\"name\":\"M\",\"address\":\"DB3.DBB52:UDT_Motor\",\"expand\":true,\"writable\":true},"
             "{\"name\":\"Sp\",\"address\":\"DB3.DBB0:real[2]\",\"expand\":true},"
             "{\"name\":\"P\",\"address\":\"DB3.DBB0:UDT_Pair\",\"expand\":true}]}}",
             NULL);
    CHECKM(st == 201 || st == 200, "bridge with expanded points (%ld)", st);
    CHECKM(WAIT_FOR(tag_num("S7/plc/M/speed") == 21.5, 3000) && tag_field_is("S7/plc/M/speed", "datatype", "float"),
           "expand: UDT member real -> float variable");
    CHECKM(WAIT_FOR(tag_value_json("S7/plc/M/running", "true"), 2000) && tag_field_is("S7/plc/M/running", "datatype", "bool") &&
               tag_value_json("S7/plc/M/fault", "false"),
           "expand: bools of the UDT");
    CHECKM(tag_num("S7/plc/M/count") == 2 && tag_field_is("S7/plc/M/count", "datatype", "int16"), "expand: int -> int16");
    CHECKM(tag_value_json("S7/plc/M/name", "\"M2\"") && tag_field_is("S7/plc/M/name", "datatype", "string"),
           "expand: string member");
    CHECKM(WAIT_FOR(tag_num("S7/plc/Sp/0") == 21.5, 2000) && tag_exists("S7/plc/Sp/1"), "expand: array elements");
    CHECKM(WAIT_FOR(tag_num("S7/plc/P/a") == 16812, 2000) && tag_num("S7/plc/P/b") == 0, "expand: a UDT declared over REST");
    st = api("PUT", "/tags/S7%2Fplc%2FM%2Fcount/value", "{\"value\":77}", NULL);
    CHECKM((st == 200 || st == 202 || st == 204) && WAIT_FOR(srv.m->db3[52 + 6] == 0 && srv.m->db3[52 + 7] == 77, 3000),
           "expand: a member written back to its own address (%ld)", st);
    st = api("PUT", "/connectors/plc/udts/UDT_Pair",
             "{\"members\":[{\"name\":\"a\",\"type\":\"int\",\"offset\":2},{\"name\":\"hi\",\"type\":\"byte\",\"offset\":0}]}", NULL);
    CHECKM(st == 200, "the UDT changes over REST (%ld)", st);
    CHECKM(WAIT_FOR(tag_num("S7/plc/P/hi") == 65, 3000) && WAIT_FOR(tag_num("S7/plc/P/a") == 0, 2000),
           "expand follows the new layout (%g)", tag_num("S7/plc/P/hi"));
    CHECKM(WAIT_FOR(!tag_exists("S7/plc/P/b") || tag_field_is("S7/plc/P/b", "quality", "bad"), 3000),
           "a member the layout dropped goes bad, then away");
    st = api("POST", "/bridges",
             "{\"id\":\"exp2\",\"type\":\"s7-to-opcua\",\"source\":{\"connector\":\"plc\","
             "\"points\":[{\"name\":\"X\",\"address\":\"DB3.DBW0:int\",\"expand\":true}]}}",
             NULL);
    CHECKM(st == 422, "expand of a single value is refused (%ld)", st);
    st = api("POST", "/bridges",
             "{\"id\":\"exp3\",\"type\":\"s7-to-opcua\",\"source\":{\"connector\":\"plc\","
             "\"points\":[{\"name\":\"X\",\"address\":\"DB3.DBB0:real[2]\",\"expand\":true,\"scale\":2}]}}",
             NULL);
    CHECKM(st == 422, "expand with scale is refused (%ld)", st);
    api("DELETE", "/bridges/exp", NULL, NULL);
    api("DELETE", "/connectors/plc/udts/UDT_Pair", NULL, NULL);

    /* The whole chain: PLC -> OPC UA node (read by a client) -> opcua-to-mqtt -> MQTT message with the value */
    UA_Client *ua = ua_connect();
    CHECKM(ua != NULL, "OPC UA client connects");
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        double d = 0;
        CHECKM(ua_read_double(ua, ns, "S7/plc/Count", &d) && d == -2.5, "OPC UA client reads the S7 point (%g)", d);
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    if (have_broker) {
        char *mq = gw_printf("{\"id\":\"s7mq\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%d\","
                             "\"reconnect\":{\"initial_ms\":200}}}",
                             mq_port);
        st = api("POST", "/connectors", mq, NULL);
        free(mq);
        CHECKM(st == 201 || st == 200, "mqtt connector created (%ld)", st);
        const char *subs[] = {"plant/#", NULL};
        peer *p = peer_new("e2e-s7mq", NULL, subs);
        int64_t t = now_ms();
        st = api("POST", "/bridges",
                 "{\"id\":\"s7up\",\"type\":\"opcua-to-mqtt\",\"source\":{\"connector\":\"local\","
                 "\"roots\":[\"nsu=urn:opcua-server:hub;s=folder:S7\"]},\"target\":{\"connector\":\"s7mq\",\"prefix\":\"plant\"}}",
                 NULL);
        CHECKM(st == 201 || st == 200, "opcua-to-mqtt bridge created (%ld)", st);
        CHECKM(wait_msg(p, "plant/S7/plc/Temp", t, json_field_num, "value=30", 5000, NULL),
               "S7 bridge point on MQTT with its value");
        CHECKM(wait_msg(p, "plant/S7/Temp", t, json_field_num, "value=30", 3000, NULL),
               "S7 route tag on MQTT with its value");
        CHECKM(wait_msg(p, "plant/S7/plc/Temp/$meta", 0, payload_has, "degC", 3000, NULL), "$meta carries the unit");
        t = now_ms();
        s7_poke(&srv, srv.m->db1, (uint8_t[]){0x42, 0x0C, 0, 0}, 4); /* 35.0 in the PLC */
        CHECKM(wait_msg(p, "plant/S7/plc/Temp", t, json_field_num, "value=35", 3000, NULL),
               "a PLC change is polled and published on MQTT");
        CHECKM(wait_msg(p, "plant/S7/Temp", t, json_field_num, "value=35", 3000, NULL),
               "the route tag follows on MQTT");
        t = now_ms();
        srv.m->cpu = S7_CPU_STOP;
        CHECKM(wait_msg(p, "plant/S7/plc/Temp", t, payload_has, "\"uncertain\"", 4000, NULL),
               "CPU STOP: the quality change is published on MQTT");
        srv.m->cpu = S7_CPU_RUN;
        CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 3000), "CPU RUN again");
        api("DELETE", "/bridges/s7up", NULL, NULL);
        api("DELETE", "/connectors/s7mq", NULL, NULL);
        peer_free(p);
        s7_poke(&srv, srv.m->db1, (uint8_t[]){0x41, 0xF0, 0, 0}, 4); /* back to 30.0 */
        CHECKM(WAIT_FOR(tag_num("S7/Temp") == 30, 2000), "value restored");
    }
    api("DELETE", "/bridges/pts", NULL, NULL);

    /* the PLC services as methods: reading ones on any connector, the others with allow_plc_control */
    {
        cJSON *r = NULL;
        st = api("POST", "/connectors/plc/call", "{\"method\":\"get_clock\"}", &r);
        const char *tm = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "outputs"), "time"));
        CHECKM(st == 200 && tm && strlen(tm) == 23 && tm[4] == '-' && tm[10] == 'T', "get_clock (%ld) %s", st, tm ? tm : "");
        cJSON_Delete(r), r = NULL;
        st = api("POST", "/connectors/plc/call", "{\"method\":\"list_blocks\",\"args\":{\"type\":\"DB\"}}", &r);
        cJSON *nums = cJSON_GetObjectItem(cJSON_GetObjectItem(r, "outputs"), "numbers");
        CHECKM(st == 200 && cJSON_GetArraySize(nums) == 3 && cJSON_GetArrayItem(nums, 2)->valueint == 3,
               "list_blocks DB: 1, 2, 3 (%ld)", st);
        cJSON_Delete(r), r = NULL;
        st = api("POST", "/connectors/plc/call", "{\"method\":\"list_blocks\"}", &r);
        cJSON *counts = cJSON_GetObjectItem(cJSON_GetObjectItem(r, "outputs"), "counts");
        CHECKM(st == 200 && cJSON_GetObjectItem(counts, "DB") && cJSON_GetObjectItem(counts, "DB")->valueint == 3,
               "list_blocks: counts per type (%ld)", st);
        cJSON_Delete(r), r = NULL;
        st = api("POST", "/connectors/plc/call", "{\"method\":\"block_info\",\"args\":[\"DB\",3]}", &r);
        cJSON *blk = cJSON_GetObjectItem(cJSON_GetObjectItem(r, "outputs"), "block");
        CHECKM(st == 200 && cJSON_GetObjectItem(blk, "mc7_size") && cJSON_GetObjectItem(blk, "mc7_size")->valueint == 2048 &&
                   !strcmp(cJSON_GetStringValue(cJSON_GetObjectItem(blk, "type")), "DB"),
               "block_info DB3 by position: 2048 bytes (%ld)", st);
        cJSON_Delete(r), r = NULL;
        st = api("POST", "/connectors/plc/call", "{\"method\":\"db_get\",\"args\":{\"db\":1}}", &r);
        cJSON *out = cJSON_GetObjectItem(r, "outputs");
        CHECKM(st == 200 && cJSON_GetObjectItem(out, "size")->valueint == 64 &&
                   !strncmp(cJSON_GetStringValue(cJSON_GetObjectItem(out, "data")), "QfAAAP/7", 8),
               "db_get DB1: all 64 bytes (%ld)", st);
        cJSON_Delete(r), r = NULL;
        st = api("POST", "/connectors/plc/call", "{\"method\":\"szl_list\"}", &r);
        CHECKM(st == 200 && cJSON_GetArraySize(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "outputs"), "ids")) > 10,
               "szl_list (%ld)", st);
        cJSON_Delete(r), r = NULL;
        st = api("POST", "/connectors/plc/call", "{\"method\":\"read_szl\",\"args\":{\"id\":17}}", &r);
        CHECKM(st == 200, "read_szl 0x0011 (%ld)", st);
        cJSON_Delete(r), r = NULL;
        st = api("POST", "/connectors/plc/call", "{\"method\":\"upload_block\",\"args\":{\"type\":\"FC\",\"number\":1}}", NULL);
        CHECKM(st == 502, "upload refused by the PLC: 502 (%ld)", st);
        st = api("POST", "/connectors/plc/call", "{\"method\":\"get_protection\"}", NULL);
        CHECKM(st == 502 || st == 200, "a list the PLC does not have: answered (%ld)", st);
        CHECKM(connector_state_is("plc", "running"), "refusals keep the connection");
        st = api("POST", "/connectors/plc/call", "{\"method\":\"plc_stop\"}", NULL);
        CHECKM(st == 403, "plc_stop without allow_plc_control: 403 (%ld)", st);
        st = api("POST", "/connectors/plc/call", "{\"method\":\"format_c\"}", NULL);
        CHECKM(st == 422, "an unknown service: 422 (%ld)", st);
        st = api("POST", "/connectors/plc/call", "{\"method\":\"block_info\",\"args\":{\"type\":\"XX\",\"number\":1}}", NULL);
        CHECKM(st == 422, "a bad block type: 422 (%ld)", st);
        char *ctl = gw_printf("{\"id\":\"plcctl\",\"kind\":\"s7\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
                              "\"slot\":2,\"timeout_ms\":500,\"allow_plc_control\":true,\"cpu_state_check_ms\":0}}",
                              s7_port);
        st = api("POST", "/connectors", ctl, NULL);
        free(ctl);
        CHECKM(st == 201 || st == 200, "a connector with allow_plc_control (%ld)", st);
        CHECKM(WAIT_FOR(connector_state_is("plcctl", "running"), 3000), "it connects");
        st = api("POST", "/connectors/plcctl/call", "{\"method\":\"plc_stop\"}", NULL);
        CHECKM(st == 200, "plc_stop (%ld)", st);
        st = api("POST", "/connectors/plcctl/call", "{\"method\":\"plc_hot_start\"}", NULL);
        CHECKM(st == 200, "plc_hot_start (%ld)", st);
        st = api("POST", "/connectors/plcctl/call", "{\"method\":\"plc_cold_start\"}", NULL);
        CHECKM(st == 200, "plc_cold_start (%ld)", st);
        st = api("POST", "/connectors/plcctl/call", "{\"method\":\"set_clock\",\"args\":{\"time\":\"now\"}}", NULL);
        CHECKM(st == 200, "set_clock now (%ld)", st);
        st = api("POST", "/connectors/plcctl/call", "{\"method\":\"set_clock\",\"args\":{\"time\":\"2026-02-30T10:00:00\"}}", NULL);
        CHECKM(st == 422, "set_clock to a day that does not exist: 422 (%ld)", st);
        st = api("POST", "/connectors/plcctl/call", "{\"method\":\"delete_block\",\"args\":{\"type\":\"FC\",\"number\":9}}", NULL);
        CHECKM(st == 200, "delete_block (%ld)", st);
        st = api("POST", "/connectors/plcctl/call", "{\"method\":\"copy_ram_to_rom\",\"args\":{\"timeout_ms\":2000}}", NULL);
        CHECKM(st == 200, "copy_ram_to_rom (%ld)", st);
        st = api("POST", "/connectors/plcctl/call", "{\"method\":\"compress\"}", NULL);
        CHECKM(st == 200, "compress (%ld)", st);
        st = api("POST", "/connectors/plcctl/call", "{\"method\":\"download_block\",\"args\":{\"data\":\"AAAA\"}}", NULL);
        CHECKM(st == 422, "download of something that is no block: 422 (%ld)", st);
        st = api("POST", "/connectors/plcctl/call", "{\"method\":\"db_fill\",\"args\":{\"db\":2,\"value\":171}}", NULL);
        CHECKM(st == 200 && srv.m->db2[0] == 171 && srv.m->db2[15] == 171, "db_fill DB2 (%ld)", st);
        /* a raw PDU: read DB1.DBB4, 2 bytes */
        st = api("POST", "/connectors/plcctl/call",
                 "{\"method\":\"exchange\",\"args\":{\"pdu\":\"MgEAAAABAA4AAAQBEgoQAgACAAGEAAAg\"}}", &r);
        const char *rep = cJSON_GetStringValue(cJSON_GetObjectItem(cJSON_GetObjectItem(r, "outputs"), "reply"));
        CHECKM(st == 200 && rep && strlen(rep) == 28 && !strncmp(rep, "MgMAAA", 6), "exchange: the read var reply (%ld) %s", st, rep ? rep : "");
        cJSON_Delete(r), r = NULL;
        CHECKM(connector_state_is("plcctl", "running"), "still connected");
        api("DELETE", "/connectors/plcctl", NULL, NULL);
    }

    srv.m->cpu = S7_CPU_STOP;
    CHECKM(WAIT_FOR(connector_state_is("plc", "degraded"), 3000), "CPU STOP -> degraded");
    CHECKM(WAIT_FOR(tag_field_is("S7/Temp", "quality", "uncertain"), 3000), "values read in STOP are uncertain");
    srv.m->cpu = S7_CPU_RUN;
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 3000), "CPU RUN -> running");
    CHECKM(WAIT_FOR(tag_field_is("S7/Temp", "quality", "good"), 3000), "values good again");

    s7_server_stop(&srv);
    CHECKM(WAIT_FOR(!connector_state_is("plc", "running"), 4000), "PLC gone -> connector reconnects");
    CHECKM(WAIT_FOR(tag_field_is("S7/Temp", "quality", "uncertain"), 3000), "source lost -> last value uncertain");
    CHECKM(WAIT_FOR(tag_field_is("S7/Count", "quality", "bad"), 3000), "source_loss bad -> bad");
    st = api("POST", "/connectors/plc/write", "{\"address\":\"DB1.DBW4\",\"value\":1}", NULL);
    CHECKM(st == 503, "writes while reconnecting fail with 503 (%ld)", st);
    srv.m->db1[0] = 0x41, srv.m->db1[1] = 0x20; /* 10.0 */
    CHECKM(s7_server_start(&srv), "snap7 test server restarts");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 5000), "connector reconnects");
    CHECKM(WAIT_FOR(tag_num("S7/Temp") == 10, 3000), "polling resumes");
    CHECKM(WAIT_FOR(tag_field_is("S7/Count", "quality", "good"), 3000), "an unchanged value is good again");
    stop(&server_pid);
out:
    s7_server_stop(&srv);
    unlink(udt_path);
    munmap(srv.m, sizeof *srv.m);
}

/* ---- s7plus: the S7CommPlus PLC emulator of the Python s7commplus package
 * (connectors/s7plus/tests/s7plus_emulator.py) in a child process, with symbolic data blocks.
 * Its memory is reached through files: "poke" changes it, "db<n>.hex" shows it. */

#ifndef FIXTURES_DIR
#define FIXTURES_DIR "tests/fixtures"
#endif
#ifndef CONNECTORS_DIR
#define CONNECTORS_DIR "connectors"
#endif

typedef struct {
    const char *python;
    char dir[300], cert[320], key[320];
    bool tls;
    pid_t pid;
} s7plus_emu;

static bool s7plus_emu_start(s7plus_emu *e) {
    char port[16], log[340];
    snprintf(port, sizeof port, "%d", s7plus_port);
    snprintf(log, sizeof log, "%s/emulator.log", e->dir);
    char *script = gw_printf("%s/s7plus/tests/s7plus_emulator.py", CONNECTORS_DIR);
    char *argv[] = {(char *)e->python, script, port, e->dir, e->tls ? e->cert : NULL, e->tls ? e->key : NULL, NULL};
    e->pid = spawn(argv, log);
    free(script);
    if (e->pid <= 0) return false;
    bool up = WAIT_FOR(port_open(s7plus_port) || waitpid(e->pid, NULL, WNOHANG) != 0, 15000) && port_open(s7plus_port);
    if (!up) stop(&e->pid);
    return up;
}

static void s7plus_poke(s7plus_emu *e, int db, int offset, const char *hex) {
    char tmp[340], path[340];
    snprintf(tmp, sizeof tmp, "%s/poke.tmp", e->dir);
    snprintf(path, sizeof path, "%s/poke", e->dir);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "%d %d %s\n", db, offset, hex);
    fclose(f);
    rename(tmp, path);
}

/* Whether the bytes of data block db at offset are (hex) */
static bool s7plus_mem_is(s7plus_emu *e, int db, int offset, const char *hex) {
    char path[340];
    snprintf(path, sizeof path, "%s/db%d.hex", e->dir, db);
    FILE *f = fopen(path, "r");
    if (!f) return false;
    char buf[2048] = {0};
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    size_t at = (size_t)offset * 2, len = strlen(hex);
    return n >= at + len && !strncmp(buf + at, hex, len);
}

/* Whether the JSON text of a browse reply contains needle (a quote inside a JSON string is written \") */
static bool browse_has(const char *path, const char *needle) {
    cJSON *res = NULL;
    long st = api("GET", path, NULL, &res);
    char *s = res ? cJSON_PrintUnformatted(res) : NULL;
    bool ok = st == 200 && s && strstr(s, needle);
    free(s);
    cJSON_Delete(res);
    return ok;
}

static void s7plus_run(const char *python, bool tls) {
    s7plus_emu e = {.python = python, .tls = tls};
    snprintf(e.dir, sizeof e.dir, "%s/s7plus-%s", workdir, tls ? "tls" : "plain");
    mkdir(e.dir, 0755);
    if (tls) {
        snprintf(e.cert, sizeof e.cert, "%s/plc.crt", e.dir);
        snprintf(e.key, sizeof e.key, "%s/plc.key", e.dir);
        char log[340];
        snprintf(log, sizeof log, "%s/openssl.log", e.dir);
        char *argv[] = {"/usr/bin/openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", e.key, "-out", e.cert,
                        "-days", "2", "-subj", "/CN=PLC_1", NULL};
        pid_t pid = spawn(argv, log);
        int status = -1;
        if (pid > 0) waitpid(pid, &status, 0);
        bool cert = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        CHECKM(cert, "self-signed PLC certificate");
        if (!cert) return;
    }
    bool listening = s7plus_emu_start(&e);
    CHECKM(listening, "s7plus emulator (%s) listens on %d", tls ? "TLS" : "no TLS", s7plus_port);
    if (!listening) return;
    /* without TLS: "auto" (the default) finds the PLC does not offer it and goes on in clear */
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"tags\":[{\"name\":\"S7P/Temp\",\"datatype\":\"double\"},{\"name\":\"S7P/Count\",\"datatype\":\"int16\"},"
        "{\"name\":\"S7P/Run\",\"datatype\":\"bool\"},{\"name\":\"S7P/Name\",\"datatype\":\"string\"},"
        "{\"name\":\"S7P/Speed\",\"datatype\":\"double\"},{\"name\":\"S7P/Level\",\"datatype\":\"int16\"},"
        "{\"name\":\"S7P/Rpm\",\"datatype\":\"uint32\"},{\"name\":\"S7P/Big\",\"datatype\":\"int32\"},"
        "{\"name\":\"S7P/Motor\",\"datatype\":\"json\"}],"
        "\"connectors\":[{\"id\":\"plc\",\"kind\":\"s7plus\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,%s"
        "\"timeout_ms\":1000,\"poll_interval_ms\":100,\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}}],"
        "\"routes\":[{\"id\":\"temp\",\"source\":\"plc:Data.temperature\",\"target\":\"tag:S7P/Temp\"},"
        "{\"id\":\"count\",\"source\":\"plc:Data.count\",\"target\":\"tag:S7P/Count\",\"source_loss\":\"bad\"},"
        "{\"id\":\"run\",\"source\":\"plc:Data.running\",\"target\":\"tag:S7P/Run\"},"
        "{\"id\":\"name\",\"source\":\"plc:Data.name\",\"target\":\"tag:S7P/Name\"},"
        "{\"id\":\"speed\",\"source\":\"plc:Motor_DB.speed\",\"target\":\"tag:S7P/Speed\"},"
        "{\"id\":\"level\",\"source\":\"plc:Data.levels[2]\",\"target\":\"tag:S7P/Level\"},"
        "{\"id\":\"rpm\",\"source\":\"plc:Data.motor.rpm\",\"target\":\"tag:S7P/Rpm\"},"
        "{\"id\":\"motor\",\"source\":\"plc:Data.motor\",\"target\":\"tag:S7P/Motor\"},"
        "{\"id\":\"big\",\"source\":\"tag:S7P/Big\",\"target\":\"plc:Data.big\"}]}}",
        HUB_AUTH, s7plus_port, tls ? "\"tls\":true," : "");
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 10000), "s7plus connector connects");
    CHECKM(WAIT_FOR(tag_num("S7P/Temp") == 21.5, 4000), "Real symbol -> tag (%g)", tag_num("S7P/Temp"));
    CHECKM(WAIT_FOR(tag_num("S7P/Count") == -5, 2000), "Int symbol -> tag");
    CHECKM(WAIT_FOR(tag_value_json("S7P/Run", "true"), 2000), "Bool symbol -> tag");
    CHECKM(WAIT_FOR(tag_value_json("S7P/Name", "\"Pump1\""), 2000), "String symbol -> tag");
    CHECKM(WAIT_FOR(tag_num("S7P/Speed") == 3.25, 2000), "a second data block");
    CHECKM(WAIT_FOR(tag_num("S7P/Level") == 8, 2000), "an array element (lower bound 1)");
    CHECKM(WAIT_FOR(tag_num("S7P/Rpm") == 1500, 2000), "a struct member");
    CHECKM(WAIT_FOR(tag_value_json("S7P/Motor", "{\"rpm\":1500,\"on\":false}"), 2000), "a whole struct -> JSON tag");
    s7plus_poke(&e, 1, 0, "41f00000"); /* 30.0 */
    CHECKM(WAIT_FOR(tag_num("S7P/Temp") == 30, 3000), "a changed value is polled into the tag");

    cJSON *res = NULL;
    long st = api("POST", "/connectors/plc/read",
                  "{\"addresses\":[\"Data.count\",\"\\\"Data\\\".temperature\",\"Data.nosuch\",\"Data.levels[3]\",\"Data.ghost\","
                  "\"Motor_DB.speed\",\"Data.name\",\"Data.levels[4]\",\"Nope.x\",\"Data.motor\"]}",
                  &res);
    CHECKM(st == 200, "batched read (%ld)", st);
    CHECKM(read_item_is(res, 0, "good", "-5") && read_item_is(res, 1, "good", "30") && read_item_is(res, 3, "good", "9") &&
               read_item_is(res, 5, "good", "3.25") && read_item_is(res, 6, "good", "\"Pump1\""),
           "the known symbols are good");
    CHECKM(read_item_is(res, 2, "bad", NULL), "an unknown member -> bad");
    CHECKM(read_item_is(res, 4, "bad", NULL), "a symbol the PLC refuses -> bad");
    CHECKM(refusal_is_quarantined("plc", "Data.ghost") && refusal_is_quarantined("plc", "Data.nosuch"),
           "a refused and an unknown symbol are quarantined");
    CHECKM(read_item_is(res, 7, "bad", NULL) && read_item_is(res, 8, "bad", NULL), "out of bounds, an unknown data block -> bad");
    CHECKM(read_item_is(res, 9, "good", "{\"rpm\":1500,\"on\":false}"), "a whole struct as a JSON object");
    cJSON_Delete(res);
    st = api("POST", "/connectors/plc/read",
             "{\"addresses\":[\"Data.levels\",\"Data.grid\",\"Data.grid[1,2]\",\"Data.pumps\",\"Data.pumps[2].rpm\","
             "\"Data.pumps[2]\"]}",
             &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "[7,8,9]"), "a whole array as a JSON array (%ld)", st);
    CHECKM(read_item_is(res, 1, "good", "[[1,2,3],[4,5,6]]") && read_item_is(res, 2, "good", "5"),
           "a two-dimensional array nested per dimension, and its element");
    CHECKM(read_item_is(res, 3, "good", "[{\"rpm\":100,\"on\":false},{\"rpm\":200,\"on\":true}]") &&
               read_item_is(res, 4, "good", "200") && read_item_is(res, 5, "good", "{\"rpm\":200,\"on\":true}"),
           "an array of structs, an element and its member");
    cJSON_Delete(res);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Data.motor\",\"value\":{\"rpm\":1}}", NULL);
    CHECKM(st == 422, "a whole struct is written member by member (%ld)", st);
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"Data..x\"]}", NULL);
    CHECKM(st == 422, "a malformed symbol is refused (%ld)", st);
    CHECKM(connector_state_is("plc", "running"), "bad items do not drop the connection");

    st = api("POST", "/connectors/plc/write", "{\"address\":\"Data.setpoint\",\"value\":12.5}", NULL);
    CHECKM(st == 200 && WAIT_FOR(s7plus_mem_is(&e, 1, 264, "41480000"), 2000), "API write Real (%ld)", st);
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"Data.setpoint\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "12.5"), "... and read back (%ld)", st);
    cJSON_Delete(res);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Data.name\",\"value\":\"abc\"}", NULL);
    CHECKM(st == 200 && WAIT_FOR(s7plus_mem_is(&e, 1, 8, "fe03616263"), 2000), "API write String (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Data.running\",\"value\":false}", NULL);
    CHECKM(st == 200 && WAIT_FOR(s7plus_mem_is(&e, 1, 6, "00"), 2000), "API write Bool (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Data.levels[1]\",\"value\":-300}", NULL);
    CHECKM(st == 200 && WAIT_FOR(s7plus_mem_is(&e, 1, 272, "fed4"), 2000), "API write an array element (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Data.count\",\"value\":40000}", NULL);
    CHECKM(st == 422, "out-of-range value refused (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Data.nosuch\",\"value\":1}", NULL);
    CHECKM(st == 422, "write to an unknown symbol refused (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Data.ghost\",\"value\":1}", NULL);
    CHECKM(st == 502, "a write the PLC refuses -> 502 (%ld)", st);
    CHECKM(connector_state_is("plc", "running"), "a refused write does not drop the connection");
    put_value("S7P/Big", "123456");
    CHECKM(WAIT_FOR(s7plus_mem_is(&e, 1, 268, "0001e240"), 3000), "tag write -> DInt symbol");

    CHECKM(browse_has("/connectors/plc/browse", "\"Motor_DB\"") && browse_has("/connectors/plc/browse", "\"Data\""),
           "browse lists the data blocks");
    CHECKM(browse_has("/connectors/plc/browse?node=%22Data%22", "\\\"Data\\\".temperature") &&
               browse_has("/connectors/plc/browse?node=%22Data%22", "\\\"Data\\\".levels"),
           "browse lists a data block's members");
    CHECKM(browse_has("/connectors/plc/browse?node=%22Data%22.levels", "\\\"Data\\\".levels[3]"), "browse lists array elements");
    CHECKM(browse_has("/connectors/plc/browse?node=%22Data%22&filter=TEMP", "\\\"Data\\\".temperature") &&
               !browse_has("/connectors/plc/browse?node=%22Data%22&filter=TEMP", "levels"),
           "browse filters a data block's members");
    CHECKM(browse_has("/connectors/plc/browse?node=%22Data%22&offset=1&limit=1", "\\\"Data\\\".count") &&
               !browse_has("/connectors/plc/browse?node=%22Data%22&offset=1&limit=1", "temperature"),
           "browse pages a data block's members");
    st = api("GET", "/connectors/plc/node?address=Data.temperature", NULL, &res);
    CHECKM(st == 200 && !strcmp(gw_json_str(res, "datatype", ""), "float") && !strcmp(gw_json_str(res, "type", ""), "Real"),
           "describe a symbol (%ld)", st);
    cJSON *plc = cJSON_GetObjectItem(res, "plc");
    CHECKM(cJSON_IsTrue(cJSON_GetObjectItem(plc, "tls")) == tls, "describe: TLS %s", tls ? "on" : "off");
    cJSON_Delete(res);

    /* s7plus-to-opcua: declared symbols as bridge tags (datatype from the point, default double) */
    st = api("POST", "/bridges",
             "{\"id\":\"sym\",\"type\":\"s7plus-to-opcua\",\"source\":{\"connector\":\"plc\",\"poll_interval_ms\":100,"
             "\"points\":[{\"name\":\"Temp\",\"address\":\"Data.temperature\"},"
             "{\"name\":\"Count\",\"address\":\"Data.count\",\"scale\":2},"
             "{\"name\":\"Run\",\"address\":\"Data.running\",\"datatype\":\"bool\"},"
             "{\"name\":\"Setpoint\",\"address\":\"\\\"Data\\\".setpoint\",\"writable\":true}]}}",
             NULL);
    CHECKM(st == 201 || st == 200, "s7plus-to-opcua bridge created (%ld)", st);
    CHECKM(WAIT_FOR(tag_num("S7/plc/Temp") == 30 && tag_field_is("S7/plc/Temp", "datatype", "double"), 4000),
           "bridge: Real symbol -> double tag (%g)", tag_num("S7/plc/Temp"));
    CHECKM(WAIT_FOR(tag_num("S7/plc/Count") == -10, 2000), "bridge: scaled Int symbol");
    CHECKM(WAIT_FOR(tag_value_json("S7/plc/Run", "false") && tag_field_is("S7/plc/Run", "datatype", "bool"), 2000),
           "bridge: Bool symbol with datatype bool");
    st = api("PUT", "/tags/S7%2Fplc%2FSetpoint/value", "{\"value\":7.5}", NULL);
    CHECKM((st == 200 || st == 202 || st == 204) && WAIT_FOR(s7plus_mem_is(&e, 1, 264, "40f00000"), 3000),
           "bridge: tag write -> symbol (%ld)", st);
    st = api("POST", "/bridges",
             "{\"id\":\"sym2\",\"type\":\"s7plus-to-opcua\",\"source\":{\"connector\":\"plc\","
             "\"points\":[{\"name\":\"X\",\"address\":\"Data.name\",\"datatype\":\"string\",\"scale\":2}]}}",
             NULL);
    CHECKM(st == 422, "bridge: scaled string refused (%ld)", st);
    api("DELETE", "/bridges/sym", NULL, NULL);

    /* expand: structs and arrays as one typed variable per member, found by browsing */
    st = api("POST", "/bridges",
             "{\"id\":\"symx\",\"type\":\"s7plus-to-opcua\",\"source\":{\"connector\":\"plc\",\"poll_interval_ms\":100,"
             "\"points\":[{\"name\":\"Motor\",\"address\":\"Data.motor\",\"expand\":true,\"writable\":true},"
             "{\"name\":\"Grid\",\"address\":\"Data.grid\",\"expand\":true},"
             "{\"name\":\"Pumps\",\"address\":\"Data.pumps\",\"expand\":true}]}}",
             NULL);
    CHECKM(st == 201 || st == 200, "s7plus bridge with expanded points (%ld)", st);
    CHECKM(WAIT_FOR(tag_num("S7/plc/Motor/rpm") == 1500, 5000) && !tag_field_is("S7/plc/Motor/rpm", "datatype", "json") &&
               WAIT_FOR(tag_value_json("S7/plc/Motor/on", "false"), 2000) && tag_field_is("S7/plc/Motor/on", "datatype", "bool"),
           "expand: struct members typed by the PLC");
    CHECKM(WAIT_FOR(tag_num("S7/plc/Grid/1/2") == 5, 2000) && tag_num("S7/plc/Grid/0/1") == 1, "expand: a 2-D array (%g)",
           tag_num("S7/plc/Grid/1/2"));
    CHECKM(WAIT_FOR(tag_num("S7/plc/Pumps/2/rpm") == 200, 2000) && tag_value_json("S7/plc/Pumps/2/on", "true"),
           "expand: an array of structs");
    st = api("PUT", "/tags/S7%2Fplc%2FMotor%2Frpm/value", "{\"value\":1234}", NULL);
    CHECKM((st == 200 || st == 202 || st == 204) && WAIT_FOR(tag_num("S7/plc/Motor/rpm") == 1234, 3000),
           "expand: a member written back (%ld)", st);
    api("DELETE", "/bridges/symx", NULL, NULL);

    stop(&e.pid);
    CHECKM(WAIT_FOR(!connector_state_is("plc", "running"), 4000), "PLC gone -> connector reconnects");
    CHECKM(WAIT_FOR(connector_state_is("plc", "reconnecting"), 4000), "state reconnecting");
    CHECKM(WAIT_FOR(tag_field_is("S7P/Temp", "quality", "uncertain"), 3000), "source lost -> last value uncertain");
    CHECKM(WAIT_FOR(tag_field_is("S7P/Count", "quality", "bad"), 3000), "source_loss bad -> bad");
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Data.count\",\"value\":1}", NULL);
    CHECKM(st == 503, "writes while reconnecting fail with 503 (%ld)", st);
    CHECKM(s7plus_emu_start(&e), "emulator restarts");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 10000), "connector reconnects");
    CHECKM(WAIT_FOR(tag_num("S7P/Temp") == 21.5, 4000), "polling resumes (%g)", tag_num("S7P/Temp"));
    CHECKM(WAIT_FOR(tag_field_is("S7P/Count", "quality", "good"), 3000), "an unchanged value is good again");
    stop(&server_pid);
out:
    stop(&e.pid);
}

static void test_s7plus(void) {
    const char *python = getenv("S7PLUS_PYTHON");
    if (!python || !*python) python = "/usr/bin/python3";
    /* the emulator needs the s7commplus package */
    char log[300];
    snprintf(log, sizeof log, "%s/s7plus-probe.log", workdir);
    char *argv[] = {(char *)python, "-c", "import s7commplus.server", NULL};
    pid_t pid = access(python, X_OK) ? -1 : spawn(argv, log);
    int status = -1;
    if (pid > 0) waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "SKIP test_s7plus: %s cannot import s7commplus (pip install s7commplus, or set $S7PLUS_PYTHON)\n",
                python);
        return;
    }
    s7plus_run(python, false);
    s7plus_run(python, true);
}

/* ---- ads: the TwinCAT emulator (server/connectors/ads/tests/ads_emulator.py, Python stdlib only) in a
 * child process. It answers ADS over AMS/TCP, sends device notifications, adds routes
 * over UDP and is driven through files: "poke" changes a symbol, "state" sets the ADS
 * state, "symver" is an online change; it writes "mem.json" and "stats.json". */

typedef struct {
    char dir[300];
    pid_t pid;
} ads_emu;

static bool ads_emu_start_with(ads_emu *e, const char *max_notes, const char *extra) {
    char port[16], udp[16], log[340];
    snprintf(port, sizeof port, "%d", ads_port);
    snprintf(udp, sizeof udp, "%d", ads_udp_port);
    snprintf(log, sizeof log, "%s/emulator.log", e->dir);
    char *script = gw_printf("%s/ads/tests/ads_emulator.py", CONNECTORS_DIR);
    char *argv[] = {"/usr/bin/python3", "-I", script, port, e->dir, "--udp", udp, "--require-route",
                    "--max-notes", (char *)max_notes, (char *)extra, NULL};
    e->pid = spawn(argv, log);
    free(script);
    if (e->pid <= 0) return false;
    bool up = WAIT_FOR(port_open(ads_port) || waitpid(e->pid, NULL, WNOHANG) != 0, 15000) && port_open(ads_port);
    if (!up) stop(&e->pid);
    return up;
}

static bool ads_emu_start(ads_emu *e, const char *max_notes) { return ads_emu_start_with(e, max_notes, NULL); }
static bool fins_emu_start(ads_emu *e, const char *max_conns); /* the Omron emulator, with test_fins */
static bool cip_emu_start(ads_emu *e);                         /* the Logix emulator, with test_cip */
static bool cip_tag_is(ads_emu *e, const char *name, const char *value_json);

static void ads_file(ads_emu *e, const char *name, const char *text) {
    char tmp[340], path[340];
    snprintf(tmp, sizeof tmp, "%s/%s.tmp", e->dir, name);
    snprintf(path, sizeof path, "%s/%s", e->dir, name);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fputs(text, f);
    fclose(f);
    rename(tmp, path);
}

static cJSON *ads_json(ads_emu *e, const char *name) {
    char path[340];
    snprintf(path, sizeof path, "%s/%s", e->dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    gw_sb sb = {0};
    char b[4096];
    size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0) gw_sb_addn(&sb, b, n);
    fclose(f);
    char *s = gw_sb_take(&sb);
    cJSON *j = s ? cJSON_Parse(s) : NULL;
    free(s);
    return j;
}

/* Whether the bytes of a symbol start with hex */
static bool ads_mem_is(ads_emu *e, const char *symbol, const char *hex) {
    cJSON *m = ads_json(e, "mem.json");
    bool ok = gw_starts_with(gw_json_str(m, symbol, ""), hex);
    cJSON_Delete(m);
    return ok;
}

static double ads_stat(ads_emu *e, const char *name) {
    cJSON *m = ads_json(e, "stats.json");
    double d = gw_json_num(m, name, -1);
    cJSON_Delete(m);
    return d;
}

static void test_ads(void) {
    if (access("/usr/bin/python3", X_OK)) {
        fprintf(stderr, "SKIP test_ads: no /usr/bin/python3\n");
        return;
    }
    ads_emu e = {0};
    snprintf(e.dir, sizeof e.dir, "%s/ads", workdir);
    mkdir(e.dir, 0755);
    /* 4 notification handles: the symbol version and 3 routes; the others are polled */
    bool listening = ads_emu_start(&e, "4");
    CHECKM(listening, "ads emulator listens on %d", ads_port);
    if (!listening) return;
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"tags\":[{\"name\":\"ADS/Counter\",\"datatype\":\"int32\"},{\"name\":\"ADS/Temp\",\"datatype\":\"double\"},"
        "{\"name\":\"ADS/Flag\",\"datatype\":\"bool\"},{\"name\":\"ADS/Name\",\"datatype\":\"string\"},"
        "{\"name\":\"ADS/Motor\",\"datatype\":\"json\"},{\"name\":\"ADS/Level\",\"datatype\":\"int16\"},"
        "{\"name\":\"ADS/Speed\",\"datatype\":\"double\"},{\"name\":\"ADS/Big\",\"datatype\":\"int32\"}],"
        "\"connectors\":[{\"id\":\"plc\",\"kind\":\"ads\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
        "\"ams_net_id\":\"127.0.0.1.1.1\",\"timeout_ms\":1000,\"poll_interval_ms\":100,\"state_check_ms\":300,"
        "\"route\":{\"username\":\"Administrator\",\"password\":\"1\",\"port\":%d},"
        "\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}}],"
        "\"routes\":[{\"id\":\"counter\",\"source\":\"plc:MAIN.counter\",\"target\":\"tag:ADS/Counter\",\"source_loss\":\"bad\"},"
        "{\"id\":\"temp\",\"source\":\"plc:MAIN.temp\",\"target\":\"tag:ADS/Temp\"},"
        "{\"id\":\"flag\",\"source\":\"plc:MAIN.flag\",\"target\":\"tag:ADS/Flag\"},"
        "{\"id\":\"name\",\"source\":\"plc:MAIN.name\",\"target\":\"tag:ADS/Name\"},"
        "{\"id\":\"motor\",\"source\":\"plc:GVL.motor\",\"target\":\"tag:ADS/Motor\"},"
        "{\"id\":\"level\",\"source\":\"plc:GVL.levels[2]\",\"target\":\"tag:ADS/Level\"},"
        "{\"id\":\"speed\",\"source\":\"plc:GVL.motor.speed\",\"target\":\"tag:ADS/Speed\"},"
        "{\"id\":\"big\",\"source\":\"tag:ADS/Big\",\"target\":\"plc:MAIN.counter\"}]}}",
        HUB_AUTH, ads_port, ads_udp_port);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 10000), "ads connector connects");
    cJSON *stats = ads_json(&e, "stats.json");
    CHECKM(cJSON_GetArraySize(cJSON_GetObjectItem(stats, "routes")) == 1, "the route was added over UDP");
    cJSON_Delete(stats);
    CHECKM(WAIT_FOR(tag_num("ADS/Counter") == 42, 4000), "DINT symbol -> tag (%g)", tag_num("ADS/Counter"));
    CHECKM(WAIT_FOR(tag_num("ADS/Temp") == 21.5, 2000), "REAL symbol -> tag");
    CHECKM(WAIT_FOR(tag_value_json("ADS/Flag", "true"), 2000), "BOOL symbol -> tag");
    CHECKM(WAIT_FOR(tag_value_json("ADS/Name", "\"Line 1\""), 2000), "STRING symbol -> tag");
    CHECKM(WAIT_FOR(tag_value_json("ADS/Motor", "{\"speed\":12.5,\"running\":true,\"count\":7,\"name\":\"M1\"}"), 2000),
           "a structure -> JSON tag");
    CHECKM(WAIT_FOR(tag_num("ADS/Level") == 8, 2000), "an array element (lower bound 1)");
    CHECKM(WAIT_FOR(tag_num("ADS/Speed") == 12.5, 2000), "a structure member");
    CHECKM(ads_stat(&e, "addnote") >= 3 && ads_stat(&e, "notifications") >= 3, "routes use device notifications");
    CHECKM(WAIT_FOR(ads_stat(&e, "sum_read") >= 1, 2000), "routes beyond the notification limit are polled with sum reads");
    double samples = ads_stat(&e, "samples");
    ads_file(&e, "poke", "MAIN.counter 4d000000\nMAIN.temp 0000f041\n"); /* 77, 30.0 */
    CHECKM(WAIT_FOR(tag_num("ADS/Counter") == 77, 3000), "a PLC change arrives as a notification");
    CHECKM(WAIT_FOR(tag_num("ADS/Temp") == 30, 3000), "... or by polling (%g)", tag_num("ADS/Temp"));
    CHECKM(WAIT_FOR(ads_stat(&e, "samples") > samples, 2000), "the PLC sent a notification");

    cJSON *res = NULL;
    long st = api("POST", "/connectors/plc/read",
                  "{\"addresses\":[\"MAIN.counter\",\"MAIN.wname\",\"MAIN.big\",\"MAIN.t\",\"MAIN.stamp\",\"MAIN.mode\","
                  "\"GVL.levels\",\"GVL.grid\",\"GVL.grid[1,2]\",\"GVL.motors[2].count\",\"MAIN.nope\",\"GVL.levels[4]\","
                  "\"ig=0x4020,io=0:DINT\"]}",
                  &res);
    CHECKM(st == 200, "batched read (%ld)", st);
    CHECKM(read_item_is(res, 0, "good", "77") && read_item_is(res, 1, "good", "\"Grüße\"") &&
               read_item_is(res, 2, "good", "-5000000000") && read_item_is(res, 3, "good", "1500") &&
               read_item_is(res, 4, "good", "\"2024-02-29T13:45:30.000Z\"") && read_item_is(res, 5, "good", "2"),
           "WSTRING, LINT, TIME (ms), DT, enum");
    CHECKM(read_item_is(res, 6, "good", "[7,8,9]") && read_item_is(res, 7, "good", "[[0,1,2],[10,11,12]]") &&
               read_item_is(res, 8, "good", "12") && read_item_is(res, 9, "good", "2"),
           "arrays as JSON, elements, an element's member");
    CHECKM(read_item_is(res, 10, "bad", NULL) && read_item_is(res, 11, "bad", NULL), "unknown symbol, out of bounds -> bad");
    CHECKM(refusal_is_quarantined("plc", "MAIN.nosuch"), "a refused address is quarantined");
    CHECKM(read_item_is(res, 12, "good", "77"), "a raw index group/offset");
    cJSON_Delete(res);
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"MAIN..x\"]}", NULL);
    CHECKM(st == 422, "a malformed symbol is refused (%ld)", st);
    CHECKM(connector_state_is("plc", "running"), "bad items do not drop the connection");

    st = api("POST", "/connectors/plc/write", "{\"address\":\"GVL.setpoint\",\"value\":12.5}", NULL);
    CHECKM(st == 200 && WAIT_FOR(ads_mem_is(&e, "GVL.setpoint", "0000000000002940"), 2000), "API write LREAL (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"MAIN.name\",\"value\":\"abc\"}", NULL);
    CHECKM(st == 200 && WAIT_FOR(ads_mem_is(&e, "MAIN.name", "61626300"), 2000), "API write STRING (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"GVL.motor.count\",\"value\":-3}", NULL);
    CHECKM(st == 200 && WAIT_FOR(tag_value_json("ADS/Motor", "{\"speed\":12.5,\"running\":true,\"count\":-3,\"name\":\"M1\"}"), 3000),
           "API write a member; the structure tag follows (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"MAIN.mode\",\"value\":70000}", NULL);
    CHECKM(st == 422, "out-of-range value refused (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"MAIN.nope\",\"value\":1}", NULL);
    CHECKM(st == 422, "write to an unknown symbol refused (%ld)", st);
    put_value("ADS/Big", "123456");
    CHECKM(WAIT_FOR(ads_mem_is(&e, "MAIN.counter", "40e20100"), 3000), "tag write -> DINT symbol");

    CHECKM(browse_has("/connectors/plc/browse", "\"GVL\"") && browse_has("/connectors/plc/browse", "\"MAIN\""),
           "browse lists the namespaces");
    CHECKM(browse_has("/connectors/plc/browse?node=MAIN", "\"MAIN.temp\"") &&
               browse_has("/connectors/plc/browse?node=MAIN", "the temperature in degC"),
           "browse lists a namespace's symbols with their comments");
    CHECKM(browse_has("/connectors/plc/browse?node=GVL.motor", "\"GVL.motor.speed\""), "browse lists a structure's members");
    CHECKM(browse_has("/connectors/plc/browse?node=GVL.grid", "\"GVL.grid[1,2]\""), "browse lists array elements");
    CHECKM(browse_has("/connectors/plc/browse?node=GVL.motors%5B2%5D", "\"GVL.motors[2].name\""),
           "browse lists an element's members");
    CHECKM(browse_has("/connectors/plc/browse?node=MAIN&filter=TEMP", "MAIN.temp") &&
               !browse_has("/connectors/plc/browse?node=MAIN&filter=TEMP", "MAIN.counter"),
           "browse filters");
    st = api("GET", "/connectors/plc/browse?node=MAIN&offset=1&limit=2", NULL, &res);
    CHECKM(st == 200 && cJSON_GetArraySize(cJSON_GetObjectItem(res, "items")) == 2 && gw_json_num(res, "total", 0) == 9 &&
               gw_json_num(res, "next_offset", 0) == 3,
           "browse pages (%ld)", st);
    cJSON_Delete(res);
    st = api("GET", "/connectors/plc/node?address=MAIN.temp", NULL, &res);
    CHECKM(st == 200 && !strcmp(gw_json_str(res, "datatype", ""), "float") && !strcmp(gw_json_str(res, "type", ""), "REAL") &&
               !strcmp(gw_json_str(cJSON_GetObjectItem(res, "plc"), "state", ""), "run"),
           "describe a symbol (%ld)", st);
    cJSON_Delete(res);

    /* ads-to-opcua: declared symbols as bridge tags, on notifications */
    st = api("POST", "/bridges",
             "{\"id\":\"sym\",\"type\":\"ads-to-opcua\",\"source\":{\"connector\":\"plc\",\"cycle_time_ms\":50,"
             "\"points\":[{\"name\":\"Temp\",\"address\":\"MAIN.temp\",\"unit\":\"degC\"},"
             "{\"name\":\"Count\",\"address\":\"GVL.motor.count\",\"scale\":2},"
             "{\"name\":\"Run\",\"address\":\"GVL.motor.running\",\"datatype\":\"bool\"},"
             "{\"name\":\"Setpoint\",\"address\":\"GVL.setpoint\",\"writable\":true}]}}",
             NULL);
    CHECKM(st == 201 || st == 200, "ads-to-opcua bridge created (%ld)", st);
    CHECKM(WAIT_FOR(tag_num("ADS/plc/Temp") == 30 && tag_field_is("ADS/plc/Temp", "datatype", "double"), 4000),
           "bridge: REAL symbol -> double tag (%g)", tag_num("ADS/plc/Temp"));
    CHECKM(WAIT_FOR(tag_num("ADS/plc/Count") == -6, 2000), "bridge: scaled member");
    CHECKM(WAIT_FOR(tag_value_json("ADS/plc/Run", "true") && tag_field_is("ADS/plc/Run", "datatype", "bool"), 2000),
           "bridge: BOOL member with datatype bool");
    st = api("PUT", "/tags/ADS%2Fplc%2FSetpoint/value", "{\"value\":7.5}", NULL);
    CHECKM((st == 200 || st == 202 || st == 204) && WAIT_FOR(ads_mem_is(&e, "GVL.setpoint", "0000000000001e40"), 3000),
           "bridge: tag write -> symbol (%ld)", st);
    CHECKM(WAIT_FOR(tag_num("ADS/plc/Setpoint") == 7.5, 3000), "bridge: the written value comes back");
    st = api("POST", "/bridges",
             "{\"id\":\"sym2\",\"type\":\"ads-to-opcua\",\"source\":{\"connector\":\"plc\","
             "\"points\":[{\"name\":\"X\",\"address\":\"MAIN.name\",\"datatype\":\"string\",\"scale\":2}]}}",
             NULL);
    CHECKM(st == 422, "bridge: scaled string refused (%ld)", st);

    /* expand: structures and arrays as one typed variable per member */
    st = api("POST", "/bridges",
             "{\"id\":\"symx\",\"type\":\"ads-to-opcua\",\"source\":{\"connector\":\"plc\",\"cycle_time_ms\":50,"
             "\"points\":[{\"name\":\"M\",\"address\":\"gvl.motor\",\"expand\":true,\"writable\":true},"
             "{\"name\":\"Grid\",\"address\":\"GVL.grid\",\"expand\":true},"
             "{\"name\":\"Motors\",\"address\":\"GVL.motors\",\"expand\":true}]}}",
             NULL);
    CHECKM(st == 201 || st == 200, "expand bridge created (%ld)", st);
    CHECKM(WAIT_FOR(tag_field_is("ADS/plc/M/running", "datatype", "bool") && tag_value_json("ADS/plc/M/running", "true") &&
                        tag_field_is("ADS/plc/M/name", "datatype", "string") && tag_field_is("ADS/plc/M/speed", "datatype", "float"),
                    5000),
           "expand: struct members as typed variables");
    CHECKM(WAIT_FOR(tag_num("ADS/plc/Grid/1/2") == 12 && tag_num("ADS/plc/Grid/0/1") == 1, 3000),
           "expand: two-dimensional array elements (%g)", tag_num("ADS/plc/Grid/1/2"));
    CHECKM(WAIT_FOR(tag_num("ADS/plc/Motors/2/speed") == 2.5 && tag_value_json("ADS/plc/Motors/2/running", "true"), 3000),
           "expand: array of structures (%g)", tag_num("ADS/plc/Motors/2/speed"));
    st = api("PUT", "/tags/ADS%2Fplc%2FM%2Fspeed/value", "{\"value\":33.5}", NULL);
    CHECKM((st == 200 || st == 202 || st == 204) && WAIT_FOR(tag_num("ADS/plc/M/speed") == 33.5, 3000),
           "expand: a member written from OPC UA comes back from the PLC (%ld)", st);
    ads_file(&e, "poke", "GVL.grid 000000000000803f00000040000020410000304100004040\n"); /* [1,2] = 12 -> 3 */
    CHECKM(WAIT_FOR(tag_num("ADS/plc/Grid/1/2") == 3, 3000), "expand: a member follows the PLC (%g)", tag_num("ADS/plc/Grid/1/2"));
    st = api("POST", "/bridges",
             "{\"id\":\"symy\",\"type\":\"ads-to-opcua\",\"source\":{\"connector\":\"plc\","
             "\"points\":[{\"name\":\"X\",\"address\":\"GVL.motor\",\"expand\":true,\"scale\":2}]}}",
             NULL);
    CHECKM(st == 422, "expand with scale refused (%ld)", st);

    /* The whole chain: PLC -> OPC UA node (read by a client) -> opcua-to-mqtt -> MQTT */
    UA_Client *ua = ua_connect();
    CHECKM(ua != NULL, "OPC UA client connects");
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        double d = 0;
        CHECKM(ua_read_double(ua, ns, "ADS/plc/Temp", &d) && d == 30, "OPC UA client reads the ADS point (%g)", d);
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    if (have_broker) {
        char *mq = gw_printf("{\"id\":\"adsmq\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%d\","
                             "\"reconnect\":{\"initial_ms\":200}}}",
                             mq_port);
        st = api("POST", "/connectors", mq, NULL);
        free(mq);
        CHECKM(st == 201 || st == 200, "mqtt connector created (%ld)", st);
        const char *subs[] = {"plant/#", NULL};
        peer *p = peer_new("e2e-adsmq", NULL, subs);
        int64_t t = now_ms();
        st = api("POST", "/bridges",
                 "{\"id\":\"adsup\",\"type\":\"opcua-to-mqtt\",\"source\":{\"connector\":\"local\","
                 "\"roots\":[\"nsu=urn:opcua-server:hub;s=folder:ADS\"]},\"target\":{\"connector\":\"adsmq\",\"prefix\":\"plant\"}}",
                 NULL);
        CHECKM(st == 201 || st == 200, "opcua-to-mqtt bridge created (%ld)", st);
        CHECKM(wait_msg(p, "plant/ADS/plc/Temp", t, json_field_num, "value=30", 5000, NULL),
               "ADS bridge point on MQTT with its value");
        CHECKM(wait_msg(p, "plant/ADS/Counter", t, json_field_num, "value=123456", 3000, NULL),
               "ADS route tag on MQTT with its value");
        CHECKM(wait_msg(p, "plant/ADS/plc/Temp/$meta", 0, payload_has, "degC", 3000, NULL), "$meta carries the unit");
        t = now_ms();
        ads_file(&e, "poke", "MAIN.counter 0f000000\n"); /* 15 */
        CHECKM(wait_msg(p, "plant/ADS/Counter", t, json_field_num, "value=15", 3000, NULL),
               "a PLC change is published on MQTT");
        t = now_ms();
        ads_file(&e, "state", "6");
        CHECKM(wait_msg(p, "plant/ADS/Counter", t, payload_has, "\"uncertain\"", 4000, NULL),
               "PLC STOP: the quality change is published on MQTT");
        ads_file(&e, "state", "5");
        CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 3000), "PLC RUN again");
        api("DELETE", "/bridges/adsup", NULL, NULL);
        api("DELETE", "/connectors/adsmq", NULL, NULL);
        peer_free(p);
    }

    /* PLC states */
    ads_file(&e, "state", "6");
    CHECKM(WAIT_FOR(connector_state_is("plc", "degraded"), 3000), "STOP -> connector degraded");
    CHECKM(WAIT_FOR(tag_field_is("ADS/Counter", "quality", "uncertain") && tag_field_is("ADS/Temp", "quality", "uncertain"), 3000),
           "STOP -> notified and polled values uncertain");
    ads_file(&e, "state", "5");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 3000), "RUN -> connector running");
    CHECKM(WAIT_FOR(tag_field_is("ADS/Counter", "quality", "good") && tag_field_is("ADS/Temp", "quality", "good"), 3000),
           "RUN -> values good again");

    /* An online change: the symbols are loaded again and the routes come back */
    double conns = ads_stat(&e, "connections");
    ads_file(&e, "symver", "1");
    CHECKM(WAIT_FOR(ads_stat(&e, "connections") > conns, 4000), "an online change reconnects");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 4000), "... and the connector runs again");
    ads_file(&e, "poke", "MAIN.counter 2a000000\n"); /* 42 */
    CHECKM(WAIT_FOR(tag_num("ADS/Counter") == 42, 3000), "routes work after the online change");
    ads_file(&e, "poke", "GVL.motors 000090400000000001000000000000000000000000000000000000000000000000000000000020400100000002000000\n"); /* [1].speed 1.5 -> 4.5 */
    CHECKM(WAIT_FOR(tag_field_is("ADS/plc/Motors/1/speed", "quality", "good") && tag_num("ADS/plc/Motors/1/speed") == 4.5, 4000),
           "expanded members are browsed again and follow the PLC after the online change (%g)",
           tag_num("ADS/plc/Motors/1/speed"));
    api("DELETE", "/bridges/symx", NULL, NULL);
    api("DELETE", "/bridges/sym", NULL, NULL);

    stop(&e.pid);
    CHECKM(WAIT_FOR(connector_state_is("plc", "reconnecting"), 4000), "PLC gone -> connector reconnects");
    CHECKM(WAIT_FOR(tag_field_is("ADS/Temp", "quality", "uncertain"), 3000), "source lost -> last value uncertain");
    CHECKM(WAIT_FOR(tag_field_is("ADS/Counter", "quality", "bad"), 3000), "source_loss bad -> bad");
    st = api("POST", "/connectors/plc/write", "{\"address\":\"MAIN.counter\",\"value\":1}", NULL);
    CHECKM(st == 503, "writes while reconnecting fail with 503 (%ld)", st);
    CHECKM(ads_emu_start(&e, "4"), "emulator restarts");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 10000), "connector reconnects (route added again)");
    CHECKM(WAIT_FOR(tag_num("ADS/Temp") == 21.5 && tag_field_is("ADS/Temp", "quality", "good"), 4000),
           "values resume (%g)", tag_num("ADS/Temp"));
    CHECKM(WAIT_FOR(tag_field_is("ADS/Counter", "quality", "good"), 3000), "a notified value is good again");

    /* The connection breaks while the connector is still starting (its reader thread sees
     * it before the start returns): the connector must reconnect, not run on a dead link. */
    stop(&e.pid);
    CHECKM(WAIT_FOR(connector_state_is("plc", "reconnecting"), 4000), "PLC gone again");
    CHECKM(ads_emu_start_with(&e, "4", "--break-at-start"), "emulator restarts, breaking the first connection at start");
    CHECKM(WAIT_FOR(ads_stat(&e, "connections") >= 2 && connector_state_is("plc", "running"), 10000),
           "a connection that breaks during the start is reconnected (%g connections)", ads_stat(&e, "connections"));
    ads_file(&e, "poke", "MAIN.counter 07000000\n"); /* 7 */
    CHECKM(WAIT_FOR(tag_num("ADS/Counter") == 7 && tag_field_is("ADS/Counter", "quality", "good"), 4000),
           "... and values flow on the new connection (%g)", tag_num("ADS/Counter"));
    stop(&server_pid);
out:
    stop(&e.pid);
}

static void test_source_loss(void) {
    char *c = cfg("\"demo\":{\"methods\":false,\"events\":false},\"hub\":{" HUB_AUTH
                  "\"connectors\":[{\"id\":\"mq\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\",\"reconnect\":{\"initial_ms\":200,\"max_ms\":500}}}],"
                  "\"routes\":[{\"id\":\"a\",\"source\":\"mq:sl/a\",\"target\":\"tag:SL/A\"},"
                  "{\"id\":\"b\",\"source\":\"mq:sl/b\",\"target\":\"tag:SL/B\",\"deadband\":{\"absolute\":5}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    CHECKM(WAIT_FOR(connector_state_is("mq", "running"), 5000), "mqtt connector connects");
    peer *p = peer_new("e2e-sl", NULL, NULL);
    pubs(p, "sl/a", "1.5");
    pubs(p, "sl/b", "10");
    CHECKM(WAIT_FOR(tag_num("SL/A") == 1.5 && tag_num("SL/B") == 10, 4000), "values arrive");
    CHECKM(tag_field_is("SL/A", "quality", "good"), "good while connected");
    peer_free(p);
    stop(&broker_pid);
    CHECKM(WAIT_FOR(connector_state_is("mq", "reconnecting"), 4000), "broker gone -> reconnecting");
    CHECKM(WAIT_FOR(tag_field_is("SL/A", "quality", "uncertain") && tag_field_is("SL/B", "quality", "uncertain"), 3000),
           "subscribed tags -> uncertain");
    CHECKM(tag_field_is("SL/A", "status_detail", "UncertainLastUsableValue") && tag_num("SL/A") == 1.5,
           "UncertainLastUsableValue with the last value");
    CHECKM(start_broker(), "broker restarts");
    CHECKM(WAIT_FOR(connector_state_is("mq", "running"), 6000), "connector reconnects");
    p = peer_new("e2e-sl2", NULL, NULL);
    pubs(p, "sl/a", "1.5");
    pubs(p, "sl/b", "10");
    CHECKM(WAIT_FOR(tag_field_is("SL/A", "quality", "good"), 4000), "a fresh value is good again");
    CHECKM(WAIT_FOR(tag_field_is("SL/B", "quality", "good"), 4000), "... also inside the deadband");
    peer_free(p);
    stop(&server_pid);
}

static void test_opcua_to_mqtt(void) {
    char *c = cfg("\"demo\":{\"methods\":true,\"events\":true},\"hub\":{" HUB_AUTH
                  "\"tags\":[{\"name\":\"Line1/Speed\",\"datatype\":\"double\",\"unit\":\"m/s\"},{\"name\":\"Line1/Count\",\"datatype\":\"int32\",\"access\":\"read\"}],"
                  "\"connectors\":[{\"id\":\"mq\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\",\"reconnect\":{\"initial_ms\":200}}}],"
                  "\"bridges\":[{\"id\":\"uaq\",\"type\":\"opcua-to-mqtt\","
                  "\"source\":{\"connector\":\"local\",\"roots\":[\"nsu=urn:opcua-server:hub;s=folder:\",\"nsu=urn:opcua-server:demo;s=Demo\"]},"
                  "\"target\":{\"connector\":\"mq\",\"prefix\":\"plant\"},"
                  "\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"Hub/Line1/Speed\"]},\"methods\":{\"allow\":[\"Demo/Add\"]},"
                  "\"events\":{\"notifiers\":[\"i=2253\"]},\"rescan_interval_s\":3,\"remove_grace_s\":1}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    const char *subs[] = {"plant/#", "reply/#", NULL};
    peer *p = peer_new("e2e-uaq", NULL, subs);
    CHECKM(wait_msg(p, "plant/$status", 0, payload_is, "online", 4000, NULL), "$status online (retained)");
    CHECKM(wait_msg(p, "plant/Hub/Line1/Speed/$meta", 0, payload_has, "m/s", 2000, NULL), "$meta with the unit");
    int64_t t = now_ms();
    put_value("Line1/Speed", "3.25");
    CHECKM(wait_msg(p, "plant/Hub/Line1/Speed", t, json_field_num, "value=3.25", 3000, NULL), "data change published");
    t = now_ms();
    pubs(p, "plant/Hub/Line1/Speed/set", "7.5");
    CHECKM(wait_msg(p, "plant/Hub/Line1/Speed/set/result", t, payload_has, "\"ok\":true", 3000, NULL), "/set -> result ok");
    CHECKM(WAIT_FOR(tag_num("Line1/Speed") == 7.5, 1000), "/set wrote the node");
    t = now_ms();
    pubs(p, "plant/Hub/Line1/Count/set", "5");
    CHECKM(!wait_msg(p, "plant/Hub/Line1/Count/set/result", t, NULL, NULL, 800, NULL), "not allow-listed: no write");
    t = now_ms();
    pubs(p, "plant/Demo/Add/$call", "{\"id\":7,\"args\":[2,3.5]}");
    CHECKM(wait_msg(p, "plant/Demo/Add/$call/result", t, payload_has, "\"sum\":5.5", 3000, NULL), "$call -> result");
    mosquitto_property *props = NULL;
    mosquitto_property_add_string(&props, MQTT_PROP_RESPONSE_TOPIC, "reply/x");
    mosquitto_property_add_binary(&props, MQTT_PROP_CORRELATION_DATA, "c1", 2);
    const char *req = "{\"id\":8,\"args\":{\"a\":1,\"b\":1}}";
    mosquitto_publish_v5(p->m, NULL, "plant/Demo/Add/$call", (int)strlen(req), req, 1, false, props);
    mosquitto_property_free_all(&props);
    msg m = {0};
    CHECKM(wait_msg(p, "reply/x", t, payload_has, "\"sum\":2", 3000, &m) && gw_str_eq(m.corr, "c1"),
           "MQTT 5 response topic and correlation data");
    msg_clear(&m);
    pubs(p, "plant/Demo/Echo/$call", "{\"id\":9,\"args\":[\"x\"]}");
    CHECKM(wait_msg(p, "plant/Demo/Echo/$call/result", t, payload_has, "BadNotSupported", 3000, NULL), "method not allowed");
    pubs(p, "plant/Demo/Add/$call", "not json");
    CHECKM(wait_msg(p, "plant/Demo/Add/$call/result", t, payload_has, "BadDecodingError", 3000, NULL), "bad request");
    CHECKM(wait_msg(p, "plant/Server/$events", t, payload_has, "SourceName", 7000, NULL), "events forwarded");
    t = now_ms();
    api("POST", "/tags", "{\"name\":\"Line2/Temp\",\"datatype\":\"double\"}", NULL);
    CHECKM(wait_msg(p, "plant/Hub/Line2/Temp", t, NULL, NULL, 2500, NULL), "new tag published without waiting for the interval");
    api("DELETE", "/tags/Line2%2FTemp", NULL, NULL);
    CHECKM(wait_msg(p, "plant/Hub/Line2/Temp", t, payload_has, "\"bad\"", 3000, NULL), "deleted tag -> bad");
    CHECKM(wait_msg(p, "plant/Hub/Line2/Temp", t, payload_is, "", 5000, NULL), "retained value cleared after the grace");
    t = now_ms();
    api("PUT", "/connectors/mq", "{\"enabled\":false}", NULL);
    stop(&server_pid);
    peer_free(p);
    (void)t;
}

/* ---- websocket both directions */

typedef struct {
    wsc *w;
    int64_t t;
} cmdctx;

/* The WebSocket peer answers one command request. */
static void *answer(void *arg) {
    cmdctx *x = arg;
    cJSON *r = ws_wait(x->w, "cmd/start", x->t, NULL, NULL, 3000);
    if (r) {
        char *id = gw_json_print(cJSON_GetObjectItem(r, "id"));
        char *reply = gw_printf("{\"topic\":\"cmd/start/reply\",\"id\":%s,\"status\":\"Good\",\"outputs\":{\"ok\":true}}", id);
        ws_send(x->w, reply);
        free(reply);
        free(id);
    }
    cJSON_Delete(r);
    return NULL;
}

static void test_websocket(void) {
    char *c = cfg("\"demo\":{\"methods\":true,\"events\":false},\"hub\":{" HUB_AUTH
                  "\"tags\":[{\"name\":\"Line1/Speed\",\"datatype\":\"double\"}],"
                  "\"connectors\":[{\"id\":\"wsin\",\"kind\":\"websocket\",\"config\":{\"mode\":\"server\",\"inbound_token\":\"" WS_TOKEN "\"}},"
                  "{\"id\":\"wsout\",\"kind\":\"websocket\",\"config\":{\"mode\":\"server\",\"inbound_token\":\"" WS_TOKEN "\"}}],"
                  "\"bridges\":[{\"id\":\"win\",\"type\":\"websocket-to-opcua\",\"source\":{\"connector\":\"wsin\",\"topics\":[\"plant/#\"]},"
                  "\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"plant/*\"]},"
                  "\"commands\":[{\"name\":\"Line1/Start\",\"request_topic\":\"cmd/start\",\"response_topic\":\"cmd/start/reply\",\"timeout_ms\":800,"
                  "\"inputs\":[{\"name\":\"speed\",\"datatype\":\"double\"}],\"outputs\":[{\"name\":\"ok\",\"datatype\":\"bool\"}]}]}},"
                  "{\"id\":\"wout\",\"type\":\"opcua-to-websocket\",\"source\":{\"connector\":\"local\",\"roots\":[\"nsu=urn:opcua-server:hub;s=folder:\",\"nsu=urn:opcua-server:demo;s=Demo\"]},"
                  "\"target\":{\"connector\":\"wsout\",\"prefix\":\"ws\"},\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"Hub/Line1/*\"]},"
                  "\"methods\":{\"allow\":[\"Demo/Add\"]}}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    wsc *bad = ws_open("/api/v1/connectors/wsin/ws?token=wrong-token-0123456789");
    CHECKM(bad == NULL, "wrong token refused");
    if (bad) ws_close(bad);
    wsc *in = ws_open("/api/v1/connectors/wsin/ws?token=" WS_TOKEN);
    CHECKM(in != NULL, "inbound peer connects");
    if (in) {
        ws_send(in, "{\"topic\":\"plant/line1/temp\",\"value\":21.5}");
        ws_send(in, "{\"topic\":\"plant/line1/state\",\"value\":\"run\",\"quality\":\"uncertain\"}");
        ws_send(in, "{\"topic\":\"other/x\",\"value\":1}");
        CHECKM(WAIT_FOR(tag_num("WebSocket/plant/line1/temp") == 21.5, 3000), "message -> tag");
        CHECKM(WAIT_FOR(tag_field_is("WebSocket/plant/line1/state", "quality", "uncertain"), 2000), "envelope quality");
        CHECKM(!tag_exists("WebSocket/other/x"), "topic filter");
        UA_Client *ua = ua_connect();
        if (ua) {
            UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
            int64_t t = now_ms();
            ua_write_double(ua, ns, "WebSocket/plant/line1/temp", 30.25);
            cJSON *w = ws_wait(in, "plant/line1/temp", t, "value", "30.25", 3000);
            CHECKM(w != NULL, "OPC UA write -> write-back message (no topic_suffix)");
            if (!w) {
                char *all = gw_json_print(in->msgs);
                fprintf(stderr, "    received: %.600s\n", all);
                free(all);
            }
            cJSON_Delete(w);
            /* the peer answers the command */
            pthread_t th;
            cmdctx cc = {in, now_ms()};
            pthread_create(&th, NULL, answer, &cc);
            bool ok = false;
            UA_StatusCode st = ua_call1(ua, ns, "WebSocket/Line1", "WebSocket/Line1/Start", 3, &ok);
            pthread_join(th, NULL);
            CHECKM(st == UA_STATUSCODE_GOOD && ok, "command over WebSocket (%s)", UA_StatusCode_name(st));
            UA_Client_disconnect(ua);
            UA_Client_delete(ua);
        }
        ws_close(in);
    }
    wsc *out = ws_open("/api/v1/connectors/wsout/ws?token=" WS_TOKEN);
    CHECKM(out != NULL, "outbound peer connects");
    if (out) {
        sleep_ms(200);
        int64_t t = now_ms();
        put_value("Line1/Speed", "1.25");
        cJSON *d = ws_wait(out, "ws/Hub/Line1/Speed", t, "value", "1.25", 3000);
        CHECKM(d && gw_str_eq(gw_json_str(d, "quality", NULL), "good"), "tag change -> WebSocket message");
        cJSON_Delete(d);
        t = now_ms();
        ws_send(out, "{\"topic\":\"ws/Hub/Line1/Speed/set\",\"value\":9.0}");
        d = ws_wait(out, "ws/Hub/Line1/Speed/set/result", t, NULL, NULL, 3000);
        CHECKM(d && cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(d, "value"), "ok")), "set -> result");
        cJSON_Delete(d);
        CHECKM(WAIT_FOR(tag_num("Line1/Speed") == 9.0, 1000), "set wrote the node");
        t = now_ms();
        ws_send(out, "{\"topic\":\"ws/Demo/Add/$call\",\"id\":5,\"args\":{\"a\":2,\"b\":3.5}}");
        d = ws_wait(out, "ws/Demo/Add/$call/result", t, NULL, NULL, 3000);
        const cJSON *res = cJSON_GetObjectItem(d, "value");
        CHECKM(gw_json_num(res, "id", 0) == 5 && gw_str_eq(gw_json_str(res, "status", NULL), "Good") &&
                   gw_json_num(cJSON_GetObjectItem(res, "outputs"), "sum", 0) == 5.5,
               "$call over WebSocket -> result");
        cJSON_Delete(d);
        ws_close(out);
    }
    stop(&server_pid);
}

/* ---- sparkplug-to-opcua */

static void test_sparkplug_to_opcua(void) {
    char *c = cfg("\"demo\":{\"methods\":false,\"events\":false},\"hub\":{" HUB_AUTH
                  "\"connectors\":[{\"id\":\"sph\",\"kind\":\"sparkplug\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\",\"role\":\"host\",\"host_id\":\"H1\",\"groups\":[\"G1\"]}}],"
                  "\"bridges\":[{\"id\":\"spin\",\"type\":\"sparkplug-to-opcua\",\"source\":{\"connector\":\"sph\",\"exclude\":[\"*/Secret\"]},"
                  "\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"G1/N1/D1/Temp\"]},\"remove_grace_s\":1}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    const char *subs[] = {"spBv1.0/G1/#", NULL};
    peer *p = peer_new("e2e-spin", NULL, subs);
    cJSON *v3 = cJSON_CreateNumber(3), *vf = cJSON_CreateFalse(), *v10 = cJSON_CreateNumber(10), *v1 = cJSON_CreateNumber(1);
    gw_sp_out nb[] = {{.name = "bdSeq", .datatype = GW_SP_INT64, .value = v3},
                      {.name = GW_SP_REBIRTH, .datatype = GW_SP_BOOLEAN, .value = vf},
                      {.name = "Uptime", .datatype = GW_SP_INT64, .value = v10, .has_alias = true, .alias = 1},
                      {.name = "Secret", .datatype = GW_SP_INT32, .value = v1, .has_alias = true, .alias = 9}};
    sp_publish(p, "spBv1.0/G1/NBIRTH/N1", nb, 4, 0);
    cJSON *temp = gw_json_float(20.5), *props = cJSON_Parse("{\"engUnit\":\"C\",\"engLow\":0.0,\"engHigh\":100.0}");
    cJSON *mode = cJSON_CreateNumber(-3);
    gw_sp_out db[] = {{.name = "Temp", .datatype = GW_SP_DOUBLE, .value = temp, .has_alias = true, .alias = 2, .properties = props},
                      {.name = "Mode", .datatype = GW_SP_INT8, .value = mode, .has_alias = true, .alias = 3},
                      {.name = "Blob", .datatype = GW_SP_FILE, .value = NULL, .has_alias = true, .alias = 4}};
    sp_publish(p, "spBv1.0/G1/DBIRTH/N1/D1", db, 3, 1);
    CHECKM(WAIT_FOR(tag_num("Sparkplug/G1/N1/D1/Temp") == 20.5, 4000), "DBIRTH -> tag");
    cJSON *t = tag("Sparkplug/G1/N1/D1/Temp");
    CHECKM(gw_str_eq(gw_json_str(t, "unit", NULL), "C") && gw_json_num(cJSON_GetObjectItem(t, "eu_range"), "high", 0) == 100 &&
               gw_str_eq(gw_json_str(t, "access", NULL), "readwrite"),
           "unit, EU range and access from the properties");
    cJSON_Delete(t);
    CHECKM(tag_num("Sparkplug/G1/N1/Uptime") == 10, "NBIRTH metric");
    CHECKM(!tag_exists("Sparkplug/G1/N1/Secret") && !tag_exists("Sparkplug/G1/N1/Node Control/Rebirth"), "exclude and control metrics");
    CHECKM(tag_field_is("Sparkplug/G1/N1/D1/Mode", "access", "read"), "not allow-listed -> read-only");
    CHECKM(tag_value_json("Sparkplug/G1/N1/D1/_Online", "true"), "_Online");
    CHECKM(!tag_exists("Sparkplug/G1/N1/D1/Blob"), "File metric skipped");
    cJSON *t2 = gw_json_float(21.25);
    gw_sp_out dd[] = {{.datatype = GW_SP_DOUBLE, .value = t2, .has_alias = true, .alias = 2, .without_type = true}};
    sp_publish(p, "spBv1.0/G1/DDATA/N1/D1", dd, 1, 2);
    CHECKM(WAIT_FOR(tag_num("Sparkplug/G1/N1/D1/Temp") == 21.25, 3000), "DDATA by alias");
    UA_Client *ua = ua_connect();
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        int64_t t0 = now_ms();
        CHECKM(ua_write_double(ua, ns, "Sparkplug/G1/N1/D1/Temp", 42.0) == UA_STATUSCODE_GOOD, "OPC UA write");
        CHECKM(wait_msg(p, "spBv1.0/G1/DCMD/N1/D1", t0, sp_metric_num, "Temp=42", 3000, NULL), "write -> DCMD");
        t0 = now_ms();
        UA_StatusCode st = UA_Client_call(ua, UA_NODEID_STRING(ns, "folder:Sparkplug/G1/N1"),
                                          UA_NODEID_STRING(ns, "method:Sparkplug/G1/N1/Rebirth"), 0, NULL, NULL, NULL);
        CHECKM(st == UA_STATUSCODE_GOOD && wait_msg(p, "spBv1.0/G1/NCMD/N1", t0, sp_has_metric, GW_SP_REBIRTH, 3000, NULL),
               "Rebirth() -> NCMD (%s)", UA_StatusCode_name(st));
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    sp_publish(p, "spBv1.0/G1/DDEATH/N1/D1", NULL, 0, 3);
    CHECKM(WAIT_FOR(tag_field_is("Sparkplug/G1/N1/D1/Temp", "quality", "uncertain"), 3000), "DDEATH -> uncertain");
    CHECKM(tag_value_json("Sparkplug/G1/N1/D1/_Online", "false"), "_Online false");
    cJSON *items[] = {v3, vf, v10, v1, temp, props, mode, t2};
    for (size_t i = 0; i < sizeof items / sizeof *items; i++) cJSON_Delete(items[i]);
    peer_free(p);
    stop(&server_pid);
}

/* ---- opcua-to-sparkplug */

static void test_opcua_to_sparkplug(void) {
    char *c = cfg("\"demo\":{\"methods\":true,\"events\":true},\"hub\":{" HUB_AUTH
                  "\"tags\":[{\"name\":\"Line1/Speed\",\"datatype\":\"double\",\"unit\":\"m/s\",\"eu_range\":{\"low\":0,\"high\":10}},"
                  "{\"name\":\"Line1/Count\",\"datatype\":\"int32\",\"access\":\"read\"},{\"name\":\"Top\",\"datatype\":\"string\"}],"
                  "\"connectors\":[{\"id\":\"spe\",\"kind\":\"sparkplug\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\",\"role\":\"edge\",\"group_id\":\"GE\",\"edge_node_id\":\"E1\"}}],"
                  "\"bridges\":[{\"id\":\"uasp\",\"type\":\"opcua-to-sparkplug\","
                  "\"source\":{\"connector\":\"local\",\"roots\":[\"nsu=urn:opcua-server:hub;s=folder:\",\"nsu=urn:opcua-server:demo;s=Demo\"]},"
                  "\"target\":{\"connector\":\"spe\",\"devices\":{\"per_folder\":1}},"
                  "\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"Hub/Line1/Speed\"]},\"methods\":{\"allow\":[\"Demo/Add\"]},"
                  "\"events\":{\"notifiers\":[\"i=2253\"]},\"batch_ms\":100,\"rescan_interval_s\":3,\"remove_grace_s\":1}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    const char *subs[] = {"spBv1.0/GE/#", NULL};
    peer *p = peer_new("e2e-uasp", NULL, subs);
    nknown = 0;
    int64_t t0 = now_ms();
    cJSON *tr = cJSON_CreateTrue();
    gw_sp_out rb[] = {{.name = GW_SP_REBIRTH, .datatype = GW_SP_BOOLEAN, .value = tr}};
    sp_publish(p, "spBv1.0/GE/NCMD/E1", rb, 1, -1);
    msg nb = {0}, db = {0}, eb = {0};
    gw_sp_payload pl;
    bool got = wait_msg(p, "spBv1.0/GE/NBIRTH/E1", t0, NULL, NULL, 4000, &nb) && sp_decode_msg(&nb, &pl);
    CHECKM(got, "Rebirth -> NBIRTH");
    if (got) {
        sp_learn(&pl);
        const gw_sp_metric *top = sp_metric(&pl, "Hub/Top");
        CHECKM(top && top->datatype == GW_SP_STRING, "variable outside a device folder -> node metric");
        CHECKM(sp_metric(&pl, "Methods/Demo/Add/Execute") && sp_metric(&pl, "Methods/Demo/Add/In/a") &&
                   sp_metric(&pl, "Methods/Demo/Add/Out/sum") && sp_metric(&pl, "Methods/Demo/Add/Status"),
               "method command metrics");
        gw_sp_payload_clear(&pl);
    }
    got = wait_msg(p, "spBv1.0/GE/DBIRTH/E1/Line1", t0, NULL, NULL, 3000, &db) && sp_decode_msg(&db, &pl);
    CHECKM(got, "DBIRTH of device Line1");
    if (got) {
        sp_learn(&pl);
        const gw_sp_metric *sp = sp_metric(&pl, "Speed"), *cn = sp_metric(&pl, "Count");
        CHECKM(sp && sp->datatype == GW_SP_DOUBLE && gw_str_eq(gw_json_str(sp->properties, "engUnit", NULL), "m/s") &&
                   gw_json_num(sp->properties, "engHigh", 0) == 10 && !cJSON_GetObjectItem(sp->properties, "readOnly"),
               "Speed: Double with engUnit/engHigh, writable");
        CHECKM(cn && cn->datatype == GW_SP_INT32 && cJSON_IsTrue(cJSON_GetObjectItem(cn->properties, "readOnly")),
               "Count: Int32, readOnly");
        gw_sp_payload_clear(&pl);
    }
    got = wait_msg(p, "spBv1.0/GE/DBIRTH/E1/Events", t0, sp_has_metric, "Events/Server", 3000, &eb);
    CHECKM(got, "Events device with Events/Server");
    if (got && sp_decode_msg(&eb, &pl)) {
        sp_learn(&pl);
        gw_sp_payload_clear(&pl);
    }
    int64_t t1 = now_ms();
    put_value("Line1/Speed", "1");
    put_value("Line1/Speed", "2");
    put_value("Line1/Speed", "3");
    CHECKM(wait_msg(p, "spBv1.0/GE/DDATA/E1/Line1", t1, sp_metric_num, "Speed=3", 3000, NULL), "DDATA with the latest value");
    CHECKM(count_msgs(p, "spBv1.0/GE/DDATA/E1/Line1", t1) <= 2, "batched (%d DDATA for 3 changes)",
           count_msgs(p, "spBv1.0/GE/DDATA/E1/Line1", t1));
    cJSON *v75 = gw_json_float(7.5), *v5 = cJSON_CreateNumber(5);
    gw_sp_out cmd[] = {{.name = "Speed", .datatype = GW_SP_DOUBLE, .value = v75}};
    sp_publish(p, "spBv1.0/GE/DCMD/E1/Line1", cmd, 1, -1);
    CHECKM(WAIT_FOR(tag_num("Line1/Speed") == 7.5, 2000), "DCMD -> OPC UA write");
    gw_sp_out cmd2[] = {{.name = "Count", .datatype = GW_SP_INT32, .value = v5}};
    sp_publish(p, "spBv1.0/GE/DCMD/E1/Line1", cmd2, 1, -1);
    CHECKM(WAIT_FOR(bridge_num("uasp", "writes_rejected") >= 1, 2000), "DCMD to a read-only metric rejected");
    int64_t t2 = now_ms();
    cJSON *a = gw_json_float(2), *b = gw_json_float(3.5), *id = cJSON_CreateNumber(42);
    gw_sp_out call[] = {{.name = "Methods/Demo/Add/In/a", .datatype = GW_SP_DOUBLE, .value = a},
                        {.name = "Methods/Demo/Add/In/b", .datatype = GW_SP_DOUBLE, .value = b},
                        {.name = "Methods/Demo/Add/CallId", .datatype = GW_SP_INT64, .value = id},
                        {.name = "Methods/Demo/Add/Execute", .datatype = GW_SP_BOOLEAN, .value = tr}};
    sp_publish(p, "spBv1.0/GE/NCMD/E1", call, 4, -1);
    msg r = {0};
    got = wait_msg(p, "spBv1.0/GE/NDATA/E1", t2, sp_metric_num, "Methods/Demo/Add/Out/sum=5.5", 3000, &r);
    bool good = false;
    if (got && sp_decode_msg(&r, &pl)) {
        const gw_sp_metric *st = sp_metric(&pl, "Methods/Demo/Add/Status"), *ci = sp_metric(&pl, "Methods/Demo/Add/CallId");
        good = st && gw_str_eq(cJSON_GetStringValue(st->value), "Good") && ci && cJSON_IsNumber(ci->value) &&
               ci->value->valuedouble == 42;
        gw_sp_payload_clear(&pl);
    }
    CHECKM(got && good, "Execute -> Out/sum 5.5, Status Good, CallId echoed");
    CHECKM(wait_msg(p, "spBv1.0/GE/DDATA/E1/Events", t2, sp_has_metric, "Events/Server", 7000, NULL), "event -> DDATA");
    int64_t t3 = now_ms();
    api("POST", "/tags", "{\"name\":\"Line1/Temp\",\"datatype\":\"float\"}", NULL);
    CHECKM(wait_msg(p, "spBv1.0/GE/DBIRTH/E1/Line1", t3, sp_has_metric, "Temp", 6000, NULL), "new variable -> DBIRTH");
    t3 = now_ms();
    api("DELETE", "/tags/Line1%2FTemp", NULL, NULL);
    CHECKM(wait_msg(p, "spBv1.0/GE/DBIRTH/E1/Line1", t3, sp_lacks_metric, "Temp", 8000, NULL), "removed variable -> DBIRTH");
    long s = api("POST", "/bridges",
                 "{\"id\":\"uasp2\",\"type\":\"opcua-to-sparkplug\",\"source\":{\"connector\":\"local\",\"roots\":[\"nsu=urn:opcua-server:hub;s=folder:\"]},"
                 "\"target\":{\"connector\":\"spe\",\"devices\":[{\"device_id\":\"Dev2\",\"include\":[\"Hub/Top\"]}]}}",
                 NULL);
    CHECKM(s == 201 && wait_msg(p, "spBv1.0/GE/DBIRTH/E1/Dev2", t3, sp_has_metric, "Top", 4000, NULL), "device list -> Dev2");
    int64_t t4 = now_ms();
    s = api("DELETE", "/bridges/uasp2", NULL, NULL);
    CHECKM(wait_msg(p, "spBv1.0/GE/DDEATH/E1/Dev2", t4, NULL, NULL, 3000, NULL), "deleting the bridge -> DDEATH");
    msg_clear(&nb);
    msg_clear(&db);
    msg_clear(&eb);
    msg_clear(&r);
    cJSON *items[] = {tr, v75, v5, a, b, id};
    for (size_t i = 0; i < sizeof items / sizeof *items; i++) cJSON_Delete(items[i]);
    peer_free(p);
    stop(&server_pid);
}


/* ---- throughput: 1000 changes/s over 100 tags, MQTT -> route -> tag -> OPC UA subscription */

#define LOAD_TAGS 100
static int load_counts[LOAD_TAGS];

static void on_load(UA_Client *c, UA_UInt32 sub, void *subctx, UA_UInt32 mon, void *monctx, UA_DataValue *dv) {
    (void)c, (void)sub, (void)subctx, (void)mon;
    if (dv->hasValue && UA_Variant_hasScalarType(&dv->value, &UA_TYPES[UA_TYPES_DOUBLE]) && *(UA_Double *)dv->value.data > 0)
        load_counts[(intptr_t)monctx]++;
}

typedef struct {
    peer *p;
    int seconds, sent;
    int64_t elapsed;
} load_ctx;

static void *load_publisher(void *arg) {
    load_ctx *l = arg;
    int per_tag = 1000 / LOAD_TAGS;
    int64_t start = now_ms();
    for (int tick = 0; tick < l->seconds * per_tag; tick++) {
        char topic[32], val[32];
        snprintf(val, sizeof val, "%d.0", tick + 1);
        for (int i = 0; i < LOAD_TAGS; i++) {
            snprintf(topic, sizeof topic, "e2e/load/T%03d", i);
            mosquitto_publish_v5(l->p->m, NULL, topic, (int)strlen(val), val, 0, false, NULL);
            l->sent++;
        }
        int64_t delay = start + (int64_t)(tick + 1) * 1000 / per_tag - now_ms();
        if (delay > 0) sleep_ms((int)delay);
    }
    l->elapsed = now_ms() - start;
    return NULL;
}

static void test_throughput(void) {
    const char *env = getenv("E2E_THROUGHPUT_S");
    int seconds = env ? atoi(env) : 5;
    if (seconds <= 0) {
        fprintf(stderr, "  skipped (E2E_THROUGHPUT_S=0)\n");
        return;
    }
    char *c = cfg("\"demo\":{\"methods\":false,\"events\":false},\"hub\":{" HUB_AUTH
                  "\"connectors\":[{\"id\":\"mq\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\"}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    for (int i = 0; i < LOAD_TAGS; i++) {
        char body[96];
        snprintf(body, sizeof body, "{\"name\":\"Load/T%03d\",\"datatype\":\"double\"}", i);
        api("POST", "/tags", body, NULL);
    }
    long s = api("POST", "/routes", "{\"id\":\"load\",\"source\":\"mq:e2e/load/+\",\"target\":\"tag:Load\",\"tag_template\":\"{tag}/{1}\"}", NULL);
    CHECKM(s == 201, "100 tags and a wildcard route (%ld)", s);
    UA_Client *ua = ua_connect();
    if (!ua) {
        CHECKM(false, "OPC UA client connects");
        stop(&server_pid);
        return;
    }
    UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
    UA_CreateSubscriptionRequest sreq = UA_CreateSubscriptionRequest_default();
    sreq.requestedPublishingInterval = 100;
    sreq.requestedMaxKeepAliveCount = 50;
    sreq.maxNotificationsPerPublish = 0;
    UA_CreateSubscriptionResponse sresp = UA_Client_Subscriptions_create(ua, sreq, NULL, NULL, NULL);
    int monitored = 0;
    for (int i = 0; i < LOAD_TAGS; i++) {
        char id[32];
        snprintf(id, sizeof id, "Load/T%03d", i);
        UA_MonitoredItemCreateRequest m = UA_MonitoredItemCreateRequest_default(UA_NODEID_STRING(ns, id));
        m.requestedParameters.samplingInterval = 0;
        m.requestedParameters.queueSize = 50;
        UA_MonitoredItemCreateResult r = UA_Client_MonitoredItems_createDataChange(
            ua, sresp.subscriptionId, UA_TIMESTAMPSTORETURN_SOURCE, m, (void *)(intptr_t)i, on_load, NULL);
        monitored += r.statusCode == UA_STATUSCODE_GOOD;
    }
    CHECKM(monitored == LOAD_TAGS, "100 monitored items");
    const char *subs[] = {NULL};
    peer *p = peer_new("e2e-load", NULL, subs);
    int64_t settle = now_ms() + 1000;
    while (now_ms() < settle) UA_Client_run_iterate(ua, 50);
    memset(load_counts, 0, sizeof load_counts);
    load_ctx l = {p, seconds, 0, 0};
    pthread_t th;
    pthread_create(&th, NULL, load_publisher, &l);
    int64_t end = now_ms() + seconds * 1000 + 15000;
    int expected = seconds * (1000 / LOAD_TAGS);
    for (;;) {
        UA_Client_run_iterate(ua, 50);
        if (l.elapsed) {
            bool all = true;
            for (int i = 0; i < LOAD_TAGS && all; i++) all = load_counts[i] >= expected;
            if (all || now_ms() > end) break;
        }
    }
    pthread_join(th, NULL);
    long received = 0, missing = 0;
    for (int i = 0; i < LOAD_TAGS; i++) {
        received += load_counts[i];
        missing += load_counts[i] < expected ? expected - load_counts[i] : 0;
    }
    double rate = l.elapsed ? l.sent * 1000.0 / (double)l.elapsed : 0;
    fprintf(stderr, "    sent %d in %.1f s (%.0f/s), received %ld over OPC UA\n", l.sent, (double)l.elapsed / 1000, rate, received);
    CHECKM(rate >= 900, "published at 1000 changes/s (%.0f/s)", rate);
    CHECKM(missing == 0, "every change reached the OPC UA subscription (%ld missing)", missing);
    UA_Client_disconnect(ua);
    UA_Client_delete(ua);
    peer_free(p);
    stop(&server_pid);
}

/* ---- OPC UA users with password_env */

static UA_StatusCode ua_login(const char *user, const char *password) {
    UA_ClientConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.logging = UA_Log_Stdout_new(UA_LOGLEVEL_FATAL);
    UA_ClientConfig_setDefault(&cfg);
    UA_Client *c = UA_Client_newWithConfig(&cfg);
    char url[64];
    snprintf(url, sizeof url, "opc.tcp://127.0.0.1:%d", ua_port);
    UA_StatusCode rc = user ? UA_Client_connectUsername(c, url, user, password) : UA_Client_connect(c, url);
    UA_Client_delete(c);
    return rc;
}

static void test_password_env(void) {
    scenario_no++;
    char path[300], log[300];
    snprintf(path, sizeof path, "%s/config%d.json", workdir, scenario_no);
    snprintf(log, sizeof log, "%s/server%d.log", workdir, scenario_no);
    FILE *f = fopen(path, "w");
    fprintf(f,
            "{\"endpoint\":{\"port\":%d},\"security\":{\"policies\":[\"None\"]},"
            "\"auth\":{\"anonymous\":false,\"username_password\":[{\"user\":\"admin\",\"password_env\":\"E2E_ADMIN_PASSWORD\"}]}}",
            ua_port);
    fclose(f);
    char *argv[] = {(char *)server_bin, "--config", path, NULL};

    unsetenv("E2E_ADMIN_PASSWORD");
    server_pid = spawn(argv, log);
    int status = 0;
    pid_t done = 0;
    for (int i = 0; i < 50 && !(done = waitpid(server_pid, &status, WNOHANG)); i++) sleep_ms(100);
    CHECKM(done == server_pid && WIFEXITED(status) && WEXITSTATUS(status) == 1,
           "unset password_env variable: server refuses to start (exit 1)");
    if (done == server_pid) server_pid = 0;
    else stop(&server_pid);

    setenv("E2E_ADMIN_PASSWORD", "from-env-123", 1);
    server_pid = spawn(argv, log);
    unsetenv("E2E_ADMIN_PASSWORD");
    if (!WAIT_FOR(port_open(ua_port), 10000)) {
        CHECKM(false, "server with password_env starts");
        stop(&server_pid);
        return;
    }
    CHECKM(ua_login("admin", "from-env-123") == UA_STATUSCODE_GOOD, "login with the password from the environment");
    CHECKM(ua_login("admin", "wrong") == UA_STATUSCODE_BADUSERACCESSDENIED, "wrong password is refused");
    CHECKM(ua_login("admin", "") != UA_STATUSCODE_GOOD, "empty password is refused");
    CHECKM(ua_login(NULL, NULL) != UA_STATUSCODE_GOOD, "anonymous is refused");
    stop(&server_pid);
}

/* Read a scalar node anonymously; returns the value as text (malloc'd) or NULL. */
static char *ua_read_text(UA_NodeId id) {
    UA_ClientConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.logging = UA_Log_Stdout_new(UA_LOGLEVEL_FATAL);
    UA_ClientConfig_setDefault(&cfg);
    UA_Client *c = UA_Client_newWithConfig(&cfg);
    char url[64];
    snprintf(url, sizeof url, "opc.tcp://127.0.0.1:%d", ua_port);
    char *out = NULL;
    UA_Variant v;
    UA_Variant_init(&v);
    if (UA_Client_connect(c, url) == UA_STATUSCODE_GOOD && UA_Client_readValueAttribute(c, id, &v) == UA_STATUSCODE_GOOD &&
        UA_Variant_isScalar(&v)) {
        if (v.type == &UA_TYPES[UA_TYPES_STRING]) {
            UA_String *s = v.data;
            out = gw_strndup((const char *)s->data, s->length);
        } else if (v.type == &UA_TYPES[UA_TYPES_LOCALIZEDTEXT]) {
            UA_LocalizedText *t = v.data;
            out = gw_strndup((const char *)t->text.data, t->text.length);
        } else {
            UA_String s = UA_STRING_NULL;
            UA_print(v.data, v.type, &s);
            out = gw_strndup((const char *)s.data, s.length);
            UA_String_clear(&s);
        }
    }
    UA_Variant_clear(&v);
    UA_Client_delete(c);
    return out;
}

/* Wait for the spawned server to exit; returns its exit status or -1. */
static int wait_exit(pid_t *pid, int timeout_ms) {
    int status = 0;
    pid_t done = 0;
    for (int i = 0; i < timeout_ms / 100 && !(done = waitpid(*pid, &status, WNOHANG)); i++) sleep_ms(100);
    if (done != *pid) {
        stop(pid);
        return -1;
    }
    *pid = 0;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void test_config_layering(void) {
    scenario_no++;
    char base[300], dir[300], over[320], log[300], setport[64];
    snprintf(base, sizeof base, "%s/layer-base%d.json", workdir, scenario_no);
    snprintf(dir, sizeof dir, "%s/conf%d.d", workdir, scenario_no);
    snprintf(over, sizeof over, "%s/10-name.json", dir);
    snprintf(log, sizeof log, "%s/server%d.log", workdir, scenario_no);
    mkdir(dir, 0700);
    FILE *f = fopen(base, "w");
    fprintf(f, "{\"endpoint\":{\"port\":1,\"app_name\":\"Base\"},\"demo\":{\"events\":false}}");
    fclose(f);
    f = fopen(over, "w");
    fprintf(f, "{\"endpoint\":{\"port\":2,\"app_name\":\"Layered ${E2E_SITE:-nowhere}\"}}");
    fclose(f);
    snprintf(setport, sizeof setport, "endpoint.port=%d", ua_port);

    /* base < directory < environment < --set */
    setenv("OPCUA__endpoint__port", "3", 1);
    setenv("E2E_SITE", "plant7", 1);
    char *argv[] = {(char *)server_bin, "--config", base, "--config-dir", dir, "--set", setport, NULL};
    server_pid = spawn(argv, log);
    unsetenv("OPCUA__endpoint__port");
    unsetenv("E2E_SITE");
    if (!WAIT_FOR(port_open(ua_port), 10000)) {
        CHECKM(false, "layered server listens on the --set port");
        stop(&server_pid);
        return;
    }
    CHECKM(true, "--set beats OPCUA__ environment beats config dir beats base file (port)");
    char *name = ua_read_text(UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER_SERVERSTATUS_BUILDINFO_PRODUCTNAME));
    CHECKM(name && !strcmp(name, "Layered plant7"), "config dir overrides the base file and ${VAR:-default} expands");
    free(name);
    stop(&server_pid);

    /* an unset ${VAR} stops the server */
    f = fopen(over, "w");
    fprintf(f, "{\"endpoint\":{\"app_name\":\"${E2E_NOT_SET}\"}}");
    fclose(f);
    unsetenv("E2E_NOT_SET");
    char *argv2[] = {(char *)server_bin, "--config", base, "--config-dir", dir, "--set", setport, NULL};
    server_pid = spawn(argv2, log);
    CHECKM(wait_exit(&server_pid, 5000) == 1, "unset ${VAR} without default: exit 1");
    /* an invalid override value stops the server */
    char *argv3[] = {(char *)server_bin, "--config", base, "--set", "endpoint.port=\"x\"", NULL};
    server_pid = spawn(argv3, log);
    CHECKM(wait_exit(&server_pid, 5000) == 1, "override that fails validation: exit 1");
    char *argv4[] = {(char *)server_bin, "--config", "/nonexistent.json", NULL};
    server_pid = spawn(argv4, log);
    CHECKM(wait_exit(&server_pid, 5000) == 1, "missing explicit config file: exit 1");
}


/* ---- edge fleet: a central registry, the broker and one container per PLC (spec edge-runtime,
 * edge-registry, uns-namespace) */

#include "gw_edge.h"
#include "gw_cmd_auth.h"
#include "gw_sign.h"

static int edge_base;
static pid_t edge_pid[3];

static int edge_http(int n) { return edge_base + 2 * n + 1; }

/* Starts edge n (its own OPC UA and API ports) from a bootstrap with the central key. */
static const char *edge_extra = ""; /* further keys of hub.edge */
static bool start_edge(int n, const char *id, const char *pub_key) {
    char path[340], log[340], file[340];
    snprintf(path, sizeof path, "%s/edge-%s.json", workdir, id);
    snprintf(log, sizeof log, "%s/edge-%s-%d.log", workdir, id, ++scenario_no);
    snprintf(file, sizeof file, "%s/edge-%s-config.json", workdir, id);
    FILE *f = fopen(path, "w");
    fprintf(f,
            "{\"endpoint\":{\"port\":%d},\"security\":{\"policies\":[\"None\"]},\"auth\":{\"anonymous\":true},"
            "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{\"listen\":\"127.0.0.1:%d\",\"auth\":{\"tokens\":"
            "[{\"name\":\"admin\",\"role\":\"admin\",\"token\":\"" TOKEN "\"}]},"
            "\"edge\":{\"id\":\"%s\",\"broker\":{\"broker_url\":\"mqtt://127.0.0.1:%d\"},"
            "\"central\":{\"public_key\":\"%s\",\"host_id\":\"central\"},\"config_file\":\"%s\","
            "\"secrets\":{\"plc_password\":\"1\"}%s}}}",
            edge_base + 2 * n, edge_http(n), id, mq_port, pub_key, file, edge_extra);
    fclose(f);
    char *argv[] = {(char *)server_bin, "--config", path, NULL};
    edge_pid[n] = spawn(argv, log);
    bool ok = WAIT_FOR(port_open(edge_http(n)) && port_open(edge_base + 2 * n), 10000);
    if (!ok) fprintf(stderr, "  edge %s did not start, see %s\n", id, log);
    return ok;
}

static long edge_api(int n, const char *method, const char *path, const char *body, cJSON **out) {
    int save = http_port;
    http_port = edge_http(n);
    long st = api(method, path, body, out);
    http_port = save;
    return st;
}

/* A field of edge n's own status (/edge). */
static bool edge_state_is(int n, const char *state, double applied) {
    cJSON *o = NULL;
    bool ok = edge_api(n, "GET", "/edge", NULL, &o) == 200 && gw_str_eq(gw_json_str(o, "state", ""), state) &&
              gw_json_num(o, "applied", -1) == applied;
    cJSON_Delete(o);
    return ok;
}

/* The central registry's view of an edge: status.<field> as JSON. */
static bool fleet_status_is(const char *id, const char *field, const char *json) {
    char p[160];
    snprintf(p, sizeof p, "/edges/%s", id);
    cJSON *o = NULL, *want = cJSON_Parse(json);
    bool ok = api("GET", p, NULL, &o) == 200 &&
              cJSON_Compare(cJSON_GetObjectItem(cJSON_GetObjectItem(o, "status"), field), want, true);
    cJSON_Delete(o);
    cJSON_Delete(want);
    return ok;
}

/* A property of a machine folder, read over OPC UA (local connector): its value equals json. */
static bool prop_is(const char *folder, const char *name, const char *json) {
    char *body = gw_printf("{\"addresses\":[\"nsu=urn:opcua-server:hub;s=folder:%s#%s\"]}", folder, name);
    cJSON *o = NULL, *want = cJSON_Parse(json);
    bool ok = api("POST", "/connectors/local/read", body, &o) == 200 &&
              cJSON_Compare(cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(o, "items"), 0), "value"), want, true);
    cJSON_Delete(o);
    cJSON_Delete(want);
    free(body);
    return ok;
}

/* The folder has no such property node. */
static bool prop_gone(const char *folder, const char *name) {
    char *body = gw_printf("{\"addresses\":[\"nsu=urn:opcua-server:hub;s=folder:%s#%s\"]}", folder, name);
    cJSON *o = NULL;
    long st = api("POST", "/connectors/local/read", body, &o);
    const cJSON *it = cJSON_GetArrayItem(cJSON_GetObjectItem(o, "items"), 0);
    bool gone = st != 200 || !gw_str_eq(gw_json_str(it, "quality", "bad"), "good");
    cJSON_Delete(o);
    free(body);
    return gone;
}

static const char *const FLEET_CENTRAL =
    "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{" HUB_AUTH "\"state_file\":\"%4$s/central/state.json\","
    "\"fleet\":{\"broker\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\"},\"sparkplug_connector\":\"spb\",\"client_id\":\"e2e-central\"%5$s},"
    "\"connectors\":[{\"id\":\"spb\",\"kind\":\"sparkplug\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\",\"role\":\"host\","
    "\"host_id\":\"central\"}}],"
    "\"bridges\":[{\"id\":\"uns\",\"type\":\"sparkplug-to-opcua\",\"source\":{\"connector\":\"spb\"},"
    "\"target\":{\"root\":\"UNS\",\"name_template\":\"{root}/{uns}/{metric}\"},"
    "\"options\":{\"remove_grace_s\":1,\"write_back\":{\"enabled\":true,\"allow\":[\"*\"],\"confirm\":true,\"timeout_ms\":3000}}}]}}";

static bool start_central_with(const char *fleet_extra) {
    /* start_server fills %1$d..%3$d; the work dir and the extra hub.fleet keys go in first */
    gw_sb sb = {0};
    for (const char *p = FLEET_CENTRAL; *p; p++) {
        if (!strncmp(p, "%4$s", 4)) {
            gw_sb_add(&sb, workdir);
            p += 3;
        } else if (!strncmp(p, "%5$s", 4)) {
            gw_sb_add(&sb, fleet_extra);
            p += 3;
        } else {
            gw_sb_addc(&sb, *p);
        }
    }
    char *rest = gw_sb_take(&sb);
    char *c = cfg(rest);
    free(rest);
    bool up = start_server(c);
    free(c);
    return up;
}

static bool start_central(void) { return start_central_with(""); }

#define ADS_EDGE                                                                                                      \
    "{\"id\":\"cell1-ads\",\"uns_path\":\"Acme/Plant1/Line1/Cell1\",\"group_id\":\"Plant1\",\"connector\":{\"kind\":"  \
    "\"ads\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"ams_net_id\":\"127.0.0.1.1.1\",\"timeout_ms\":1000,"     \
    "\"poll_interval_ms\":100,\"route\":{\"username\":\"Administrator\",\"password\":\"%s\",\"port\":%d}}},"         \
    "\"points\":[{\"name\":\"Counter\",\"address\":\"MAIN.counter\",\"datatype\":\"int32\"},"                         \
    "{\"name\":\"Temp\",\"address\":\"MAIN.temp\",\"writable\":true},"                                               \
    "{\"name\":\"Motor\",\"address\":\"GVL.motor\",\"expand\":true}]}"

#define MB_POINTS                                                                                                     \
    "[{\"name\":\"Pressure\",\"address\":\"hr/0\"},{\"name\":\"Setpoint\",\"address\":\"hr/1\",\"writable\":true}%s]"

#define EDGE_DCMD "spBv1.0/Plant1/DCMD/cell2-mb/PLC"
#define EDGE_SP "/tags/UNS/Acme/Plant1/Line1/Cell2/Setpoint/value"

static double edge_refused(int n) {
    cJSON *o = NULL;
    edge_api(n, "GET", "/edge", NULL, &o);
    double r = gw_json_num(cJSON_GetObjectItem(o, "commands"), "refused", -1);
    cJSON_Delete(o);
    return r;
}

/* What somebody with access to the broker can and cannot do with an edge's write commands. */
static void check_signed_commands(peer *p, mb_server *srv) {
    int64_t t = now_ms();
    msg m = {0};
    CHECKM(api("PUT", EDGE_SP, "{\"value\":60}", NULL) == 200 && WAIT_FOR(mb_hr(srv, 1) == 60, 4000) &&
               wait_msg(p, EDGE_DCMD, t, NULL, NULL, 2000, &m),
           "a write from the central server, recorded on the broker");
    size_t body = gw_cmd_auth_body(m.payload, (size_t)m.len);
    CHECKM(body + GW_CMD_SIG_LEN == (size_t)m.len, "it is signed");
    CHECKM(api("PUT", EDGE_SP, "{\"value\":61}", NULL) == 200 && WAIT_FOR(mb_hr(srv, 1) == 61, 4000), "another write");
    double before = edge_refused(1);
    pub(p, EDGE_DCMD, m.payload, m.len, false);
    CHECKM(WAIT_FOR(edge_refused(1) == before + 1, 3000), "the recorded command sent again is refused");
    pub(p, EDGE_DCMD, m.payload, (int)body, false);
    CHECKM(WAIT_FOR(edge_refused(1) == before + 2, 3000), "without the signature too");
    char *key = gw_sign_keygen();
    gw_cmd_auth *own = gw_cmd_auth_new();
    gw_cmd_auth_key(own, key);
    gw_cmd_auth_edge(own, "cell2-mb", true);
    uint8_t *f = malloc(body);
    memcpy(f, m.payload, body);
    size_t fl = body;
    CHECK(gw_cmd_auth_sign(own, "cell2-mb", EDGE_DCMD, &f, &fl, now_ms()));
    pub(p, EDGE_DCMD, f, (int)fl, false);
    CHECKM(WAIT_FOR(edge_refused(1) == before + 3, 3000), "and signed with another key");
    CHECKM(WAIT_FOR(fleet_status_is("cell2-mb", "writes", "\"on\""), 3000), "the registry knows the edge's switch");
    cJSON *o = NULL;
    CHECKM(WAIT_FOR((cJSON_Delete(o), o = NULL, api("GET", "/edges/cell2-mb", NULL, &o)) == 200 &&
                        gw_json_num(cJSON_GetObjectItem(cJSON_GetObjectItem(o, "status"), "commands"), "refused", 0) == before + 3,
                    4000),
           "and the refusals");
    cJSON_Delete(o);
    o = NULL;
    CHECKM(edge_api(1, "GET", "/audit/writes?result=refused&limit=1", NULL, &o) == 200 &&
               gw_str_eq(gw_json_str(cJSON_GetArrayItem(cJSON_GetObjectItem(o, "items"), 0), "address", NULL), EDGE_DCMD),
           "they are in the edge's audit");
    cJSON_Delete(o);
    CHECKM(mb_hr(srv, 1) == 61, "none of them reached the PLC");
    CHECKM(api("PUT", EDGE_SP, "{\"value\":62}", NULL) == 200 && WAIT_FOR(mb_hr(srv, 1) == 62, 4000),
           "the central server can still write");
    free(f);
    gw_cmd_auth_free(own);
    free(key);
    free(m.topic);
    free(m.payload);
}

static void test_edge_fleet(void) {
    if (access("/usr/bin/python3", X_OK)) {
        fprintf(stderr, "SKIP test_edge_fleet: no /usr/bin/python3\n");
        return;
    }
    edge_base = 10000 + (int)(getpid() % 1000) * 6;
    ads_emu e = {0}, fe = {0};
    snprintf(e.dir, sizeof e.dir, "%s/fleet-ads", workdir);
    mkdir(e.dir, 0755);
    char central_dir[300];
    snprintf(central_dir, sizeof central_dir, "%s/central", workdir);
    mkdir(central_dir, 0755);
    mb_server srv = {.map = modbus_mapping_new(10, 10, 10, 10)};
    pthread_mutex_init(&srv.mu, NULL);
    srv.map->tab_registers[0] = 812;
    srv.map->tab_bits[0] = 1;
    peer *p = NULL;
    char *v1 = NULL;
    bool ok = ads_emu_start(&e, "1000");
    CHECKM(ok, "ads emulator listens");
    ok = ok && mb_server_start(&srv);
    ok = ok && start_central();
    CHECKM(ok, "central server starts");
    if (!ok) goto out;

    cJSON *o = NULL;
    CHECKM(api("GET", "/fleet", NULL, &o) == 200 && gw_sign_is_key(gw_json_str(o, "public_key", NULL)),
           "the registry has a signing key");
    char *pub_key = strdup(gw_json_str(o, "public_key", ""));
    cJSON_Delete(o);

    /* the registry refuses what an edge would refuse */
    char *bad = gw_printf(ADS_EDGE, ads_port, "1", ads_udp_port);
    CHECKM(api("POST", "/edges", bad, NULL) == 422, "a literal secret in the connector config -> 422");
    free(bad);
    CHECKM(api("POST", "/edges",
               "{\"id\":\"x\",\"group_id\":\"G\",\"connector\":{\"kind\":\"rest\",\"config\":{}},\"points\":[]}", NULL) == 422,
           "a kind that cannot run at an edge -> 422");
    char *ads_edge = gw_printf(ADS_EDGE, ads_port, "${secret:plc_password}", ads_udp_port);
    CHECKM(api("POST", "/edges", ads_edge, NULL) == 201, "edge cell1-ads registered");
    char *mbp = gw_printf(MB_POINTS, "");
    char *mb_edge = gw_printf("{\"id\":\"cell2-mb\",\"uns_path\":\"Acme/Plant1/Line1/Cell2\",\"group_id\":\"Plant1\","
                              "\"connector\":{\"kind\":\"modbus\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"timeout_ms\":300}},"
                              "\"source\":{\"poll_interval_ms\":100},\"points\":%s}",
                              mb_port, mbp);
    free(mbp);
    CHECKM(api("POST", "/edges", mb_edge, NULL) == 201, "edge cell2-mb registered");
    CHECKM(api("POST", "/edges", mb_edge, NULL) == 409, "an edge id is unique");
    CHECKM(api("PUT", "/edges/cell2-mb", mb_edge, NULL) == 200 && fleet_status_is("cell2-mb", "wanted", "1"),
           "an unchanged edge keeps its version");
    CHECKM(api("GET", "/edges/cell2-mb/config", NULL, &o) == 200 && cJSON_IsString(cJSON_GetObjectItem(o, "signature")),
           "the signed config message");
    v1 = gw_json_print(o);
    cJSON_Delete(o);

    bool edges = start_edge(0, "cell1-ads", pub_key) && start_edge(1, "cell2-mb", pub_key);
    CHECKM(edges, "two edge containers start");
    if (!edges) goto out_key;
    CHECKM(WAIT_FOR(edge_state_is(0, "running", 1) && edge_state_is(1, "running", 1), 8000), "both apply version 1");
    CHECKM(WAIT_FOR(tag_num("UNS/Acme/Plant1/Line1/Cell1/Counter") == 42, 8000), "ADS edge -> central at its UNS path");
    CHECKM(WAIT_FOR(tag_num("UNS/Acme/Plant1/Line1/Cell1/Motor/speed") == 12.5, 4000), "expanded structure members");
    CHECKM(WAIT_FOR(tag_num("UNS/Acme/Plant1/Line1/Cell2/Pressure") == 812, 4000), "Modbus edge -> central");
    CHECKM(WAIT_FOR(fleet_status_is("cell1-ads", "up_to_date", "true") && fleet_status_is("cell1-ads", "online", "true") &&
                        fleet_status_is("cell1-ads", "plc", "\"running\""),
                    4000),
           "the registry sees the edge applied, online, its PLC running");
    CHECKM(fleet_status_is("cell1-ads", "drift", "{\"drifted\":false,\"missing\":[]}"), "no drift");
    {
        const char *cell1 = "UNS/Acme/Plant1/Line1/Cell1";
        CHECKM(WAIT_FOR(prop_is(cell1, "EdgeId", "\"cell1-ads\"") && prop_is(cell1, "Kind", "\"ads\"") &&
                            prop_is(cell1, "ConfigVersion", "1") && prop_is(cell1, "AppliedVersion", "1") &&
                            prop_is(cell1, "State", "\"running\"") && prop_is(cell1, "Online", "true") &&
                            prop_is(cell1, "PlcState", "\"running\""),
                        4000),
               "the machine folder carries the edge's properties over OPC UA");
        CHECKM(!prop_gone(cell1, "LastSeen"), "and LastSeen");
        cJSON *dup = cJSON_Parse(mb_edge);
        cJSON_ReplaceItemInObject(dup, "id", cJSON_CreateString("cell2-copy"));
        cJSON_ReplaceItemInObject(dup, "uns_path", cJSON_CreateString("Acme/Plant1/Line1/Cell1"));
        char *dtext = gw_json_print(dup);
        cJSON *er = NULL;
        CHECKM(api("POST", "/edges", dtext, &er) == 409 && gw_str_eq(gw_json_str(er, "code", ""), "uns_path_in_use") &&
                   api("GET", "/edges/cell2-copy", NULL, NULL) == 404,
               "a second edge at the same UNS path: 409 uns_path_in_use");
        cJSON_Delete(er);
        free(dtext);
        cJSON_Delete(dup);
    }
    CHECKM(edge_api(0, "PUT", "/connectors/plc", "{\"kind\":\"ads\",\"config\":{\"host\":\"10.0.0.1\"}}", NULL) == 409 &&
               edge_api(0, "DELETE", "/bridges/points", NULL, NULL) == 409,
           "the edge's objects belong to its config: 409 managed");

    /* writes: OPC UA -> DCMD -> edge -> PLC, done when the value comes back */
    CHECKM(api("PUT", "/tags/UNS/Acme/Plant1/Line1/Cell2/Setpoint/value", "{\"value\":55}", NULL) == 200, "write accepted");
    CHECKM(WAIT_FOR(mb_hr(&srv, 1) == 55, 4000), "the write reached the PLC through the edge");
    CHECKM(WAIT_FOR(tag_num("UNS/Acme/Plant1/Line1/Cell2/Setpoint") == 55, 3000), "and came back");
    cJSON *b = NULL;
    CHECKM(WAIT_FOR((api("GET", "/bridges/uns", NULL, &b) == 200 && gw_json_num(b, "writes_forwarded", 0) >= 1) ||
                        (cJSON_Delete(b), b = NULL, false),
                    3000),
           "confirmed by the returning DDATA");
    cJSON_Delete(b);

    /* a new tag table: only that edge's config changes, its PLC connection stays */
    cJSON *conn = NULL;
    edge_api(1, "GET", "/connectors/plc/status", NULL, &conn);
    char *since = strdup(gw_json_str(conn, "since", ""));
    cJSON_Delete(conn);
    char *pts = gw_printf(MB_POINTS, ",{\"name\":\"Running\",\"address\":\"coil/0\"}");
    CHECKM(api("PUT", "/edges/cell2-mb/points", pts, NULL) == 200 && fleet_status_is("cell2-mb", "wanted", "2"),
           "points changed: version 2");
    free(pts);
    CHECKM(prop_is("UNS/Acme/Plant1/Line1/Cell2", "ConfigVersion", "2"), "ConfigVersion follows at once");
    CHECKM(WAIT_FOR(edge_state_is(1, "running", 2), 5000), "the edge applies version 2");
    CHECKM(WAIT_FOR(prop_is("UNS/Acme/Plant1/Line1/Cell2", "AppliedVersion", "2"), 3000), "AppliedVersion when it reports it");
    CHECKM(WAIT_FOR(tag_value_json("UNS/Acme/Plant1/Line1/Cell2/Running", "true"), 5000), "the new point reaches the central part");
    conn = NULL;
    edge_api(1, "GET", "/connectors/plc/status", NULL, &conn);
    CHECKM(gw_str_eq(gw_json_str(conn, "since", ""), since) && gw_str_eq(gw_json_str(conn, "state", ""), "running"),
           "the PLC connection stayed up");
    cJSON_Delete(conn);
    free(since);
    CHECKM(edge_state_is(0, "running", 1), "the other edge is untouched");

    /* configs the edge must not apply */
    const char *subs[] = {"uns/$edge/+/status", EDGE_DCMD, NULL};
    p = peer_new("e2e-fleet", NULL, subs);
    pubs(p, "uns/$edge/cell2-mb/config", v1); /* replayed version 1 */
    sleep_ms(700);
    CHECKM(edge_state_is(1, "running", 2), "a replayed older version is ignored");
    char *other = gw_sign_keygen();
    cJSON *forged = cJSON_Parse("{\"edge_id\":\"cell2-mb\",\"version\":99,\"sparkplug\":{\"group_id\":\"Plant1\"},"
                                "\"connector\":{\"kind\":\"modbus\",\"config\":{\"host\":\"10.9.9.9\"}},\"points\":[]}");
    char *msg = gw_edge_seal(forged, other);
    pubs(p, "uns/$edge/cell2-mb/config", msg);
    free(msg);
    CHECKM(WAIT_FOR(edge_state_is(1, "rejected", 2), 3000), "a config signed by another key is rejected, version 2 stays");
    CHECKM(WAIT_FOR(fleet_status_is("cell2-mb", "state", "\"rejected\""), 3000), "the registry shows the rejection");
    pubs(p, "uns/$edge/cell2-mb/config", "{\"config\":\"{}\"}");
    sleep_ms(500);
    CHECKM(edge_state_is(1, "rejected", 2), "an unsigned config is rejected");
    char path[340];
    snprintf(path, sizeof path, "%s/edge-cell2-mb-config.json", workdir);
    FILE *cf = fopen(path, "rb");
    char text[65536] = {0};
    if (cf) {
        size_t n = fread(text, 1, sizeof text - 1, cf);
        text[n] = 0;
        fclose(cf);
    }
    CHECKM(strstr(text, "\\\"version\\\":2") && !strstr(text, "10.9.9.9"), "the local file holds version 2 only");
    CHECKM(tag_num("UNS/Acme/Plant1/Line1/Cell2/Pressure") == 812, "data still flows");
    free(other);
    cJSON_Delete(forged);

    check_signed_commands(p, &srv);

    /* the site switches writing off at the edge: neither config nor commands can switch it on */
    stop(&edge_pid[1]);
    edge_extra = ",\"writes\":\"off\"";
    CHECKM(start_edge(1, "cell2-mb", pub_key), "the edge restarts with writes off");
    edge_extra = "";
    CHECKM(WAIT_FOR(edge_state_is(1, "running", 2) && fleet_status_is("cell2-mb", "writes", "\"off\""), 6000),
           "the registry shows it");
    CHECKM(WAIT_FOR(fleet_status_is("cell2-mb", "online", "true") &&
                        tag_field_is("UNS/Acme/Plant1/Line1/Cell2/Pressure", "quality", "good"), 6000),
           "reading goes on");
    api("PUT", "/tags/UNS/Acme/Plant1/Line1/Cell2/Setpoint/value", "{\"value\":99}", NULL);
    sleep_ms(1000);
    CHECKM(mb_hr(&srv, 1) == 62, "nothing is written");
    stop(&edge_pid[1]);
    /* or it sets limits, which the central server can only tighten */
    edge_extra = ",\"write_policy\":{\"mode\":\"allowlist\",\"allow\":[\"hr/1\"],\"limits\":{\"hr/1\":{\"max\":80}}}";
    CHECKM(start_edge(1, "cell2-mb", pub_key), "the edge restarts with a write policy of its own");
    edge_extra = "";
    CHECKM(WAIT_FOR(edge_state_is(1, "running", 2) && fleet_status_is("cell2-mb", "writes", "\"limited\"") &&
                        fleet_status_is("cell2-mb", "online", "true") &&
                        tag_field_is("UNS/Acme/Plant1/Line1/Cell2/Pressure", "quality", "good"), 8000), "the registry shows that too");
    CHECKM(WAIT_FOR((api("PUT", "/tags/UNS/Acme/Plant1/Line1/Cell2/Setpoint/value", "{\"value\":70}", NULL), sleep_ms(300), mb_hr(&srv, 1) == 70), 5000),
           "within its limits it is written");
    api("PUT", "/tags/UNS/Acme/Plant1/Line1/Cell2/Setpoint/value", "{\"value\":99}", NULL);
    sleep_ms(1000);
    CHECKM(mb_hr(&srv, 1) == 70, "beyond them it is not (%d)", mb_hr(&srv, 1));
    stop(&edge_pid[1]);
    CHECKM(start_edge(1, "cell2-mb", pub_key) && WAIT_FOR(edge_state_is(1, "running", 2), 6000), "and on again");

    /* the machine moves: a new UNS path, the same NodeIds rule */
    char *moved = gw_printf("{\"uns_path\":\"Acme/Plant1/Line2/Cell2\",\"group_id\":\"Plant1\",\"connector\":{\"kind\":\"modbus\","
                            "\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"timeout_ms\":300}},\"source\":{\"poll_interval_ms\":100},"
                            "\"points\":" MB_POINTS "}",
                            mb_port, ",{\"name\":\"Running\",\"address\":\"coil/0\"}");
    CHECKM(api("PUT", "/edges/cell2-mb", moved, NULL) == 200, "UNS path changed: version 3");
    free(moved);
    CHECKM(WAIT_FOR(edge_state_is(1, "running", 3), 5000), "the edge applies version 3 and is running again");
    CHECKM(WAIT_FOR(tag_num("UNS/Acme/Plant1/Line2/Cell2/Pressure") == 812, 5000), "its variables moved to the new path");
    CHECKM(WAIT_FOR(!tag_exists("UNS/Acme/Plant1/Line1/Cell2/Pressure"), 3000), "and left the old one");
    CHECKM(WAIT_FOR(prop_is("UNS/Acme/Plant1/Line2/Cell2", "EdgeId", "\"cell2-mb\"") &&
                        prop_gone("UNS/Acme/Plant1/Line1/Cell2", "EdgeId"),
                    4000),
           "its properties moved with it");

    /* an edge stops: its data stays, uncertain */
    stop(&edge_pid[0]);
    CHECKM(WAIT_FOR(tag_field_is("UNS/Acme/Plant1/Line1/Cell1/Counter", "quality", "uncertain"), 5000),
           "a stopped edge's values are UncertainLastUsableValue");
    CHECKM(WAIT_FOR(fleet_status_is("cell1-ads", "online", "false") && fleet_status_is("cell1-ads", "state", "\"offline\""), 4000),
           "the registry shows it offline");
    CHECKM(WAIT_FOR(prop_is("UNS/Acme/Plant1/Line1/Cell1", "Online", "false") &&
                        prop_is("UNS/Acme/Plant1/Line1/Cell1", "State", "\"offline\""),
                    4000),
           "and so do the folder's properties");

    /* restart while the broker is down: it runs from its local file */
    peer_free(p);
    p = NULL;
    stop(&broker_pid);
    CHECKM(start_edge(0, "cell1-ads", pub_key), "edge restarts without a broker");
    CHECKM(WAIT_FOR(edge_state_is(0, "running", 1), 5000), "from its local config file");
    cJSON *t = NULL;
    CHECKM(WAIT_FOR((edge_api(0, "GET", "/tags/PLC/Counter/value", NULL, &t) == 200 && gw_json_num(t, "value", 0) == 42) ||
                        (cJSON_Delete(t), t = NULL, false),
                    5000),
           "and reads its PLC");
    cJSON_Delete(t);
    CHECKM(start_broker(), "broker back");
    CHECKM(WAIT_FOR(tag_field_is("UNS/Acme/Plant1/Line1/Cell1/Counter", "quality", "good"), 15000), "data flows again");
    CHECKM(WAIT_FOR(fleet_status_is("cell2-mb", "applied", "3"), 10000), "the registry republished the retained configs");

    /* the central part restarts: the registry is its files */
    stop(&server_pid);
    CHECKM(start_central(), "central restarts");
    CHECKM(fleet_status_is("cell2-mb", "wanted", "3") && fleet_status_is("cell1-ads", "wanted", "1"), "versions kept");
    CHECKM(WAIT_FOR(tag_num("UNS/Acme/Plant1/Line2/Cell2/Pressure") == 812 && tag_num("UNS/Acme/Plant1/Line1/Cell1/Counter") == 42,
                    10000),
           "the namespace is back (rebirth)");

    /* removing an edge from the registry: its node is shown as unregistered */
    CHECKM(api("DELETE", "/edges/cell2-mb", NULL, NULL) == 204 && api("GET", "/edges/cell2-mb", NULL, NULL) == 404, "edge deleted");
    CHECKM(WAIT_FOR(tag_num("UNS/Unregistered/Plant1/cell2-mb/Pressure") == 812, 5000), "an unknown edge node goes below Unregistered");
    CHECKM(WAIT_FOR(prop_gone("UNS/Acme/Plant1/Line2/Cell2", "EdgeId"), 3000) &&
               prop_gone("UNS/Unregistered/Plant1/cell2-mb", "EdgeId"),
           "a deleted edge's properties are gone");
    CHECKM(api("POST", "/edges", mb_edge, &o) == 201 && gw_json_num(o, "version", 0) == 4, "a new edge of that id continues the versions (%g)",
           gw_json_num(o, "version", 0));
    cJSON_Delete(o);
    CHECKM(WAIT_FOR(edge_state_is(1, "running", 4), 5000), "and the edge takes it");

    /* an Omron PLC at an edge: kind fins, published with fins-to-opcua */
    snprintf(fe.dir, sizeof fe.dir, "%s/fleet-fins", workdir);
    mkdir(fe.dir, 0755);
    CHECKM(fins_emu_start(&fe, "0"), "fins emulator listens");
    char *fins_edge = gw_printf("{\"id\":\"cell3-fins\",\"uns_path\":\"Acme/Plant1/Line1/Cell3\",\"group_id\":\"Plant1\","
                                "\"connector\":{\"kind\":\"fins\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"timeout_ms\":300}},"
                                "\"source\":{\"poll_interval_ms\":100},\"points\":[{\"name\":\"Temp\",\"address\":\"D100:float32\"},"
                                "{\"name\":\"Running\",\"address\":\"CIO0.05\"},{\"name\":\"Setpoint\",\"address\":\"D200:int16\","
                                "\"writable\":true}]}",
                                fins_port);
    CHECKM(api("POST", "/edges", fins_edge, NULL) == 201, "edge cell3-fins registered");
    free(fins_edge);
    CHECKM(start_edge(2, "cell3-fins", pub_key), "the fins edge starts");
    CHECKM(WAIT_FOR(edge_state_is(2, "running", 1), 8000), "and applies version 1");
    CHECKM(WAIT_FOR(tag_num("UNS/Acme/Plant1/Line1/Cell3/Temp") == 12.5 &&
                        tag_value_json("UNS/Acme/Plant1/Line1/Cell3/Running", "true"),
                    8000),
           "FINS edge -> central at its UNS path");
    CHECKM(WAIT_FOR(prop_is("UNS/Acme/Plant1/Line1/Cell3", "Kind", "\"fins\""), 4000), "its folder says kind fins");
    CHECKM(api("PUT", "/tags/UNS/Acme/Plant1/Line1/Cell3/Setpoint/value", "{\"value\":-7}", NULL) == 200 &&
               WAIT_FOR(ads_mem_is(&fe, "D200", "fff9"), 4000),
           "a write reaches the Omron PLC through the edge");

    /* a Logix controller at an edge: kind cip, published with cip-to-opcua (edge slot 2 again) */
    stop(&edge_pid[2]);
    stop(&fe.pid);
    snprintf(fe.dir, sizeof fe.dir, "%s/fleet-cip", workdir);
    mkdir(fe.dir, 0755);
    CHECKM(cip_emu_start(&fe), "cip emulator listens");
    char *cip_edge = gw_printf("{\"id\":\"cell4-cip\",\"uns_path\":\"Acme/Plant1/Line1/Cell4\",\"group_id\":\"Plant1\","
                               "\"connector\":{\"kind\":\"cip\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"timeout_ms\":300}},"
                               "\"source\":{\"poll_interval_ms\":100},\"points\":[{\"name\":\"Speed\",\"address\":\"Motor1.Speed:REAL\"},"
                               "{\"name\":\"Running\",\"address\":\"Motor1.Running:BOOL\"},{\"name\":\"Setpoint\",\"address\":\"Setpoint:DINT\","
                               "\"writable\":true}]}",
                               cip_port);
    CHECKM(api("POST", "/edges", cip_edge, NULL) == 201, "edge cell4-cip registered");
    free(cip_edge);
    CHECKM(start_edge(2, "cell4-cip", pub_key), "the cip edge starts");
    CHECKM(WAIT_FOR(edge_state_is(2, "running", 1), 8000), "and applies version 1");
    CHECKM(WAIT_FOR(tag_num("UNS/Acme/Plant1/Line1/Cell4/Speed") == 1450 &&
                        tag_value_json("UNS/Acme/Plant1/Line1/Cell4/Running", "true"),
                    8000),
           "EtherNet/IP edge -> central at its UNS path");
    CHECKM(WAIT_FOR(prop_is("UNS/Acme/Plant1/Line1/Cell4", "Kind", "\"cip\""), 4000), "its folder says kind cip");
    CHECKM(api("PUT", "/tags/UNS/Acme/Plant1/Line1/Cell4/Setpoint/value", "{\"value\":-7}", NULL) == 200 &&
               WAIT_FOR(cip_tag_is(&fe, "Setpoint", "-7"), 4000),
           "a write reaches the Logix controller through the edge");

out_key:
    free(pub_key);
    free(ads_edge);
    free(mb_edge);
out:
    free(v1);
    if (p) peer_free(p);
    for (int i = 0; i < 3; i++) stop(&edge_pid[i]);
    stop(&server_pid);
    stop(&fe.pid);
    mb_server_stop(&srv);
    modbus_mapping_free(srv.map);
    stop(&e.pid);
}

/* ---- deploy on click: a fake Kubernetes API whose kubelet runs the edges as processes */

static int kube_port;
static pid_t kube_pid;

static long kube_req(const char *method, const char *path, const char *body, cJSON **out) {
    CURL *c = curl_easy_init();
    char url[512];
    snprintf(url, sizeof url, "http://127.0.0.1:%d%s", kube_port, path);
    struct curl_slist *h = curl_slist_append(NULL, "Authorization: Bearer " TOKEN);
    h = curl_slist_append(h, "Content-Type: application/json");
    buf b = {0};
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_NOPROXY, "*");
    if (body) curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    long status = 0;
    if (curl_easy_perform(c) == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);
    if (out) *out = b.data ? cJSON_Parse(b.data) : NULL;
    free(b.data);
    return status;
}

/* status.deployment.<field> of an edge equals json ("null": no deployment). */
static bool deployment_is(const char *id, const char *field, const char *json) {
    char p[160];
    snprintf(p, sizeof p, "/edges/%s", id);
    cJSON *o = NULL, *want = cJSON_Parse(json);
    bool ok = false;
    if (api("GET", p, NULL, &o) == 200) {
        const cJSON *d = cJSON_GetObjectItem(cJSON_GetObjectItem(o, "status"), "deployment");
        ok = !strcmp(json, "null") ? d == NULL : cJSON_Compare(cJSON_GetObjectItem(d, field), want, true);
    }
    cJSON_Delete(o);
    cJSON_Delete(want);
    return ok;
}

static int kube_count(const char *path) {
    cJSON *o = NULL;
    int n = kube_req("GET", path, NULL, &o) == 200 ? cJSON_GetArraySize(cJSON_GetObjectItem(o, "items")) : -1;
    cJSON_Delete(o);
    return n;
}

#define NS_PATH "/api/v1/namespaces/plant1"
#define DEP_PATH "/apis/apps/v1/namespaces/plant1/deployments"
#define FLEET_SEL "?labelSelector=app.kubernetes.io%2Fmanaged-by%3Dopcua-server-fleet"

static void test_edge_deploy(void) {
    if (access("/usr/bin/python3", X_OK)) {
        fprintf(stderr, "SKIP test_edge_deploy: no /usr/bin/python3\n");
        return;
    }
    edge_base = 10000 + (int)(getpid() % 1000) * 6;
    kube_port = edge_base + 4;
    /* start from an empty registry: test_edge_fleet leaves its edges in the same work dir */
    char *clear = gw_printf("rm -rf '%s/central/edges'", workdir);
    CHECKM(system(clear) == 0, "the central registry starts empty");
    free(clear);
    ads_emu e = {0};
    bool ok = ads_emu_start(&e, "1000");
    CHECKM(ok, "ads emulator listens");
    char token_file[320], kport[16], eport[16], log[340];
    snprintf(token_file, sizeof token_file, "%s/kube-token", workdir);
    FILE *tf = fopen(token_file, "w");
    fprintf(tf, "%s\n", TOKEN);
    fclose(tf);
    snprintf(kport, sizeof kport, "%d", kube_port);
    /* pod ports 16000..19999, see main() for the port layout */
    snprintf(eport, sizeof eport, "%d", 16000 + (int)(getpid() % 100) * 40);
    snprintf(log, sizeof log, "%s/kube-fake.log", workdir);
    char *script = gw_printf("%s/kube_fake.py", FIXTURES_DIR);
    char *argv[] = {"/usr/bin/python3", "-I", script, kport, workdir, (char *)server_bin, TOKEN, eport, NULL};
    kube_pid = spawn(argv, log);
    free(script);
    ok = ok && WAIT_FOR(port_open(kube_port), 5000);
    CHECKM(ok, "fake Kubernetes API listens");
    char *extra = gw_printf(",\"kubernetes\":{\"api_url\":\"http://127.0.0.1:%d\",\"token_file\":\"%s\",\"namespace\":\"plant1\","
                            "\"image\":\"ghcr.io/jakobgabriel/opcua-server:test\",\"resync_s\":5,\"labels\":{\"team\":\"ot\"}}",
                            kube_port, token_file);
    ok = ok && start_central_with(extra);
    free(extra);
    CHECKM(ok, "central server with hub.fleet.kubernetes starts");
    if (!ok) goto out;
    cJSON *o = NULL;
    CHECKM(api("GET", "/fleet", NULL, &o) == 200 &&
               gw_str_eq(gw_json_str(cJSON_GetObjectItem(o, "kubernetes"), "namespace", ""), "plant1"),
           "GET /fleet shows the deployment settings");
    cJSON_Delete(o);

    char *ads_edge = gw_printf(ADS_EDGE, ads_port, "${secret:plc_password}", ads_udp_port);
    CHECKM(api("POST", "/edges", ads_edge, NULL) == 201, "edge cell1-ads registered");
    CHECKM(api("GET", "/edges/cell1-ads/manifests", NULL, &o) == 422, "manifests need deploy.secret for its ${secret:...}");
    cJSON_Delete(o);
    CHECKM(api("POST", "/edges/cell1-ads/deploy", "{}", NULL) == 202 &&
               WAIT_FOR(deployment_is("cell1-ads", "state", "\"error\"") && deployment_is("cell1-ads", "reason", "\"invalid\""), 3000),
           "deploying without deploy.secret: state error");
    CHECKM(fleet_status_is("cell1-ads", "wanted", "1"), "deploy settings do not change the config version");

    /* the Secret lives in Kubernetes only */
    CHECKM(kube_req("POST", NS_PATH "/secrets",
                    "{\"apiVersion\":\"v1\",\"kind\":\"Secret\",\"metadata\":{\"name\":\"cell1-secrets\"},"
                    "\"stringData\":{\"plc_password\":\"1\"}}",
                    NULL) == 201,
           "Secret cell1-secrets created in the cluster");
    CHECKM(api("POST", "/edges/cell1-ads/deploy", "{\"secret\":\"cell1-secrets\"}", &o) == 202, "deploy on click: 202");
    cJSON_Delete(o);
    CHECKM(api("GET", "/edges/cell1-ads/manifests", NULL, &o) == 200 && gw_str_eq(gw_json_str(o, "kind", ""), "List") &&
               cJSON_GetArraySize(cJSON_GetObjectItem(o, "items")) == 2,
           "manifests: ConfigMap and Deployment");
    char *mtext = o ? gw_json_print(o) : NULL;
    CHECKM(mtext && strstr(mtext, "EDGE_SECRET_0") && strstr(mtext, "\"secretKeyRef\"") && !strstr(mtext, "${secret:"),
           "secrets appear only as secretKeyRefs");
    free(mtext);
    cJSON_Delete(o);
    CHECKM(WAIT_FOR(kube_count(DEP_PATH FLEET_SEL) == 1 && kube_count(NS_PATH "/configmaps" FLEET_SEL) == 1, 5000),
           "the Deployment and ConfigMap are applied");
    CHECKM(WAIT_FOR(deployment_is("cell1-ads", "state", "\"running\""), 20000), "the pod runs: deployment state running");
    CHECKM(WAIT_FOR(tag_num("UNS/Acme/Plant1/Line1/Cell1/Counter") == 42, 15000),
           "the deployed edge gets its config and its values reach the central namespace");
    CHECKM(WAIT_FOR(fleet_status_is("cell1-ads", "applied", "1") && fleet_status_is("cell1-ads", "online", "true"), 5000),
           "and it reports applied and online");
    CHECKM(WAIT_FOR(prop_is("UNS/Acme/Plant1/Line1/Cell1", "Deployment", "\"running\""), 8000),
           "the machine folder's Deployment property");
    o = NULL;
    CHECKM(kube_req("GET", DEP_PATH "/opcua-edge-cell1-ads", NULL, &o) == 200 &&
               gw_str_eq(gw_json_str(gw_json_pointer(o, "/metadata/labels"), "team", ""), "ot") &&
               gw_str_eq(gw_json_str(gw_json_pointer(o, "/metadata/annotations"), "opcua-server.io/edge-id", ""), "cell1-ads"),
           "labels and the edge-id annotation");
    cJSON_Delete(o);

    /* a missing Secret: the pod cannot start */
    char *e3 = gw_printf("{\"id\":\"cell3-ads\",\"uns_path\":\"Acme/Plant1/Line1/Cell3\",\"group_id\":\"Plant1\",\"connector\":{\"kind\":"
                         "\"ads\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"ams_net_id\":\"127.0.0.1.1.1\","
                         "\"route\":{\"username\":\"Administrator\",\"password\":\"${secret:plc_password}\",\"port\":%d}}},"
                         "\"points\":[{\"name\":\"Counter\",\"address\":\"MAIN.counter\"}],"
                         "\"deploy\":{\"enabled\":true,\"secret\":\"nope\"}}",
                         ads_port, ads_udp_port);
    CHECKM(api("POST", "/edges", e3, NULL) == 201, "edge cell3-ads registered with deploy.enabled");
    free(e3);
    CHECKM(WAIT_FOR(deployment_is("cell3-ads", "state", "\"failed\"") &&
                        deployment_is("cell3-ads", "reason", "\"CreateContainerConfigError\""),
                    15000),
           "a missing Secret: failed, CreateContainerConfigError");

    /* the API refuses */
    CHECKM(kube_req("POST", "/fake/forbid/deployments", "", NULL) == 200, "service account loses the right to write Deployments");
    CHECKM(api("POST", "/edges/cell3-ads/deploy", "{\"secret\":\"cell1-secrets\"}", NULL) == 202 &&
               WAIT_FOR(deployment_is("cell3-ads", "state", "\"error\""), 5000),
           "RBAC refusal: state error");
    o = NULL;
    api("GET", "/edges/cell3-ads", NULL, &o);
    CHECKM(strstr(gw_json_str(gw_json_pointer(o, "/status/deployment"), "message", ""), "forbidden") != NULL,
           "with the API's message");
    cJSON_Delete(o);
    CHECKM(api("GET", "/fleet", NULL, NULL) == 200, "the gateway keeps answering");
    kube_req("DELETE", "/fake/forbid/deployments", NULL, NULL);
    CHECKM(WAIT_FOR(deployment_is("cell3-ads", "state", "\"running\""), 25000), "rights back: the next resync deploys it");

    /* undeploy and prune */
    CHECKM(api("DELETE", "/edges/cell1-ads/deploy", NULL, NULL) == 202, "undeploy: 202");
    CHECKM(WAIT_FOR(kube_req("GET", DEP_PATH "/opcua-edge-cell1-ads", NULL, NULL) == 404 &&
                        kube_req("GET", NS_PATH "/configmaps/opcua-edge-cell1-ads", NULL, NULL) == 404,
                    5000),
           "its objects are deleted");
    CHECKM(WAIT_FOR(deployment_is("cell1-ads", "", "null"), 5000), "status.deployment is gone");
    CHECKM(WAIT_FOR(fleet_status_is("cell1-ads", "online", "false"), 8000), "the edge's pod stopped: offline");
    CHECKM(WAIT_FOR(prop_is("UNS/Acme/Plant1/Line1/Cell1", "Deployment", "\"not_deployed\""), 5000), "Deployment property: not_deployed");
    CHECKM(kube_req("POST", DEP_PATH,
                    "{\"apiVersion\":\"apps/v1\",\"kind\":\"Deployment\",\"metadata\":{\"name\":\"opcua-edge-ghost\",\"labels\":{"
                    "\"app.kubernetes.io/managed-by\":\"opcua-server-fleet\",\"opcua-server.io/fleet\":\"x\"},"
                    "\"annotations\":{\"opcua-server.io/edge-id\":\"ghost\"}},\"spec\":{\"template\":{\"metadata\":{},\"spec\":"
                    "{\"containers\":[{\"name\":\"edge\",\"image\":\"bad\"}]}}}}",
                    NULL) == 201,
           "a Deployment of another fleet");
    o = NULL;
    api("GET", "/fleet", NULL, &o);
    char *fid = strdup(gw_json_str(cJSON_GetObjectItem(o, "kubernetes"), "fleet_id", ""));
    cJSON_Delete(o);
    char *orphan = gw_printf("{\"apiVersion\":\"v1\",\"kind\":\"ConfigMap\",\"metadata\":{\"name\":\"opcua-edge-gone\",\"labels\":{"
                             "\"app.kubernetes.io/managed-by\":\"opcua-server-fleet\",\"opcua-server.io/fleet\":\"%s\"},"
                             "\"annotations\":{\"opcua-server.io/edge-id\":\"gone\"}},\"data\":{}}",
                             fid);
    free(fid);
    CHECKM(kube_req("POST", NS_PATH "/configmaps", orphan, NULL) == 201, "an object of this fleet whose edge is gone");
    free(orphan);
    CHECKM(WAIT_FOR(kube_req("GET", NS_PATH "/configmaps/opcua-edge-gone", NULL, NULL) == 404, 12000), "is pruned");
    CHECKM(kube_req("GET", DEP_PATH "/opcua-edge-ghost", NULL, NULL) == 200, "another fleet's objects are left alone");

    /* deleting a deployed edge deletes its objects */
    CHECKM(api("DELETE", "/edges/cell3-ads", NULL, NULL) == 204, "deployed edge deleted");
    CHECKM(WAIT_FOR(kube_req("GET", DEP_PATH "/opcua-edge-cell3-ads", NULL, NULL) == 404, 8000), "and its Deployment with it");
    free(ads_edge);
out:
    stop(&server_pid);
    stop(&kube_pid);
    stop(&e.pid);
}

/* ---- fins: the Omron emulator (server/connectors/fins/tests/fins_emulator.py, Python stdlib only) in a
 * child process, FINS/TCP and FINS/UDP on one port. It is driven through files: "poke"
 * changes words, "mode" sets the CPU mode, "mute" stops answers, "refuse" refuses reads of
 * more than one word; it writes "mem.json" and "stats.json". The ads_emu helpers fit. */

static bool fins_emu_start(ads_emu *e, const char *max_conns) {
    char port[16], log[340];
    snprintf(port, sizeof port, "%d", fins_port);
    snprintf(log, sizeof log, "%s/emulator.log", e->dir);
    char *script = gw_printf("%s/fins/tests/fins_emulator.py", CONNECTORS_DIR);
    char *argv[] = {"/usr/bin/python3", "-I", script, port, e->dir, "--max-conns", (char *)max_conns, NULL};
    e->pid = spawn(argv, log);
    free(script);
    if (e->pid <= 0) return false;
    bool up = WAIT_FOR(port_open(fins_port) || waitpid(e->pid, NULL, WNOHANG) != 0, 15000) && port_open(fins_port);
    if (!up) stop(&e->pid);
    return up;
}

static void unlink_in(const char *dir, const char *name) {
    char path[340];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    unlink(path);
}

static bool fins_stat_has(ads_emu *e, const char *name, int n) {
    cJSON *m = ads_json(e, "stats.json");
    bool ok = false;
    const cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(m, name)) ok = ok || (cJSON_IsNumber(it) && it->valueint == n);
    cJSON_Delete(m);
    return ok;
}

static bool connector_error_has(const char *id, const char *text) {
    char p[128];
    snprintf(p, sizeof p, "/connectors/%s/status", id);
    cJSON *o = NULL;
    bool ok = api("GET", p, NULL, &o) == 200 &&
              strstr(gw_json_str(cJSON_GetObjectItem(o, "last_error"), "message", ""), text) != NULL;
    cJSON_Delete(o);
    return ok;
}

static void test_fins(void) {
    if (access("/usr/bin/python3", X_OK)) {
        fprintf(stderr, "SKIP test_fins: no /usr/bin/python3\n");
        return;
    }
    ads_emu e = {0};
    snprintf(e.dir, sizeof e.dir, "%s/fins", workdir);
    mkdir(e.dir, 0755);
    bool listening = fins_emu_start(&e, "1");
    CHECKM(listening, "fins emulator listens on %d", fins_port);
    if (!listening) return;
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"tags\":[{\"name\":\"FINS/Temp\",\"datatype\":\"double\"},{\"name\":\"FINS/Run\",\"datatype\":\"bool\"},"
        "{\"name\":\"FINS/Bcd\",\"datatype\":\"int32\"},{\"name\":\"FINS/Out\",\"datatype\":\"int16\"},"
        "{\"name\":\"FINS/Udp\",\"datatype\":\"int32\"}],"
        "\"connectors\":[{\"id\":\"plc\",\"kind\":\"fins\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
        "\"timeout_ms\":300,\"poll_interval_ms\":100,\"status_interval_ms\":200,\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}},"
        "{\"id\":\"plcu\",\"kind\":\"fins\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"transport\":\"udp\","
        "\"src_node\":25,\"timeout_ms\":300,\"poll_interval_ms\":100,\"status_interval_ms\":0}}],"
        "\"routes\":[{\"id\":\"temp\",\"source\":\"plc:D100:float32\",\"target\":\"tag:FINS/Temp\"},"
        "{\"id\":\"run\",\"source\":\"plc:CIO0.05\",\"target\":\"tag:FINS/Run\"},"
        "{\"id\":\"bcd\",\"source\":\"plc:D300:bcd16\",\"target\":\"tag:FINS/Bcd\"},"
        "{\"id\":\"udp\",\"source\":\"plcu:D5:int16\",\"target\":\"tag:FINS/Udp\"},"
        "{\"id\":\"out\",\"source\":\"tag:FINS/Out\",\"target\":\"plc:D200:int16\"}],"
        "\"bridges\":[{\"id\":\"press\",\"type\":\"fins-to-opcua\",\"source\":{\"connector\":\"plc\",\"poll_interval_ms\":100,"
        "\"points\":[{\"name\":\"Zone1/Temp\",\"address\":\"D100:float32\",\"unit\":\"degC\"},"
        "{\"name\":\"Zone1/Setpoint\",\"address\":\"D201:int16\",\"scale\":0.1,\"writable\":true},"
        "{\"name\":\"Door\",\"address\":\"W10.3\",\"writable\":true},"
        "{\"name\":\"Timer\",\"address\":\"T0\"},{\"name\":\"Done\",\"address\":\"TF0\"},"
        "{\"name\":\"Label\",\"address\":\"D302:string6\"}]}}]}}",
        HUB_AUTH, fins_port, fins_port);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && connector_state_is("plcu", "running"), 10000),
           "fins connectors connect over TCP and UDP");
    CHECKM(WAIT_FOR(fins_stat_has(&e, "nodes", 239), 2000), "FINS/TCP handshake assigned node 239");
    CHECKM(WAIT_FOR(fins_stat_has(&e, "src_nodes", 239) && fins_stat_has(&e, "src_nodes", 25), 2000),
           "commands carry the assigned node (TCP) and src_node (UDP)");
    CHECKM(WAIT_FOR(tag_num("FINS/Temp") == 12.5, 4000), "REAL in DM, low word first -> tag (%g)", tag_num("FINS/Temp"));
    CHECKM(WAIT_FOR(tag_value_json("FINS/Run", "true"), 2000), "a CIO bit -> tag");
    CHECKM(WAIT_FOR(tag_num("FINS/Bcd") == 1234, 2000), "BCD -> tag");
    CHECKM(WAIT_FOR(tag_num("FINS/Udp") == 5, 2000), "a word over FINS/UDP");
    CHECKM(WAIT_FOR(tag_num("FINS/plc/Zone1/Temp") == 12.5, 3000), "bridge point -> tag (%g)", tag_num("FINS/plc/Zone1/Temp"));
    CHECKM(tag_field_is("FINS/plc/Zone1/Temp", "unit", "degC") && tag_field_is("FINS/plc/Zone1/Temp", "datatype", "float"),
           "bridge point unit and datatype");
    CHECKM(WAIT_FOR(tag_num("FINS/plc/Timer") == 100 && tag_value_json("FINS/plc/Done", "true") &&
                        tag_value_json("FINS/plc/Label", "\"Line 1\""),
                    2000),
           "timer PV, completion flag and string points");
    CHECKM(tag_field_is("FINS/plc/Timer", "access", "read") && tag_field_is("FINS/plc/Door", "access", "readwrite"),
           "timers are read-only, writable bits readwrite");

    ads_file(&e, "poke", "D100 00004170\nD5 0007\nD350 00AB\n"); /* 15.0, 7, not BCD */
    CHECKM(WAIT_FOR(tag_num("FINS/Temp") == 15 && tag_num("FINS/Udp") == 7, 3000), "PLC changes are polled");

    cJSON *res = NULL;
    long st = api("POST", "/connectors/plc/read",
                  "{\"addresses\":[\"D0\",\"D1\",\"D2:int32\",\"D9\",\"D40000\",\"CIO0\",\"E0_100\",\"H5\",\"D302:string6\","
                  "\"D350:bcd16\",\"CF2\",\"C2\"]}",
                  &res);
    CHECKM(st == 200, "batched read (%ld)", st);
    CHECKM(read_item_is(res, 0, "good", "0") && read_item_is(res, 1, "good", "1") &&
               read_item_is(res, 2, "good", "196610") && read_item_is(res, 3, "good", "9"),
           "words and an int32 (low word first)");
    CHECKM(read_item_is(res, 4, "bad", NULL), "an address past the end of DM is bad");
    CHECKM(refusal_is_quarantined("plc", "D40000"), "a refused address is quarantined");
    CHECKM(read_item_is(res, 5, "good", "32") && read_item_is(res, 6, "good", "777") && read_item_is(res, 7, "good", "5"),
           "CIO, EM bank 0, HR");
    CHECKM(read_item_is(res, 8, "good", "\"Line 1\"") && read_item_is(res, 10, "good", "false") &&
               read_item_is(res, 11, "good", "7"),
           "string, counter flag and counter PV");
    CHECKM(read_item_is(res, 9, "bad", NULL), "an invalid BCD digit is bad");
    cJSON_Delete(res);
    /* D0, D1 and D2:int32 are one Memory Area Read of 4 words; D9 is apart (max_gap 0) */
    CHECKM(WAIT_FOR(ads_stat(&e, "max_read") == 4, 2000), "neighbouring words in one request (largest read %g)",
           ads_stat(&e, "max_read"));
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"D0\",\"X12\"]}", NULL);
    CHECKM(st == 422, "a malformed address is refused (%ld)", st);

    ads_file(&e, "refuse", "");
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"D0\",\"D1\",\"D2\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "0") && read_item_is(res, 2, "good", "2"),
           "a refused batch is read address by address (%ld)", st);
    cJSON_Delete(res);
    unlink_in(e.dir, "refuse");

    st = api("POST", "/connectors/plc/write", "{\"address\":\"W10.3\",\"value\":true}", NULL);
    CHECKM(st == 200 && WAIT_FOR(ads_mem_is(&e, "W10", "0009"), 2000), "a bit write leaves the other bits (%ld)", st);
    CHECKM(WAIT_FOR(tag_value_json("FINS/plc/Door", "true"), 2000), "the bridge reads the bit back");
    st = api("POST", "/connectors/plc/write", "{\"address\":\"D10:float32\",\"value\":-2.5}", NULL);
    CHECKM(st == 200 && WAIT_FOR(ads_mem_is(&e, "D10", "0000") && ads_mem_is(&e, "D11", "c020"), 2000),
           "API write REAL, low word first (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"TF0\",\"value\":true}", NULL);
    CHECKM(st == 422, "a completion flag is read-only (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"D1:int16\",\"value\":40000}", NULL);
    CHECKM(st == 422, "out-of-range value refused (%ld)", st);
    put_value("FINS/Out", "-12");
    CHECKM(WAIT_FOR(ads_mem_is(&e, "D200", "fff4"), 3000), "tag write -> D200");

    UA_Client *ua = ua_connect();
    CHECKM(ua != NULL, "OPC UA client connects");
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        CHECKM(ua_write_double(ua, ns, "FINS/plc/Zone1/Setpoint", 4) == UA_STATUSCODE_GOOD, "OPC UA write to a point");
        CHECKM(WAIT_FOR(ads_mem_is(&e, "D201", "0028"), 3000), "write-back unscaled into D201");
        CHECKM(ua_write_double(ua, ns, "FINS/plc/Timer", 1) != UA_STATUSCODE_GOOD, "a timer point refuses writes");
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    st = api("POST", "/bridges", "{\"id\":\"b1\",\"type\":\"fins-to-opcua\",\"source\":{\"connector\":\"plc\",\"points\":[{\"name\":\"X\",\"address\":\"T1\",\"writable\":true}]}}", NULL);
    CHECKM(st == 422, "a writable timer point is refused (%ld)", st);

    /* PROGRAM mode: degraded, values uncertain; RUN again: running, good */
    ads_file(&e, "mode", "0");
    CHECKM(WAIT_FOR(connector_state_is("plc", "degraded"), 3000), "PROGRAM mode degrades the connector");
    CHECKM(WAIT_FOR(tag_field_is("FINS/Temp", "quality", "uncertain"), 3000), "... and values are uncertain");
    unlink_in(e.dir, "mode");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && tag_field_is("FINS/Temp", "quality", "good"), 3000),
           "RUN mode: running and good again");

    /* a CPU fatal error: degraded, values uncertain */
    ads_file(&e, "fatal", "0040");
    CHECKM(WAIT_FOR(connector_state_is("plc", "degraded") && tag_field_is("FINS/Temp", "quality", "uncertain"), 8000),
           "a CPU fatal error degrades the connector, values are uncertain");
    unlink_in(e.dir, "fatal");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && tag_field_is("FINS/Temp", "quality", "good"), 8000),
           "no fatal error: running and good again");

    /* the PLC closes the idle FINS/TCP connection: reconnected at once, values stay good */
    double handshakes = ads_stat(&e, "handshakes");
    ads_file(&e, "drop", "");
    CHECKM(WAIT_FOR(ads_stat(&e, "dropped") >= 1 && ads_stat(&e, "handshakes") > handshakes, 3000),
           "a closed connection is opened again");
    {
        bool good = true;
        for (int i = 0; i < 10; i++) {
            good = good && tag_field_is("FINS/Temp", "quality", "good");
            usleep(50000);
        }
        CHECKM(good && connector_state_is("plc", "running"), "the reconnect is transparent: running and good");
    }

    /* a PLC that hangs: timeouts degrade, then the connector reconnects */
    handshakes = ads_stat(&e, "handshakes");
    ads_file(&e, "mute", "");
    CHECKM(WAIT_FOR(!connector_state_is("plc", "running"), 3000), "timeouts degrade the connector");
    CHECKM(WAIT_FOR(ads_stat(&e, "handshakes") > handshakes, 6000), "after 3 timeouts it reconnects");
    unlink_in(e.dir, "mute");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && tag_field_is("FINS/Temp", "quality", "good"), 6000),
           "the PLC answers again: running and good");

    /* the emulator takes one FINS/TCP connection: a second connector is turned away */
    char *second = gw_printf("{\"id\":\"plc2\",\"kind\":\"fins\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
                             "\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}}",
                             fins_port);
    st = api("POST", "/connectors", second, NULL);
    free(second);
    CHECKM(st == 201 || st == 200, "a second connector is added (%ld)", st);
    CHECKM(WAIT_FOR(connector_error_has("plc2", "all FINS/TCP connections of the PLC are in use"), 4000),
           "a full PLC is reported as such");
    CHECKM(connector_state_is("plc", "running"), "the first connector stays up");
    stop(&server_pid);
out:
    stop(&e.pid);
}

/* ---- melsec: the MELSEC emulator (server/connectors/melsec/tests/melsec_emulator.py, Python stdlib only) in a
 * child process, MC protocol 3E and 4E over TCP and UDP on one port; a second one plays an
 * iQ-R. Driven through files ("poke", "mode", "mute", "refuse", "drop"); it writes "mem.json"
 * (words as on the wire, little-endian) and "stats.json". The ads_emu helpers fit. */

static bool melsec_emu_start(ads_emu *e, int port, const char *series) {
    char ps[16], log[340];
    snprintf(ps, sizeof ps, "%d", port);
    snprintf(log, sizeof log, "%s/emulator.log", e->dir);
    char *script = gw_printf("%s/melsec/tests/melsec_emulator.py", CONNECTORS_DIR);
    char *argv[] = {"/usr/bin/python3", "-I", script, ps, e->dir, "--series", (char *)series, NULL};
    e->pid = spawn(argv, log);
    free(script);
    if (e->pid <= 0) return false;
    bool up = WAIT_FOR(port_open(port) || waitpid(e->pid, NULL, WNOHANG) != 0, 15000) && port_open(port);
    if (!up) stop(&e->pid);
    return up;
}

static bool melsec_stat_has(ads_emu *e, const char *name, const char *value) {
    cJSON *m = ads_json(e, "stats.json");
    bool ok = false;
    const cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(m, name)) ok = ok || (cJSON_IsString(it) && !strcmp(it->valuestring, value));
    cJSON_Delete(m);
    return ok;
}

static void test_melsec(void) {
    if (access("/usr/bin/python3", X_OK)) {
        fprintf(stderr, "SKIP test_melsec: no /usr/bin/python3\n");
        return;
    }
    ads_emu e = {0}, r = {0};
    snprintf(e.dir, sizeof e.dir, "%s/melsec", workdir);
    snprintf(r.dir, sizeof r.dir, "%s/melsec-iqr", workdir);
    mkdir(e.dir, 0755);
    mkdir(r.dir, 0755);
    bool listening = melsec_emu_start(&e, melsec_port, "ql") && melsec_emu_start(&r, melsec_port + 1, "iqr");
    CHECKM(listening, "melsec emulators listen on %d and %d", melsec_port, melsec_port + 1);
    if (!listening) goto out;
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"tags\":[{\"name\":\"MC/Temp\",\"datatype\":\"double\"},{\"name\":\"MC/Run\",\"datatype\":\"bool\"},"
        "{\"name\":\"MC/Bcd\",\"datatype\":\"int32\"},{\"name\":\"MC/Out\",\"datatype\":\"int16\"},"
        "{\"name\":\"MC/Udp\",\"datatype\":\"int32\"},{\"name\":\"MC/Iqr\",\"datatype\":\"int32\"}],"
        "\"connectors\":[{\"id\":\"plc\",\"kind\":\"melsec\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
        "\"timeout_ms\":300,\"poll_interval_ms\":100,\"status_interval_ms\":200,\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}},"
        "{\"id\":\"plcu\",\"kind\":\"melsec\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"transport\":\"udp\","
        "\"frame\":\"4e\",\"timeout_ms\":300,\"poll_interval_ms\":100,\"status_interval_ms\":0}},"
        "{\"id\":\"plcr\",\"kind\":\"melsec\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"series\":\"iqr\","
        "\"frame\":\"4e\",\"timeout_ms\":300,\"poll_interval_ms\":100}}],"
        "\"routes\":[{\"id\":\"temp\",\"source\":\"plc:D100:float32\",\"target\":\"tag:MC/Temp\"},"
        "{\"id\":\"run\",\"source\":\"plc:M5\",\"target\":\"tag:MC/Run\"},"
        "{\"id\":\"bcd\",\"source\":\"plc:D300:bcd16\",\"target\":\"tag:MC/Bcd\"},"
        "{\"id\":\"udp\",\"source\":\"plcu:D5\",\"target\":\"tag:MC/Udp\"},"
        "{\"id\":\"iqr\",\"source\":\"plcr:D7\",\"target\":\"tag:MC/Iqr\"},"
        "{\"id\":\"out\",\"source\":\"tag:MC/Out\",\"target\":\"plc:D200\"}],"
        "\"bridges\":[{\"id\":\"press\",\"type\":\"melsec-to-opcua\",\"source\":{\"connector\":\"plc\",\"poll_interval_ms\":100,"
        "\"points\":[{\"name\":\"Zone1/Temp\",\"address\":\"D100:float32\",\"unit\":\"degC\"},"
        "{\"name\":\"Zone1/Setpoint\",\"address\":\"D201\",\"scale\":0.1,\"writable\":true},"
        "{\"name\":\"Lamp\",\"address\":\"Y10\",\"writable\":true},{\"name\":\"Input\",\"address\":\"X1F\"},"
        "{\"name\":\"Timer\",\"address\":\"TN0\"},{\"name\":\"Done\",\"address\":\"TS0\"},"
        "{\"name\":\"Label\",\"address\":\"D302:string6\"}]}}]}}",
        HUB_AUTH, melsec_port, melsec_port, melsec_port + 1);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && connector_state_is("plcu", "running") &&
                        connector_state_is("plcr", "running"),
                    10000),
           "melsec connectors connect: 3E over TCP, 4E over UDP, iQ-R");
    CHECKM(WAIT_FOR(melsec_stat_has(&e, "frames", "3e") && melsec_stat_has(&e, "frames", "4e"), 2000),
           "the PLC saw 3E and 4E frames");
    CHECKM(WAIT_FOR(tag_num("MC/Temp") == 12.5, 4000), "float32 in D, low word first -> tag (%g)", tag_num("MC/Temp"));
    CHECKM(WAIT_FOR(tag_value_json("MC/Run", "true"), 2000), "an M relay -> tag");
    CHECKM(WAIT_FOR(tag_num("MC/Bcd") == 1234, 2000), "BCD -> tag");
    CHECKM(WAIT_FOR(tag_num("MC/Udp") == 5, 2000), "a word over UDP with 4E frames");
    CHECKM(WAIT_FOR(tag_num("MC/Iqr") == 7, 2000), "a word from an iQ-R (4-byte device numbers)");
    CHECKM(WAIT_FOR(ads_stat(&e, "status") > 0, 2000), "the operating status (SD203) is read");
    CHECKM(WAIT_FOR(tag_num("MELSEC/plc/Zone1/Temp") == 12.5, 3000), "bridge point -> tag (%g)",
           tag_num("MELSEC/plc/Zone1/Temp"));
    CHECKM(tag_field_is("MELSEC/plc/Zone1/Temp", "unit", "degC") && tag_field_is("MELSEC/plc/Zone1/Temp", "datatype", "float"),
           "bridge point unit and datatype");
    CHECKM(WAIT_FOR(tag_num("MELSEC/plc/Timer") == 100 && tag_value_json("MELSEC/plc/Done", "true") &&
                        tag_value_json("MELSEC/plc/Input", "true") && tag_value_json("MELSEC/plc/Lamp", "true") &&
                        tag_value_json("MELSEC/plc/Label", "\"Line 1\""),
                    2000),
           "timer value and contact, X and Y bits and string points");
    CHECKM(WAIT_FOR(ads_stat(&e, "bit_reads") > 0, 2000), "timer contacts are read in bit units");
    CHECKM(tag_field_is("MELSEC/plc/Done", "access", "read") && tag_field_is("MELSEC/plc/Lamp", "access", "readwrite"),
           "contacts are read-only, writable bits readwrite");

    ads_file(&e, "poke", "D100 00007041\nD5 0700\nD350 AB00\nM5 00\n"); /* 15.0, 7, not BCD, M5 off */
    CHECKM(WAIT_FOR(tag_num("MC/Temp") == 15 && tag_num("MC/Udp") == 7 && tag_value_json("MC/Run", "false"), 3000),
           "PLC changes are polled");

    cJSON *res = NULL;
    long st = api("POST", "/connectors/plc/read",
                  "{\"addresses\":[\"D0\",\"D1\",\"D2:int32\",\"D9\",\"D40000\",\"M0:uint16\",\"ZR100\",\"R5\",\"D302:string6\","
                  "\"D350:bcd16\",\"CC2\",\"CN2\",\"X1F\",\"Y10\",\"D10.1\"]}",
                  &res);
    CHECKM(st == 200, "batched read (%ld)", st);
    CHECKM(read_item_is(res, 0, "good", "0") && read_item_is(res, 1, "good", "1") &&
               read_item_is(res, 2, "good", "196610") && read_item_is(res, 3, "good", "9"),
           "words and an int32 (low word first)");
    CHECKM(read_item_is(res, 4, "bad", NULL), "an address past the end of D is bad");
    CHECKM(refusal_is_quarantined("plc", "D40000"), "a refused address is quarantined");
    CHECKM(read_item_is(res, 5, "good", "0") && read_item_is(res, 6, "good", "777") && read_item_is(res, 7, "good", "5"),
           "a word of M relays, ZR (hexadecimal) and R");
    CHECKM(read_item_is(res, 8, "good", "\"Line 1\"") && read_item_is(res, 10, "good", "false") &&
               read_item_is(res, 11, "good", "7"),
           "string, counter coil and counter value");
    CHECKM(read_item_is(res, 12, "good", "true") && read_item_is(res, 13, "good", "true") &&
               read_item_is(res, 14, "good", "true"),
           "X and Y bits and a bit of a word (D10 = 10)");
    CHECKM(read_item_is(res, 9, "bad", NULL), "an invalid BCD digit is bad");
    cJSON_Delete(res);
    /* D0, D1 and D2:int32 are one Batch Read of 4 words; D9 is apart (max_gap 0) */
    CHECKM(WAIT_FOR(ads_stat(&e, "max_read") == 4, 2000), "neighbouring words in one request (largest read %g)",
           ads_stat(&e, "max_read"));
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"D0\",\"Q12\"]}", NULL);
    CHECKM(st == 422, "a malformed address is refused (%ld)", st);

    ads_file(&e, "refuse", "");
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"D0\",\"D1\",\"D2\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "0") && read_item_is(res, 2, "good", "2"),
           "a refused batch is read address by address (%ld)", st);
    cJSON_Delete(res);
    unlink_in(e.dir, "refuse");

    st = api("POST", "/connectors/plc/write", "{\"address\":\"Y10\",\"value\":false}", NULL);
    CHECKM(st == 200 && WAIT_FOR(ads_mem_is(&e, "Y10", "0") && ads_mem_is(&e, "Y11", "0"), 2000),
           "a bit write in bit units (%ld)", st);
    CHECKM(WAIT_FOR(tag_value_json("MELSEC/plc/Lamp", "false"), 2000), "the bridge reads the bit back");
    st = api("POST", "/connectors/plc/write", "{\"address\":\"D10:float32\",\"value\":-2.5}", NULL);
    CHECKM(st == 200 && WAIT_FOR(ads_mem_is(&e, "D10", "0000") && ads_mem_is(&e, "D11", "20c0"), 2000),
           "API write float32, low word first (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"M16:uint16\",\"value\":3}", NULL);
    CHECKM(st == 200, "a word of M relays is written (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"TS0\",\"value\":true}", NULL);
    CHECKM(st == 422, "a timer contact is read-only (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"D1.3\",\"value\":true}", NULL);
    CHECKM(st == 422, "a bit of a word is read-only (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"D1\",\"value\":40000}", NULL);
    CHECKM(st == 422, "out-of-range value refused (%ld)", st);
    put_value("MC/Out", "-12");
    CHECKM(WAIT_FOR(ads_mem_is(&e, "D200", "f4ff"), 3000), "tag write -> D200");

    UA_Client *ua = ua_connect();
    CHECKM(ua != NULL, "OPC UA client connects");
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        CHECKM(ua_write_double(ua, ns, "MELSEC/plc/Zone1/Setpoint", 4) == UA_STATUSCODE_GOOD, "OPC UA write to a point");
        CHECKM(WAIT_FOR(ads_mem_is(&e, "D201", "2800"), 3000), "write-back unscaled into D201");
        CHECKM(ua_write_double(ua, ns, "MELSEC/plc/Timer", 1) != UA_STATUSCODE_GOOD, "a read-only point refuses writes");
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    st = api("POST", "/bridges", "{\"id\":\"b1\",\"type\":\"melsec-to-opcua\",\"source\":{\"connector\":\"plc\",\"points\":[{\"name\":\"X\",\"address\":\"TS1\",\"writable\":true}]}}", NULL);
    CHECKM(st == 422, "a writable timer contact point is refused (%ld)", st);
    st = api("POST", "/connectors", "{\"id\":\"noport\",\"kind\":\"melsec\",\"config\":{\"host\":\"127.0.0.1\"}}", NULL);
    CHECKM(st == 422, "a connector without a port is refused (%ld)", st);

    /* STOP: degraded, values uncertain; RUN again: running, good */
    ads_file(&e, "mode", "2");
    CHECKM(WAIT_FOR(connector_state_is("plc", "degraded"), 3000), "STOP degrades the connector");
    CHECKM(WAIT_FOR(tag_field_is("MC/Temp", "quality", "uncertain"), 3000), "... and values are uncertain");
    unlink_in(e.dir, "mode");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && tag_field_is("MC/Temp", "quality", "good"), 3000),
           "RUN: running and good again");

    /* the PLC closes the idle TCP connection: reconnected at once, values stay good */
    double conns = ads_stat(&e, "connections");
    ads_file(&e, "drop", "");
    CHECKM(WAIT_FOR(ads_stat(&e, "dropped") >= 1 && ads_stat(&e, "connections") > conns, 3000),
           "a closed connection is opened again");
    {
        bool good = true;
        for (int i = 0; i < 10; i++) {
            good = good && tag_field_is("MC/Temp", "quality", "good");
            usleep(50000);
        }
        CHECKM(good && connector_state_is("plc", "running"), "the reconnect is transparent: running and good");
    }

    /* a PLC that hangs: timeouts degrade (a 3E stream is opened again after each), then the
     * connector gives up and reconnects */
    ads_file(&e, "mute", "");
    CHECKM(WAIT_FOR(!connector_state_is("plc", "running"), 3000), "timeouts degrade the connector");
    CHECKM(WAIT_FOR(connector_error_has("plc", "timed out") || connector_state_is("plc", "reconnecting"), 6000),
           "after 3 timeouts it gives up and reconnects");
    unlink_in(e.dir, "mute");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && tag_field_is("MC/Temp", "quality", "good"), 6000),
           "the PLC answers again: running and good");
    CHECKM(connector_state_is("plcr", "running"), "the iQ-R connector stays up");
    stop(&server_pid);
out:
    stop(&e.pid);
    stop(&r.pid);
}

/* ---- keyence: the KV emulator (server/connectors/keyence/tests/keyence_emulator.py, Python stdlib only) in a
 * child process, Host Link over TCP and UDP on one port. Driven through files ("poke", "mode",
 * "error", "mute", "late", "refuse", "protect", "drop"); it writes "mem.json" and "stats.json". */

static bool keyence_emu_start(ads_emu *e) {
    char ps[16], log[340];
    snprintf(ps, sizeof ps, "%d", keyence_port);
    snprintf(log, sizeof log, "%s/emulator.log", e->dir);
    char *script = gw_printf("%s/keyence/tests/keyence_emulator.py", CONNECTORS_DIR);
    char *argv[] = {"/usr/bin/python3", "-I", script, ps, e->dir, NULL};
    e->pid = spawn(argv, log);
    free(script);
    if (e->pid <= 0) return false;
    bool up = WAIT_FOR(port_open(keyence_port) || waitpid(e->pid, NULL, WNOHANG) != 0, 15000) && port_open(keyence_port);
    if (!up) stop(&e->pid);
    return up;
}

static void test_keyence(void) {
    if (access("/usr/bin/python3", X_OK)) {
        fprintf(stderr, "SKIP test_keyence: no /usr/bin/python3\n");
        return;
    }
    ads_emu e = {0};
    snprintf(e.dir, sizeof e.dir, "%s/keyence", workdir);
    mkdir(e.dir, 0755);
    bool listening = keyence_emu_start(&e);
    CHECKM(listening, "the KV emulator listens on %d", keyence_port);
    if (!listening) return;
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"tags\":[{\"name\":\"KV/Temp\",\"datatype\":\"double\"},{\"name\":\"KV/Out\",\"datatype\":\"int16\"},{\"name\":\"KV/Udp\",\"datatype\":\"int32\"}],"
        "\"connectors\":[{\"id\":\"plc\",\"kind\":\"keyence\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
        "\"timeout_ms\":300,\"poll_interval_ms\":100,\"status_interval_ms\":200,\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}},"
        "{\"id\":\"plcu\",\"kind\":\"keyence\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"transport\":\"udp\","
        "\"timeout_ms\":300,\"poll_interval_ms\":100,\"status_interval_ms\":0,\"reconnect_after_timeouts\":0}}],"
        "\"routes\":[{\"id\":\"temp\",\"source\":\"plc:DM100:float32\",\"target\":\"tag:KV/Temp\"},"
        "{\"id\":\"udp\",\"source\":\"plcu:DM5\",\"target\":\"tag:KV/Udp\"},"
        "{\"id\":\"out\",\"source\":\"tag:KV/Out\",\"target\":\"plc:DM200:int16\"}],"
        "\"bridges\":[{\"id\":\"cell\",\"type\":\"keyence-to-opcua\",\"source\":{\"connector\":\"plc\",\"poll_interval_ms\":100,"
        "\"rates\":{\"slow\":60000},"
        "\"points\":[{\"name\":\"Zone1/Temp\",\"address\":\"DM100:float32\",\"unit\":\"degC\"},"
        "{\"name\":\"Zone1/Setpoint\",\"address\":\"DM201:int16\",\"scale\":0.1,\"writable\":true,\"rate\":\"slow\"},"
        "{\"name\":\"Lamp\",\"address\":\"MR10\",\"writable\":true},{\"name\":\"Input\",\"address\":\"X1F\"},"
        "{\"name\":\"Timer\",\"address\":\"TC0\"},{\"name\":\"Done\",\"address\":\"T0\"},"
        "{\"name\":\"Label\",\"address\":\"DM302:string6\"}]}}]}}",
        HUB_AUTH, keyence_port, keyence_port);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && connector_state_is("plcu", "running"), 10000), "keyence connectors connect over TCP and UDP");
    CHECKM(WAIT_FOR(tag_num("KV/Temp") == 12.5, 4000), "float32 in DM, low word first -> tag (%g)", tag_num("KV/Temp"));
    CHECKM(WAIT_FOR(tag_num("KV/Udp") == 5 && ads_stat(&e, "udp") > 0, 2000), "a word over UDP");
    CHECKM(WAIT_FOR(tag_num("Keyence/plc/Zone1/Temp") == 12.5 && tag_num("Keyence/plc/Timer") == 100 && tag_value_json("Keyence/plc/Done", "true") &&
                        tag_value_json("Keyence/plc/Input", "true") && tag_value_json("Keyence/plc/Lamp", "false") &&
                        tag_value_json("Keyence/plc/Label", "\"Line 1\""),
                    3000),
           "bridge points: float, timer value and contact, relays and a string");
    CHECKM(tag_field_is("Keyence/plc/Zone1/Temp", "unit", "degC") && tag_field_is("Keyence/plc/Zone1/Temp", "datatype", "float") &&
               tag_field_is("Keyence/plc/Done", "access", "read") && tag_field_is("Keyence/plc/Lamp", "access", "readwrite"),
           "their unit, datatype and access");
    ads_file(&e, "poke", "DM100 0 16752\nDM5 7\nDM350 171\n"); /* 15.0, 7, not BCD */
    CHECKM(WAIT_FOR(tag_num("KV/Temp") == 15 && tag_num("KV/Udp") == 7, 3000), "PLC changes are polled");

    cJSON *res = NULL;
    double r0 = ads_stat(&e, "read");
    long st = api("POST", "/connectors/plc/read",
                  "{\"addresses\":[\"DM0\",\"DM1\",\"DM2:int32\",\"DM9\",\"DM40000\",\"MR0:uint16\",\"EM5\",\"DM300:bcd16\",\"DM350:bcd16\","
                  "\"C2\",\"CC2\",\"CS2:int32\",\"R115\",\"DM10.1\",\"W10\",\"AT3\"]}",
                  &res);
    CHECKM(st == 200, "batched read (%ld)", st);
    CHECKM(read_item_is(res, 0, "good", "0") && read_item_is(res, 1, "good", "1") && read_item_is(res, 2, "good", "196610") && read_item_is(res, 3, "good", "9"),
           "words and an int32 (low word first)");
    CHECKM(read_item_is(res, 4, "bad", NULL), "an address past the end of DM is bad");
    CHECKM(refusal_is_quarantined("plc", "DM40000"), "a refused address is quarantined");
    CHECKM(read_item_is(res, 5, "good", "32") && read_item_is(res, 6, "good", "5") && read_item_is(res, 7, "good", "1234") && read_item_is(res, 8, "bad", NULL),
           "a word of relays, EM, BCD and an invalid BCD digit");
    CHECKM(read_item_is(res, 9, "good", "false") && read_item_is(res, 10, "good", "7") && read_item_is(res, 11, "good", "10"), "a counter's contact, value and preset");
    CHECKM(read_item_is(res, 12, "good", "true") && read_item_is(res, 13, "good", "true") && read_item_is(res, 14, "good", "1") && read_item_is(res, 15, "good", "33"),
           "a relay, a bit of a word (DM10 = 10), W (hexadecimal) and a trimmer");
    cJSON_Delete(res);
    CHECKM(WAIT_FOR(ads_stat(&e, "max_read") == 4 && ads_stat(&e, "read") > r0, 2000), "neighbours in one command (largest read %g)", ads_stat(&e, "max_read"));
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"DM0\",\"MR16\"]}", NULL);
    CHECKM(st == 422, "a relay above 15 is refused (%ld)", st);
    ads_file(&e, "refuse", "");
    sleep_ms(150);
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"DM0\",\"DM1\",\"DM2\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "0") && read_item_is(res, 2, "good", "2"), "a refused batch is read address by address (%ld)", st);
    cJSON_Delete(res);
    unlink_in(e.dir, "refuse");

    st = api("POST", "/connectors/plc/write", "{\"address\":\"MR10\",\"value\":true}", NULL);
    CHECKM(st == 200 && WAIT_FOR(ads_mem_is(&e, "MR10", "1") && ads_mem_is(&e, "MR11", "0"), 2000), "a relay is written (%ld)", st);
    CHECKM(WAIT_FOR(tag_value_json("Keyence/plc/Lamp", "true"), 2000), "the bridge reads it back");
    st = api("POST", "/connectors/plc/write", "{\"address\":\"DM10:float32\",\"value\":-2.5}", NULL);
    CHECKM(st == 200 && WAIT_FOR(ads_mem_is(&e, "DM10", "0") && ads_mem_is(&e, "DM11", "49184"), 2000), "float32, low word first (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"T0\",\"value\":true}", NULL);
    CHECKM(st == 422, "a timer's contact is read-only (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"DM1\",\"value\":70000}", NULL);
    CHECKM(st == 422, "an out-of-range value is refused (%ld)", st);
    ads_file(&e, "protect", "");
    sleep_ms(150);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"DM1\",\"value\":5}", NULL);
    CHECKM(st >= 500 && ads_mem_is(&e, "DM1", "1"), "a write-protected PLC: the write fails (%ld)", st);
    unlink_in(e.dir, "protect");
    sleep_ms(150);
    put_value("KV/Out", "-12");
    CHECKM(WAIT_FOR(ads_mem_is(&e, "DM200", "65524"), 3000), "tag write -> DM200");
    UA_Client *ua = ua_connect();
    CHECKM(ua != NULL, "OPC UA client connects");
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        CHECKM(ua_write_double(ua, ns, "Keyence/plc/Zone1/Setpoint", 4) == UA_STATUSCODE_GOOD && WAIT_FOR(ads_mem_is(&e, "DM201", "40"), 3000),
               "OPC UA write to a point, unscaled into DM201");
        CHECKM(ua_write_double(ua, ns, "Keyence/plc/Timer", 1) != UA_STATUSCODE_GOOD, "a read-only point refuses writes");
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    st = api("POST", "/bridges", "{\"id\":\"b1\",\"type\":\"keyence-to-opcua\",\"source\":{\"connector\":\"plc\",\"points\":[{\"name\":\"X\",\"address\":\"T1\",\"writable\":true}]}}", NULL);
    CHECKM(st == 422, "a writable contact point is refused (%ld)", st);

    /* PROGRAM: degraded and uncertain; an error: degraded, values good */
    ads_file(&e, "mode", "0");
    CHECKM(WAIT_FOR(connector_state_is("plc", "degraded") && tag_field_is("KV/Temp", "quality", "uncertain"), 3000), "PROGRAM: degraded, values uncertain");
    unlink_in(e.dir, "mode");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && tag_field_is("KV/Temp", "quality", "good"), 3000), "RUN: running and good again");
    ads_file(&e, "error", "12");
    CHECKM(WAIT_FOR(connector_state_is("plc", "degraded"), 3000) && tag_field_is("KV/Temp", "quality", "good"), "an error of the PLC: degraded, values good");
    unlink_in(e.dir, "error");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 3000), "the error is cleared");

    double conns = ads_stat(&e, "connections");
    ads_file(&e, "drop", "");
    CHECKM(WAIT_FOR(ads_stat(&e, "dropped") >= 1 && ads_stat(&e, "connections") > conns, 3000), "a closed connection is opened again");
    bool good = true;
    for (int i = 0; i < 10; i++) {
        good = good && tag_field_is("KV/Temp", "quality", "good");
        usleep(50000);
    }
    CHECKM(good && connector_state_is("plc", "running"), "without a gap");

    /* late replies: with no number in them, one must not pass for the answer to another read */
    ads_file(&e, "late", "");
    sleep_ms(150);
    bool wrong = false, timed_out = false;
    for (int i = 0; i < 6; i++) {
        char *q = gw_printf("{\"addresses\":[\"DM%d\"]}", 20 + i), want[16];
        snprintf(want, sizeof want, "%d", 20 + i);
        st = api("POST", "/connectors/plcu/read", q, &res);
        free(q);
        bool is_good = !read_item_is(res, 0, "bad", NULL);
        timed_out = timed_out || !is_good;
        wrong = wrong || (st == 200 && is_good && !read_item_is(res, 0, "good", want));
        cJSON_Delete(res);
    }
    CHECKM(!wrong && timed_out, "a late reply is not taken for the next one (UDP)");
    unlink_in(e.dir, "late");

    ads_file(&e, "mute", "");
    CHECKM(WAIT_FOR(connector_error_has("plc", "timed out") || connector_state_is("plc", "reconnecting"), 6000), "a PLC that hangs: after 3 timeouts it reconnects");
    unlink_in(e.dir, "mute");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && tag_field_is("KV/Temp", "quality", "good"), 6000), "the PLC answers again: running and good");
    stop(&server_pid);
out:
    stop(&e.pid);
}

/* ---- panasonic: the FP emulator (server/connectors/panasonic/tests/panasonic_emulator.py, Python stdlib only) in a
 * child process, MEWTOCOL-COM over TCP and UDP on one port. Driven through files ("poke", "mode",
 * "error", "mute", "late", "refuse", "protect", "standard", "drop"); it writes "mem.json" and "stats.json". */

static bool panasonic_emu_start(ads_emu *e) {
    char ps[16], log[340];
    snprintf(ps, sizeof ps, "%d", panasonic_port);
    snprintf(log, sizeof log, "%s/emulator.log", e->dir);
    char *script = gw_printf("%s/panasonic/tests/panasonic_emulator.py", CONNECTORS_DIR);
    char *argv[] = {"/usr/bin/python3", "-I", script, ps, e->dir, NULL};
    e->pid = spawn(argv, log);
    free(script);
    if (e->pid <= 0) return false;
    bool up = WAIT_FOR(port_open(panasonic_port) || waitpid(e->pid, NULL, WNOHANG) != 0, 15000) && port_open(panasonic_port);
    if (!up) stop(&e->pid);
    return up;
}

static void test_panasonic(void) {
    if (access("/usr/bin/python3", X_OK)) {
        fprintf(stderr, "SKIP test_panasonic: no /usr/bin/python3\n");
        return;
    }
    ads_emu e = {0};
    snprintf(e.dir, sizeof e.dir, "%s/panasonic", workdir);
    mkdir(e.dir, 0755);
    bool listening = panasonic_emu_start(&e);
    CHECKM(listening, "the FP emulator listens on %d", panasonic_port);
    if (!listening) return;
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"tags\":[{\"name\":\"FP/Temp\",\"datatype\":\"double\"},{\"name\":\"FP/Out\",\"datatype\":\"int16\"},{\"name\":\"FP/Udp\",\"datatype\":\"int32\"}],"
        "\"connectors\":[{\"id\":\"plc\",\"kind\":\"panasonic\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
        "\"timeout_ms\":300,\"poll_interval_ms\":100,\"status_interval_ms\":200,\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}},"
        "{\"id\":\"plcu\",\"kind\":\"panasonic\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"transport\":\"udp\","
        "\"timeout_ms\":300,\"poll_interval_ms\":100,\"status_interval_ms\":0,\"reconnect_after_timeouts\":0}}],"
        "\"routes\":[{\"id\":\"temp\",\"source\":\"plc:DT100:float32\",\"target\":\"tag:FP/Temp\"},"
        "{\"id\":\"udp\",\"source\":\"plcu:DT5\",\"target\":\"tag:FP/Udp\"},"
        "{\"id\":\"out\",\"source\":\"tag:FP/Out\",\"target\":\"plc:DT200:int16\"}],"
        "\"bridges\":[{\"id\":\"cell\",\"type\":\"panasonic-to-opcua\",\"source\":{\"connector\":\"plc\",\"poll_interval_ms\":100,"
        "\"rates\":{\"slow\":60000},"
        "\"points\":[{\"name\":\"Zone1/Temp\",\"address\":\"DT100:float32\",\"unit\":\"degC\"},"
        "{\"name\":\"Zone1/Setpoint\",\"address\":\"DT201:int16\",\"scale\":0.1,\"writable\":true,\"rate\":\"slow\"},"
        "{\"name\":\"Lamp\",\"address\":\"RA\",\"writable\":true},{\"name\":\"Input\",\"address\":\"X1F\"},"
        "{\"name\":\"Timer\",\"address\":\"EV0\"},{\"name\":\"Done\",\"address\":\"T0\"},"
        "{\"name\":\"Label\",\"address\":\"DT302:string6\"}]}}]}}",
        HUB_AUTH, panasonic_port, panasonic_port);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && connector_state_is("plcu", "running"), 10000), "panasonic connectors connect over TCP and UDP");
    CHECKM(WAIT_FOR(tag_num("FP/Temp") == 12.5, 4000), "float32 in DT, low word first -> tag (%g)", tag_num("FP/Temp"));
    CHECKM(WAIT_FOR(tag_num("FP/Udp") == 5 && ads_stat(&e, "udp") > 0, 2000), "a word over UDP");
    CHECKM(WAIT_FOR(tag_num("Panasonic/plc/Zone1/Temp") == 12.5 && tag_num("Panasonic/plc/Timer") == 100 && tag_value_json("Panasonic/plc/Done", "true") &&
                        tag_value_json("Panasonic/plc/Input", "true") && tag_value_json("Panasonic/plc/Lamp", "false") &&
                        tag_value_json("Panasonic/plc/Label", "\"Line 1\""),
                    3000),
           "bridge points: float, timer value and contact, relays and a string");
    CHECKM(tag_field_is("Panasonic/plc/Zone1/Temp", "unit", "degC") && tag_field_is("Panasonic/plc/Zone1/Temp", "datatype", "float") &&
               tag_field_is("Panasonic/plc/Done", "access", "read") && tag_field_is("Panasonic/plc/Lamp", "access", "readwrite"),
           "their unit, datatype and access");
    ads_file(&e, "poke", "D100 0 16752\nD5 7\nD350 171\n"); /* 15.0, 7, not BCD */
    CHECKM(WAIT_FOR(tag_num("FP/Temp") == 15 && tag_num("FP/Udp") == 7, 3000), "PLC changes are polled");

    cJSON *res = NULL;
    double r0 = ads_stat(&e, "read");
    long st = api("POST", "/connectors/plc/read",
                  "{\"addresses\":[\"DT0\",\"DT1\",\"DT2:int32\",\"DT9\",\"DT40000\",\"WR0\",\"FL5\",\"DT300:bcd16\",\"DT350:bcd16\","
                  "\"C1008\",\"EV1008\",\"SV1008:int16\",\"X1F\",\"DT10.1\",\"LD16\",\"T0\"]}",
                  &res);
    CHECKM(st == 200, "batched read (%ld)", st);
    CHECKM(read_item_is(res, 0, "good", "0") && read_item_is(res, 1, "good", "1") && read_item_is(res, 2, "good", "196610") && read_item_is(res, 3, "good", "9"),
           "words and an int32 (low word first)");
    CHECKM(read_item_is(res, 4, "bad", NULL), "an address past the end of DT is bad");
    CHECKM(refusal_is_quarantined("plc", "DT40000"), "a refused address is quarantined");
    CHECKM(read_item_is(res, 5, "good", "32") && read_item_is(res, 6, "good", "5") && read_item_is(res, 7, "good", "1234") && read_item_is(res, 8, "bad", NULL),
           "a word of relays, FL, BCD and an invalid BCD digit");
    CHECKM(read_item_is(res, 9, "good", "false") && read_item_is(res, 10, "good", "7") && read_item_is(res, 11, "good", "10"), "a counter's contact, value and preset");
    CHECKM(read_item_is(res, 12, "good", "true") && read_item_is(res, 13, "good", "true") && read_item_is(res, 14, "good", "1") && read_item_is(res, 15, "good", "true"),
           "an input, a bit of a word (DT10 = 10), LD and a timer's contact");
    cJSON_Delete(res);
    CHECKM(WAIT_FOR(ads_stat(&e, "max_read") == 4 && ads_stat(&e, "read") > r0, 2000), "neighbours in one command (largest read %g)", ads_stat(&e, "max_read"));
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"DT0\",\"R100000\"]}", NULL);
    CHECKM(st == 422, "a relay that does not exist is refused (%ld)", st);
    CHECKM(ads_stat(&e, "expansion") > 0, "it found out that the PLC takes expansion frames");
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"T0\",\"T1\",\"T2\",\"T3\",\"T4\",\"T5\",\"T6\",\"T7\",\"T8\",\"T2000\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "true") && read_item_is(res, 8, "good", "false") && read_item_is(res, 9, "bad", NULL) &&
               WAIT_FOR(ads_stat(&e, "max_contacts") == 8, 1000),
           "contacts are read eight at a time, a missing one is bad alone");
    cJSON_Delete(res);
    ads_file(&e, "refuse", "");
    sleep_ms(150);
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"DT0\",\"DT1\",\"DT2\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "0") && read_item_is(res, 2, "good", "2"), "a refused batch is read address by address (%ld)", st);
    cJSON_Delete(res);
    unlink_in(e.dir, "refuse");

    st = api("POST", "/connectors/plc/write", "{\"address\":\"RA\",\"value\":true}", NULL);
    CHECKM(st == 200 && WAIT_FOR(ads_mem_is(&e, "RA", "1") && ads_mem_is(&e, "RB", "0"), 2000), "a relay is written (%ld)", st);
    CHECKM(WAIT_FOR(tag_value_json("Panasonic/plc/Lamp", "true"), 2000), "the bridge reads it back");
    st = api("POST", "/connectors/plc/write", "{\"address\":\"DT10:float32\",\"value\":-2.5}", NULL);
    CHECKM(st == 200 && WAIT_FOR(ads_mem_is(&e, "DT10", "0") && ads_mem_is(&e, "DT11", "49184"), 2000), "float32, low word first (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"T0\",\"value\":true}", NULL);
    CHECKM(st == 422, "a timer's contact is read-only (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"DT1\",\"value\":70000}", NULL);
    CHECKM(st == 422, "an out-of-range value is refused (%ld)", st);
    ads_file(&e, "protect", "");
    sleep_ms(150);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"DT1\",\"value\":5}", NULL);
    CHECKM(st >= 500 && ads_mem_is(&e, "DT1", "1"), "a write-protected PLC: the write fails (%ld)", st);
    unlink_in(e.dir, "protect");
    sleep_ms(150);
    put_value("FP/Out", "-12");
    CHECKM(WAIT_FOR(ads_mem_is(&e, "DT200", "65524"), 3000), "tag write -> DT200");
    UA_Client *ua = ua_connect();
    CHECKM(ua != NULL, "OPC UA client connects");
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        CHECKM(ua_write_double(ua, ns, "Panasonic/plc/Zone1/Setpoint", 4) == UA_STATUSCODE_GOOD && WAIT_FOR(ads_mem_is(&e, "DT201", "40"), 3000),
               "OPC UA write to a point, unscaled into DT201");
        CHECKM(ua_write_double(ua, ns, "Panasonic/plc/Timer", 1) != UA_STATUSCODE_GOOD, "a read-only point refuses writes");
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    st = api("POST", "/bridges", "{\"id\":\"b1\",\"type\":\"panasonic-to-opcua\",\"source\":{\"connector\":\"plc\",\"points\":[{\"name\":\"X\",\"address\":\"T1\",\"writable\":true}]}}", NULL);
    CHECKM(st == 422, "a writable contact point is refused (%ld)", st);

    /* PROGRAM: degraded and uncertain; an error: degraded, values good */
    ads_file(&e, "mode", "0");
    CHECKM(WAIT_FOR(connector_state_is("plc", "degraded") && tag_field_is("FP/Temp", "quality", "uncertain"), 3000), "PROGRAM: degraded, values uncertain");
    unlink_in(e.dir, "mode");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && tag_field_is("FP/Temp", "quality", "good"), 3000), "RUN: running and good again");
    ads_file(&e, "error", "12");
    CHECKM(WAIT_FOR(connector_state_is("plc", "degraded"), 3000) && tag_field_is("FP/Temp", "quality", "good"), "an error of the PLC: degraded, values good");
    unlink_in(e.dir, "error");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 3000), "the error is cleared");

    double conns = ads_stat(&e, "connections");
    ads_file(&e, "drop", "");
    CHECKM(WAIT_FOR(ads_stat(&e, "dropped") >= 1 && ads_stat(&e, "connections") > conns, 3000), "a closed connection is opened again");
    bool good = true;
    for (int i = 0; i < 10; i++) {
        good = good && tag_field_is("FP/Temp", "quality", "good");
        usleep(50000);
    }
    CHECKM(good && connector_state_is("plc", "running"), "without a gap");

    /* late replies: with no number in them, one must not pass for the answer to another read */
    ads_file(&e, "late", "");
    sleep_ms(150);
    bool wrong = false, timed_out = false;
    for (int i = 0; i < 6; i++) {
        char *q = gw_printf("{\"addresses\":[\"DT%d\"]}", 20 + i), want[16];
        snprintf(want, sizeof want, "%d", 20 + i);
        st = api("POST", "/connectors/plcu/read", q, &res);
        free(q);
        bool is_good = !read_item_is(res, 0, "bad", NULL);
        timed_out = timed_out || !is_good;
        wrong = wrong || (st == 200 && is_good && !read_item_is(res, 0, "good", want));
        cJSON_Delete(res);
    }
    CHECKM(!wrong && timed_out, "a late reply is not taken for the next one (UDP)");
    unlink_in(e.dir, "late");

    ads_file(&e, "mute", "");
    CHECKM(WAIT_FOR(connector_error_has("plc", "timed out") || connector_state_is("plc", "reconnecting"), 6000), "a PLC that hangs: after 3 timeouts it reconnects");
    unlink_in(e.dir, "mute");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && tag_field_is("FP/Temp", "quality", "good"), 6000), "the PLC answers again: running and good");

    /* a PLC that knows standard frames only: found out at the next connect */
    ads_file(&e, "standard", "");
    sleep_ms(150);
    st = api("PATCH", "/connectors/plc", "{\"config\":{\"max_gap\":100}}", NULL);
    CHECKM(st == 200 && WAIT_FOR(connector_state_is("plc", "running"), 6000), "a PLC without expansion frames (%ld)", st);
    double seen = ads_stat(&e, "expansion");
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"DT0\",\"DT60\",\"DT99\",\"DT0:string60\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "0") && read_item_is(res, 1, "good", "60") && read_item_is(res, 2, "good", "99") &&
               read_item_is(res, 3, "bad", NULL) && ads_stat(&e, "expansion") == seen,
           "reads are split to fit standard frames; a value longer than one is bad");
    cJSON_Delete(res);
    stop(&server_pid);
out:
    stop(&e.pid);
}

/* ---- saia: the PCD emulator (server/connectors/saia/tests/saia_emulator.py, Python stdlib only) in a
 * child process, Ether-S-Bus over UDP, station 10. Driven through files ("poke", "mode", "mute",
 * "late", "lose", "refuse", "protect", "nostation"); it writes "mem.json" and "stats.json". */

static bool saia_emu_start(ads_emu *e) {
    char ps[16], log[340];
    snprintf(ps, sizeof ps, "%d", saia_port);
    snprintf(log, sizeof log, "%s/emulator.log", e->dir);
    char *script = gw_printf("%s/saia/tests/saia_emulator.py", CONNECTORS_DIR);
    char *argv[] = {"/usr/bin/python3", "-I", script, ps, e->dir, NULL};
    e->pid = spawn(argv, log);
    free(script);
    if (e->pid <= 0) return false;
    /* UDP: the emulator is up once it writes its stats */
    bool up = WAIT_FOR(ads_stat(e, "read") >= 0 || waitpid(e->pid, NULL, WNOHANG) != 0, 15000) && ads_stat(e, "read") >= 0;
    if (!up) stop(&e->pid);
    return up;
}

static void test_saia(void) {
    if (access("/usr/bin/python3", X_OK)) {
        fprintf(stderr, "SKIP test_saia: no /usr/bin/python3\n");
        return;
    }
    ads_emu e = {0};
    snprintf(e.dir, sizeof e.dir, "%s/saia", workdir);
    mkdir(e.dir, 0755);
    bool listening = saia_emu_start(&e);
    CHECKM(listening, "the PCD emulator listens on %d", saia_port);
    if (!listening) return;
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"tags\":[{\"name\":\"PCD/Temp\",\"datatype\":\"double\"},{\"name\":\"PCD/Out\",\"datatype\":\"int32\"}],"
        "\"connectors\":[{\"id\":\"plc\",\"kind\":\"saia\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
        "\"timeout_ms\":300,\"poll_interval_ms\":100,\"status_interval_ms\":200,\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}},"
        "{\"id\":\"slow\",\"kind\":\"saia\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"station\":10,\"retries\":0,"
        "\"timeout_ms\":300,\"status_interval_ms\":0,\"reconnect_after_timeouts\":0}},"
        "{\"id\":\"other\",\"kind\":\"saia\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"station\":11,\"timeout_ms\":200}}],"
        "\"routes\":[{\"id\":\"temp\",\"source\":\"plc:R100:ffp\",\"target\":\"tag:PCD/Temp\"},"
        "{\"id\":\"out\",\"source\":\"tag:PCD/Out\",\"target\":\"plc:R200\"}],"
        "\"bridges\":[{\"id\":\"cell\",\"type\":\"saia-to-opcua\",\"source\":{\"connector\":\"plc\",\"poll_interval_ms\":100,"
        "\"rates\":{\"slow\":60000},"
        "\"points\":[{\"name\":\"Zone1/Temp\",\"address\":\"R100:ffp\",\"unit\":\"degC\"},"
        "{\"name\":\"Zone1/Setpoint\",\"address\":\"R201\",\"scale\":0.1,\"writable\":true,\"rate\":\"slow\"},"
        "{\"name\":\"Pump\",\"address\":\"O2\",\"writable\":true},{\"name\":\"Input\",\"address\":\"I31\"},"
        "{\"name\":\"Timer\",\"address\":\"T3\"},{\"name\":\"Count\",\"address\":\"C1400\"},{\"name\":\"Log\",\"address\":\"DB10.5\"}]}}]}}",
        HUB_AUTH, saia_port, saia_port, saia_port);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && connector_state_is("slow", "running"), 10000),
           "saia connectors connect, with the station number asked for and given");
    CHECKM(WAIT_FOR(connector_error_has("other", "station number"), 3000), "a wrong station number: no answer, and the reason says so");
    CHECKM(WAIT_FOR(tag_num("PCD/Temp") == 12.5, 4000), "an ffp register -> tag (%g)", tag_num("PCD/Temp"));
    CHECKM(WAIT_FOR(tag_num("Saia/plc/Zone1/Temp") == 12.5 && tag_num("Saia/plc/Timer") == 250 && tag_num("Saia/plc/Count") == 7 &&
                        tag_num("Saia/plc/Log") == 1005 && tag_value_json("Saia/plc/Input", "true") && tag_value_json("Saia/plc/Pump", "false"),
                    3000),
           "bridge points: ffp, timer, counter, data block, input and output");
    CHECKM(tag_field_is("Saia/plc/Zone1/Temp", "unit", "degC") && tag_field_is("Saia/plc/Zone1/Temp", "datatype", "float") &&
               tag_field_is("Saia/plc/Log", "access", "read") && tag_field_is("Saia/plc/Pump", "access", "readwrite"),
           "their unit, datatype and access");
    ads_file(&e, "poke", "R100 4026531908\n"); /* 0xF0000044: 15.0 */
    CHECKM(WAIT_FOR(tag_num("PCD/Temp") == 15, 3000), "PLC changes are polled");

    cJSON *res = NULL;
    long st = api("POST", "/connectors/slow/read",
                  "{\"addresses\":[\"R0\",\"R1\",\"R9\",\"R40000\",\"R101:float32\",\"R102\",\"R102:uint32\",\"F5\",\"F4\",\"I31\",\"DB10.0\",\"DB10.99:uint32\",\"DB11.0\"]}", &res);
    CHECKM(st == 200, "batched read (%ld)", st);
    CHECKM(read_item_is(res, 0, "good", "0") && read_item_is(res, 1, "good", "1") && read_item_is(res, 2, "good", "9") && read_item_is(res, 4, "good", "12.5") &&
               read_item_is(res, 5, "good", "-5") && read_item_is(res, 6, "good", "4294967291"),
           "registers as int32, uint32 and float32");
    CHECKM(read_item_is(res, 7, "good", "true") && read_item_is(res, 8, "good", "false") && read_item_is(res, 9, "good", "true"), "flags and an input");
    CHECKM(read_item_is(res, 10, "good", "1000") && read_item_is(res, 11, "good", "1099") && read_item_is(res, 12, "bad", NULL), "a data block; one that does not exist is bad");
    CHECKM(read_item_is(res, 3, "bad", NULL) && refusal_is_quarantined("slow", "R40000"), "a register past the end is bad and quarantined");
    cJSON_Delete(res);
    cJSON *list = cJSON_CreateArray();
    for (int i = 0; i < 150; i++) {
        char a[16];
        snprintf(a, sizeof a, i < 50 ? "R%d" : "F%d", i < 50 ? i : 1000 + i);
        cJSON_AddItemToArray(list, cJSON_CreateString(a));
    }
    cJSON *q = cJSON_CreateObject();
    cJSON_AddItemToObject(q, "addresses", list);
    char *qs = cJSON_PrintUnformatted(q);
    cJSON_Delete(q);
    double r0 = ads_stat(&e, "read");
    st = api("POST", "/connectors/slow/read", qs, &res);
    free(qs);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "0") && read_item_is(res, 49, "good", "49") && read_item_is(res, 149, "good", "false"), "150 addresses (%ld)", st);
    cJSON_Delete(res);
    CHECKM(WAIT_FOR(ads_stat(&e, "max_words") == 32 && ads_stat(&e, "max_bits") >= 100, 2000) && ads_stat(&e, "read") > r0, "32 registers and 100 flags to a request");
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"R0\",\"F1:int32\"]}", NULL);
    CHECKM(st == 422, "an address that makes no sense is refused (%ld)", st);
    ads_file(&e, "refuse", "");
    sleep_ms(150);
    st = api("POST", "/connectors/slow/read", "{\"addresses\":[\"R0\",\"R1\",\"R2\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "0") && read_item_is(res, 2, "good", "2"), "a refused batch is read address by address (%ld)", st);
    cJSON_Delete(res);
    unlink_in(e.dir, "refuse");

    st = api("POST", "/connectors/plc/write", "{\"address\":\"O2\",\"value\":true}", NULL);
    CHECKM(st == 200 && WAIT_FOR(ads_mem_is(&e, "O2", "1") && ads_mem_is(&e, "O3", "0"), 2000), "an output is written (%ld)", st);
    CHECKM(WAIT_FOR(tag_value_json("Saia/plc/Pump", "true"), 2000), "the bridge reads it back");
    st = api("POST", "/connectors/plc/write", "{\"address\":\"R210:ffp\",\"value\":-12.5}", NULL);
    CHECKM(st == 200 && WAIT_FOR(ads_mem_is(&e, "R210", "3355443396"), 2000), "an ffp register is written (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"T3\",\"value\":100}", NULL);
    CHECKM(st == 200 && WAIT_FOR(ads_mem_is(&e, "T3", "100"), 2000), "a timer is written (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"DB10.1\",\"value\":1}", NULL);
    CHECKM(st == 422, "data blocks are read-only (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"R1:ffp\",\"value\":1e30}", NULL);
    CHECKM(st == 422, "a value ffp cannot hold is refused (%ld)", st);
    ads_file(&e, "protect", "");
    sleep_ms(150);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"R1\",\"value\":5}", &res);
    CHECKM(st >= 500 && ads_mem_is(&e, "R1", "1"), "a PLC that wants a password: the write fails (%ld)", st);
    cJSON_Delete(res);
    unlink_in(e.dir, "protect");
    sleep_ms(150);
    put_value("PCD/Out", "-12");
    CHECKM(WAIT_FOR(ads_mem_is(&e, "R200", "4294967284"), 3000), "tag write -> R200");
    UA_Client *ua = ua_connect();
    CHECKM(ua != NULL, "OPC UA client connects");
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        CHECKM(ua_write_double(ua, ns, "Saia/plc/Zone1/Setpoint", 4) == UA_STATUSCODE_GOOD && WAIT_FOR(ads_mem_is(&e, "R201", "40"), 3000),
               "OPC UA write to a point, unscaled into R201");
        CHECKM(ua_write_double(ua, ns, "Saia/plc/Timer", 1) != UA_STATUSCODE_GOOD, "a read-only point refuses writes");
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    st = api("POST", "/bridges", "{\"id\":\"b1\",\"type\":\"saia-to-opcua\",\"source\":{\"connector\":\"plc\",\"points\":[{\"name\":\"X\",\"address\":\"I1\",\"writable\":true}]}}", NULL);
    CHECKM(st == 422, "a writable input point is refused (%ld)", st);

    /* STOP and HALT: degraded and uncertain */
    static const char *const STOPPED[] = {"S", "H"};
    for (size_t i = 0; i < 2; i++) {
        ads_file(&e, "mode", STOPPED[i]);
        CHECKM(WAIT_FOR(connector_state_is("plc", "degraded") && tag_field_is("PCD/Temp", "quality", "uncertain"), 3000), "CPU status %s: degraded, values uncertain", STOPPED[i]);
        ads_file(&e, "mode", "R");
        CHECKM(WAIT_FOR(connector_state_is("plc", "running") && tag_field_is("PCD/Temp", "quality", "good"), 3000), "RUN: running and good again");
    }

    /* lost datagrams: reads are repeated, writes are not */
    ads_file(&e, "lose", "");
    sleep_ms(150);
    double again = ads_stat(&e, "repeated");
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"R7\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "7") && WAIT_FOR(ads_stat(&e, "repeated") > again, 1000), "a lost request is sent again");
    cJSON_Delete(res);
    double writes = ads_stat(&e, "write");
    st = api("POST", "/connectors/slow/write", "{\"address\":\"R7\",\"value\":8}", NULL);
    sleep_ms(150);
    CHECKM(st >= 500 && ads_stat(&e, "write") == writes && ads_mem_is(&e, "R7", "7"), "a lost write fails and is not repeated (%ld)", st);
    unlink_in(e.dir, "lose");

    /* late replies: the sequence number tells them from the answer to another read */
    ads_file(&e, "late", "");
    sleep_ms(150);
    bool wrong = false, timed_out = false;
    for (int i = 0; i < 6; i++) {
        char *rq = gw_printf("{\"addresses\":[\"R%d\"]}", 20 + i), want[16];
        snprintf(want, sizeof want, "%d", 20 + i);
        st = api("POST", "/connectors/slow/read", rq, &res);
        free(rq);
        bool is_good = !read_item_is(res, 0, "bad", NULL);
        timed_out = timed_out || !is_good;
        wrong = wrong || (st == 200 && is_good && !read_item_is(res, 0, "good", want));
        cJSON_Delete(res);
    }
    CHECKM(!wrong && timed_out, "a late reply is not taken for the next one");
    unlink_in(e.dir, "late");

    ads_file(&e, "mute", "");
    CHECKM(WAIT_FOR(connector_state_is("plc", "reconnecting"), 8000), "a PLC that hangs: it reconnects");
    unlink_in(e.dir, "mute");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && tag_field_is("PCD/Temp", "quality", "good"), 8000), "the PLC answers again: running and good");
    stop(&e.pid);
    CHECKM(WAIT_FOR(connector_state_is("plc", "reconnecting"), 8000), "a closed port is noticed");
    CHECKM(saia_emu_start(&e) && WAIT_FOR(connector_state_is("plc", "running"), 8000), "the PLC is back");
    stop(&server_pid);
out:
    stop(&e.pid);
}

/* ---- bacnet: the BACnet/IP device emulator (server/connectors/bacnet/tests/bacnet_emulator.py, Python stdlib
 * only) in a child process, plain and as a device behind a router (no ReadPropertyMultiple,
 * 480-byte APDUs, a long object-list). Driven through files ("poke", "status", "fault",
 * "mute"); it writes "mem.json" and "stats.json". */

static bool bacnet_emu_start(ads_emu *e, int port, char *const *extra) {
    char ps[16], log[340];
    snprintf(ps, sizeof ps, "%d", port);
    snprintf(log, sizeof log, "%s/emulator.log", e->dir);
    char *script = gw_printf("%s/bacnet/tests/bacnet_emulator.py", CONNECTORS_DIR);
    char *argv[16] = {"/usr/bin/python3", "-I", script, ps, e->dir};
    int n = 5;
    for (; extra && *extra && n < 15; extra++) argv[n++] = *extra;
    argv[n] = NULL;
    e->pid = spawn(argv, log);
    free(script);
    if (e->pid <= 0) return false;
    /* UDP: the emulator is up once it writes its stats */
    bool up = WAIT_FOR(ads_stat(e, "datagrams") >= 0 || waitpid(e->pid, NULL, WNOHANG) != 0, 15000) &&
              ads_stat(e, "datagrams") >= 0;
    if (!up) stop(&e->pid);
    return up;
}

static double bacnet_mem(ads_emu *e, const char *object) {
    cJSON *m = ads_json(e, "mem.json");
    double d = gw_json_num(m, object, -1e9);
    cJSON_Delete(m);
    return d;
}

static bool bacnet_browse(const char *conn, const char *filter, double *total, char **first) {
    char *esc = url_escape(filter), *p = gw_printf("/connectors/%s/browse?filter=%s", conn, esc);
    cJSON *res = NULL;
    long st = api("GET", p, NULL, &res);
    free(esc);
    free(p);
    *total = gw_json_num(res, "total", -1);
    const cJSON *it = cJSON_GetArrayItem(cJSON_GetObjectItem(res, "items"), 0);
    *first = it ? gw_printf("%s|%s|%s", gw_json_str(it, "address", ""), gw_json_str(it, "name", ""),
                            gw_json_str(it, "datatype", "")) : strdup("");
    cJSON_Delete(res);
    return st == 200;
}

static void test_bacnet(void) {
    if (access("/usr/bin/python3", X_OK)) {
        fprintf(stderr, "SKIP test_bacnet: no /usr/bin/python3\n");
        return;
    }
    ads_emu e = {0}, r = {0};
    snprintf(e.dir, sizeof e.dir, "%s/bacnet", workdir);
    snprintf(r.dir, sizeof r.dir, "%s/bacnet-routed", workdir);
    mkdir(e.dir, 0755);
    mkdir(r.dir, 0755);
    char *routed[] = {"--network", "5", "--mac", "0a", "--no-rpm", "--max-apdu", "480", "--objects", "150", NULL};
    bool listening = bacnet_emu_start(&e, bacnet_port, NULL) && bacnet_emu_start(&r, bacnet_port + 1, routed);
    CHECKM(listening, "bacnet emulators listen on %d and %d", bacnet_port, bacnet_port + 1);
    if (!listening) goto out;
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"tags\":[{\"name\":\"BN/Temp\",\"datatype\":\"double\"},{\"name\":\"BN/Fan\",\"datatype\":\"bool\"},"
        "{\"name\":\"BN/Speed\",\"datatype\":\"uint32\"},{\"name\":\"BN/Out\",\"datatype\":\"double\"},"
        "{\"name\":\"BN/Routed\",\"datatype\":\"double\"}],"
        "\"connectors\":[{\"id\":\"bn\",\"kind\":\"bacnet\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
        "\"timeout_ms\":300,\"poll_interval_ms\":100,\"status_interval_ms\":200,\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}},"
        "{\"id\":\"bnr\",\"kind\":\"bacnet\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"network\":5,\"mac\":\"0a\","
        "\"device_instance\":1234,\"timeout_ms\":300,\"poll_interval_ms\":100}}],"
        "\"routes\":[{\"id\":\"temp\",\"source\":\"bn:ai:0\",\"target\":\"tag:BN/Temp\"},"
        "{\"id\":\"fan\",\"source\":\"bn:binary-input:0\",\"target\":\"tag:BN/Fan\"},"
        "{\"id\":\"speed\",\"source\":\"bn:msv:0\",\"target\":\"tag:BN/Speed\"},"
        "{\"id\":\"routed\",\"source\":\"bnr:ai:2\",\"target\":\"tag:BN/Routed\"},"
        "{\"id\":\"out\",\"source\":\"tag:BN/Out\",\"target\":\"bn:av:5\"}],"
        "\"bridges\":[{\"id\":\"ahu\",\"type\":\"bacnet-to-opcua\",\"source\":{\"connector\":\"bn\",\"poll_interval_ms\":100,"
        "\"points\":[{\"name\":\"Zone/Temp\",\"address\":\"ai:0\",\"unit\":\"degC\"},"
        "{\"name\":\"Zone/Setpoint\",\"address\":\"av:0\",\"writable\":true},"
        "{\"name\":\"Fan\",\"address\":\"bo:0\",\"writable\":true},{\"name\":\"Speed\",\"address\":\"msv:0\"},"
        "{\"name\":\"Name\",\"address\":\"device:1234.object-name\"},"
        "{\"name\":\"Pressure\",\"address\":\"ai:3\",\"scale\":0.001}]}}]}}",
        HUB_AUTH, bacnet_port, bacnet_port + 1);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("bn", "running") && connector_state_is("bnr", "running"), 10000),
           "bacnet connectors connect: direct, and through a router");
    CHECKM(ads_stat(&e, "who_is") >= 1 && ads_stat(&r, "who_is") == 0, "Who-Is finds the device; device_instance skips it");
    CHECKM(WAIT_FOR(tag_num("BN/Temp") == 21.5 && tag_value_json("BN/Fan", "true") && tag_num("BN/Speed") == 2, 4000),
           "analog, binary and multi-state present values -> tags (%g)", tag_num("BN/Temp"));
    CHECKM(WAIT_FOR(tag_num("BN/Routed") == 55, 4000), "a device behind a router (%g)", tag_num("BN/Routed"));
    CHECKM(ads_stat(&r, "routed") > 0 && ads_stat(&r, "rejected") >= 1 && ads_stat(&r, "rp") > 0,
           "DNET/DADR reach it; ReadPropertyMultiple refused, ReadProperty used");
    CHECKM(WAIT_FOR(ads_stat(&e, "rpm") > 0, 2000), "the direct device is read with ReadPropertyMultiple");
    CHECKM(WAIT_FOR(tag_num("BACnet/bn/Zone/Temp") == 21.5 && tag_value_json("BACnet/bn/Name", "\"Emulated AHU\"") &&
                        tag_num("BACnet/bn/Speed") == 2 && tag_value_json("BACnet/bn/Fan", "false"),
                    3000),
           "bridge points -> tags");
    CHECKM(WAIT_FOR(fabs(tag_num("BACnet/bn/Pressure") - 1.01325) < 1e-6, 3000), "a scaled point (%g)",
           tag_num("BACnet/bn/Pressure"));
    CHECKM(tag_field_is("BACnet/bn/Zone/Temp", "datatype", "float") && tag_field_is("BACnet/bn/Zone/Temp", "unit", "degC") &&
               tag_field_is("BACnet/bn/Fan", "datatype", "bool") && tag_field_is("BACnet/bn/Speed", "datatype", "uint32") &&
               tag_field_is("BACnet/bn/Name", "datatype", "string") && tag_field_is("BACnet/bn/Pressure", "datatype", "double"),
           "point datatypes from the object type and property");
    CHECKM(tag_field_is("BACnet/bn/Zone/Setpoint", "access", "readwrite") && tag_field_is("BACnet/bn/Zone/Temp", "access", "read"),
           "writable points readwrite, inputs read-only");

    ads_file(&e, "poke", "ai:0 23.5\nbi:0 0\n");
    CHECKM(WAIT_FOR(tag_num("BN/Temp") == 23.5 && tag_value_json("BN/Fan", "false"), 3000), "device changes are polled");

    cJSON *res = NULL;
    long st = api("POST", "/connectors/bn/read",
                  "{\"addresses\":[\"av:0\",\"ai:9\",\"msv:0.state-text\",\"msv:0.state-text[3]\",\"ai:1.status-flags\","
                  "\"integer-value:0\",\"characterstring-value:0\",\"ai:1.units\",\"ai:1.high-limit\",\"device:1234.object-list[0]\"]}",
                  &res);
    CHECKM(st == 200, "batched read (%ld)", st);
    CHECKM(read_item_is(res, 0, "good", "12.5") && read_item_is(res, 1, "bad", NULL) &&
               read_item_is(res, 8, "bad", NULL),
           "an unknown object and an unknown property are bad, the rest of the batch good");
    CHECKM(refusal_is_quarantined("bn", "ai:9"), "a refused address is quarantined");
    CHECKM(read_item_is(res, 2, "good", "[\"Off\",\"Low\",\"High\"]") && read_item_is(res, 3, "good", "\"High\"") &&
               read_item_is(res, 4, "good", "[false,false,false,false]"),
           "arrays, array elements and bit strings");
    CHECKM(read_item_is(res, 5, "good", "-5") && read_item_is(res, 6, "good", "\"Line 1\"") &&
               read_item_is(res, 7, "good", "62") && read_item_is(res, 9, "good", "25"),
           "signed, character string, enumerated, the length of the object-list");
    cJSON_Delete(res);
    st = api("POST", "/connectors/bn/read", "{\"addresses\":[\"ai:0\",\"nope:1\"]}", NULL);
    CHECKM(st == 422, "a malformed address is refused (%ld)", st);

    /* writes: priority, relinquish, refusals */
    st = api("POST", "/connectors/bn/write", "{\"address\":\"av:1\",\"value\":33.5,\"options\":{\"priority\":8}}", NULL);
    CHECKM(st == 200 && WAIT_FOR(bacnet_mem(&e, "analog-value:1") == 33.5 && ads_stat(&e, "last_priority") == 8, 2000),
           "a present-value write at priority 8 (%ld)", st);
    st = api("POST", "/connectors/bn/write", "{\"address\":\"av:1\",\"value\":null,\"options\":{\"priority\":8}}", NULL);
    CHECKM(st == 200 && WAIT_FOR(bacnet_mem(&e, "analog-value:1") == 0, 2000), "null relinquishes the priority (%ld)", st);
    st = api("POST", "/connectors/bn/write", "{\"address\":\"bv:2\",\"value\":true}", NULL);
    CHECKM(st == 200 && WAIT_FOR(bacnet_mem(&e, "binary-value:2") == 1 && ads_stat(&e, "last_priority") == 16, 2000),
           "a binary value, at the default priority 16 (%ld)", st);
    st = api("POST", "/connectors/bn/write", "{\"address\":\"av:3.object-name\",\"value\":\"Renamed\"}", NULL);
    CHECKM(st == 200, "a property other than present-value (%ld)", st);
    st = api("POST", "/connectors/bn/write", "{\"address\":\"msv:0\",\"value\":9}", NULL);
    CHECKM(st == 502, "the device refuses a state out of range (%ld)", st);
    st = api("POST", "/connectors/bn/write", "{\"address\":\"ai:0\",\"value\":1}", NULL);
    CHECKM(st == 422, "an input's present value is read-only (%ld)", st);
    st = api("POST", "/connectors/bn/write", "{\"address\":\"bo:0\",\"value\":\"on\"}", NULL);
    CHECKM(st == 422, "a value of the wrong type is refused (%ld)", st);
    put_value("BN/Out", "7.5");
    CHECKM(WAIT_FOR(bacnet_mem(&e, "analog-value:5") == 7.5, 3000), "tag write -> av:5");
    UA_Client *ua = ua_connect();
    CHECKM(ua != NULL, "OPC UA client connects");
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        UA_Float sp = 19.5f; /* the point is a float, as the analog value is */
        UA_Variant v;
        UA_Variant_setScalar(&v, &sp, &UA_TYPES[UA_TYPES_FLOAT]);
        CHECKM(UA_Client_writeValueAttribute(ua, UA_NODEID_STRING(ns, "BACnet/bn/Zone/Setpoint"), &v) == UA_STATUSCODE_GOOD,
               "OPC UA write (Float) to a point");
        CHECKM(WAIT_FOR(bacnet_mem(&e, "analog-value:0") == 19.5, 3000), "written to av:0");
        CHECKM(ua_write_double(ua, ns, "BACnet/bn/Zone/Temp", 1) != UA_STATUSCODE_GOOD, "a read-only point refuses writes");
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    st = api("POST", "/bridges", "{\"id\":\"b1\",\"type\":\"bacnet-to-opcua\",\"source\":{\"connector\":\"bn\",\"points\":[{\"name\":\"X\",\"address\":\"ai:1.status-flags\"}]}}", NULL);
    CHECKM(st == 422, "a point of unknown type needs a datatype (%ld)", st);
    st = api("POST", "/connectors", "{\"id\":\"nohost\",\"kind\":\"bacnet\",\"config\":{\"port\":47808}}", NULL);
    CHECKM(st == 422, "a connector without a host is refused (%ld)", st);
    st = api("POST", "/connectors", "{\"id\":\"nomac\",\"kind\":\"bacnet\",\"config\":{\"host\":\"127.0.0.1\",\"network\":5}}", NULL);
    CHECKM(st == 422, "a routed device needs mac (%ld)", st);

    /* browse: the object-list with names, from memory after the first time */
    double total;
    char *first = NULL;
    CHECKM(bacnet_browse("bn", "", &total, &first) && total == 25, "browse lists the device's objects (%g)", total);
    free(first);
    CHECKM(bacnet_browse("bn", "temperature 2", &total, &first) && total == 1 && !strcmp(first, "analog-input:2|Temperature 2|float"),
           "browse filters by name (%s)", first);
    free(first);
    double aborted = ads_stat(&r, "aborted");
    CHECKM(bacnet_browse("bnr", "extra value 249", &total, &first) && total == 1 && strstr(first, "analog-value:249|"),
           "a long object-list (175 objects, 480-byte APDUs) is read element by element (%s)", first);
    free(first);
    CHECKM(WAIT_FOR(ads_stat(&r, "aborted") > aborted, 2000), "... after the whole list was aborted (segmentation not supported)");

    /* status flags and system status */
    ads_file(&e, "fault", "analog-input:0\n");
    CHECKM(WAIT_FOR(tag_field_is("BN/Temp", "quality", "uncertain"), 3000), "an object in fault: uncertain");
    unlink_in(e.dir, "fault");
    CHECKM(WAIT_FOR(tag_field_is("BN/Temp", "quality", "good"), 3000), "fault cleared: good");
    ads_file(&e, "status", "4");
    CHECKM(WAIT_FOR(connector_state_is("bn", "degraded"), 3000), "a non-operational device degrades the connector");
    CHECKM(WAIT_FOR(tag_field_is("BN/Fan", "quality", "uncertain"), 3000), "... and values are uncertain");
    unlink_in(e.dir, "status");
    CHECKM(WAIT_FOR(connector_state_is("bn", "running") && tag_field_is("BN/Fan", "quality", "good"), 3000),
           "operational: running and good again");

    /* a device that hangs: timeouts degrade, then the connector gives up and reconnects */
    ads_file(&e, "mute", "");
    CHECKM(WAIT_FOR(!connector_state_is("bn", "running"), 3000), "timeouts degrade the connector");
    CHECKM(WAIT_FOR(connector_error_has("bn", "timed out") || connector_state_is("bn", "reconnecting"), 6000),
           "after 3 timeouts it gives up and reconnects");
    unlink_in(e.dir, "mute");
    CHECKM(WAIT_FOR(connector_state_is("bn", "running") && tag_field_is("BN/Temp", "quality", "good"), 6000),
           "the device answers again: running and good");
    CHECKM(connector_state_is("bnr", "running"), "the routed connector stays up");
    stop(&server_pid);
out:
    stop(&e.pid);
    stop(&r.pid);
}

/* ---- pccc: the SLC 500 / MicroLogix emulator (server/connectors/pccc/tests/pccc_emulator.py, Python stdlib
 * only) in a child process: PCCC over EtherNet/IP, over a CIP connection or unconnected.
 * Driven through files ("poke", "mode", "fault", "mute", "drop"); it writes "mem.json" (the
 * data files, T/C/R elements as [control, PRE, ACC]) and "stats.json". */

static bool pccc_emu_start(ads_emu *e, int port, char *const *extra) {
    char ps[16], log[340];
    snprintf(ps, sizeof ps, "%d", port);
    snprintf(log, sizeof log, "%s/emulator.log", e->dir);
    char *script = gw_printf("%s/pccc/tests/pccc_emulator.py", CONNECTORS_DIR);
    char *argv[16] = {"/usr/bin/python3", "-I", script, ps, e->dir};
    int n = 5;
    for (; extra && *extra && n < 15; extra++) argv[n++] = *extra;
    argv[n] = NULL;
    e->pid = spawn(argv, log);
    free(script);
    if (e->pid <= 0) return false;
    bool up = WAIT_FOR(port_open(port) || waitpid(e->pid, NULL, WNOHANG) != 0, 15000) && port_open(port);
    if (!up) stop(&e->pid);
    return up;
}

/* An element of a data file in mem.json; for T/C/R, member 1 is PRE and 2 is ACC */
static const cJSON *pccc_item(cJSON *m, const char *file, int element, int member) {
    const cJSON *it = cJSON_GetArrayItem(cJSON_GetObjectItem(m, file), element);
    return member >= 0 ? cJSON_GetArrayItem(it, member) : it;
}

static double pccc_mem(ads_emu *e, const char *file, int element, int member) {
    cJSON *m = ads_json(e, "mem.json");
    const cJSON *it = pccc_item(m, file, element, member);
    double d = cJSON_IsNumber(it) ? it->valuedouble : -1e9;
    cJSON_Delete(m);
    return d;
}

static bool pccc_mem_str(ads_emu *e, const char *file, int element, const char *want) {
    cJSON *m = ads_json(e, "mem.json");
    const cJSON *it = pccc_item(m, file, element, -1);
    bool ok = cJSON_IsString(it) && !strcmp(it->valuestring, want);
    cJSON_Delete(m);
    return ok;
}

static void test_pccc(void) {
    if (access("/usr/bin/python3", X_OK)) {
        fprintf(stderr, "SKIP test_pccc: no /usr/bin/python3\n");
        return;
    }
    ads_emu e = {0}, u = {0};
    snprintf(e.dir, sizeof e.dir, "%s/pccc", workdir);
    snprintf(u.dir, sizeof u.dir, "%s/pccc-unconnected", workdir);
    mkdir(e.dir, 0755);
    mkdir(u.dir, 0755);
    char *small[] = {"--no-connected", "--max-bytes", "40", NULL};
    bool listening = pccc_emu_start(&e, pccc_port, NULL) && pccc_emu_start(&u, pccc_port + 1, small);
    CHECKM(listening, "pccc emulators listen on %d and %d", pccc_port, pccc_port + 1);
    if (!listening) goto out;
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"tags\":[{\"name\":\"PC/Count\",\"datatype\":\"double\"},{\"name\":\"PC/Bit\",\"datatype\":\"bool\"},"
        "{\"name\":\"PC/Temp\",\"datatype\":\"double\"},{\"name\":\"PC/Acc\",\"datatype\":\"double\"},"
        "{\"name\":\"PC/Far\",\"datatype\":\"double\"},{\"name\":\"PC/Out\",\"datatype\":\"double\"}],"
        "\"connectors\":[{\"id\":\"pc\",\"kind\":\"pccc\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
        "\"timeout_ms\":300,\"poll_interval_ms\":100,\"status_interval_ms\":200,\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}},"
        "{\"id\":\"pu\",\"kind\":\"pccc\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"connected\":false,"
        "\"max_gap\":40,\"timeout_ms\":300,\"poll_interval_ms\":100}},"
        "{\"id\":\"pbad\",\"kind\":\"pccc\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"timeout_ms\":300,"
        "\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}}],"
        "\"routes\":[{\"id\":\"count\",\"source\":\"pc:N7:0\",\"target\":\"tag:PC/Count\"},"
        "{\"id\":\"bit\",\"source\":\"pc:B3/28\",\"target\":\"tag:PC/Bit\"},"
        "{\"id\":\"temp\",\"source\":\"pc:F8:0\",\"target\":\"tag:PC/Temp\"},"
        "{\"id\":\"acc\",\"source\":\"pc:T4:0.ACC\",\"target\":\"tag:PC/Acc\"},"
        "{\"id\":\"far\",\"source\":\"pu:N12:299\",\"target\":\"tag:PC/Far\"},"
        "{\"id\":\"out\",\"source\":\"tag:PC/Out\",\"target\":\"pc:N7:10\"}],"
        "\"bridges\":[{\"id\":\"line\",\"type\":\"pccc-to-opcua\",\"source\":{\"connector\":\"pc\",\"poll_interval_ms\":100,"
        "\"points\":[{\"name\":\"Count\",\"address\":\"N7:0\",\"unit\":\"pcs\"},"
        "{\"name\":\"Speed\",\"address\":\"F8:1\",\"writable\":true},"
        "{\"name\":\"Done\",\"address\":\"T4:0/DN\"},{\"name\":\"Name\",\"address\":\"ST10:0\"},"
        "{\"name\":\"Total\",\"address\":\"L9:0\"},"
        "{\"name\":\"Level\",\"address\":\"N7:2\",\"scale\":0.1}]}}]}}",
        HUB_AUTH, pccc_port, pccc_port + 1, pccc_port + 1);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("pc", "running") && connector_state_is("pu", "running"), 10000),
           "pccc connectors connect: over a CIP connection, and unconnected");
    CHECKM(ads_stat(&e, "forward_open") >= 1 && ads_stat(&u, "forward_open") == 0 && ads_stat(&u, "sessions") >= 1,
           "Forward Open for the connected one only");
    CHECKM(WAIT_FOR(connector_error_has("pbad", "set connected to false"), 4000),
           "a processor without CIP connections: the error says to set connected to false");
    CHECKM(WAIT_FOR(tag_num("PC/Count") == 123 && tag_value_json("PC/Bit", "true") && tag_num("PC/Temp") == 21.5 &&
                        tag_num("PC/Acc") == 25,
                    4000),
           "integer, bit, float and timer accumulator -> tags (%g)", tag_num("PC/Count"));
    CHECKM(WAIT_FOR(tag_num("PC/Far") == 777, 4000), "an element above 254, unconnected (%g)", tag_num("PC/Far"));
    CHECKM(WAIT_FOR(ads_stat(&e, "unit") > 0 && ads_stat(&u, "rr") > 0 && ads_stat(&e, "rr") > 0, 2000),
           "connected data for the reads, unconnected for the unconnected one");
    CHECKM(WAIT_FOR(tag_num("PCCC/pc/Count") == 123 && tag_value_json("PCCC/pc/Name", "\"Line 1\"") &&
                        tag_value_json("PCCC/pc/Done", "false") && tag_num("PCCC/pc/Total") == 100000,
                    3000),
           "bridge points -> tags");
    CHECKM(WAIT_FOR(fabs(tag_num("PCCC/pc/Level") - 4.0) < 1e-9, 3000), "a scaled point (%g)", tag_num("PCCC/pc/Level"));
    CHECKM(tag_field_is("PCCC/pc/Count", "datatype", "int16") && tag_field_is("PCCC/pc/Count", "unit", "pcs") &&
               tag_field_is("PCCC/pc/Speed", "datatype", "float") && tag_field_is("PCCC/pc/Done", "datatype", "bool") &&
               tag_field_is("PCCC/pc/Name", "datatype", "string") && tag_field_is("PCCC/pc/Total", "datatype", "int32") &&
               tag_field_is("PCCC/pc/Level", "datatype", "double"),
           "point datatypes from the file type");
    CHECKM(tag_field_is("PCCC/pc/Speed", "access", "readwrite") && tag_field_is("PCCC/pc/Count", "access", "read"),
           "writable points readwrite, the rest read-only");

    ads_file(&e, "poke", "N7:0 456\nB3:1 0\n");
    CHECKM(WAIT_FOR(tag_num("PC/Count") == 456 && tag_value_json("PC/Bit", "false"), 3000), "processor changes are polled");

    cJSON *res = NULL;
    long st = api("POST", "/connectors/pc/read",
                  "{\"addresses\":[\"N7:1\",\"N7:200\",\"N7:2/3\",\"L9:0\",\"ST10:0\",\"A11:0\",\"C5:0.PRE\",\"C5:0/CU\","
                  "\"R6:0.LEN\",\"R6:0/DN\",\"S:1\",\"O:0/2\",\"I:0\",\"F8:1\",\"N20:0\"]}",
                  &res);
    CHECKM(st == 200, "batched read (%ld)", st);
    CHECKM(read_item_is(res, 0, "good", "-5") && read_item_is(res, 1, "bad", NULL) && read_item_is(res, 14, "bad", NULL),
           "an element past the end and a missing file are bad, the rest of the batch good");
    CHECKM(refusal_is_quarantined("pc", "N7:200"), "a refused address is quarantined");
    CHECKM(read_item_is(res, 2, "good", "true") && read_item_is(res, 3, "good", "100000") &&
               read_item_is(res, 4, "good", "\"Line 1\"") && read_item_is(res, 5, "good", "\"OK\""),
           "bits, long, string and ASCII");
    CHECKM(read_item_is(res, 6, "good", "10") && read_item_is(res, 7, "good", "true") && read_item_is(res, 8, "good", "8") &&
               read_item_is(res, 9, "good", "true"),
           "counter and control members and bits");
    CHECKM(read_item_is(res, 10, "good", "30") && read_item_is(res, 11, "good", "true") &&
               read_item_is(res, 12, "good", "3") && read_item_is(res, 13, "good", "-1.25"),
           "status, output and input files");
    cJSON_Delete(res);
    CHECKM(ads_stat(&e, "max_read") > 2, "contiguous elements are read in one request (%g bytes)", ads_stat(&e, "max_read"));
    double refused = ads_stat(&u, "refused");
    st = api("POST", "/connectors/pu/read", "{\"addresses\":[\"N7:0\",\"N7:30\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "123") && read_item_is(res, 1, "good", "0"),
           "a batch the processor refuses (62 bytes, it takes 40) is read element by element (%ld)", st);
    cJSON_Delete(res);
    CHECKM(WAIT_FOR(ads_stat(&u, "refused") > refused, 2000) && ads_stat(&u, "max_read") <= 40, "... after the refusal");
    st = api("POST", "/connectors/pc/read", "{\"addresses\":[\"N7:0\",\"Q7:1\"]}", NULL);
    CHECKM(st == 422, "a malformed address is refused (%ld)", st);

    /* writes: values, masked bits, members, refusals */
    st = api("POST", "/connectors/pc/write", "{\"address\":\"N7:5\",\"value\":-1234}", NULL);
    CHECKM(st == 200 && WAIT_FOR(pccc_mem(&e, "N7", 5, -1) == -1234, 2000), "an integer write (%ld)", st);
    double masked = ads_stat(&e, "masked");
    st = api("POST", "/connectors/pc/write", "{\"address\":\"N7:2/0\",\"value\":true}", NULL);
    CHECKM(st == 200 && WAIT_FOR(pccc_mem(&e, "N7", 2, -1) == 41 && ads_stat(&e, "masked") > masked, 2000),
           "a bit is a masked write and leaves the others (%ld)", st);
    st = api("POST", "/connectors/pc/write", "{\"address\":\"F8:3\",\"value\":2.5}", NULL);
    CHECKM(st == 200 && WAIT_FOR(pccc_mem(&e, "F8", 3, -1) == 2.5, 2000), "a float write (%ld)", st);
    st = api("POST", "/connectors/pc/write", "{\"address\":\"L9:1\",\"value\":-70000}", NULL);
    CHECKM(st == 200 && WAIT_FOR(pccc_mem(&e, "L9", 1, -1) == -70000, 2000), "a long write (%ld)", st);
    st = api("POST", "/connectors/pc/write", "{\"address\":\"ST10:1\",\"value\":\"Hello\"}", NULL);
    CHECKM(st == 200 && WAIT_FOR(pccc_mem_str(&e, "ST10", 1, "Hello"), 2000), "a string write (%ld)", st);
    st = api("POST", "/connectors/pc/write", "{\"address\":\"T4:0.PRE\",\"value\":200}", NULL);
    CHECKM(st == 200 && WAIT_FOR(pccc_mem(&e, "T4", 0, 1) == 200 && pccc_mem(&e, "T4", 0, 2) == 25, 2000),
           "a timer preset, the accumulator untouched (%ld)", st);
    st = api("POST", "/connectors/pc/write", "{\"address\":\"I:0\",\"value\":1}", NULL);
    CHECKM(st == 422, "the input file is read-only (%ld)", st);
    st = api("POST", "/connectors/pc/write", "{\"address\":\"T4:0/DN\",\"value\":true}", NULL);
    CHECKM(st == 422, "a timer status bit is read-only (%ld)", st);
    st = api("POST", "/connectors/pc/write", "{\"address\":\"N7:0\",\"value\":40000}", NULL);
    CHECKM(st == 422, "a value out of the INT range is refused (%ld)", st);
    st = api("POST", "/connectors/pc/write", "{\"address\":\"N7:500\",\"value\":1}", NULL);
    CHECKM(st == 502, "the processor refuses an element past the end (%ld)", st);
    put_value("PC/Out", "42");
    CHECKM(WAIT_FOR(pccc_mem(&e, "N7", 10, -1) == 42, 3000), "tag write -> N7:10");
    UA_Client *ua = ua_connect();
    CHECKM(ua != NULL, "OPC UA client connects");
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        UA_Float sp = 3.5f;
        UA_Variant v;
        UA_Variant_setScalar(&v, &sp, &UA_TYPES[UA_TYPES_FLOAT]);
        CHECKM(UA_Client_writeValueAttribute(ua, UA_NODEID_STRING(ns, "PCCC/pc/Speed"), &v) == UA_STATUSCODE_GOOD,
               "OPC UA write (Float) to a point");
        CHECKM(WAIT_FOR(pccc_mem(&e, "F8", 1, -1) == 3.5, 3000), "written to F8:1");
        CHECKM(ua_write_double(ua, ns, "PCCC/pc/Count", 1) != UA_STATUSCODE_GOOD, "a read-only point refuses writes");
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    st = api("POST", "/connectors", "{\"id\":\"nohost\",\"kind\":\"pccc\",\"config\":{\"port\":44818}}", NULL);
    CHECKM(st == 422, "a connector without a host is refused (%ld)", st);
    st = api("POST", "/connectors", "{\"id\":\"big\",\"kind\":\"pccc\",\"config\":{\"host\":\"127.0.0.1\",\"max_bytes\":500}}", NULL);
    CHECKM(st == 422, "max_bytes above 236 is refused (%ld)", st);

    /* the processor's mode and faults */
    ads_file(&e, "mode", "program");
    CHECKM(WAIT_FOR(connector_state_is("pc", "degraded"), 3000), "program mode degrades the connector");
    CHECKM(WAIT_FOR(tag_field_is("PC/Count", "quality", "uncertain"), 3000), "... and values are uncertain");
    unlink_in(e.dir, "mode");
    CHECKM(WAIT_FOR(connector_state_is("pc", "running") && tag_field_is("PC/Count", "quality", "good"), 3000),
           "run mode: running and good again");
    ads_file(&e, "fault", "");
    CHECKM(WAIT_FOR(connector_state_is("pc", "degraded") && connector_error_has("pc", "major error"), 3000),
           "a major fault degrades the connector");
    unlink_in(e.dir, "fault");
    CHECKM(WAIT_FOR(connector_state_is("pc", "running"), 3000), "fault cleared: running");

    /* a broken connection is reopened and the request repeated */
    double opens = ads_stat(&e, "forward_open");
    ads_file(&e, "drop", "");
    CHECKM(WAIT_FOR(ads_stat(&e, "forward_open") > opens, 4000), "a dropped connection is opened again");
    ads_file(&e, "poke", "N7:0 789\n");
    CHECKM(WAIT_FOR(tag_num("PC/Count") == 789 && tag_field_is("PC/Count", "quality", "good"), 4000),
           "... and polling goes on");

    /* a processor that hangs: timeouts degrade, then the connector gives up and reconnects */
    ads_file(&e, "mute", "");
    CHECKM(WAIT_FOR(!connector_state_is("pc", "running"), 3000), "timeouts degrade the connector");
    CHECKM(WAIT_FOR(connector_error_has("pc", "timed out") || connector_state_is("pc", "reconnecting"), 6000),
           "after 3 timeouts it gives up and reconnects");
    unlink_in(e.dir, "mute");
    CHECKM(WAIT_FOR(connector_state_is("pc", "running") && tag_field_is("PC/Count", "quality", "good"), 6000),
           "the processor answers again: running and good");
    CHECKM(connector_state_is("pu", "running"), "the unconnected connector stays up");
    stop(&server_pid);
out:
    stop(&e.pid);
    stop(&u.pid);
}

/* ---- cip: the Logix emulator (server/connectors/cip/tests/cip_emulator.py, Python stdlib only) in a child
 * process: EtherNet/IP behind a route path "1,0". Driven through files ("poke", "mode",
 * "fault", "mute", "nomsp", "drop"); it writes "tags.json" and "stats.json". */

static bool cip_emu_start(ads_emu *e) {
    char port[16], log[340];
    snprintf(port, sizeof port, "%d", cip_port);
    snprintf(log, sizeof log, "%s/emulator.log", e->dir);
    char *script = gw_printf("%s/cip/tests/cip_emulator.py", CONNECTORS_DIR);
    char *argv[] = {"/usr/bin/python3", "-I", script, port, e->dir, NULL};
    e->pid = spawn(argv, log);
    free(script);
    if (e->pid <= 0) return false;
    bool up = WAIT_FOR(port_open(cip_port) || waitpid(e->pid, NULL, WNOHANG) != 0, 15000) && port_open(cip_port);
    if (!up) stop(&e->pid);
    return up;
}

/* Whether tag name in the emulator's tags.json equals the JSON value */
static bool cip_tag_is(ads_emu *e, const char *name, const char *value_json) {
    cJSON *m = ads_json(e, "tags.json");
    cJSON *w = cJSON_Parse(value_json);
    bool ok = cJSON_Compare(cJSON_GetObjectItem(m, name), w, true);
    cJSON_Delete(w);
    cJSON_Delete(m);
    return ok;
}

static void test_cip(void) {
    if (access("/usr/bin/python3", X_OK)) {
        fprintf(stderr, "SKIP test_cip: no /usr/bin/python3\n");
        return;
    }
    ads_emu e = {0};
    snprintf(e.dir, sizeof e.dir, "%s/cip", workdir);
    mkdir(e.dir, 0755);
    bool listening = cip_emu_start(&e);
    CHECKM(listening, "cip emulator listens on %d", cip_port);
    if (!listening) return;
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s"
        "\"tags\":[{\"name\":\"CIP/Speed\",\"datatype\":\"double\"},{\"name\":\"CIP/Flag\",\"datatype\":\"bool\"},"
        "{\"name\":\"CIP/Motor\",\"datatype\":\"double\"},{\"name\":\"CIP/Out\",\"datatype\":\"int32\"},"
        "{\"name\":\"CIP/Main\",\"datatype\":\"int32\"}],"
        "\"connectors\":[{\"id\":\"plc\",\"kind\":\"cip\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,"
        "\"timeout_ms\":300,\"poll_interval_ms\":100,\"status_interval_ms\":200,\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}},"
        "{\"id\":\"wrong\",\"kind\":\"cip\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"path\":\"1,3\","
        "\"timeout_ms\":300,\"reconnect\":{\"initial_ms\":200,\"max_ms\":400}}}],"
        "\"routes\":[{\"id\":\"speed\",\"source\":\"plc:Speed\",\"target\":\"tag:CIP/Speed\"},"
        "{\"id\":\"flag\",\"source\":\"plc:Flag\",\"target\":\"tag:CIP/Flag\"},"
        "{\"id\":\"motor\",\"source\":\"plc:Motor1.Speed\",\"target\":\"tag:CIP/Motor\"},"
        "{\"id\":\"main\",\"source\":\"plc:Program:Main.Count\",\"target\":\"tag:CIP/Main\"},"
        "{\"id\":\"out\",\"source\":\"tag:CIP/Out\",\"target\":\"plc:Setpoint\"}],"
        "\"bridges\":[{\"id\":\"line\",\"type\":\"cip-to-opcua\",\"source\":{\"connector\":\"plc\",\"poll_interval_ms\":100,"
        "\"points\":[{\"name\":\"Motor/Speed\",\"address\":\"Motor1.Speed\",\"unit\":\"rpm\"},"
        "{\"name\":\"Motor/Running\",\"address\":\"Motor1.Running:BOOL\",\"writable\":true},"
        "{\"name\":\"Count\",\"address\":\"Count\",\"scale\":0.5,\"writable\":true},"
        "{\"name\":\"Bit3\",\"address\":\"Status.0\"},"
        "{\"name\":\"Label\",\"address\":\"Name:STRING\",\"writable\":true},"
        "{\"name\":\"Speeds\",\"address\":\"Speeds[0]{10}\"}]}}]}}",
        HUB_AUTH, cip_port, cip_port);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 10000), "the cip connector registers a session");
    CHECKM(WAIT_FOR(connector_error_has("wrong", "path"), 4000), "a wrong route path is reported");
    CHECKM(WAIT_FOR(tag_num("CIP/Speed") == 12.5, 4000), "REAL -> tag (%g)", tag_num("CIP/Speed"));
    CHECKM(WAIT_FOR(tag_value_json("CIP/Flag", "true"), 2000), "BOOL -> tag");
    CHECKM(WAIT_FOR(tag_num("CIP/Motor") == 1450, 2000), "a structure member -> tag (%g)", tag_num("CIP/Motor"));
    CHECKM(WAIT_FOR(tag_num("CIP/Main") == 7, 2000), "a program tag -> tag");
    CHECKM(WAIT_FOR(tag_num("CIP/plc/Motor/Speed") == 1450 && tag_value_json("CIP/plc/Motor/Running", "true") &&
                        tag_num("CIP/plc/Count") == 21 && tag_value_json("CIP/plc/Bit3", "true") &&
                        tag_value_json("CIP/plc/Label", "\"Line 1\"") &&
                        tag_value_json("CIP/plc/Speeds", "[0,10,20,30,40,50,60,70,80,90]"),
                    4000),
           "bridge points: member, BOOL member, scaled DINT, bit, STRING, array");
    CHECKM(tag_field_is("CIP/plc/Motor/Speed", "unit", "rpm") && tag_field_is("CIP/plc/Motor/Speed", "datatype", "double"),
           "bridge point unit and datatype");
    CHECKM(WAIT_FOR(ads_stat(&e, "msp") >= 1, 2000), "reads are batched in Multiple Service Packets");

    ads_file(&e, "poke", "Speed 15.0\nCount 99\n");
    CHECKM(WAIT_FOR(tag_num("CIP/Speed") == 15 && tag_num("CIP/plc/Count") == 49.5, 3000), "PLC changes are polled");

    cJSON *res = NULL;
    long st = api("POST", "/connectors/plc/read",
                  "{\"addresses\":[\"Small\",\"Word\",\"UWord\",\"UD\",\"Big\",\"Ratio\",\"Grid[1,2]\",\"Motor1.Temps[2]\","
                  "\"Motors[1].Name\",\"Motors[1].Drive.Fault\",\"Nope\",\"Trend[0]{200}\",\"Motor1.Drive\",\"Speeds[11]\"]}",
                  &res);
    CHECKM(st == 200, "batched read (%ld)", st);
    CHECKM(read_item_is(res, 0, "good", "-5") && read_item_is(res, 1, "good", "1234") &&
               read_item_is(res, 2, "good", "65000") && read_item_is(res, 3, "good", "4000000000") &&
               read_item_is(res, 4, "good", "1234567890123") && read_item_is(res, 5, "good", "3.25"),
           "SINT, INT, UINT, UDINT, LINT, LREAL");
    CHECKM(read_item_is(res, 6, "good", "12") && read_item_is(res, 7, "good", "22.5"), "a 2-D element and a member element");
    CHECKM(read_item_is(res, 8, "good", "\"B\"") && read_item_is(res, 9, "good", "true"),
           "nested members in an array of structures");
    CHECKM(read_item_is(res, 10, "bad", NULL) && read_item_is(res, 13, "bad", NULL), "an unknown tag and an index past the end are bad");
    CHECKM(refusal_is_quarantined("plc", "NoSuchTag"), "a refused address is quarantined");
    {
        cJSON *it = cJSON_GetArrayItem(cJSON_GetObjectItem(res, "items"), 11);
        cJSON *v = cJSON_GetObjectItem(it, "value");
        CHECKM(gw_str_eq(gw_json_str(it, "quality", NULL), "good") && cJSON_GetArraySize(v) == 200 &&
                   cJSON_GetArrayItem(v, 199)->valuedouble == 99.5,
               "an array larger than a packet is read in fragments");
    }
    CHECKM(read_item_is(res, 12, "good", "{\"Amps\":3.5,\"Fault\":false}"), "a structure is decoded to JSON");
    cJSON_Delete(res);
    CHECKM(WAIT_FOR(ads_stat(&e, "fragments") >= 1, 2000), "Read Tag Fragmented was used");
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"Speed\",\"Bad Name\"]}", NULL);
    CHECKM(st == 422, "a malformed address is refused (%ld)", st);

    ads_file(&e, "nomsp", "");
    st = api("POST", "/connectors/plc/read", "{\"addresses\":[\"Count\",\"Word\",\"Ratio\"]}", &res);
    CHECKM(st == 200 && read_item_is(res, 0, "good", "99") && read_item_is(res, 2, "good", "3.25"),
           "without Multiple Service Packet tags are read one by one (%ld)", st);
    cJSON_Delete(res);
    unlink_in(e.dir, "nomsp");

    st = api("POST", "/connectors/plc/write", "{\"address\":\"Status.4\",\"value\":true}", NULL);
    CHECKM(st == 200 && WAIT_FOR(cip_tag_is(&e, "Status", "17"), 2000), "a bit write leaves the other bits (%ld)", st);
    CHECKM(WAIT_FOR(ads_stat(&e, "rmw") >= 1, 2000), "... with Read-Modify-Write");
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Ratio\",\"value\":-2.5}", NULL);
    CHECKM(st == 200 && WAIT_FOR(cip_tag_is(&e, "Ratio", "-2.5"), 2000), "API write LREAL (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Speeds[2]{3}\",\"value\":[7,8,9]}", NULL);
    CHECKM(st == 200 && WAIT_FOR(cip_tag_is(&e, "Speeds", "[0,10,7,8,9,50,60,70,80,90]"), 2000), "API write of array elements (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Name\",\"value\":\"Line 22\"}", NULL);
    CHECKM(st == 200 && WAIT_FOR(cip_tag_is(&e, "Name", "\"Line 22\""), 2000), "API write STRING (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Name\",\"value\":\"Line \\u00f8\"}", NULL);
    CHECKM(st == 422, "a STRING takes printable ASCII only (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Small\",\"value\":300}", NULL);
    CHECKM(st == 422, "out-of-range value refused (%ld)", st);
    st = api("POST", "/connectors/plc/write", "{\"address\":\"Word:DINT\",\"value\":5}", NULL);
    CHECKM(st != 200, "a write with the wrong type is refused by the controller (%ld)", st);
    put_value("CIP/Out", "-12");
    CHECKM(WAIT_FOR(cip_tag_is(&e, "Setpoint", "-12"), 3000), "tag write -> Setpoint");

    UA_Client *ua = ua_connect();
    CHECKM(ua != NULL, "OPC UA client connects");
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        CHECKM(ua_write_double(ua, ns, "CIP/plc/Count", 4) == UA_STATUSCODE_GOOD, "OPC UA write to a point");
        CHECKM(WAIT_FOR(cip_tag_is(&e, "Count", "8"), 3000), "write-back unscaled into Count");
        CHECKM(ua_write_double(ua, ns, "CIP/plc/Motor/Speed", 1) != UA_STATUSCODE_GOOD, "a read-only point refuses writes");
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    st = api("POST", "/bridges", "{\"id\":\"b1\",\"type\":\"cip-to-opcua\",\"source\":{\"connector\":\"plc\",\"points\":[{\"name\":\"X\",\"address\":\"Name:STRING\",\"scale\":2}]}}", NULL);
    CHECKM(st == 422, "a scaled STRING point is refused (%ld)", st);

    /* browse */
    CHECKM(browse_has("/connectors/plc/browse", "\"Motor1\"") && browse_has("/connectors/plc/browse", "\"Program:Main\"") &&
               !browse_has("/connectors/plc/browse", "__SystemTag") && !browse_has("/connectors/plc/browse", "Local:1:I"),
           "browse lists controller tags and programs, not system or module tags");
    CHECKM(browse_has("/connectors/plc/browse?node=Motor1", "\"Motor1.Drive\"") &&
               browse_has("/connectors/plc/browse?node=Motor1", "\"Motor1.Running\"") &&
               !browse_has("/connectors/plc/browse?node=Motor1", "ZZZZ"),
           "browse lists the members of a structure, not hidden ones");
    CHECKM(browse_has("/connectors/plc/browse?node=Program:Main", "\"Program:Main.Count\""), "browse lists program tags");
    CHECKM(browse_has("/connectors/plc/browse?node=Speeds", "\"Speeds[9]\""), "browse lists array elements");
    CHECKM(browse_has("/connectors/plc/browse?filter=SPEED", "\"Speeds\"") &&
               !browse_has("/connectors/plc/browse?filter=SPEED", "\"Count\""),
           "browse filter");
    CHECKM(browse_has("/connectors/plc/browse?limit=2", "\"next_offset\":2"), "browse pages");

    /* PROGRAM mode and a major fault: degraded, values uncertain */
    ads_file(&e, "mode", "program");
    CHECKM(WAIT_FOR(connector_state_is("plc", "degraded"), 3000), "PROGRAM mode degrades the connector");
    CHECKM(WAIT_FOR(tag_field_is("CIP/Speed", "quality", "uncertain"), 3000), "... and values are uncertain");
    unlink_in(e.dir, "mode");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && tag_field_is("CIP/Speed", "quality", "good"), 3000),
           "RUN mode: running and good again");
    ads_file(&e, "fault", "");
    CHECKM(WAIT_FOR(connector_state_is("plc", "degraded") && connector_error_has("plc", "fault"), 3000),
           "a major fault degrades the connector");
    unlink_in(e.dir, "fault");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running"), 3000), "no fault: running again");

    /* the controller closes the connection: a new session at once, values stay good */
    double sessions = ads_stat(&e, "sessions");
    ads_file(&e, "drop", "");
    CHECKM(WAIT_FOR(ads_stat(&e, "dropped") >= 1 && ads_stat(&e, "sessions") > sessions, 3000),
           "a closed connection is opened again");
    {
        bool good = true;
        for (int i = 0; i < 10; i++) {
            good = good && tag_field_is("CIP/Speed", "quality", "good");
            usleep(50000);
        }
        CHECKM(good && connector_state_is("plc", "running"), "the reconnect is transparent: running and good");
    }

    /* a controller that hangs: timeouts degrade, then the connector reconnects */
    sessions = ads_stat(&e, "sessions");
    ads_file(&e, "mute", "");
    CHECKM(WAIT_FOR(!connector_state_is("plc", "running"), 3000), "timeouts degrade the connector");
    CHECKM(WAIT_FOR(ads_stat(&e, "sessions") > sessions, 6000), "after 3 timeouts it registers a new session");
    unlink_in(e.dir, "mute");
    CHECKM(WAIT_FOR(connector_state_is("plc", "running") && tag_field_is("CIP/Speed", "quality", "good"), 6000),
           "the controller answers again: running and good");
    stop(&server_pid);
out:
    stop(&e.pid);
}

/* ============================================================ server settings */

#include <ifaddrs.h>

static bool connector_state_is(const char *id, const char *want) {
    char p[128];
    snprintf(p, sizeof p, "/connectors/%s/status", id);
    cJSON *o = NULL;
    bool ok = api("GET", p, NULL, &o) == 200 && !strcmp(gw_json_str(o, "state", ""), want);
    cJSON_Delete(o);
    return ok;
}

static UA_ByteString file_bytes(const char *path) {
    UA_ByteString b = UA_BYTESTRING_NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return b;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n > 0 && UA_ByteString_allocBuffer(&b, (size_t)n) == UA_STATUSCODE_GOOD && fread(b.data, 1, (size_t)n, f) != (size_t)n)
        UA_ByteString_clear(&b);
    fclose(f);
    return b;
}

/* Connects with an application certificate over Basic256Sha256/SignAndEncrypt. */
/* A connected client over Basic256Sha256 (user NULL: anonymous), or NULL with *rc saying why. */
static UA_Client *ua_open_secure(const UA_ByteString *cert, const UA_ByteString *key, const char *app_uri,
                                 UA_MessageSecurityMode mode, const char *user, const char *password, UA_StatusCode *rc) {
    UA_ClientConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.logging = UA_Log_Stdout_new(UA_LOGLEVEL_FATAL);
    UA_ClientConfig_setDefaultEncryption(&cfg, *cert, *key, NULL, 0, NULL, 0);
    /* the client side accepts any server certificate: only the server's verdict is tested */
    if (cfg.certificateVerification.clear) cfg.certificateVerification.clear(&cfg.certificateVerification);
    UA_CertificateVerification_AcceptAll(&cfg.certificateVerification);
    cfg.securityMode = mode;
    cfg.securityPolicyUri = UA_STRING_ALLOC("http://opcfoundation.org/UA/SecurityPolicy#Basic256Sha256");
    UA_String_clear(&cfg.clientDescription.applicationUri);
    cfg.clientDescription.applicationUri = UA_STRING_ALLOC(app_uri);
    UA_Client *c = UA_Client_newWithConfig(&cfg);
    char url[64];
    snprintf(url, sizeof url, "opc.tcp://127.0.0.1:%d", ua_port);
    *rc = user ? UA_Client_connectUsername(c, url, user, password) : UA_Client_connect(c, url);
    if (*rc == UA_STATUSCODE_GOOD) return c;
    UA_Client_delete(c);
    return NULL;
}

static UA_StatusCode ua_connect_secure(const UA_ByteString *cert, const UA_ByteString *key, const char *app_uri) {
    UA_StatusCode rc;
    UA_Client *c = ua_open_secure(cert, key, app_uri, UA_MESSAGESECURITYMODE_SIGNANDENCRYPT, NULL, NULL, &rc);
    if (c) UA_Client_delete(c);
    return rc;
}

typedef struct {
    size_t n, none_policy, not_encrypted, cert_tokens;
} endpoint_summary;

static bool get_endpoints(endpoint_summary *out) {
    memset(out, 0, sizeof *out);
    UA_ClientConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.logging = UA_Log_Stdout_new(UA_LOGLEVEL_FATAL);
    UA_ClientConfig_setDefault(&cfg);
    cfg.endpoint.securityMode = UA_MESSAGESECURITYMODE_NONE; /* no endpoint selection */
    cfg.endpoint.securityPolicyUri = UA_STRING_ALLOC("http://opcfoundation.org/UA/SecurityPolicy#None");
    UA_Client *c = UA_Client_newWithConfig(&cfg);
    char url[64];
    snprintf(url, sizeof url, "opc.tcp://127.0.0.1:%d", ua_port);
    UA_EndpointDescription *e = NULL;
    size_t n = 0;
    bool ok = UA_Client_getEndpoints(c, url, &n, &e) == UA_STATUSCODE_GOOD;
    UA_String none = UA_STRING("http://opcfoundation.org/UA/SecurityPolicy#None");
    for (size_t i = 0; ok && i < n; i++) {
        out->n++;
        if (UA_String_equal(&e[i].securityPolicyUri, &none)) out->none_policy++;
        if (e[i].securityMode != UA_MESSAGESECURITYMODE_SIGNANDENCRYPT) out->not_encrypted++;
        for (size_t j = 0; j < e[i].userIdentityTokensSize; j++)
            if (e[i].userIdentityTokens[j].tokenType == UA_USERTOKENTYPE_CERTIFICATE) out->cert_tokens++;
    }
    UA_Array_delete(e, n, &UA_TYPES[UA_TYPES_ENDPOINTDESCRIPTION]);
    UA_Client_delete(c);
    return ok;
}

/* A non-loopback IPv4 address of this machine, or false. */
static bool other_ipv4(struct in_addr *out) {
    struct ifaddrs *ifs = NULL, *i;
    bool found = false;
    if (getifaddrs(&ifs)) return false;
    for (i = ifs; i && !found; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        struct in_addr a = ((struct sockaddr_in *)i->ifa_addr)->sin_addr;
        if ((ntohl(a.s_addr) >> 24) == 127) continue;
        *out = a;
        found = true;
    }
    freeifaddrs(ifs);
    return found;
}

static bool connect_to(struct in_addr a, int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr = a};
    bool ok = connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0;
    close(fd);
    return ok;
}

static void test_server_settings(void) {
    scenario_no++;
    char path[300], log[300];
    snprintf(path, sizeof path, "%s/config%d.json", workdir, scenario_no);
    snprintf(log, sizeof log, "%s/server%d.log", workdir, scenario_no);
    FILE *f = fopen(path, "w");
    fprintf(f,
            "{\"endpoint\":{\"host\":\"127.0.0.1\",\"port\":%d},\"security\":{\"policies\":[\"None\"]},"
            "\"auth\":{\"anonymous\":true},\"log\":{\"format\":\"json\"},"
            "\"build_info\":{\"manufacturer_name\":\"ACME\",\"software_version\":\"9.8.7\"},"
            "\"limits\":{\"max_nodes_per_read\":2},\"demo\":{\"enabled\":false},"
            "\"simulators\":[{\"name\":\"Strokes\",\"type\":\"counter\",\"folder\":\"Line1/Press\",\"datatype\":\"int32\","
            "\"interval_ms\":100,\"min\":0,\"max\":1000000},"
            "{\"name\":\"Wave\",\"type\":\"square\",\"folder\":\"Line1\",\"node_id\":\"press.wave\",\"interval_ms\":100,\"min\":2,\"max\":4,\"period_ms\":400}]}",
            ua_port);
    fclose(f);
    char *argv[] = {(char *)server_bin, "--config", path, NULL};
    server_pid = spawn(argv, log);
    if (!WAIT_FOR(port_open(ua_port), 10000)) {
        CHECKM(false, "server with custom settings starts");
        stop(&server_pid);
        return;
    }
    char *s = ua_read_text(UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER_SERVERSTATUS_BUILDINFO_MANUFACTURERNAME));
    CHECKM(s && !strcmp(s, "ACME"), "build_info.manufacturer_name is served (%s)", s ? s : "null");
    free(s);
    s = ua_read_text(UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER_SERVERSTATUS_BUILDINFO_SOFTWAREVERSION));
    CHECKM(s && !strcmp(s, "9.8.7"), "build_info.software_version is served");
    free(s);

    UA_Client *c = ua_connect();
    CHECKM(c != NULL, "client connects");
    if (c) {
        UA_UInt16 ns = ua_ns(c, "urn:opcua-server:demo");
        UA_Variant v;
        UA_Variant_init(&v);
        UA_StatusCode rc = UA_Client_readValueAttribute(c, UA_NODEID_STRING(ns, "Line1/Press/Strokes"), &v);
        CHECKM(rc == UA_STATUSCODE_GOOD && UA_Variant_hasScalarType(&v, &UA_TYPES[UA_TYPES_INT32]),
               "simulator in its own folder with datatype int32 (Line1/Press/Strokes)");
        int32_t first = rc == UA_STATUSCODE_GOOD && v.data ? *(int32_t *)v.data : 0;
        UA_Variant_clear(&v);
        sleep_ms(500);
        int32_t second = 0;
        if (UA_Client_readValueAttribute(c, UA_NODEID_STRING(ns, "Line1/Press/Strokes"), &v) == UA_STATUSCODE_GOOD &&
            UA_Variant_hasScalarType(&v, &UA_TYPES[UA_TYPES_INT32]))
            second = *(int32_t *)v.data;
        UA_Variant_clear(&v);
        CHECKM(second >= first + 3, "counter advances every interval_ms (%d -> %d in 500 ms)", first, second);
        double w = 0;
        CHECKM(ua_read_double(c, ns, "press.wave", &w) && (w == 2 || w == 4), "square wave with node_id press.wave (%g)", w);

        UA_BrowsePathResult *bp = NULL;
        UA_NodeId folder;
        rc = UA_Client_readNodeIdAttribute(c, UA_NODEID_STRING(ns, "Demo"), &folder);
        CHECKM(rc != UA_STATUSCODE_GOOD, "demo.enabled false: no Demo folder");
        (void)bp;

        UA_ReadValueId ids[3];
        for (int i = 0; i < 3; i++) {
            UA_ReadValueId_init(&ids[i]);
            ids[i].nodeId = UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER_SERVERSTATUS_CURRENTTIME);
            ids[i].attributeId = UA_ATTRIBUTEID_VALUE;
        }
        UA_ReadRequest rq;
        UA_ReadRequest_init(&rq);
        rq.nodesToRead = ids;
        rq.nodesToReadSize = 3;
        UA_ReadResponse rs = UA_Client_Service_read(c, rq);
        CHECKM(rs.responseHeader.serviceResult == UA_STATUSCODE_BADTOOMANYOPERATIONS,
               "limits.max_nodes_per_read 2: reading 3 nodes is refused (%s)", UA_StatusCode_name(rs.responseHeader.serviceResult));
        UA_ReadResponse_clear(&rs);
        rq.nodesToReadSize = 2;
        rs = UA_Client_Service_read(c, rq);
        CHECKM(rs.responseHeader.serviceResult == UA_STATUSCODE_GOOD, "reading 2 nodes works");
        UA_ReadResponse_clear(&rs);
        UA_Client_disconnect(c);
        UA_Client_delete(c);
    }

    struct in_addr other;
    if (other_ipv4(&other))
        CHECKM(!connect_to(other, ua_port), "endpoint.host 127.0.0.1: not reachable on %s", inet_ntoa(other));
    else
        fprintf(stderr, "  skip host binding check: no non-loopback IPv4 address\n");
    stop(&server_pid);

    /* log.format json: every line is a JSON object */
    FILE *lf = fopen(log, "r");
    char line[8192];
    int lines = 0, json = 0;
    while (lf && fgets(line, sizeof line, lf)) {
        lines++;
        cJSON *o = cJSON_Parse(line);
        if (o && cJSON_IsString(cJSON_GetObjectItem(o, "msg")) && cJSON_IsString(cJSON_GetObjectItem(o, "level"))) json++;
        cJSON_Delete(o);
    }
    if (lf) fclose(lf);
    CHECKM(lines > 3 && json == lines, "log.format json: %d of %d lines are JSON objects with level and msg", json, lines);
}

static void test_secure_server(void) {
    scenario_no++;
    char path[300], log[300], own[300], trust[300], certp[340], keyp[340], trusted_cert[340];
    snprintf(path, sizeof path, "%s/config%d.json", workdir, scenario_no);
    snprintf(log, sizeof log, "%s/server%d.log", workdir, scenario_no);
    snprintf(own, sizeof own, "%s/own%d", workdir, scenario_no);
    snprintf(trust, sizeof trust, "%s/trusted%d", workdir, scenario_no);
    snprintf(certp, sizeof certp, "%s/server.der", own);
    snprintf(keyp, sizeof keyp, "%s/server.key.der", own);
    snprintf(trusted_cert, sizeof trusted_cert, "%s/client.der", trust);
    mkdir(trust, 0700);
    FILE *f = fopen(path, "w");
    fprintf(f,
            "{\"endpoint\":{\"port\":%d,\"app_uri\":\"urn:e2e:secure\"},"
            "\"security\":{\"policies\":[\"Basic256Sha256\",\"Aes128_Sha256_RsaOaep\"],\"modes\":[\"SignAndEncrypt\"],"
            "\"client_certificates\":\"trust_list\",\"trust_list_dir\":\"%s\",\"auto_cert\":{\"dir\":\"%s\"}},"
            "\"auth\":{\"anonymous\":true},"
            "\"hub\":{\"listen\":\"127.0.0.1:%d\",\"auth\":{\"tokens\":[{\"name\":\"admin\",\"role\":\"admin\",\"token\":\"" TOKEN "\"}]}}}",
            ua_port, trust, own, http_port);
    fclose(f);
    char *argv[] = {(char *)server_bin, "--config", path, NULL};
    server_pid = spawn(argv, log);
    if (!WAIT_FOR(port_open(ua_port) && port_open(http_port), 15000)) {
        CHECKM(false, "secure server starts, see %s", log);
        stop(&server_pid);
        return;
    }
    endpoint_summary es;
    CHECKM(get_endpoints(&es) && es.n == 2, "two endpoints, one per policy (%zu)", es.n);
    CHECKM(es.none_policy == 0, "no None endpoint when policies lacks \"None\"");
    CHECKM(es.not_encrypted == 0, "security.modes [SignAndEncrypt]: no Sign-only endpoint");
    CHECKM(es.cert_tokens == 0, "auth.x509 off: no certificate user token");
    CHECKM(WAIT_FOR(connector_state_is("local", "running"), 8000),
           "the gateway's local connector connects over the secure endpoint");

    UA_ByteString cert = file_bytes(certp), key = file_bytes(keyp);
    CHECKM(cert.length > 0 && key.length > 0, "auto_cert wrote server.der and server.key.der");
    struct stat st;
    CHECKM(stat(keyp, &st) == 0 && (st.st_mode & 077) == 0, "private key is readable by the owner only");
    UA_StatusCode rc = cert.length ? ua_connect_secure(&cert, &key, "urn:e2e:secure") : UA_STATUSCODE_BAD;
    CHECKM(rc != UA_STATUSCODE_GOOD, "trust_list: an untrusted client certificate is rejected (%s)", UA_StatusCode_name(rc));
    stop(&server_pid);

    /* trust the certificate, restart: the same certificate is reused and accepted */
    f = fopen(trusted_cert, "wb");
    if (f) {
        fwrite(cert.data, 1, cert.length, f);
        fclose(f);
    }
    server_pid = spawn(argv, log);
    if (!WAIT_FOR(port_open(ua_port), 15000)) {
        CHECKM(false, "secure server restarts");
        stop(&server_pid);
        UA_ByteString_clear(&cert);
        UA_ByteString_clear(&key);
        return;
    }
    UA_ByteString again = file_bytes(certp);
    CHECKM(UA_ByteString_equal(&again, &cert), "auto_cert reuses the certificate on restart");
    UA_ByteString_clear(&again);
    rc = ua_connect_secure(&cert, &key, "urn:e2e:secure");
    CHECKM(rc == UA_STATUSCODE_GOOD, "a certificate in trust_list_dir is accepted (%s)", UA_StatusCode_name(rc));
    stop(&server_pid);
    UA_ByteString_clear(&cert);
    UA_ByteString_clear(&key);
}


static void test_hub_limits(void) {
    char *c = cfg("\"hub\":{" HUB_AUTH "\"limits\":{\"http_max_body_bytes\":2048,\"route_queue\":5,\"state_save_delay_ms\":50},"
                  "\"tags\":[{\"name\":\"L/A\",\"datatype\":\"string\"}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server with hub.limits starts");
    if (!up) return;
    char small[600], big[4200];
    snprintf(small, sizeof small, "{\"value\":\"%0500d\"}", 0);
    snprintf(big, sizeof big, "{\"value\":\"%04000d\"}", 0);
    long st = api("PUT", "/tags/L%2FA/value", small, NULL);
    CHECKM(st == 200 || st == 204, "a body under hub.limits.http_max_body_bytes is accepted (%ld)", st);
    st = api("PUT", "/tags/L%2FA/value", big, NULL);
    CHECKM(st == 413, "a body over hub.limits.http_max_body_bytes gets 413 (%ld)", st);
    stop(&server_pid);
}

/* Editing a tag replaces its node; its history goes on, without the placeholder the stack puts into a new node. */
static void test_tag_history(void) {
    char *c = cfg("\"historizing\":{\"enabled\":true},\"hub\":{" HUB_AUTH "\"tags\":["
                  "{\"name\":\"H/Before\",\"datatype\":\"double\"},{\"name\":\"H/After\",\"datatype\":\"double\"}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server with history starts");
    if (!up) return;
    const char *edit = "{\"datatype\":\"double\",\"unit\":\"m\"}";
    CHECK(api("PUT", "/tags/H%2FBefore", edit, NULL) == 200); /* edited before it had a value */
    CHECK(api("PUT", "/tags/H%2FBefore/value", "{\"value\":1.5}", NULL) == 200);
    CHECK(api("PUT", "/tags/H%2FAfter/value", "{\"value\":1.5}", NULL) == 200);
    usleep(300000);
    CHECK(api("PUT", "/tags/H%2FAfter", edit, NULL) == 200);
    usleep(300000);
    static const char *const paths[] = {"/tags/H%2FBefore/history", "/tags/H%2FAfter/history"};
    for (size_t i = 0; i < 2; i++) {
        cJSON *r = NULL;
        long st = api("GET", paths[i], NULL, &r);
        const cJSON *items = cJSON_GetObjectItem(r, "items"), *it;
        CHECKM(st == 200 && cJSON_GetArraySize(items) > 0, "the history of an edited tag can be read (%ld)", st);
        cJSON_ArrayForEach(it, items) {
            double v = cJSON_GetNumberValue(cJSON_GetObjectItem(it, "value"));
            CHECKM(v == 1.5, "only values that were written are in the history (%g)", v);
        }
        cJSON_Delete(r);
    }
    stop(&server_pid);
}


static void test_listen_and_shutdown(void) {
    scenario_no++;
    char path[300], log[300];
    snprintf(path, sizeof path, "%s/config%d.json", workdir, scenario_no);
    snprintf(log, sizeof log, "%s/server%d.log", workdir, scenario_no);
    int second = ua_port + 7;
    FILE *f = fopen(path, "w");
    fprintf(f,
            "{\"endpoint\":{\"port\":%d,\"urls\":[\"opc.tcp://127.0.0.1:%d\",\"opc.tcp://127.0.0.1:%d\"]},"
            "\"security\":{\"policies\":[\"None\"]},\"auth\":{\"anonymous\":true,\"x509\":true},"
            "\"shutdown_delay_ms\":1500}",
            ua_port, ua_port, second);
    fclose(f);
    char *argv[] = {(char *)server_bin, "--config", path, NULL};
    server_pid = spawn(argv, log);
    CHECKM(WAIT_FOR(port_open(ua_port) && port_open(second), 10000), "endpoint.urls: listening on both URLs");
    endpoint_summary es;
    CHECKM(get_endpoints(&es) && es.cert_tokens > 0, "auth.x509 true: the certificate user token is offered");
    kill(server_pid, SIGTERM);
    sleep_ms(700);
    CHECKM(port_open(ua_port), "shutdown_delay_ms 1500: still serving 700 ms after SIGTERM");
    int st = wait_exit(&server_pid, 5000);
    CHECKM(st == 0, "then it exits cleanly (%d)", st);
}

/* ================================================================== main */

/* ---- nodesets and method bindings */

#ifndef FIXTURES_DIR
#define FIXTURES_DIR "tests/fixtures"
#endif
#define DEMO_NS "urn:opcua-server:test:method-demo"

static char *fixture(const char *name) {
    char *path = gw_printf("%s/%s", FIXTURES_DIR, name);
    FILE *f = fopen(path, "rb");
    free(path);
    if (!f) return NULL;
    gw_sb sb = {0};
    char b[4096];
    size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0) gw_sb_addn(&sb, b, n);
    fclose(f);
    return gw_sb_take(&sb);
}

static long upload_nodeset(const char *method, const char *path, const char *id, const char *xml, cJSON **out) {
    cJSON *b = cJSON_CreateObject();
    if (id) cJSON_AddStringToObject(b, "id", id);
    cJSON_AddStringToObject(b, "xml", xml);
    char *body = gw_json_print(b);
    long s = api(method, path, body, out);
    free(body);
    cJSON_Delete(b);
    return s;
}

static const char *binding_state(const char *id) {
    static char st[32];
    cJSON *o = NULL;
    char *path = gw_printf("/method-bindings/%s", id);
    api("GET", path, NULL, &o);
    free(path);
    snprintf(st, sizeof st, "%s", gw_json_str(o, "state", "?"));
    cJSON_Delete(o);
    return st;
}

/* Calculator.Scale(value, factor) -> (result, label) */
static UA_StatusCode ua_scale(double value, double factor, double *result, char **label) {
    UA_Client *c = ua_connect();
    if (!c) return UA_STATUSCODE_BADCOMMUNICATIONERROR;
    UA_UInt16 ns = ua_ns(c, DEMO_NS);
    UA_Variant in[2];
    UA_Variant_setScalar(&in[0], &value, &UA_TYPES[UA_TYPES_DOUBLE]);
    UA_Variant_setScalar(&in[1], &factor, &UA_TYPES[UA_TYPES_DOUBLE]);
    size_t n = 0;
    UA_Variant *outs = NULL;
    UA_StatusCode st = ns ? UA_Client_call(c, UA_NODEID_NUMERIC(ns, 5000), UA_NODEID_NUMERIC(ns, 7000), 2, in, &n, &outs)
                          : UA_STATUSCODE_BADNODEIDUNKNOWN;
    if (st == UA_STATUSCODE_GOOD && n == 2) {
        if (result && UA_Variant_hasScalarType(&outs[0], &UA_TYPES[UA_TYPES_DOUBLE])) *result = *(UA_Double *)outs[0].data;
        if (label && UA_Variant_hasScalarType(&outs[1], &UA_TYPES[UA_TYPES_STRING])) {
            UA_String *s = outs[1].data;
            *label = gw_strndup((const char *)s->data, s->length);
        }
    }
    UA_Array_delete(outs, n, &UA_TYPES[UA_TYPES_VARIANT]);
    UA_Client_disconnect(c);
    UA_Client_delete(c);
    return st;
}


static void test_nodesets(void) {
    char *xml = fixture("MethodDemo.NodeSet2.xml");
    CHECKM(xml != NULL, "fixture readable");
    if (!xml) return;
    char *state = gw_printf("%s/nodesets-state/state.json", workdir);
    /* paths are spliced in, not formatted: the config is a printf format itself */
    gw_sb sb = {0};
    gw_sb_add(&sb, "\"demo\":{\"methods\":true,\"events\":false},\"nodeset_files\":[\"" FIXTURES_DIR
                   "/../../../nodesets/example/DemoExtensions.NodeSet2.xml\"],\"hub\":{" HUB_AUTH
                   "\"persist\":true,\"state_file\":\"");
    gw_sb_add(&sb, state);
    gw_sb_add(&sb, "\",\"connectors\":[{\"id\":\"mq\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\"}}],"
                   "\"tags\":[{\"name\":\"Calc/Value\",\"datatype\":\"double\"},{\"name\":\"Calc/Factor\",\"datatype\":\"double\"},"
                   "{\"name\":\"Calc/Result\",\"datatype\":\"double\"},{\"name\":\"Calc/Label\",\"datatype\":\"string\"}]}}");
    char *rest = gw_sb_take(&sb);
    char *c = cfg(rest);
    free(rest);
    bool up = start_server(c);
    CHECKM(up, "server starts");
    if (!up) goto out;

    cJSON *o = NULL;
    CHECKM(api("GET", "/nodesets", NULL, &o) == 200 && cJSON_IsTrue(cJSON_GetObjectItem(o, "supported")), "loader built in");
    const cJSON *first = cJSON_GetArrayItem(cJSON_GetObjectItem(o, "items"), 0);
    CHECKM(gw_str_eq(gw_json_str(first, "origin", ""), "config") && gw_str_eq(gw_json_str(first, "status", ""), "loaded") &&
               gw_str_eq(gw_json_str(first, "id", ""), "DemoExtensions"),
           "nodeset_files listed and loaded");
    cJSON_Delete(o);
    CHECKM(api("DELETE", "/nodesets/DemoExtensions", NULL, NULL) == 409, "config nodeset not deletable");
    {
        UA_Client *ua = ua_connect();
        char *g = NULL;
        if (ua) {
            UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:demo-extensions");
            g = ns ? ua_read_text(UA_NODEID_NUMERIC(ns, 1001)) : NULL;
            UA_Client_disconnect(ua);
            UA_Client_delete(ua);
        }
        CHECKM(g && strstr(g, "user-supplied"), "config nodeset nodes readable over OPC UA (%s)", g ? g : "-");
        free(g);
    }

    /* a binding may come before its method */
    long s = api("POST", "/method-bindings",
                 "{\"id\":\"scale\",\"method\":\"nsu=" DEMO_NS ";i=7000\",\"action\":{\"type\":\"tags\","
                 "\"inputs\":[\"Calc/Value\",\"Calc/Factor\"],\"outputs\":[\"Calc/Result\",\"Calc/Label\"]}}",
                 NULL);
    CHECKM(s == 201 && !strcmp(binding_state("scale"), "unbound"), "binding without its nodeset: unbound (%ld)", s);
    CHECKM(ua_scale(1, 1, NULL, NULL) == UA_STATUSCODE_BADNODEIDUNKNOWN, "method absent before the upload");

    s = upload_nodeset("POST", "/nodesets", "method-demo", xml, &o);
    const cJSON *m0 = cJSON_GetArrayItem(cJSON_GetObjectItem(o, "methods"), 0);
    CHECKM(s == 201 && gw_json_num(o, "node_count", 0) == 5 && gw_str_eq(gw_json_str(m0, "browse_name", ""), "Scale") &&
               gw_str_eq(gw_json_str(m0, "display_name", ""), "Scale & label") &&
               gw_str_eq(gw_json_str(m0, "node_id", ""), "nsu=" DEMO_NS ";i=7000") &&
               gw_str_eq(gw_json_str(m0, "binding", ""), "scale"),
           "upload: nodes, methods and their binding (%ld)", s);
    cJSON_Delete(o);
    CHECKM(!strcmp(binding_state("scale"), "bound"), "binding bound once the method exists");
    CHECKM(upload_nodeset("POST", "/nodesets", "again", xml, &o) == 409 &&
               strstr(gw_json_str(o, "title", ""), "method-demo"),
           "second upload of the same nodes refused, naming the owner");
    cJSON_Delete(o);
    CHECKM(upload_nodeset("POST", "/nodesets", "junk", "<html/>", NULL) == 422, "not a NodeSet2 document: 422");
    s = upload_nodeset("POST", "/nodesets", "broken",
                       "<UANodeSet><NamespaceUris><Uri>urn:e2e:broken</Uri></NamespaceUris>"
                       "<UAObject NodeId=\"ns=1;i=1\" BrowseName=\"1:A\"><References>"
                       "<Reference ReferenceType=\"Organizes\" IsForward=\"false\">i=85</Reference></References></UAObject>"
                       "<UAObject NodeId=\"ns=1;i=2\" BrowseName=\"1:B\"><References>"
                       "<Reference ReferenceType=\"HasTypeDefinition\">ns=1;i=999</Reference></References></UAObject>"
                       "</UANodeSet>",
                       NULL);
    CHECKM(s == 422 && api("GET", "/nodesets/broken", NULL, NULL) == 404, "rejected document: 422, not listed (%ld)", s);

    put_value("Calc/Result", "42.5");
    put_value("Calc/Label", "\"ok\"");
    double r = 0;
    char *label = NULL;
    UA_StatusCode st = ua_scale(3, 2, &r, &label);
    CHECKM(st == UA_STATUSCODE_GOOD && r == 42.5 && label && !strcmp(label, "ok"),
           "tags action: outputs from tags (%s, %g, %s)", UA_StatusCode_name(st), r, label ? label : "-");
    free(label);
    CHECKM(tag_num("Calc/Value") == 3 && tag_num("Calc/Factor") == 2, "tags action: inputs written to tags");
    /* the local connector connected before this namespace existed: its nsu= lookup must still find it */
    s = 0;
    WAIT_FOR((s = api("POST", "/connectors/local/call",
                      "{\"method\":\"nsu=" DEMO_NS ";i=7000\",\"object\":\"nsu=" DEMO_NS ";i=5000\",\"args\":[1,1]}",
                      &o)) == 200 ||
                 (cJSON_Delete(o), o = NULL, false),
             5000);
    CHECKM(s == 200 && cJSON_GetArrayItem(cJSON_GetObjectItem(o, "output_list"), 0) &&
               cJSON_GetArrayItem(cJSON_GetObjectItem(o, "output_list"), 0)->valuedouble == 42.5,
           "connector call into a namespace added at runtime (%ld)", s);
    cJSON_Delete(o);
    CHECKM(api("GET", "/method-bindings/scale", NULL, &o) == 200 && gw_json_num(o, "calls", 0) == 2 && /* the OPC UA call and the connector call */
               gw_str_eq(gw_json_str(cJSON_GetArrayItem(cJSON_GetObjectItem(o, "outputs"), 1), "datatype", ""), "string"),
           "binding reports calls and argument types");
    cJSON_Delete(o);

    /* connector_call through the builtin local connector: Scale -> demo Add */
    s = api("PUT", "/method-bindings/scale",
            "{\"method\":\"nsu=" DEMO_NS ";i=7000\",\"action\":{\"type\":\"connector_call\",\"connector\":\"local\","
            "\"method\":\"nsu=urn:opcua-server:demo;s=Add\"}}",
            NULL);
    CHECKM(s == 200 && WAIT_FOR(!strcmp(binding_state("scale"), "bound"), 2000), "binding replaced (%ld)", s);
    r = 0;
    st = UA_STATUSCODE_BAD;
    WAIT_FOR((st = ua_scale(3, 2, &r, NULL)) == UA_STATUSCODE_GOOD, 5000); /* local connector may still connect */
    CHECKM(st == UA_STATUSCODE_GOOD && r == 5, "connector_call action: result of the called method (%s, %g)",
           UA_StatusCode_name(st), r);
    CHECKM(api("POST", "/method-bindings",
               "{\"id\":\"twice\",\"method\":\"nsu=" DEMO_NS ";i=7000\",\"action\":{\"type\":\"tags\",\"outputs\":[]}}",
               NULL) == 409,
           "a method takes one binding");
    CHECKM(api("POST", "/method-bindings",
               "{\"id\":\"x\",\"method\":\"i=85\",\"action\":{\"type\":\"write\",\"connector\":\"nope\",\"address\":\"a\"}}",
               NULL) == 404,
           "unknown connector refused");

    if (have_broker) {
        const char *subs[] = {"calc/#", NULL};
        peer *p = peer_new("e2e-ns", NULL, subs);
        s = api("PUT", "/method-bindings/scale",
                "{\"method\":\"nsu=" DEMO_NS ";i=7000\",\"action\":{\"type\":\"write\",\"connector\":\"mq\",\"address\":\"calc/scale\"}}",
                NULL);
        sleep_ms(300);
        int64_t t = now_ms();
        st = ua_scale(4, 5, NULL, NULL);
        msg mm = {0};
        bool got = wait_msg(p, "calc/scale", t, payload_has, "\"factor\":5", 3000, &mm);
        CHECKM(s == 200 && st == UA_STATUSCODE_GOOD && got && strstr((char *)mm.payload, "\"method\":\"Scale\""),
               "write action: {method, inputs} published (%s)", UA_StatusCode_name(st));
        msg_clear(&mm);
        peer_free(p);
    }

    /* persistence: the upload and the binding survive a restart */
    stop(&server_pid);
    up = start_server(c);
    CHECKM(up && WAIT_FOR(api("GET", "/nodesets/method-demo", NULL, &o) == 200 &&
                              gw_str_eq(gw_json_str(o, "status", ""), "loaded"),
                          5000),
           "upload restored after a restart");
    cJSON_Delete(o);
    CHECKM(WAIT_FOR(!strcmp(binding_state("scale"), "bound"), 3000), "binding restored and bound");

    /* replace and delete */
    CHECKM(upload_nodeset("PUT", "/nodesets/method-demo", NULL, xml, NULL) == 200 &&
               !strcmp(binding_state("scale"), "bound"),
           "replace keeps the binding bound");
    s = api("DELETE", "/nodesets/method-demo", NULL, NULL);
    CHECKM(s == 204 && !strcmp(binding_state("scale"), "unbound"), "deleting the nodeset unbinds (%ld)", s);
    st = ua_scale(1, 1, NULL, NULL);
    CHECKM(st == UA_STATUSCODE_BADNODEIDUNKNOWN || st == UA_STATUSCODE_BADMETHODINVALID, "its nodes are gone (%s)", UA_StatusCode_name(st));
    CHECKM(upload_nodeset("POST", "/nodesets", "method-demo", xml, NULL) == 201 &&
               !strcmp(binding_state("scale"), "bound"),
           "uploading again rebinds");
    CHECKM(api("DELETE", "/method-bindings/scale", NULL, NULL) == 204 &&
               ua_scale(1, 1, NULL, NULL) != UA_STATUSCODE_GOOD,
           "deleting the binding leaves the method unimplemented");
    stop(&server_pid);
out:
    free(c);
    free(state);
    free(xml);
}

/* A server that is left running keeps the ports, and the next scenarios would test that one. */
static void no_server_left(const char *scenario) {
    if (server_pid <= 0) return;
    CHECKM(false, "%s stops its server", scenario);
    stop(&server_pid);
}

/* $E2E_ONLY: run only the scenarios whose name contains it */
#define SCENARIO(fn)                                                         \
    do {                                                                     \
        const char *_only = getenv("E2E_ONLY");                             \
        if (!_only || strstr(#fn, _only)) {                                  \
            RUN(fn);                                                         \
            no_server_left(#fn);                                             \
        }                                                                    \
    } while (0)

/* Whether the build has all of these connector modules ("modbus s7"). */
static bool build_has(const char *kinds, const char *scenario) {
    gw_strv v = gw_split(kinds, ' ', true);
    bool all = true;
    for (size_t i = 0; i < v.n; i++)
        if (!gw_conn_kind_get(v.v[i])) {
            fprintf(stderr, "SKIP %s: connector kind '%s' is not in this build\n", scenario, v.v[i]);
            all = false;
        }
    gw_strv_free(&v);
    return all;
}
#define SCENARIO_WITH(kinds, fn)            \
    do {                                    \
        if (build_has(kinds, #fn)) SCENARIO(fn); \
    } while (0)

static void cleanup(void) {
    stop(&server_pid);
    stop(&broker_pid);
}

static void on_signal(int sig) {
    (void)sig;
    cleanup();
    _exit(2);
}

/* ---- MQTT over TLS: the own client against Mosquitto's TLS listener, MQTT 5 and 3.1.1 */

static void test_mqtt_tls(void) {
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s\"connectors\":["
        "{\"id\":\"tls5\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtts://127.0.0.1:%d\",\"tls\":{\"ca_file\":\"%s/ca.crt\"},"
        "\"reconnect\":{\"initial_ms\":200}}},"
        "{\"id\":\"tls3\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtts://127.0.0.1:%d\",\"tls\":{\"ca_file\":\"%s/ca.crt\"},"
        "\"protocol_version\":\"3.1.1\",\"reconnect\":{\"initial_ms\":200}}},"
        "{\"id\":\"badca\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtts://127.0.0.1:%d\",\"tls\":{\"ca_file\":\"%s/other.crt\"},"
        "\"reconnect\":{\"initial_ms\":200}}}],"
        "\"bridges\":[{\"id\":\"t5\",\"type\":\"mqtt-to-opcua\",\"source\":{\"connector\":\"tls5\",\"topics\":[\"tls/#\"]},"
        "\"target\":{\"root\":\"TLS5\"},\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"tls/*\"],\"topic_suffix\":\"/set\"}}},"
        "{\"id\":\"t3\",\"type\":\"mqtt-to-opcua\",\"source\":{\"connector\":\"tls3\",\"topics\":[\"tls3/#\"]},"
        "\"target\":{\"root\":\"TLS3\"},\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"tls3/*\"],\"topic_suffix\":\"/set\"}}}]}}",
        HUB_AUTH, mq_tls_port, workdir, mq_tls_port, workdir, mq_tls_port, workdir);
    char *c = cfg(body);
    free(body);
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    CHECKM(WAIT_FOR(connector_state_is("tls5", "running") && connector_state_is("tls3", "running"), 6000),
           "MQTT 5 and 3.1.1 connect over TLS");
    CHECKM(WAIT_FOR(connector_error_has("badca", "certificate"), 6000) && !connector_state_is("badca", "running"),
           "a broker certificate from another CA is refused");
    const char *subs[] = {"tls/#", "tls3/#", NULL};
    peer *p = peer_new("e2e-tls", NULL, subs);
    pubs(p, "tls/a", "1.5");
    pubs(p, "tls3/a", "2.5");
    CHECKM(WAIT_FOR(tag_num("TLS5/tls/a") == 1.5, 4000), "MQTT 5 over TLS -> tag");
    CHECKM(WAIT_FOR(tag_num("TLS3/tls3/a") == 2.5, 4000), "MQTT 3.1.1 over TLS -> tag");
    /* a 200 kB message crosses several TLS records */
    size_t n = 200000;
    char *big = malloc(n + 3);
    big[0] = '"';
    memset(big + 1, 'x', n);
    big[n + 1] = '"';
    big[n + 2] = 0;
    pub(p, "tls/big", big, (int)n + 2, false);
    free(big);
    CHECKM(WAIT_FOR(tag_field_is("TLS5/tls/big", "datatype", "string"), 4000), "a 200 kB message over TLS");
    UA_Client *ua = ua_connect();
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        int64_t t = now_ms();
        CHECKM(ua_write_double(ua, ns, "TLS5/tls/a", 4.25) == UA_STATUSCODE_GOOD &&
                   wait_msg(p, "tls/a/set", t, payload_is, "4.25", 3000, NULL),
               "write-back published over TLS (MQTT 5)");
        t = now_ms();
        CHECKM(ua_write_double(ua, ns, "TLS3/tls3/a", 5.5) == UA_STATUSCODE_GOOD &&
                   wait_msg(p, "tls3/a/set", t, payload_is, "5.5", 3000, NULL),
               "write-back published over TLS (MQTT 3.1.1)");
        UA_Client_delete(ua);
    }
    peer_free(p);
    stop(&server_pid);
}

/* ---- writing to devices: the write policy on every path, the audit, the freeze */

static UA_Client *ua_connect_as(const char *user, const char *password) {
    UA_ClientConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.logging = UA_Log_Stdout_new(UA_LOGLEVEL_ERROR);
    UA_ClientConfig_setDefault(&cfg);
    UA_Client *c = UA_Client_newWithConfig(&cfg);
    char url[64];
    snprintf(url, sizeof url, "opc.tcp://127.0.0.1:%d", ua_port);
    if (UA_Client_connectUsername(c, url, user, password) == UA_STATUSCODE_GOOD) return c;
    UA_Client_delete(c);
    return NULL;
}

/* Status of a write; *code (if given) the error code, "" for none. */
static long dev_write(const char *conn, const char *address, const char *value, char code[64]) {
    char *p = gw_printf("/connectors/%s/write", conn), *b = gw_printf("{\"address\":\"%s\",\"value\":%s}", address, value);
    cJSON *o = NULL;
    long st = api("POST", p, b, &o);
    const cJSON *e = cJSON_GetObjectItem(o, "error");
    if (code) snprintf(code, 64, "%s", gw_json_str(cJSON_IsObject(e) ? e : o, "code", ""));
    cJSON_Delete(o);
    free(p);
    free(b);
    return st;
}

static bool refused_as(const char *conn, const char *address, const char *value, long status, const char *code) {
    char got[64];
    long st = dev_write(conn, address, value, got);
    if (st == status && !strcmp(got, code)) return true;
    fprintf(stderr, "    %s = %s: %ld %s, expected %ld %s\n", address, value, st, got, status, code);
    return false;
}

/* The newest audit record the query finds, or NULL. */
static cJSON *audit_one(const char *query) {
    char *p = gw_printf("/audit/writes?limit=1&%s", query);
    cJSON *o = NULL;
    api("GET", p, NULL, &o);
    cJSON *it = cJSON_DetachItemFromArray(cJSON_GetObjectItem(o, "items"), 0);
    cJSON_Delete(o);
    free(p);
    return it;
}

static bool audit_is(const char *query, const char *kind, const char *name, const char *via, const char *result) {
    cJSON *r = audit_one(query);
    const cJSON *o = cJSON_GetObjectItem(r, "origin");
    bool ok = r && gw_str_eq(gw_json_str(o, "kind", NULL), kind) && gw_str_eq(gw_json_str(o, "name", NULL), name) &&
              gw_str_eq(gw_json_str(r, "via", NULL), via) && gw_str_eq(gw_json_str(r, "result", NULL), result);
    cJSON_Delete(r);
    return ok;
}

static void audit_show(const char *query) {
    cJSON *r = audit_one(query);
    char *s = r ? gw_json_print(r) : strdup("no record");
    fprintf(stderr, "    %s: %s\n", query, s);
    free(s);
    cJSON_Delete(r);
}
#define CHECK_AUDIT(q, kind, name, via, result, ...)                       \
    do {                                                                   \
        bool _a = WAIT_FOR(audit_is(q, kind, name, via, result), 3000);    \
        CHECKM(_a, __VA_ARGS__);                                           \
        if (!_a) audit_show(q);                                            \
    } while (0)

/* Who may write: OPC UA sessions by user, tag and encryption; API tokens by connector and tag. */
static UA_StatusCode call_add(UA_Client *c) {
    UA_UInt16 ns = ua_ns(c, "urn:opcua-server:demo");
    UA_Double x[2] = {1, 2};
    UA_Variant in[2];
    for (int i = 0; i < 2; i++) UA_Variant_setScalar(&in[i], &x[i], &UA_TYPES[UA_TYPES_DOUBLE]);
    size_t n = 0;
    UA_Variant *out = NULL;
    UA_StatusCode st = UA_Client_call(c, UA_NODEID_STRING(ns, "Demo"), UA_NODEID_STRING(ns, "Add"), 2, in, &n, &out);
    UA_Array_delete(out, n, &UA_TYPES[UA_TYPES_VARIANT]);
    return st;
}

static bool seen_writable(UA_Client *c, UA_UInt16 ns, const char *tag) {
    UA_Byte l = 0;
    UA_Client_readUserAccessLevelAttribute(c, UA_NODEID_STRING(ns, (char *)tag), &l);
    return l & UA_ACCESSLEVELMASK_WRITE;
}

static void test_write_rights(void) {
    const UA_StatusCode DENIED = UA_STATUSCODE_BADUSERACCESSDENIED, GOOD = UA_STATUSCODE_GOOD;
    mb_server srv = {.map = modbus_mapping_new(100, 100, 200, 100)};
    pthread_mutex_init(&srv.mu, NULL);
    CHECKM(mb_server_start(&srv), "Modbus test server listens");
    char *dir = gw_printf("%s/rights-pki", workdir), *mb = gw_printf("\"config\":{\"host\":\"127.0.0.1\",\"port\":%d}}", mb_port);
    char *c = gw_printf(
        "{\"endpoint\":{\"port\":%%1$d,\"app_uri\":\"urn:e2e:rights\"},"
        "\"security\":{\"policies\":[\"None\"],\"auto_cert\":{\"dir\":\"%s\"}},"
        "\"auth\":{\"anonymous\":true,\"writes\":\"role\",\"username_password\":["
        "{\"user\":\"op\",\"password\":\"op-pw-1\",\"role\":\"operator\"},{\"user\":\"guest\",\"password\":\"guest-pw-1\"},"
        "{\"user\":\"hmi1\",\"password\":\"hmi1-pw-1\",\"role\":\"operator\",\"write_tags\":[\"Line1/*\"]}]},"
        "\"hub\":{\"listen\":\"127.0.0.1:%%2$d\",\"auth\":{\"tokens\":["
        "{\"name\":\"admin\",\"role\":\"admin\",\"token\":\"" TOKEN "\"},"
        "{\"name\":\"l1\",\"role\":\"operator\",\"token\":\"line1token\",\"scopes\":{\"connectors\":[\"line1*\",\"local\"],\"tags\":[\"Line1/*\",\"To2\"]}},"
        "{\"name\":\"t\",\"role\":\"operator\",\"token\":\"tagtoken\",\"scopes\":{\"tags\":[\"To2\"]}}]},"
        "\"connectors\":[{\"id\":\"line1-plc\",\"kind\":\"modbus\",%s,{\"id\":\"press2\",\"kind\":\"modbus\",%s],"
        "\"tags\":[{\"name\":\"Line1/SP\",\"datatype\":\"double\"},{\"name\":\"Line2/SP\",\"datatype\":\"double\"},{\"name\":\"To2\",\"datatype\":\"double\"}],"
        "\"routes\":[{\"id\":\"to2\",\"source\":\"tag:To2\",\"target\":\"press2:hr/10\"}]}}", dir, mb, mb);
    bool up = start_server(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("press2", "running") && connector_state_is("line1-plc", "running") && connector_state_is("local", "running"), 8000), "connectors run");
    UA_Client *an = ua_connect(), *op = ua_connect_as("op", "op-pw-1"), *gu = ua_connect_as("guest", "guest-pw-1"), *h1 = ua_connect_as("hmi1", "hmi1-pw-1");
    CHECKM(an && op && gu && h1, "clients connect");
    if (an && op && gu && h1) {
        UA_UInt16 ns = ua_ns(an, "urn:opcua-server:hub");
        CHECKM(ua_write_double(an, ns, "Line1/SP", 1) == DENIED && !seen_writable(an, ns, "Line1/SP"), "anonymous may not write, and sees that");
        CHECKM(ua_write_double(gu, ns, "Line1/SP", 1) == DENIED, "nor a user without a role");
        CHECKM(ua_write_double(op, ns, "Line1/SP", 2) == GOOD && ua_write_double(op, ns, "Line2/SP", 2) == GOOD && seen_writable(op, ns, "Line2/SP"), "an operator may");
        CHECKM(ua_write_double(h1, ns, "Line1/SP", 3) == GOOD && ua_write_double(h1, ns, "Line2/SP", 3) == DENIED, "write_tags limits a user to its tags");
        CHECKM(WAIT_FOR(tag_num("Line1/SP") == 3, 3000) && tag_num("Line2/SP") == 2, "the values say the same");
        UA_StatusCode ca = call_add(an), co = call_add(op), ch = call_add(h1);
        CHECKM(ca == UA_STATUSCODE_BADNOTEXECUTABLE && co == GOOD && ch == UA_STATUSCODE_BADNOTEXECUTABLE, "methods likewise (%s, %s, %s)",
               UA_StatusCode_name(ca), UA_StatusCode_name(co), UA_StatusCode_name(ch));
    }
    if (an) UA_Client_delete(an);
    if (op) UA_Client_delete(op);
    if (gu) UA_Client_delete(gu);
    if (h1) UA_Client_delete(h1);
    CHECKM(api("PUT", "/tags/Line2/SP/value", "{\"value\":4}", NULL) == 200, "REST is not affected by auth.writes");
    char code[64];
    CHECKM(dev_write("local", "nsu=urn:opcua-server:hub;s=Line2/SP", "5", NULL) == 200 && WAIT_FOR(tag_num("Line2/SP") == 5, 3000), "nor is the gateway's own connection");

    api_token = "line1token";
    CHECKM(dev_write("line1-plc", "hr/1", "7", NULL) == 200 && mb_hr(&srv, 1) == 7, "a scoped token writes to its connector");
    CHECKM(dev_write("press2", "hr/2", "7", code) == 403 && !strcmp(code, "out_of_scope") && mb_hr(&srv, 2) == 0, "but not to another");
    CHECKM(api("POST", "/connectors/press2/call", "{\"method\":\"raw_request\",\"args\":{}}", NULL) == 403, "nor call its methods");
    CHECKM(api("PUT", "/tags/Line1/SP/value", "{\"value\":6}", NULL) == 200 && api("PUT", "/tags/Line2/SP/value", "{\"value\":6}", NULL) == 403, "tags by pattern");
    cJSON *o = NULL;
    long st = api("POST", "/tags/values", "{\"writes\":[{\"name\":\"Line1/SP\",\"value\":8},{\"name\":\"Line2/SP\",\"value\":8}]}", &o);
    const cJSON *rs = cJSON_GetObjectItem(o, "results");
    CHECKM(st == 207 && cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetArrayItem(rs, 0), "ok")) &&
               gw_str_eq(gw_json_str(cJSON_GetArrayItem(rs, 1), "code", NULL), "out_of_scope"), "in a batch, one by one");
    cJSON_Delete(o);
    CHECKM(dev_write("local", "nsu=urn:opcua-server:hub;s=Line2/SP", "9", code) == 403 && tag_num("Line2/SP") == 5, "local is no way around the tags");
    CHECKM(api("PUT", "/tags/To2/value", "{\"value\":11}", NULL) == 200, "a tag that a route writes to another connector");
    CHECKM(api("GET", "/tags/Line2/SP/value", NULL, NULL) == 200, "reading is not limited");
    wsc *w = ws_open("/api/v1/ws?access_token=line1token");
    CHECKM(w != NULL, "a WebSocket client with the scoped token");
    if (w) {
        ws_send(w, "{\"op\":\"write\",\"id\":1,\"name\":\"Line2/SP\",\"value\":21}");
        ws_send(w, "{\"op\":\"call\",\"id\":2,\"connector\":\"press2\",\"method\":\"raw_request\",\"args\":{}}");
        ws_send(w, "{\"op\":\"write\",\"id\":3,\"name\":\"Line1/SP\",\"value\":22}");
        CHECKM(WAIT_FOR(tag_num("Line1/SP") == 22, 3000), "writes its tags");
        sleep_ms(200);
        ws_close(w);
        CHECKM(tag_num("Line2/SP") == 5, "but not others");
    }
    api_token = TOKEN;
    CHECK_AUDIT("connector=press2&address=hr/10", "api", "l1", "route:to2", "refused", "... does not get there");
    CHECK_AUDIT("connector=press2&address=hr/2", "api", "l1", NULL, "refused", "the direct attempt is audited");
    CHECK_AUDIT("connector=press2&address=raw_request", "api", "l1", NULL, "refused", "and the method call");
    CHECKM(mb_hr(&srv, 10) == 0, "nothing was written");
    /* the test device serves one connection at a time */
    CHECKM(api("POST", "/connectors/line1-plc/stop", NULL, NULL) < 300, "the other connector stops");
    CHECKM(WAIT_FOR(connector_state_is("press2", "running") && dev_write("press2", "hr/20", "1", NULL) == 200, 8000), "press2 has the device");
    api_token = "tagtoken";
    CHECKM(api("PUT", "/tags/To2/value", "{\"value\":12}", NULL) == 200 && WAIT_FOR(mb_hr(&srv, 10) == 12, 3000), "with only tags, the route carries it");
    CHECKM(dev_write("press2", "hr/10", "13", NULL) == 403, "but nothing goes to a connector directly");
    api_token = TOKEN;
    stop(&server_pid);

    /* encryption */
    static const char NONE[] = "[\"None\"]", ROLE[] = "\"writes\":\"role\"";
    char *a1 = strstr(c, NONE), *a2 = strstr(c, ROLE);
    char *c2 = gw_printf("%.*s[\"None\",\"Basic256Sha256\"]%.*s\"writes_need_encryption\":true%s", (int)(a1 - c), c,
                         (int)(a2 - a1 - (int)sizeof NONE + 1), a1 + sizeof NONE - 1, a2 + sizeof ROLE - 1);
    up = start_server(c2);
    free(c2);
    CHECKM(up, "server starts with writes_need_encryption");
    if (up) {
        char *cp = gw_printf("%s/server.der", dir), *kp = gw_printf("%s/server.key.der", dir);
        UA_ByteString cert = file_bytes(cp), key = file_bytes(kp);
        free(cp), free(kp);
        UA_StatusCode rs1, rs2;
        UA_Client *plain = ua_connect(); /* a user name is not even offered without encryption */
        UA_Client *sig = ua_open_secure(&cert, &key, "urn:e2e:rights", UA_MESSAGESECURITYMODE_SIGN, "op", "op-pw-1", &rs1);
        UA_Client *enc = ua_open_secure(&cert, &key, "urn:e2e:rights", UA_MESSAGESECURITYMODE_SIGNANDENCRYPT, "op", "op-pw-1", &rs2);
        CHECKM(sig && enc, "clients connect (%s, %s)", UA_StatusCode_name(rs1), UA_StatusCode_name(rs2));
        UA_UInt16 ns = enc ? ua_ns(enc, "urn:opcua-server:hub") : 0;
        CHECKM(plain && ua_write_double(plain, ns, "Line1/SP", 1) == DENIED, "no write without encryption");
        CHECKM(sig && ua_write_double(sig, ns, "Line1/SP", 1) == DENIED, "nor with only a signature");
        CHECKM(enc && ua_write_double(enc, ns, "Line1/SP", 1) == GOOD, "with encryption, yes");
        if (plain) UA_Client_delete(plain);
        if (sig) UA_Client_delete(sig);
        if (enc) UA_Client_delete(enc);
        UA_ByteString_clear(&cert), UA_ByteString_clear(&key);
        CHECKM(WAIT_FOR(connector_state_is("local", "running"), 8000) && dev_write("local", "nsu=urn:opcua-server:hub;s=Line2/SP", "5", NULL) == 200, "the gateway's own connection still writes");
    }
out:
    api_token = TOKEN;
    stop(&server_pid);
    mb_server_stop(&srv);
    modbus_mapping_free(srv.map);
    free(c), free(dir), free(mb);
}

/* ---- the method ExecuteScript */

static char *read_file(const char *path);

typedef struct {
    UA_StatusCode status;
    bool ok;
    char result[2048], error[512], log[512]; /* log: the lines, each with a '|' after it */
} script_out;

static void put_text(char *out, size_t size, const UA_String *s) {
    snprintf(out, size, "%.*s", (int)s->length, (const char *)s->data);
}

static script_out run_script(UA_Client *c, const char *code, const char *args) {
    script_out r;
    memset(&r, 0, sizeof r);
    UA_UInt16 ns = ua_ns(c, "urn:opcua-server:hub");
    UA_String text[2] = {UA_STRING((char *)code), UA_STRING((char *)args)};
    UA_Variant in[2], *out = NULL;
    for (int i = 0; i < 2; i++) UA_Variant_setScalar(&in[i], &text[i], &UA_TYPES[UA_TYPES_STRING]);
    size_t n = 0;
    r.status = UA_Client_call(c, UA_NODEID_STRING(ns, "scripting:Scripting"), UA_NODEID_STRING(ns, "scripting:ExecuteScript"), 2, in, &n, &out);
    if (r.status == UA_STATUSCODE_GOOD && n == 4) {
        r.ok = *(UA_Boolean *)out[0].data;
        put_text(r.result, sizeof r.result, out[1].data);
        put_text(r.error, sizeof r.error, out[2].data);
        for (size_t i = 0; i < out[3].arrayLength; i++) {
            size_t k = strlen(r.log);
            const UA_String *l = (const UA_String *)out[3].data + i;
            snprintf(r.log + k, sizeof r.log - k, "%.*s|", (int)l->length, (const char *)l->data);
        }
    }
    UA_Array_delete(out, n, &UA_TYPES[UA_TYPES_VARIANT]);
    return r;
}

static bool script_gives(UA_Client *c, const char *code, const char *args, const char *want) {
    script_out r = run_script(c, code, args);
    if (r.status == UA_STATUSCODE_GOOD && r.ok && !strcmp(r.result, want)) return true;
    fprintf(stderr, "    %s\n    gives %s ok=%d %s %s, not %s\n", code, UA_StatusCode_name(r.status), r.ok, r.result, r.error, want);
    return false;
}

static bool script_fails(UA_Client *c, const char *code, const char *with) {
    script_out r = run_script(c, code, "");
    if (r.status == UA_STATUSCODE_GOOD && !r.ok && strstr(r.error, with)) return true;
    fprintf(stderr, "    %s\n    gives %s ok=%d %s %s, not an error with %s\n", code, UA_StatusCode_name(r.status), r.ok, r.result, r.error, with);
    return false;
}

#define SCRIPT_CONFIG(scripts)                                                                                       \
    "{\"endpoint\":{\"port\":%1$d},\"security\":{\"policies\":[\"None\"]},"                                          \
    "\"auth\":{\"anonymous\":true,\"username_password\":["                                                           \
    "{\"user\":\"op\",\"password\":\"op-pw-1\"},"                                                                    \
    "{\"user\":\"hmi1\",\"password\":\"hmi1-pw-1\",\"write_tags\":[\"Line1/*\"]}]}," scripts                         \
    "\"hub\":{\"listen\":\"127.0.0.1:%2$d\",\"auth\":{\"tokens\":[{\"name\":\"admin\",\"role\":\"admin\",\"token\":\"" TOKEN "\"}]}," \
    "\"tags\":[{\"name\":\"Line1/SP\",\"datatype\":\"double\"},{\"name\":\"Line2/SP\",\"datatype\":\"double\"},"      \
    "{\"name\":\"Big\",\"datatype\":\"int64\"},{\"name\":\"Text\",\"datatype\":\"string\"}]}}"

static void test_script(void) {
    const UA_StatusCode REFUSED = UA_STATUSCODE_BADNOTEXECUTABLE;
    bool up = start_server(SCRIPT_CONFIG(""));
    CHECKM(up, "server starts, with nothing said about scripts");
    if (!up) return;
    UA_Client *an = ua_connect(), *op = ua_connect_as("op", "op-pw-1"), *h1 = ua_connect_as("hmi1", "hmi1-pw-1");
    CHECKM(an && op && h1, "clients connect");
    if (an && op && h1) {
        UA_UInt16 ns = ua_ns(an, "urn:opcua-server:hub");
        CHECKM(run_script(an, "1", "").status == REFUSED, "an anonymous session may not run scripts");
        UA_Boolean seen = true, seen_op = false;
        UA_Client_readUserExecutableAttribute(an, UA_NODEID_STRING(ns, "scripting:ExecuteScript"), &seen);
        UA_Client_readUserExecutableAttribute(op, UA_NODEID_STRING(ns, "scripting:ExecuteScript"), &seen_op);
        CHECKM(!seen && seen_op, "and sees that");
        CHECKM(script_gives(op, "args.a.map(x => x * 2)", "{\"a\":[1,2]}", "[2,4]"), "arguments and a result as JSON");
        CHECKM(script_gives(op, "opc.user", "", "\"op\""), "the script knows its caller");
        CHECKM(script_gives(op, "log('a', {b: 1}); console.log(2); null", "", "null"), "null is a result");
        script_out r = run_script(op, "log('a', {b: 1}); console.log(2); undefined", "");
        CHECKM(r.ok && !*r.result && !strcmp(r.log, "a {\"b\":1}|2|"), "none is an empty text; the log lines come back (%s)", r.log);

        CHECKM(script_gives(op, "const t = opc.tag('Line1/SP'); opc.write(t, 41); opc.write(t, opc.read(t) + 1); opc.read(t)", "", "42"), "reads and writes a tag");
        CHECKM(WAIT_FOR(tag_num("Line1/SP") == 42, 3000), "the gateway gets the value, as from any client");
        CHECKM(script_gives(op, "opc.write(opc.tag('Big'), '9007199254740993'); [opc.read(opc.tag('Big')), (opc.write(opc.tag('Big'), 5), opc.read(opc.tag('Big')))]", "", "[\"9007199254740993\",5]"), "64-bit numbers are exact");
        char *doc = read_file(FIXTURES_DIR "/../../../docs/scripting.md"), *from = doc ? strstr(doc, "```js\n") : NULL, *to = from ? strstr(from, "\n```") : NULL;
        CHECKM(to != NULL, "docs/scripting.md has an example");
        if (to) {
            *to = 0;
            char *code = gw_printf("const tag = {'Line1/SpeedSP': 'Line1/SP', 'Line1/State': 'Text', 'Line1/Temp': 'Line2/SP'}, at = opc.tag;\n"
                                   "opc.write(at('Line1/SP'), 100); opc.write(at('Line2/SP'), args.temp); opc.write(at('Text'), 'RUNNING');\n"
                                   "function example(opc) { %s }\nexample({tag: n => at(tag[n]), read: opc.read, write: opc.write})", strchr(from, '\n'));
            CHECKM(script_gives(op, code, "{\"step\":5,\"maxSpeed\":120,\"maxTemp\":80,\"temp\":60}", "{\"changed\":true,\"speed\":105}") &&
                       script_gives(op, code, "{\"step\":5,\"maxSpeed\":120,\"maxTemp\":80,\"temp\":81}", "{\"changed\":false,\"speed\":100}"),
                   "which does what the page says");
            free(code);
        }
        free(doc);
        CHECKM(script_gives(op, "opc.write(opc.tag('Text'), 'Grüße'); opc.readValue(opc.tag('Text')).value", "", "\"Grüße\""), "text");
        CHECKM(script_gives(op, "opc.browse('i=85').map(x => x.browseName).includes('Scripting')", "", "true"), "browses");
        CHECKM(script_gives(op, "const d = opc.namespace('urn:opcua-server:demo'); opc.call(`ns=${d};s=Demo`, `ns=${d};s=Add`, 1.5, 2)", "", "3.5"), "calls a method");
        CHECKM(script_gives(op, "try { opc.read('ns=1;s=nope') } catch (e) { e.status }", "", "\"BadNodeIdUnknown\""), "an error can be caught, with its status");
        CHECKM(script_fails(op, "opc.write(opc.tag('Line1/SP'), 'high')", "does not fit"), "a value of the wrong type");
        CHECKM(script_fails(op, "opc.write('i=2256', 1)", "BadUserAccessDenied"), "a variable of the server itself");
        CHECKM(script_fails(op, "opc.call('i=2253', 'i=11492', 1)", "methods of OPC UA itself"), "methods of namespace 0");
        CHECKM(script_fails(op, "opc.call(opc.tag('scripting:Scripting'), opc.tag('scripting:ExecuteScript'), '1', '')", "another script"), "a script in a script");
        CHECKM(script_fails(op, "opc.read(5)", "a node id is a text"), "a node id of the wrong type");
        CHECKM(script_fails(op, "let a = 1;\nlet b =", "line 2"), "a syntax error, with its line");

        CHECKM(script_gives(h1, "opc.write(opc.tag('Line1/SP'), 7); opc.read(opc.tag('Line1/SP'))", "", "7"), "a user with write_tags may run scripts, which write its tags");
        CHECKM(script_fails(h1, "opc.write(opc.tag('Line2/SP'), 7)", "BadUserAccessDenied"), "but no others");
        CHECKM(script_fails(h1, "const d = opc.namespace('urn:opcua-server:demo'); opc.call(`ns=${d};s=Demo`, `ns=${d};s=Add`, 1, 2)", "BadUserAccessDenied"), "nor the methods it may not call");

        int64_t t0 = now_ms();
        CHECKM(script_fails(op, "while (true) {}", "TimeoutError"), "an endless loop is stopped");
        CHECKM(now_ms() - t0 < 2000, "soon (%lld ms)", (long long)(now_ms() - t0));
        CHECKM(script_fails(op, "let a = [1]; for (;;) a = a.concat(a)", "MemoryError"), "and one that takes all memory");
        UA_StatusCode last = UA_STATUSCODE_GOOD;
        for (int i = 0; i < 30 && last == UA_STATUSCODE_GOOD; i++) last = run_script(op, "while (true) {}", "").status;
        CHECKM(last == UA_STATUSCODE_BADRESOURCEUNAVAILABLE, "scripts that take too much together are refused (%s)", UA_StatusCode_name(last));
        CHECKM(ua_write_double(op, ns, "Line1/SP", 8) == UA_STATUSCODE_GOOD, "the server goes on");
        CHECKM(WAIT_FOR(run_script(op, "1", "").status == UA_STATUSCODE_GOOD, 5000), "and soon runs scripts again");
        CHECKM(api("POST", "/connectors/local/call", "{\"object\":\"nsu=urn:opcua-server:hub;s=scripting:Scripting\",\"method\":\"nsu=urn:opcua-server:hub;s=scripting:ExecuteScript\",\"args\":{\"Code\":\"1\",\"Arguments\":\"\"}}", NULL) >= 400,
               "nothing comes in through the gateway's own session");
    }
    if (an) UA_Client_delete(an);
    if (op) UA_Client_delete(op);
    if (h1) UA_Client_delete(h1);
    stop(&server_pid);

    up = start_server(SCRIPT_CONFIG("\"scripts\":{\"access\":\"anyone\",\"allow_gateway\":true,\"max_time_ms\":20},"));
    CHECKM(up, "server starts with scripts for anyone");
    an = up ? ua_connect() : NULL;
    if (an) {
        CHECKM(script_gives(an, "opc.write(opc.tag('Line1/SP'), 3); 6 * 7", "", "42"), "an anonymous session runs one");
        CHECKM(WAIT_FOR(tag_num("Line1/SP") == 3, 3000), "and writes a tag");
        CHECKM(script_fails(an, "for (;;);", "20 ms"), "max_time_ms counts");
        cJSON *o = NULL;
        CHECKM(WAIT_FOR(connector_state_is("local", "running"), 8000), "the local connector runs");
        long st = api("POST", "/connectors/local/call", "{\"object\":\"nsu=urn:opcua-server:hub;s=scripting:Scripting\",\"method\":\"nsu=urn:opcua-server:hub;s=scripting:ExecuteScript\",\"args\":{\"Code\":\"6 * 7\",\"Arguments\":\"\"}}", &o);
        char *s = o ? gw_json_print(o) : strdup("");
        CHECKM(st == 200 && strstr(s, "42"), "allow_gateway: over REST (%ld %s)", st, s);
        free(s);
        cJSON_Delete(o);
        UA_Client_delete(an);
    }
    stop(&server_pid);

    up = start_server(SCRIPT_CONFIG("\"scripts\":{\"users\":[\"hmi1\"]},"));
    CHECKM(up, "server starts with scripts for one user");
    op = up ? ua_connect_as("op", "op-pw-1") : NULL, h1 = up ? ua_connect_as("hmi1", "hmi1-pw-1") : NULL;
    CHECKM(op && h1 && run_script(op, "1", "").status == REFUSED && script_gives(h1, "1", "", "1"), "only that one runs them");
    if (op) UA_Client_delete(op);
    if (h1) UA_Client_delete(h1);
    stop(&server_pid);

    up = start_server(SCRIPT_CONFIG("\"scripts\":{\"enabled\":false},"));
    CHECKM(up, "server starts without scripts");
    op = up ? ua_connect_as("op", "op-pw-1") : NULL;
    UA_StatusCode none = op ? run_script(op, "1", "").status : UA_STATUSCODE_GOOD;
    CHECKM(none == UA_STATUSCODE_BADMETHODINVALID, "there is no such method (%s)", UA_StatusCode_name(none));
    if (op) UA_Client_delete(op);
    stop(&server_pid);
}

#define WP_CONN                                                                                                        \
    "{%s\"kind\":\"modbus\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"timeout_ms\":300,\"max_queue\":10,"            \
    "\"reconnect\":{\"initial_ms\":200,\"max_ms\":400},\"write_policy\":%s}}"

static long put_policy(const char *method, const char *path, const char *policy) {
    char *b = gw_printf(WP_CONN, !strcmp(method, "POST") ? "\"id\":\"mb\"," : "", mb_port, policy);
    long st = api(method, path, b, NULL);
    free(b);
    return st;
}

static char *read_file(const char *path) {
    UA_ByteString b = file_bytes(path);
    char *s = gw_bytes_str((const char *)b.data, b.length);
    UA_ByteString_clear(&b);
    return s;
}

/* POST /writes/holds/<id>/<what> as a token; its status, the problem's code in code. */
static long decide(const char *token, const char *id, const char *what, char code[64]) {
    const char *was = api_token;
    api_token = token;
    char *p = gw_printf("/writes/holds/%s/%s", id, what);
    cJSON *o = NULL;
    long st = api("POST", p, NULL, &o);
    snprintf(code, 64, "%s", gw_json_str(o, "code", ""));
    cJSON_Delete(o);
    free(p);
    api_token = was;
    return st;
}

/* Asks for a write as a token; the id of the hold, or "". */
static void ask_write(const char *token, const char *conn, const char *address, int value, char id[64]) {
    const char *was = api_token;
    api_token = token;
    char *p = gw_printf("/connectors/%s/write", conn), *b = gw_printf("{\"address\":\"%s\",\"value\":%d}", address, value);
    cJSON *o = NULL;
    long st = api("POST", p, b, &o);
    snprintf(id, 64, "%s", st == 202 && gw_json_str(o, "expires_at", NULL) ? gw_json_str(o, "hold_id", "") : "");
    if (!*id) fprintf(stderr, "    write: %ld %s\n", st, gw_json_str(o, "code", ""));
    cJSON_Delete(o);
    free(p);
    free(b);
    api_token = was;
}

static void test_four_eyes(void) {
    mb_server srv = {.map = modbus_mapping_new(100, 100, 200, 100)};
    pthread_mutex_init(&srv.mu, NULL);
    CHECKM(mb_server_start(&srv), "Modbus test server listens");
    char *c = gw_printf(
        "{\"endpoint\":{\"port\":%%1$d},\"security\":{\"policies\":[\"None\"]},\"auth\":{\"anonymous\":true},"
        "\"hub\":{\"listen\":\"127.0.0.1:%%2$d\",\"auth\":{\"tokens\":["
        "{\"name\":\"admin\",\"role\":\"admin\",\"token\":\"" TOKEN "\"},"
        "{\"name\":\"op-a\",\"role\":\"operator\",\"token\":\"token-op-a\"},{\"name\":\"op-b\",\"role\":\"operator\",\"token\":\"token-op-b\"},"
        "{\"name\":\"other\",\"role\":\"operator\",\"token\":\"token-other\",\"scopes\":{\"connectors\":[\"press*\"],\"tags\":[]}},"
        "{\"name\":\"eye\",\"role\":\"viewer\",\"token\":\"token-eye\"}]},"
        "\"connectors\":[{\"id\":\"mb\",\"kind\":\"modbus\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"max_queue\":10,"
        "\"write_policy\":{\"mode\":\"open\",\"confirm_within_s\":5,\"limits\":{\"hr/1?\":{\"max\":100,\"four_eyes\":true}}}}}],"
        "\"tags\":[{\"name\":\"SP\",\"datatype\":\"double\"}],\"routes\":[{\"id\":\"sp\",\"source\":\"tag:SP\",\"target\":\"mb:hr/11\"}],"
        "\"bridges\":[{\"id\":\"line\",\"type\":\"modbus-to-opcua\",\"source\":{\"connector\":\"mb\",\"poll_interval_ms\":100,\"points\":["
        "{\"name\":\"Mode\",\"address\":\"hr/10\",\"writable\":true},{\"name\":\"Speed\",\"address\":\"hr/20\",\"writable\":true}]}}]}}", mb_port);
    bool up = start_server(c);
    CHECKM(up, "server starts");
    if (!up) goto out;
    CHECKM(WAIT_FOR(connector_state_is("mb", "running"), 5000), "it connects");
    char id[64], id2[64], code[64];
    ask_write("token-op-a", "mb", "hr/10", 42, id);
    CHECKM(*id && mb_hr(&srv, 10) == 0, "a write to a four-eyes address waits");
    CHECK_AUDIT("address=hr/10", "api", "op-a", NULL, "held", "... which the audit says");
    cJSON *o = NULL;
    CHECKM(api("GET", "/writes/holds", NULL, &o) == 200 && cJSON_GetArraySize(cJSON_GetObjectItem(o, "items")) == 1 &&
               gw_json_num(cJSON_GetArrayItem(cJSON_GetObjectItem(o, "items"), 0), "value", 0) == 42, "it is listed with its value");
    cJSON_Delete(o);
    CHECKM(decide("token-op-a", id, "confirm", code) == 403 && !strcmp(code, "own_write"), "nobody confirms their own write");
    CHECKM(decide("token-eye", id, "confirm", code) == 403 && decide("token-other", id, "confirm", code) == 403 && !strcmp(code, "out_of_scope") &&
               decide("token-other", id, "reject", code) == 403, "nor does a viewer, or a token of another line");
    CHECKM(mb_hr(&srv, 10) == 0, "nothing was written so far");
    CHECKM(decide("token-op-b", id, "confirm", code) == 200 && mb_hr(&srv, 10) == 42, "a second operator confirms it: written");
    o = audit_one("address=hr/10");
    CHECKM(gw_str_eq(gw_json_str(o, "result", NULL), "written") && gw_str_eq(gw_json_str(o, "confirmed_by", NULL), "api:op-b") &&
               gw_str_eq(gw_json_str(cJSON_GetObjectItem(o, "origin"), "name", NULL), "op-a") && gw_str_eq(gw_json_str(o, "hold_id", NULL), id),
           "the audit names both");
    cJSON_Delete(o);
    CHECKM(decide("token-op-b", id, "confirm", code) == 404, "once");

    ask_write("token-op-a", "mb", "hr/10", 43, id);
    CHECKM(decide("token-op-b", id, "reject", code) == 200 && decide("token-op-b", id, "confirm", code) == 404 && mb_hr(&srv, 10) == 42, "rejected: not written");
    CHECK_AUDIT("address=hr/10", "api", "op-a", NULL, "rejected", "... audited");
    CHECKM(refused_as("mb", "hr/10", "101", 422, "value_out_of_limits"), "a value outside the limits does not wait at all");
    CHECKM(dev_write("mb", "hr/20", "5", NULL) == 200 && mb_hr(&srv, 20) == 5, "other addresses are written as ever");

    put_value("SP", "60"); /* no way around it */
    CHECK_AUDIT("address=hr/11", "api", "admin", "route:sp", "refused", "a route is refused");
    UA_Client *u = ua_connect();
    CHECKM(u != NULL, "an OPC UA client");
    if (u) {
        UA_UInt16 ns = ua_ns(u, "urn:opcua-server:hub");
        CHECKM(WAIT_FOR(tag_num("Modbus/mb/Mode") == 42, 3000) && !seen_writable(u, ns, "Modbus/mb/Mode") && seen_writable(u, ns, "Modbus/mb/Speed"), "its bridge point is read-only");
        UA_Client_delete(u);
    }

    ask_write("token-op-a", "mb", "hr/10", 44, id);
    CHECKM(api("POST", "/writes/freeze", "{\"reason\":\"test\"}", NULL) == 200 && decide("token-op-b", id, "confirm", code) == 403 &&
               !strcmp(code, "writes_frozen") && api("POST", "/writes/unfreeze", NULL, NULL) == 200, "a freeze counts for what waits too");
    ask_write("token-op-a", "mb", "hr/10", 45, id);
    CHECKM(WAIT_FOR(({ cJSON *r = audit_one("result=expired"); bool e = gw_str_eq(gw_json_str(r, "hold_id", NULL), id); cJSON_Delete(r); e; }), 9000),
           "without an answer it expires");
    CHECKM(decide("token-op-b", id, "confirm", code) == 404, "... and cannot be confirmed any more");
    ask_write("token-op-a", "mb", "hr/10", 46, id);
    mb_server_stop(&srv);
    CHECKM(WAIT_FOR(connector_state_is("mb", "reconnecting"), 8000) && decide("token-op-b", id, "confirm", code) == 503,
           "not queued for when the device is back (%s)", code);
    long made = api("POST", "/connectors", "{\"id\":\"mb2\",\"kind\":\"modbus\",\"config\":{\"host\":\"127.0.0.1\",\"port\":1,"
                    "\"write_policy\":{\"mode\":\"open\",\"limits\":{\"*\":{\"four_eyes\":true}}}}}", NULL);
    ask_write("token-op-b", "mb2", "hr/12", 47, id2);
    long del = api("DELETE", "/connectors/mb2", NULL, NULL), st = decide("token-op-a", id2, "confirm", code);
    CHECKM(made == 201 && *id2 && del == 204 && st == 503, "a connector that is gone (%ld, %ld %s)", del, st, code);
    CHECKM(mb_hr(&srv, 10) == 42 && mb_hr(&srv, 11) == 0 && mb_hr(&srv, 12) == 0, "the device has only what two people wanted");
out:
    stop(&server_pid);
    mb_server_stop(&srv);
    modbus_mapping_free(srv.map);
    free(c);
}

/* The audit events a client saw: "<user>|<source>|<status>|<new>|<old>\n" each. */
static void on_audit_event(UA_Client *c, UA_UInt32 sub, void *sctx, UA_UInt32 mon, void *ctx, size_t n, UA_Variant *f) {
    (void)c, (void)sub, (void)sctx, (void)mon;
    if (n != 5) return;
    for (size_t i = 0; i < n; i++) {
        cJSON *v = f[i].type ? gw_ua_jsonable(&f[i]) : cJSON_CreateNull();
        char *s = cJSON_IsString(v) ? strdup(v->valuestring) : cJSON_PrintUnformatted(v);
        gw_sb_addf(ctx, "%s%s", s, i + 1 < n ? "|" : "\n");
        free(s);
        cJSON_Delete(v);
    }
}

static bool subscribe_audit(UA_Client *c, gw_sb *seen) {
    static const struct { UA_UInt32 type; const char *name; } F[] = {
        {UA_NS0ID_AUDITEVENTTYPE, "ClientUserId"}, {UA_NS0ID_BASEEVENTTYPE, "SourceName"}, {UA_NS0ID_AUDITEVENTTYPE, "Status"},
        {UA_NS0ID_AUDITWRITEUPDATEEVENTTYPE, "NewValue"}, {UA_NS0ID_AUDITWRITEUPDATEEVENTTYPE, "OldValue"}};
    UA_CreateSubscriptionRequest rq = UA_CreateSubscriptionRequest_default();
    rq.requestedPublishingInterval = 50;
    UA_CreateSubscriptionResponse rs = UA_Client_Subscriptions_create(c, rq, NULL, NULL, NULL);
    UA_SimpleAttributeOperand so[5];
    UA_QualifiedName qn[5];
    for (size_t i = 0; i < 5; i++) {
        UA_SimpleAttributeOperand_init(&so[i]);
        qn[i] = UA_QUALIFIEDNAME(0, (char *)F[i].name);
        so[i].typeDefinitionId = UA_NODEID_NUMERIC(0, F[i].type);
        so[i].browsePath = &qn[i];
        so[i].browsePathSize = 1;
        so[i].attributeId = UA_ATTRIBUTEID_VALUE;
    }
    UA_EventFilter filter;
    UA_EventFilter_init(&filter);
    filter.selectClauses = so;
    filter.selectClausesSize = 5;
    UA_MonitoredItemCreateRequest item;
    UA_MonitoredItemCreateRequest_init(&item);
    item.itemToMonitor.nodeId = UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER);
    item.itemToMonitor.attributeId = UA_ATTRIBUTEID_EVENTNOTIFIER;
    item.monitoringMode = UA_MONITORINGMODE_REPORTING;
    item.requestedParameters.queueSize = 100;
    UA_ExtensionObject_setValueNoDelete(&item.requestedParameters.filter, &filter, &UA_TYPES[UA_TYPES_EVENTFILTER]);
    UA_MonitoredItemCreateResult r = UA_Client_MonitoredItems_createEvent(c, rs.subscriptionId, UA_TIMESTAMPSTORETURN_BOTH, item, seen,
                                                                          on_audit_event, NULL);
    bool ok = r.statusCode == UA_STATUSCODE_GOOD;
    UA_MonitoredItemCreateResult_clear(&r);
    return ok;
}

static bool saw(UA_Client *c, gw_sb *seen, const char *line) {
    UA_Client_run_iterate(c, 10);
    return seen->buf && strstr(seen->buf, line);
}

static void test_write_policy(void) {
    static const char *const POLICY =
        "{\"mode\":\"allowlist\",\"allow\":[\"hr/1*\",\"hr/5\",\"coil/0\"],\"deny\":[\"hr/13\"],\"record_previous\":true,"
        "\"limits\":{\"hr/10\":{\"min\":0,\"max\":80},\"hr/11\":{\"max_step\":5},\"hr/12\":{\"values\":[1,2]},"
        "\"hr/15*\":{\"verify\":true}},\"rate\":{\"per_address_ms\":0}}";
    mb_server srv = {.map = modbus_mapping_new(100, 100, 200, 100)};
    pthread_mutex_init(&srv.mu, NULL);
    CHECKM(mb_server_start(&srv), "Modbus test server listens");
    char *state = gw_printf("%s/writes-state.json", workdir), *file = gw_printf("%s/writes.jsonl", workdir);
    gw_sb sb = {0}; /* paths are spliced in: the config is a printf format itself */
    gw_sb_add(&sb,
        "{\"endpoint\":{\"port\":%1$d},\"security\":{\"policies\":[\"None\"]},"
        "\"auth\":{\"anonymous\":true,\"username_password\":[{\"user\":\"alice\",\"password\":\"alice-pw-1\"}]},"
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{" HUB_AUTH
        "\"persist\":true,\"state_file\":\"");
    gw_sb_add(&sb, state);
    gw_sb_add(&sb, "\",\"audit\":{\"log\":\"all\",\"opcua_events\":true,\"file\":\"");
    gw_sb_add(&sb, file);
    gw_sb_add(&sb, "\"},"
        "\"tags\":[{\"name\":\"SP\",\"datatype\":\"double\"},{\"name\":\"Far\",\"datatype\":\"double\"}]}}");
    char *c = gw_sb_take(&sb);
    bool up = start_server(c);
    if (!up) {
        CHECKM(false, "server starts");
        goto out;
    }
    CHECKM(put_policy("POST", "/connectors", "{\"mode\":\"sometimes\"}") == 422, "an unknown mode is refused");
    CHECKM(put_policy("POST", "/connectors", "{\"mode\":\"open\",\"refuse_when\":[\"program\"]}") == 422,
           "refuse_when is refused for a kind that knows no PLC state");
    CHECKM(put_policy("POST", "/connectors", "{\"mode\":\"open\",\"limits\":{\"hr/1\":{\"min\":3,\"max\":1}}}") == 422,
           "min above max is refused");
    CHECKM(put_policy("POST", "/connectors", POLICY) == 201, "a connector with a write policy");
    CHECKM(WAIT_FOR(connector_state_is("mb", "running"), 5000), "it connects");
    long st = api("POST", "/routes", "{\"id\":\"sp\",\"source\":\"tag:SP\",\"target\":\"mb:hr/10\"}", NULL);
    st += api("POST", "/routes", "{\"id\":\"far\",\"source\":\"tag:Far\",\"target\":\"mb:hr/50\"}", NULL);
    CHECKM(st == 402, "routes to it");
    st = api("POST", "/bridges",
             "{\"id\":\"line\",\"type\":\"modbus-to-opcua\",\"source\":{\"connector\":\"mb\",\"poll_interval_ms\":100,"
             "\"points\":[{\"name\":\"Speed\",\"address\":\"hr/10\",\"writable\":true},"
             "{\"name\":\"Locked\",\"address\":\"hr/20\",\"writable\":true}]}}", NULL);
    CHECKM(st == 201, "a bridge from it");

    /* REST */
    CHECKM(dev_write("mb", "hr/10", "50", NULL) == 200 && mb_hr(&srv, 10) == 50, "an allowed write");
    CHECK_AUDIT("address=hr/10", "api", "admin", NULL, "written", "... audited with the token's name");
    cJSON *r = audit_one("address=hr/10");
    CHECKM(gw_json_num(r, "value", -1) == 50 && gw_json_num(r, "previous", -1) == 0, "... with the new and the previous value");
    cJSON_Delete(r);
    CHECKM(refused_as("mb", "hr/20", "1", 403, "write_refused") && refused_as("mb", "hr/13", "1", 403, "write_refused"),
           "outside the allowlist, and denied");
    CHECKM(refused_as("mb", "hr/10", "81", 422, "value_out_of_limits") && refused_as("mb", "hr/12", "3", 422, "value_out_of_limits"),
           "above max, and not one of the values");
    CHECKM(refused_as("mb", "hr/11", "6", 422, "value_out_of_limits") && dev_write("mb", "hr/11", "5", NULL) == 200 &&
               dev_write("mb", "hr/11", "10", NULL) == 200 && refused_as("mb", "hr/11", "16", 422, "value_out_of_limits"),
           "max_step counts from the value in the device");
    mb_set_hr(&srv, 11, 100);
    CHECKM(dev_write("mb", "hr/11", "104", NULL) == 200, "... also when the device changed it");
    CHECKM(mb_hr(&srv, 20) == 0 && mb_hr(&srv, 13) == 0 && mb_hr(&srv, 10) == 50 && mb_hr(&srv, 12) == 0 && mb_hr(&srv, 11) == 104,
           "nothing refused reached the device");
    CHECK_AUDIT("address=hr/20", "api", "admin", NULL, "refused", "refusals are audited");
    CHECKM(dev_write("mb", "hr/15", "7", NULL) == 200, "a verified write");
    CHECK_AUDIT("address=hr/15", "api", "admin", NULL, "verified", "... audited as verified");
    CHECKM(api("POST", "/connectors/mb/call", "{\"method\":\"mask_write_register\",\"args\":{\"address\":\"hr/10\",\"and_mask\":0,\"or_mask\":1}}", NULL) == 403 &&
               mb_hr(&srv, 10) == 50,
           "a method that writes needs a call: entry");
    CHECK_AUDIT("address=mask_write_register", "api", "admin", NULL, "refused", "... and is audited");

    /* a route */
    put_value("SP", "60");
    CHECKM(WAIT_FOR(mb_hr(&srv, 10) == 60, 3000), "a route writes within the limits");
    CHECK_AUDIT("address=hr/10", "api", "admin", "route:sp", "written", "... audited with who wrote the tag, via the route");
    put_value("SP", "90");
    put_value("Far", "1");
    CHECK_AUDIT("address=hr/10&result=refused", "api", "admin", "route:sp", "refused", "a route above the limit is refused");
    CHECK_AUDIT("address=hr/50", "api", "admin", "route:far", "refused", "a route to a forbidden address is refused");
    CHECKM(mb_hr(&srv, 10) == 60 && mb_hr(&srv, 50) == 0, "... and nothing is written");

    /* a bridge, from OPC UA */
    CHECKM(tag_field_is("Modbus/mb/Speed", "access", "readwrite") && tag_field_is("Modbus/mb/Locked", "access", "read"),
           "a writable point the policy forbids is a read-only node");
    UA_Client *ua = ua_connect(), *al = ua_connect_as("alice", "alice-pw-1");
    CHECKM(ua && al, "OPC UA clients connect");
    UA_UInt16 ns = ua ? ua_ns(ua, "urn:opcua-server:hub") : 0;
    UA_Client *ev = ua_connect();
    gw_sb events = {0};
    CHECKM(ev && subscribe_audit(ev, &events), "a client subscribes to audit events");
    if (ua && al) {
        CHECKM(ua_write_double(al, ns, "Modbus/mb/Speed", 70) == UA_STATUSCODE_GOOD ||
                   ua_write_uint16(al, ns, "Modbus/mb/Speed", 70) == UA_STATUSCODE_GOOD,
               "an OPC UA write to a point");
        CHECKM(WAIT_FOR(mb_hr(&srv, 10) == 70, 3000), "... reaches the device");
        CHECK_AUDIT("address=hr/10", "opcua", "alice", "bridge:line", "written", "... audited with the OPC UA user");
        ua_write_uint16(ua, ns, "Modbus/mb/Speed", 200);
        CHECK_AUDIT("address=hr/10", "opcua", "anonymous", "bridge:line", "refused", "above the limit: refused");
        CHECKM(mb_hr(&srv, 10) == 70 && WAIT_FOR(tag_num("Modbus/mb/Speed") == 70, 3000), "... the point shows the device's value again");
        CHECKM(run_script(al, "opc.write(opc.tag('Modbus/mb/Speed'), 72)", "").ok && WAIT_FOR(mb_hr(&srv, 10) == 72, 3000), "a write by a script reaches the device");
        CHECK_AUDIT("address=hr/10", "opcua", "alice", "bridge:line", "written", "... audited with who called the script");
        CHECKM(run_script(al, "opc.write(opc.tag('Modbus/mb/Speed'), 200)", "").ok, "the write policy counts for scripts");
        CHECK_AUDIT("address=hr/10", "opcua", "alice", "bridge:line", "refused", "... too");
        CHECKM(run_script(al, "opc.write(opc.tag('Modbus/mb/Speed'), 70)", "").ok && WAIT_FOR(mb_hr(&srv, 10) == 70 && tag_num("Modbus/mb/Speed") == 70, 3000), "and back");
        if (ev) {
            CHECKM(WAIT_FOR(saw(ev, &events, "opcua:alice|mb:hr/10|true|70.0|60.0\n"), 3000), "an event says who wrote what, and the value before");
            CHECKM(WAIT_FOR(saw(ev, &events, "opcua:anonymous|mb:hr/10|false|200.0|"), 3000), "... and what was refused (%s)", events.buf ? events.buf : "");
        }
        CHECKM(ua_write_uint16(ua, ns, "Modbus/mb/Locked", 1) != UA_STATUSCODE_GOOD, "the forbidden point refuses the write");
    }

    /* the audit API */
    cJSON *o = NULL;
    CHECKM(api("GET", "/audit/writes?limit=2&connector=mb&origin=api:*", NULL, &o) == 200 &&
               cJSON_GetArraySize(cJSON_GetObjectItem(o, "items")) == 2 && gw_json_str(o, "next_cursor", NULL),
           "the audit is filtered and paged");
    char *next = gw_printf("/audit/writes?limit=2&connector=mb&origin=api:*&cursor=%s", gw_json_str(o, "next_cursor", ""));
    double last = gw_json_num(cJSON_GetArrayItem(cJSON_GetObjectItem(o, "items"), 1), "seq", 0);
    cJSON_Delete(o);
    CHECKM(api("GET", next, NULL, &o) == 200 && gw_json_num(cJSON_GetArrayItem(cJSON_GetObjectItem(o, "items"), 0), "seq", 1e9) < last,
           "... the next page is older");
    cJSON_Delete(o);
    free(next);
    CHECKM(api("GET", "/audit/writes?cursor=x", NULL, NULL) == 422 && api("GET", "/audit/writes?from=yesterday", NULL, NULL) == 422,
           "a bad cursor and a bad time are refused");

    /* another policy, without a reconnect */
    int before = mb_requests(&srv, 1);
    st = put_policy("PUT", "/connectors/mb", "{\"mode\":\"allowlist\",\"allow\":[\"hr/20\",\"call:mask_write_register\"]}");
    CHECKM(st == 200 && connector_state_is("mb", "running") && mb_requests(&srv, 1) >= before, "a new policy is applied live (%ld)", st);
    CHECKM(WAIT_FOR(tag_field_is("Modbus/mb/Speed", "access", "read") && tag_field_is("Modbus/mb/Locked", "access", "readwrite"), 3000),
           "... and the bridge's nodes follow it");
    CHECKM(refused_as("mb", "hr/10", "1", 403, "write_refused") && dev_write("mb", "hr/20", "9", NULL) == 200, "... as do writes");
    st = api("POST", "/connectors/mb/call", "{\"method\":\"mask_write_register\",\"args\":{\"address\":\"hr/20\",\"and_mask\":0,\"or_mask\":3}}", NULL);
    CHECKM(st == 200 && mb_hr(&srv, 20) == 3, "a method with its call: entry (%ld)", st);
    CHECK_AUDIT("address=mask_write_register", "api", "admin", NULL, "written", "... audited");

    /* the freeze */
    CHECKM(api("POST", "/writes/freeze", "{}", NULL) == 422, "a freeze needs a reason");
    CHECKM(api("POST", "/writes/freeze", "{\"reason\":\"maintenance\"}", &o) == 200 && cJSON_IsTrue(cJSON_GetObjectItem(o, "frozen")) &&
               gw_str_eq(gw_json_str(o, "by", NULL), "api:admin") && cJSON_IsTrue(cJSON_GetObjectItem(o, "survives_restart")),
           "writes are frozen");
    cJSON_Delete(o);
    CHECKM(refused_as("mb", "hr/20", "1", 403, "writes_frozen"), "a frozen write is refused");
    CHECKM(api("POST", "/connectors/mb/read", "{\"addresses\":[\"hr/20\"]}", NULL) == 200, "reads go on");
    CHECK_AUDIT("address=hr/20", "api", "admin", NULL, "refused", "... audited");
    if (ua) {
        CHECKM(!seen_writable(ua, ns, "Modbus/mb/Locked") && ua_write_uint16(ua, ns, "Modbus/mb/Locked", 5) == UA_STATUSCODE_BADUSERACCESSDENIED,
               "an OPC UA client is told at once");
        CHECKM(ua_write_double(ua, ns, "SP", 61) == UA_STATUSCODE_GOOD, "a tag that is no point of a device can still be written");
        dev_write("local", "nsu=urn:opcua-server:hub;s=Modbus/mb/Locked", "6", NULL);
        CHECK_AUDIT("address=hr/20&result=refused", "api", "admin", "bridge:line", "refused", "a write through local is refused at the device, and audited");
        CHECKM(WAIT_FOR(tag_num("Modbus/mb/Locked") == 3, 3000) && mb_hr(&srv, 20) == 3, "the point shows the device's value");
        CHECKM(api("POST", "/writes/unfreeze", NULL, NULL) == 200 && seen_writable(ua, ns, "Modbus/mb/Locked") &&
                   api("POST", "/writes/freeze", "{\"reason\":\"maintenance\"}", NULL) == 200, "writable again when unfrozen");
    }
    if (ev) {
        CHECKM(WAIT_FOR(saw(ev, &events, "api:admin|freeze|true|null|null"), 3000), "the freeze is an event too");
        UA_Client_delete(ev);
    }
    free(gw_sb_take(&events));
    if (ua) UA_Client_delete(ua);
    if (al) UA_Client_delete(al);
    stop(&server_pid);
    char *text = read_file(file);
    CHECKM(strstr(text, "\"op\":\"freeze\"") && strstr(text, "\"name\":\"alice\"") && strstr(text, "maintenance"), "the audit file");
    CHECKM(!strstr(text, TOKEN), "... without the token itself");
    free(text);

    CHECKM(start_server(c), "server restarts");
    CHECKM(WAIT_FOR(connector_state_is("mb", "running"), 5000) && refused_as("mb", "hr/20", "1", 403, "writes_frozen"),
           "still frozen after a restart");
    CHECKM(api("GET", "/writes", NULL, &o) == 200 && gw_str_eq(gw_json_str(o, "reason", NULL), "maintenance"), "... with its reason");
    cJSON_Delete(o);
    CHECKM(bodyless_post_closes("/writes/unfreeze"), "a POST without Content-Length closes the connection");
    CHECKM(api("POST", "/writes/unfreeze", NULL, NULL) == 200 && dev_write("mb", "hr/20", "4", NULL) == 200, "unfrozen");

    /* a write queued while the device is away is checked again when it is back */
    CHECKM(put_policy("PUT", "/connectors/mb", "{\"mode\":\"open\"}") == 200, "an open policy");
    mb_server_stop(&srv);
    CHECKM(WAIT_FOR(!connector_state_is("mb", "running"), 5000), "the device goes away");
    st = dev_write("mb", "hr/30", "1", NULL);
    CHECKM(st == 200, "a write is queued (%ld)", st);
    dev_write("mb", "hr/31", "1", NULL);
    CHECK_AUDIT("address=hr/30", "api", "admin", NULL, "queued", "... audited as queued");
    CHECKM(put_policy("PUT", "/connectors/mb", "{\"mode\":\"open\",\"deny\":[\"hr/30\"]}") == 200, "the policy forbids it meanwhile");
    CHECKM(mb_server_start(&srv) && WAIT_FOR(mb_hr(&srv, 31) == 1, 6000) && mb_hr(&srv, 30) == 0, "only what is still allowed is written");
    CHECK_AUDIT("address=hr/30", "api", "admin", NULL, "refused", "... the other is audited as refused");
    CHECK_AUDIT("address=hr/31", "api", "admin", NULL, "written", "... and this one as written");

    CHECKM(put_policy("PUT", "/connectors/mb", "null") == 422, "write_policy: null is refused");
    st = api("GET", "/writes", NULL, &o);
    CHECKM(st == 200 && cJSON_GetArraySize(cJSON_GetObjectItem(o, "without_policy")) == 0, "no connector without a policy");
    cJSON_Delete(o);
    stop(&server_pid);
out:
    mb_server_stop(&srv);
    modbus_mapping_free(srv.map);
    pthread_mutex_destroy(&srv.mu);
    free(state);
    free(file);
    free(c);
}

/* refuse_when, for every kind that has an emulator with a run state. Nothing reads from the
 * connectors and their own status checks are off: the state is asked before each write. */
static void test_write_plc_state(void) {
    if (access("/usr/bin/python3", X_OK)) {
        fprintf(stderr, "SKIP test_write_plc_state: no /usr/bin/python3\n");
        return;
    }
    enum { ADS, FINS, MELSEC, KEYENCE, PANASONIC, SAIA, BACNET, PCCC, CIP, S7, N };
    static const struct {
        const char *id, *address, *value, *file, *stop, *run; /* the emulator's file and what it takes to stop and run */
        const char *fault_file, *fault;                       /* NULL: no fault */
    } K[N] = {
        [ADS] = {"ads", "GVL.setpoint", "2.5", "state", "6", "5", "state", "11"},
        [FINS] = {"fins", "D10", "7", "mode", "0", "4", NULL, NULL},
        [MELSEC] = {"melsec", "D10", "7", "mode", "2", "0", NULL, NULL},
        [KEYENCE] = {"keyence", "DM10", "7", "mode", "0", "1", NULL, NULL},
        [PANASONIC] = {"panasonic", "DT10", "7", "mode", "0", "1", NULL, NULL},
        [SAIA] = {"saia", "R10", "7", "mode", "S", "R", "mode", "H"},
        [BACNET] = {"bacnet", "av:1", "2.5", "status", "3", "0", "status", "4"},
        [PCCC] = {"pccc", "N7:5", "7", "mode", "program", "run", "fault", ""},
        [CIP] = {"cip", "Setpoint", "7", "mode", "program", "run", "fault", ""},
        [S7] = {"s7", "DB1.DBW4", "7", NULL, NULL, NULL, NULL, NULL},
    };
    ads_emu e[N] = {0};
    for (int k = 0; k < S7; k++) {
        snprintf(e[k].dir, sizeof e[k].dir, "%s/state-%s", workdir, K[k].id);
        mkdir(e[k].dir, 0755);
    }
    bool ok = ads_emu_start(&e[ADS], "4") && fins_emu_start(&e[FINS], "0") && melsec_emu_start(&e[MELSEC], melsec_port, "ql") &&
              keyence_emu_start(&e[KEYENCE]) && panasonic_emu_start(&e[PANASONIC]) && saia_emu_start(&e[SAIA]) &&
              bacnet_emu_start(&e[BACNET], bacnet_port, NULL) && pccc_emu_start(&e[PCCC], pccc_port, NULL) &&
              cip_emu_start(&e[CIP]);
    CHECKM(ok, "emulators listen");
    const char *why = NULL;
    s7_server srv = {.api = gw_snap7(&why)};
    srv.m = srv.api ? mmap(NULL, sizeof *srv.m, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0) : MAP_FAILED;
    if (srv.m != MAP_FAILED) srv.m->cpu = S7_CPU_RUN;
    bool s7 = srv.m != MAP_FAILED && s7_server_start(&srv);
    if (!s7) fprintf(stderr, "  skip s7: %s\n", why ? why : "the test server does not start");
#define WP "\"write_policy\":{\"mode\":\"open\",\"refuse_when\":[\"program\",\"fault\"]}}}"
#define LO "\"config\":{\"host\":\"127.0.0.1\",\"timeout_ms\":500,\"port\":%d,"
    char *body = gw_printf(
        "\"demo\":{\"methods\":false,\"events\":false},\"hub\":{%s\"connectors\":["
        "{\"id\":\"ads\",\"kind\":\"ads\"," LO "\"ams_net_id\":\"127.0.0.1.1.1\",\"state_check_ms\":60000,"
        "\"route\":{\"username\":\"Administrator\",\"password\":\"1\",\"port\":%d}," WP ","
        "{\"id\":\"fins\",\"kind\":\"fins\"," LO "\"status_interval_ms\":0," WP ","
        "{\"id\":\"melsec\",\"kind\":\"melsec\"," LO "\"status_interval_ms\":0," WP ","
        "{\"id\":\"keyence\",\"kind\":\"keyence\"," LO "\"status_interval_ms\":0," WP ","
        "{\"id\":\"panasonic\",\"kind\":\"panasonic\"," LO "\"status_interval_ms\":0," WP ","
        "{\"id\":\"saia\",\"kind\":\"saia\"," LO "\"status_interval_ms\":0," WP ","
        "{\"id\":\"bacnet\",\"kind\":\"bacnet\"," LO "\"status_interval_ms\":0," WP ","
        "{\"id\":\"pccc\",\"kind\":\"pccc\"," LO "\"status_interval_ms\":0," WP ","
        "{\"id\":\"cip\",\"kind\":\"cip\"," LO "\"status_interval_ms\":0," WP ","
        "{\"id\":\"s7\",\"kind\":\"s7\"," LO "\"rack\":0,\"slot\":2,\"cpu_state_check_ms\":0," WP "]}}",
        HUB_AUTH, ads_port, ads_udp_port, fins_port, melsec_port, keyence_port, panasonic_port, saia_port, bacnet_port, pccc_port, cip_port, s7_port);
    char *c = cfg(body);
    free(body);
    ok = ok && start_server(c);
    free(c);
    CHECKM(ok, "server starts");
    for (int k = 0; ok && k < N; k++) {
        const char *id = K[k].id;
        if (k == S7 && !s7) continue;
        CHECKM(WAIT_FOR(connector_state_is(id, "running"), 8000) && dev_write(id, K[k].address, K[k].value, NULL) == 200,
               "%s: written in RUN", id);
        if (k == S7) srv.m->cpu = S7_CPU_STOP;
        else ads_file(&e[k], K[k].file, K[k].stop);
    }
    sleep_ms(400); /* the emulators look at their files */
    for (int k = 0; ok && k < N; k++)
        if (k != S7 || s7)
            CHECKM(refused_as(K[k].id, K[k].address, K[k].value, 409, "plc_state"), "%s: refused when stopped", K[k].id);
    for (int k = 0; ok && k < N; k++) {
        if (k == S7 && s7) srv.m->cpu = S7_CPU_RUN;
        else if (k != S7) ads_file(&e[k], K[k].file, K[k].run);
    }
    sleep_ms(400);
    for (int k = 0; ok && k < N; k++) {
        if (k == S7 && !s7) continue;
        CHECKM(dev_write(K[k].id, K[k].address, K[k].value, NULL) == 200, "%s: written again in RUN", K[k].id);
        if (K[k].fault_file) ads_file(&e[k], K[k].fault_file, K[k].fault);
    }
    sleep_ms(400);
    for (int k = 0; ok && k < N; k++)
        if (K[k].fault_file)
            CHECKM(refused_as(K[k].id, K[k].address, K[k].value, 409, "plc_state"), "%s: refused on a fault", K[k].id);
    stop(&server_pid);
    if (s7) s7_server_stop(&srv);
    if (srv.m != MAP_FAILED) munmap(srv.m, sizeof *srv.m);
    for (int k = 0; k < S7; k++) stop(&e[k].pid);
}

int main(int argc, char **argv) {
    if (argc > 1) server_bin = argv[1];
    if (access(server_bin, X_OK)) {
        fprintf(stderr, "no server binary at %s\n", server_bin);
        return 2;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    atexit(cleanup);
    snprintf(workdir, sizeof workdir, "/tmp/opcua-e2e-XXXXXX");
    if (!mkdtemp(workdir)) return 2;
    /* Every port stays below the kernel's ephemeral range (32768..60999 by default), where a client
     * socket of this or another process may already hold it: base_port 20000..29999, edge_base
     * 10000..15999, fake-Kubernetes pods 16000..19999. */
    base_port = 20000 + (int)(getpid() % 1000) * 10;
    ua_port = base_port;
    http_port = base_port + 1;
    mq_port = base_port + 2;
    mq_tls_port = 30000 + (int)(getpid() % 1000) * 2;
    mb_port = base_port + 3;
    s7_port = base_port + 5;
    s7plus_port = base_port + 6;
    ads_port = base_port + 7;
    ads_udp_port = base_port + 8;
    fins_port = base_port + 9;
    cip_port = base_port + 4;
    /* two MELSEC emulators (Q and iQ-R), above the TLS broker's ports and below the ephemeral range */
    melsec_port = 32000 + (int)(getpid() % 384) * 2;
    keyence_port = 17000 + (int)(getpid() % 384) * 2;
    panasonic_port = 16000 + (int)(getpid() % 384) * 2;
    bacnet_port = 19000 + (int)(getpid() % 384) * 2;
    pccc_port = 18000 + (int)(getpid() % 384) * 2;
    saia_port = 14000 + (int)(getpid() % 384) * 2;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    mosquitto_lib_init();
    fprintf(stderr, "e2e: %s, logs in %s\n", server_bin, workdir);
    bool broker = start_broker();
    have_broker = broker;
    SCENARIO(test_nodesets);
    SCENARIO(test_password_env);
    SCENARIO(test_config_layering);
    SCENARIO(test_server_settings);
    SCENARIO(test_secure_server);
    SCENARIO(test_hub_limits);
    SCENARIO(test_tag_history);
    SCENARIO(test_listen_and_shutdown);
    SCENARIO(test_websocket);
    SCENARIO(test_script);
    SCENARIO_WITH("modbus", test_modbus);
    SCENARIO_WITH("modbus", test_modbus_bridge);
    SCENARIO_WITH("modbus", test_modbus_rtu);
    SCENARIO_WITH("s7", test_s7);
    SCENARIO_WITH("modbus s7", test_quarantine);
    SCENARIO_WITH("modbus", test_write_burst);
    SCENARIO_WITH("modbus", test_poll_rates);
    SCENARIO_WITH("s7plus", test_s7plus);
    SCENARIO_WITH("ads", test_ads);
    SCENARIO_WITH("fins", test_fins);
    SCENARIO_WITH("melsec", test_melsec);
    SCENARIO_WITH("keyence", test_keyence);
    SCENARIO_WITH("panasonic", test_panasonic);
    SCENARIO_WITH("saia", test_saia);
    SCENARIO_WITH("bacnet", test_bacnet);
    SCENARIO_WITH("pccc", test_pccc);
    SCENARIO_WITH("cip", test_cip);
    SCENARIO_WITH("modbus", test_write_policy);
    SCENARIO_WITH("modbus", test_four_eyes);
    SCENARIO_WITH("modbus", test_write_rights);
    SCENARIO_WITH("ads bacnet cip fins keyence melsec panasonic pccc s7 saia", test_write_plc_state);
    if (broker) {
        SCENARIO(test_mqtt_to_opcua);
        SCENARIO(test_first_values);
        SCENARIO(test_opcua_to_mqtt);
        SCENARIO(test_source_loss);
        SCENARIO(test_sparkplug_to_opcua);
        SCENARIO(test_opcua_to_sparkplug);
        SCENARIO_WITH("ads cip fins modbus rest", test_edge_fleet);
        SCENARIO_WITH("ads", test_edge_deploy);
        SCENARIO(test_throughput);
        if (have_tls_broker) SCENARIO(test_mqtt_tls);
        else fprintf(stderr, "SKIP MQTT over TLS: openssl could not make the test certificates\n");
    } else {
        fprintf(stderr, "SKIP MQTT and Sparkplug scenarios: no mosquitto (set $MOSQUITTO)\n");
    }
    mosquitto_lib_cleanup();
    curl_global_cleanup();
    TEST_MAIN_END();
}
