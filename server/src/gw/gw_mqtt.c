/* MQTT client on libmosquitto. */
#define _GNU_SOURCE
#include "gw_mqtt.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gw_conn.h"

static pthread_once_t g_init = PTHREAD_ONCE_INIT;
static void lib_init(void) { mosquitto_lib_init(); }

struct gw_mqtt {
    struct mosquitto *m;
    bool v5;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool got_connack;
    int connack;
    bool connected;
    bool closing;
    bool loop_running;
    gw_mqtt_on_message on_message;
    gw_mqtt_on_lost on_lost;
    void *ctx;
    int acked[64]; /* ring of the latest acknowledged message ids (QoS > 0) */
    unsigned nacked;
};

static void on_publish(struct mosquitto *m, void *obj, int mid, int rc, const mosquitto_property *props) {
    gw_mqtt *c = obj;
    pthread_mutex_lock(&c->mu);
    c->acked[c->nacked++ % 64] = rc == 0 ? mid : -mid;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
}

static void on_connect(struct mosquitto *m, void *obj, int rc, int flags, const mosquitto_property *props) {
    gw_mqtt *c = obj;
    pthread_mutex_lock(&c->mu);
    c->got_connack = true;
    c->connack = rc;
    c->connected = rc == 0;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
}

static void on_disconnect(struct mosquitto *m, void *obj, int rc, const mosquitto_property *props) {
    gw_mqtt *c = obj;
    pthread_mutex_lock(&c->mu);
    bool report = c->connected && !c->closing && rc != 0;
    c->connected = false;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    if (report && c->on_lost) {
        char buf[160];
        snprintf(buf, sizeof buf, "broker connection lost: %s",
                 rc == MOSQ_ERR_KEEPALIVE ? "keepalive timeout"
                 : c->v5 && rc > 0x7f ? mosquitto_reason_string(rc)
                                      : mosquitto_strerror(rc));
        c->on_lost(c->ctx, buf);
    }
}

static void on_msg(struct mosquitto *m, void *obj, const struct mosquitto_message *msg, const mosquitto_property *props) {
    gw_mqtt *c = obj;
    if (c->closing || !c->on_message) return;
    c->on_message(c->ctx, msg->topic, msg->payload, msg->payloadlen, msg->retain, props);
}

static bool permanent_reason(bool v5, int rc) {
    if (v5) return rc == 0x84 || rc == 0x85 || rc == 0x86 || rc == 0x87 || rc == 0x8A || rc == 0x8C;
    return rc == 1 || rc == 2 || rc == 4 || rc == 5;
}

static bool parse_url(const char *url, char *host, size_t hostn, int *port, bool *secure) {
    *secure = gw_starts_with(url, "mqtts://");
    const char *p = url + (*secure ? 8 : 7);
    size_t n = strcspn(p, ":/");
    if (!n || n >= hostn) return false;
    memcpy(host, p, n);
    host[n] = 0;
    *port = *secure ? 8883 : 1883;
    if (p[n] == ':') *port = atoi(p + n + 1);
    return *port > 0 && *port < 65536;
}

gw_mqtt *gw_mqtt_open(const cJSON *config, const char *client_id, bool v5, bool clean, const gw_mqtt_will *will,
                      gw_mqtt_on_message on_message, gw_mqtt_on_lost on_lost, void *ctx, gw_err *err) {
    pthread_once(&g_init, lib_init);
    char host[256];
    int port;
    bool secure;
    if (!parse_url(gw_json_str(config, "broker_url", ""), host, sizeof host, &port, &secure)) {
        gw_fail(err, GW_E_PERMANENT, 0, "invalid broker_url");
        return NULL;
    }
    gw_mqtt *c = calloc(1, sizeof *c);
    pthread_mutex_init(&c->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&c->cv, &ca);
    pthread_condattr_destroy(&ca);
    c->v5 = v5;
    c->on_message = on_message;
    c->on_lost = on_lost;
    c->ctx = ctx;
    c->m = mosquitto_new(client_id, clean, c);
    if (!c->m) {
        gw_fail(err, GW_E_PERMANENT, 0, "cannot create the MQTT client: %s", strerror(errno));
        gw_mqtt_close(c);
        return NULL;
    }
    mosquitto_int_option(c->m, MOSQ_OPT_PROTOCOL_VERSION, v5 ? MQTT_PROTOCOL_V5 : MQTT_PROTOCOL_V311);
    mosquitto_connect_v5_callback_set(c->m, on_connect);
    mosquitto_disconnect_v5_callback_set(c->m, on_disconnect);
    mosquitto_message_v5_callback_set(c->m, on_msg);
    mosquitto_publish_v5_callback_set(c->m, on_publish);
    mosquitto_reconnect_delay_set(c->m, 3600, 3600, false); /* the runtime reconnects, not libmosquitto */
    const char *user = gw_json_str(config, "username", NULL);
    if (user) mosquitto_username_pw_set(c->m, user, gw_json_str(config, "password", NULL));
    if (will && will->topic) {
        int rc = mosquitto_will_set_v5(c->m, will->topic, will->len, will->payload, will->qos, will->retain, NULL);
        if (rc != MOSQ_ERR_SUCCESS) {
            gw_fail(err, GW_E_PERMANENT, 0, "invalid last will: %s", mosquitto_strerror(rc));
            gw_mqtt_close(c);
            return NULL;
        }
    }
    if (secure) {
        const cJSON *tls = cJSON_GetObjectItem(config, "tls");
        const char *ca_file = gw_json_str(tls, "ca_file", NULL);
        int rc = MOSQ_ERR_SUCCESS;
        if (!ca_file) rc = mosquitto_int_option(c->m, MOSQ_OPT_TLS_USE_OS_CERTS, 1);
        if (rc == MOSQ_ERR_SUCCESS)
            rc = mosquitto_tls_set(c->m, ca_file, ca_file ? NULL : "/etc/ssl/certs", gw_json_str(tls, "client_cert", NULL),
                                   gw_json_str(tls, "client_key", NULL), NULL);
        if (rc == MOSQ_ERR_SUCCESS && gw_json_bool(tls, "insecure_skip_verify", false)) {
            mosquitto_tls_insecure_set(c->m, true);
            rc = mosquitto_tls_opts_set(c->m, 0 /* SSL_VERIFY_NONE */, NULL, NULL);
        }
        if (rc != MOSQ_ERR_SUCCESS) {
            gw_fail(err, GW_E_PERMANENT, 0, "TLS setup failed: %s", mosquitto_strerror(rc));
            gw_mqtt_close(c);
            return NULL;
        }
    }
    int keepalive = (int)gw_json_num(config, "keepalive_s", 30);
    int rc = mosquitto_connect_bind_v5(c->m, host, port, keepalive, NULL, NULL);
    if (rc != MOSQ_ERR_SUCCESS) {
        const char *why = rc == MOSQ_ERR_ERRNO ? strerror(errno) : mosquitto_strerror(rc);
        bool perm = rc == MOSQ_ERR_TLS && why && strstr(why, "certificate");
        gw_fail(err, perm ? GW_E_PERMANENT : GW_E_IO, 0, "cannot connect to %s:%d: %s", host, port, why);
        gw_mqtt_close(c);
        return NULL;
    }
    if (mosquitto_loop_start(c->m) != MOSQ_ERR_SUCCESS) {
        gw_fail(err, GW_E_IO, 0, "cannot start the MQTT network thread");
        gw_mqtt_close(c);
        return NULL;
    }
    c->loop_running = true;
    double tmo = gw_json_num(config, "connect_timeout_s", 10);
    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    long long ns = (long long)dl.tv_nsec + (long long)(tmo * 1e9);
    dl.tv_sec += (time_t)(ns / 1000000000LL);
    dl.tv_nsec = (long)(ns % 1000000000LL);
    pthread_mutex_lock(&c->mu);
    while (!c->got_connack)
        if (pthread_cond_timedwait(&c->cv, &c->mu, &dl) != 0) break;
    bool got = c->got_connack;
    int ack = c->connack;
    pthread_mutex_unlock(&c->mu);
    if (!got) {
        gw_fail(err, GW_E_IO, 0, "cannot connect to %s:%d: no CONNACK within %gs", host, port, tmo);
        gw_mqtt_close(c);
        return NULL;
    }
    if (ack != 0) {
        const char *why = v5 ? mosquitto_reason_string(ack) : mosquitto_connack_string(ack);
        if (permanent_reason(v5, ack)) gw_fail(err, GW_E_PERMANENT, 0, "broker refused the connection: %s", why);
        else gw_fail(err, GW_E_IO, 0, "cannot connect to %s:%d: %s", host, port, why);
        gw_mqtt_close(c);
        return NULL;
    }
    return c;
}

void gw_mqtt_close(gw_mqtt *c) {
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    c->closing = true;
    pthread_mutex_unlock(&c->mu);
    if (c->m) {
        mosquitto_disconnect(c->m);
        if (c->loop_running) mosquitto_loop_stop(c->m, false);
        mosquitto_destroy(c->m);
    }
    pthread_mutex_destroy(&c->mu);
    pthread_cond_destroy(&c->cv);
    free(c);
}

bool gw_mqtt_v5(const gw_mqtt *c) { return c->v5; }

bool gw_mqtt_subscribe(gw_mqtt *c, const char *filter, int qos, gw_err *err) {
    int rc = mosquitto_subscribe_v5(c->m, NULL, filter, qos, 0, NULL);
    if (rc != MOSQ_ERR_SUCCESS) return gw_fail(err, GW_E_IO, 0, "subscribe failed: %s", mosquitto_strerror(rc));
    return true;
}

void gw_mqtt_unsubscribe(gw_mqtt *c, const char *filter) { mosquitto_unsubscribe_v5(c->m, NULL, filter, NULL); }

bool gw_mqtt_publish(gw_mqtt *c, const char *topic, const void *payload, int len, int qos, bool retain,
                     mosquitto_property *props, gw_err *err) {
    int rc = mosquitto_publish_v5(c->m, NULL, topic, len, payload, qos, retain, c->v5 ? props : NULL);
    mosquitto_property_free_all(&props);
    if (rc != MOSQ_ERR_SUCCESS) return gw_fail(err, GW_E_IO, 0, "publish failed: %s", mosquitto_strerror(rc));
    return true;
}

bool gw_mqtt_publish_wait(gw_mqtt *c, const char *topic, const void *payload, int len, int qos, bool retain,
                          int timeout_ms, gw_err *err) {
    int mid = 0;
    int rc = mosquitto_publish_v5(c->m, &mid, topic, len, payload, qos, retain, NULL);
    if (rc != MOSQ_ERR_SUCCESS) return gw_fail(err, GW_E_IO, 0, "publish failed: %s", mosquitto_strerror(rc));
    if (qos == 0) return true;
    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    long long ns = (long long)dl.tv_nsec + (long long)timeout_ms * 1000000LL;
    dl.tv_sec += (time_t)(ns / 1000000000LL);
    dl.tv_nsec = (long)(ns % 1000000000LL);
    int result = 0; /* 1 acked, -1 refused */
    pthread_mutex_lock(&c->mu);
    for (;;) {
        for (unsigned i = 0; i < 64 && i < c->nacked && !result; i++) {
            int a = c->acked[(c->nacked - 1 - i) % 64];
            if (a == mid) result = 1;
            else if (a == -mid) result = -1;
        }
        if (result || !c->connected) break;
        if (pthread_cond_timedwait(&c->cv, &c->mu, &dl) != 0) break;
    }
    bool connected = c->connected;
    pthread_mutex_unlock(&c->mu);
    if (result == 1) return true;
    if (result == -1) return gw_fail(err, GW_E_IO, 0, "the broker refused the message on %s", topic);
    if (!connected) return gw_fail(err, GW_E_IO, 0, "connection lost publishing on %s", topic);
    return gw_fail(err, GW_E_IO, 0, "no acknowledgement within %d ms for %s", timeout_ms, topic);
}

/* ------------------------------------------------------------------ topics */

const char *gw_mqtt_check_topic(const char *topic, bool wildcards) {
    if (!topic || !*topic) return "topic is empty";
    if (strlen(topic) > 65535) return "topic is too long";
    gw_strv lv = gw_split(topic, '/', false);
    const char *why = NULL;
    for (size_t i = 0; i < lv.n && !why; i++) {
        const char *l = lv.v[i];
        if (strchr(l, '+') || strchr(l, '#')) {
            if (!wildcards) why = "wildcards (+, #) are not allowed in a publish topic";
            else if (strcmp(l, "+") && strcmp(l, "#")) why = "a wildcard must fill a whole level";
            else if (!strcmp(l, "#") && i != lv.n - 1) why = "'#' must be the last level";
        }
    }
    gw_strv_free(&lv);
    return why;
}

bool gw_mqtt_has_wildcards(const char *topic) {
    gw_strv lv = gw_split(topic, '/', false);
    bool w = false;
    for (size_t i = 0; i < lv.n; i++)
        if (!strcmp(lv.v[i], "+") || !strcmp(lv.v[i], "#")) w = true;
    gw_strv_free(&lv);
    return w;
}

bool gw_mqtt_wildcard_parts(const char *pattern, const char *topic, gw_strv *out) {
    memset(out, 0, sizeof *out);
    gw_strv p = gw_split(pattern, '/', false), t = gw_split(topic, '/', false);
    bool ok = true;
    if (p.n && (!strcmp(p.v[0], "+") || !strcmp(p.v[0], "#")) && t.n && t.v[0][0] == '$') ok = false;
    size_t i = 0;
    for (; ok && i < p.n; i++) {
        if (!strcmp(p.v[i], "#")) {
            for (size_t j = i; j < t.n; j++) gw_strv_push(out, t.v[j]);
            goto done;
        }
        if (i >= t.n) ok = false;
        else if (!strcmp(p.v[i], "+")) gw_strv_push(out, t.v[i]);
        else if (strcmp(p.v[i], t.v[i])) ok = false;
    }
    if (ok && p.n != t.n) ok = false;
done:
    gw_strv_free(&p);
    gw_strv_free(&t);
    if (!ok) gw_strv_free(out);
    return ok;
}

bool gw_mqtt_matches(const char *pattern, const char *topic) {
    if (!gw_mqtt_has_wildcards(pattern)) return !strcmp(pattern, topic);
    gw_strv parts;
    bool ok = gw_mqtt_wildcard_parts(pattern, topic, &parts);
    gw_strv_free(&parts);
    return ok;
}

cJSON *gw_mqtt_check_broker_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    const cJSON *tls = cJSON_GetObjectItem(config, "tls");
    bool cert = gw_json_str(tls, "client_cert", NULL) && *gw_json_str(tls, "client_cert", "");
    bool key = gw_json_str(tls, "client_key", NULL) && *gw_json_str(tls, "client_key", "");
    if (cert != key) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "pointer", "/tls/client_cert");
        cJSON_AddStringToObject(e, "message", "client_cert and client_key go together");
        cJSON_AddItemToArray(errs, e);
    }
    return errs;
}

/* ---------------------------------------------------------------- payloads */

bool gw_utf8_valid(const void *data, size_t len) {
    const unsigned char *s = data;
    size_t i = 0;
    while (i < len) {
        unsigned char c = s[i];
        size_t n;
        if (c < 0x80) {
            i++;
            continue;
        }
        if (c >= 0xC2 && c <= 0xDF) n = 1;
        else if (c >= 0xE0 && c <= 0xEF) n = 2;
        else if (c >= 0xF0 && c <= 0xF4) n = 3;
        else return false;
        if (i + n >= len) return false;
        for (size_t k = 1; k <= n; k++)
            if ((s[i + k] & 0xC0) != 0x80) return false;
        i += n + 1;
    }
    return true;
}

bool gw_mqtt_decode(const void *payload, int len, const char *fmt, gw_value *out, char **why) {
    if (gw_str_eq(fmt, "raw")) {
        if (!gw_utf8_valid(payload, (size_t)len)) {
            *why = strdup("payload is not UTF-8 text");
            return false;
        }
        char *s = strndup(payload ? payload : "", (size_t)len);
        gw_value_init(out, cJSON_CreateString(s), GW_Q_GOOD);
        free(s);
        return true;
    }
    cJSON *doc = len > 0 ? cJSON_ParseWithLength(payload, (size_t)len) : NULL;
    if (!doc) {
        char shown[41];
        size_t n = len < 40 ? (size_t)len : 40;
        size_t k = 0;
        for (size_t i = 0; i < n; i++) {
            char ch = ((const char *)payload)[i];
            shown[k++] = (ch >= 32 && ch < 127) ? ch : '?';
        }
        shown[k] = 0;
        *why = gw_printf("payload is not JSON: '%s'", shown);
        return false;
    }
    gw_err err = {0};
    if (!gw_value_from_json(doc, out, &err)) {
        *why = strdup(err.message ? err.message : "invalid value");
        gw_err_clear(&err);
        return false;
    }
    return true;
}

char *gw_mqtt_encode(const gw_value *v, const char *fmt, int *len) {
    char *s;
    if (gw_str_eq(fmt, "raw")) {
        s = cJSON_IsString(v->value) ? strdup(v->value->valuestring) : v->value ? gw_json_print(v->value) : strdup("null");
    } else {
        cJSON *doc = cJSON_CreateObject();
        cJSON_AddItemToObject(doc, "value", v->value ? cJSON_Duplicate(v->value, true) : cJSON_CreateNull());
        cJSON_AddStringToObject(doc, "quality", gw_quality_name(v->quality));
        char ts[32];
        int64_t t = v->source_ts ? v->source_ts : v->server_ts ? v->server_ts : gw_now_ms();
        cJSON_AddStringToObject(doc, "timestamp", gw_ts_format(t, ts));
        if (v->quality != GW_Q_GOOD && v->status_detail) cJSON_AddStringToObject(doc, "status", v->status_detail);
        s = gw_json_print(doc);
        cJSON_Delete(doc);
    }
    *len = (int)strlen(s);
    return s;
}
