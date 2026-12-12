/* The "mqtt" connector kind: subscribe to topics and publish values.
 *
 * Addresses are topics; source addresses may use + and # (whole levels). A
 * wildcard route creates one tag per matching topic. Payloads are "json" (a bare
 * value or an envelope with value, quality and timestamp) or "raw" (UTF-8
 * text), chosen per route with `format`. Two internal formats serve bridges:
 * "message" delivers {payload (base64), retain, response_topic,
 * correlation_data (base64), user_properties}; "bytes" publishes a string
 * value as is, or {"b64": ...} decoded. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "gw_conn.h"
#include "gw_mqtt.h"

typedef struct {
    uint64_t key;
    char *pattern;
    char *fmt;
} msub;

typedef struct {
    char *filter;
    int count;
} mfilter;

typedef struct {
    gw_conn_ctx *x;
    gw_mqtt *cl;
    int default_qos;
    pthread_mutex_t mu;
    msub *subs;
    size_t nsubs;
    mfilter *filters;
    size_t nfilters;
} mq;

static bool valid_format(const char *f) {
    return !strcmp(f, "json") || !strcmp(f, "raw") || !strcmp(f, "message") || !strcmp(f, "bytes");
}

static const char *format_of(const cJSON *options, gw_err *err) {
    const char *f = gw_json_str(options, "format", "json");
    if (!valid_format(f)) {
        gw_fail(err, GW_E_IO, 0, "format must be one of json, raw");
        return NULL;
    }
    return f;
}

/* ---------------------------------------------------------------- config */

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = gw_mqtt_check_broker_config(config);
    const cJSON *lw = cJSON_GetObjectItem(config, "last_will");
    const char *why = lw ? gw_mqtt_check_topic(gw_json_str(lw, "topic", ""), false) : NULL;
    if (why) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "pointer", "/last_will/topic");
        cJSON_AddStringToObject(e, "message", why);
        cJSON_AddItemToArray(errs, e);
    }
    return errs;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    const char *why = gw_mqtt_check_topic(address, role == GW_ADDR_SOURCE);
    return why ? gw_invalid_address(err, address, "%s", why) : true;
}

static bool matches(const cJSON *config, const char *pattern, const char *address) {
    return gw_mqtt_matches(pattern, address);
}

static gw_strv wildcard_parts(const cJSON *config, const char *pattern, const char *address) {
    gw_strv out = {0};
    if (gw_mqtt_has_wildcards(pattern)) gw_mqtt_wildcard_parts(pattern, address, &out);
    return out;
}

static bool has_wildcards(const cJSON *config, const char *address) { return gw_mqtt_has_wildcards(address); }

/* ---------------------------------------------------------------- messages */

static cJSON *message_json(const void *payload, int len, bool retain, const mosquitto_property *props) {
    cJSON *o = cJSON_CreateObject();
    char *b = gw_base64_encode(payload, (size_t)len, false);
    cJSON_AddStringToObject(o, "payload", b);
    free(b);
    cJSON_AddBoolToObject(o, "retain", retain);
    char *rt = NULL;
    if (props && mosquitto_property_read_string(props, MQTT_PROP_RESPONSE_TOPIC, &rt, false)) {
        cJSON_AddStringToObject(o, "response_topic", rt);
        free(rt);
    } else {
        cJSON_AddNullToObject(o, "response_topic");
    }
    void *cd = NULL;
    uint16_t cdlen = 0;
    if (props && mosquitto_property_read_binary(props, MQTT_PROP_CORRELATION_DATA, &cd, &cdlen, false)) {
        char *e = gw_base64_encode(cd, cdlen, false);
        cJSON_AddStringToObject(o, "correlation_data", e);
        free(e);
        free(cd);
    } else {
        cJSON_AddNullToObject(o, "correlation_data");
    }
    cJSON *up = cJSON_AddObjectToObject(o, "user_properties");
    const mosquitto_property *p = props;
    bool skip = false;
    char *k = NULL, *v = NULL;
    while (p && (p = mosquitto_property_read_string_pair(p, MQTT_PROP_USER_PROPERTY, &k, &v, skip))) {
        cJSON_DeleteItemFromObject(up, k);
        cJSON_AddStringToObject(up, k, v);
        free(k);
        free(v);
        skip = true;
    }
    return o;
}

static void on_message(void *ctx, const char *topic, const void *payload, int len, bool retain,
                       const mosquitto_property *props) {
    mq *q = ctx;
    pthread_mutex_lock(&q->mu);
    for (size_t i = 0; i < q->nsubs; i++) {
        msub *s = &q->subs[i];
        if (!gw_mqtt_matches(s->pattern, topic)) continue;
        gw_value v;
        if (!strcmp(s->fmt, "message")) {
            gw_value_init(&v, message_json(payload, len, retain, props), GW_Q_GOOD);
            gw_conn_deliver(q->x, s->key, topic, &v);
            continue;
        }
        char *why = NULL;
        if (gw_mqtt_decode(payload, len, s->fmt, &v, &why)) {
            gw_conn_deliver(q->x, s->key, topic, &v);
        } else {
            gw_conn_deliver_error(q->x, s->key, topic, "%s", why);
            free(why);
        }
    }
    pthread_mutex_unlock(&q->mu);
}

static void on_lost(void *ctx, const char *reason) {
    mq *q = ctx;
    gw_conn_lost(q->x, "%s", reason);
}

/* --------------------------------------------------------------- lifecycle */

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    mq *q = calloc(1, sizeof *q);
    q->x = x;
    pthread_mutex_init(&q->mu, NULL);
    q->default_qos = (int)gw_json_num(config, "default_qos", 1);
    gw_mqtt_will will = {0}, *wp = NULL;
    const cJSON *lw = cJSON_GetObjectItem(config, "last_will");
    if (lw) {
        will.topic = gw_json_str(lw, "topic", "");
        will.payload = gw_json_str(lw, "payload", "");
        will.len = (int)strlen(will.payload);
        will.qos = (int)gw_json_num(lw, "qos", 1);
        will.retain = gw_json_bool(lw, "retain", false);
        wp = &will;
    }
    const char *cid = gw_json_str(config, "client_id", NULL);
    char *client_id = cid ? strdup(cid) : gw_printf("opcua-hub-%s", gw_conn_ctx_id(x));
    bool v5 = gw_str_eq(gw_json_str(config, "protocol_version", "5"), "5");
    q->cl = gw_mqtt_open(config, client_id, v5, gw_json_bool(config, "clean_start", true), wp, on_message, on_lost, q,
                         err);
    free(client_id);
    if (!q->cl) {
        pthread_mutex_destroy(&q->mu);
        free(q);
        return NULL;
    }
    return q;
}

static void stop(void *d) {
    mq *q = d;
    gw_mqtt_close(q->cl); /* joins the network thread: no callbacks after this */
    for (size_t i = 0; i < q->nsubs; i++) {
        free(q->subs[i].pattern);
        free(q->subs[i].fmt);
    }
    for (size_t i = 0; i < q->nfilters; i++) free(q->filters[i].filter);
    free(q->subs);
    free(q->filters);
    pthread_mutex_destroy(&q->mu);
    free(q);
}

/* ------------------------------------------------------------- operations */

static bool subscribe(void *d, uint64_t key, const char *address, const cJSON *options, gw_err *err) {
    mq *q = d;
    const char *fmt = format_of(options, err);
    if (!fmt) return false;
    int qos = (int)gw_json_num(options, "qos", q->default_qos);
    pthread_mutex_lock(&q->mu);
    mfilter *f = NULL;
    for (size_t i = 0; i < q->nfilters; i++)
        if (!strcmp(q->filters[i].filter, address)) f = &q->filters[i];
    if (!f && !gw_mqtt_subscribe(q->cl, address, qos, err)) {
        pthread_mutex_unlock(&q->mu);
        return false;
    }
    if (!f) {
        q->filters = realloc(q->filters, (q->nfilters + 1) * sizeof *q->filters);
        f = &q->filters[q->nfilters++];
        f->filter = strdup(address);
        f->count = 0;
    }
    f->count++;
    q->subs = realloc(q->subs, (q->nsubs + 1) * sizeof *q->subs);
    q->subs[q->nsubs++] = (msub){key, strdup(address), strdup(fmt)};
    pthread_mutex_unlock(&q->mu);
    return true;
}

static void unsubscribe(void *d, uint64_t key) {
    mq *q = d;
    pthread_mutex_lock(&q->mu);
    for (size_t i = 0; i < q->nsubs; i++) {
        if (q->subs[i].key != key) continue;
        char *pattern = q->subs[i].pattern;
        free(q->subs[i].fmt);
        q->subs[i] = q->subs[--q->nsubs];
        for (size_t j = 0; j < q->nfilters; j++) {
            if (strcmp(q->filters[j].filter, pattern)) continue;
            if (--q->filters[j].count == 0) {
                gw_mqtt_unsubscribe(q->cl, pattern);
                free(q->filters[j].filter);
                q->filters[j] = q->filters[--q->nfilters];
            }
            break;
        }
        free(pattern);
        break;
    }
    pthread_mutex_unlock(&q->mu);
}

static bool write_value(void *d, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    mq *q = d;
    const char *fmt = format_of(options, err);
    if (!fmt) return false;
    char *payload;
    int len;
    if (!strcmp(fmt, "bytes")) {
        const char *b64 = cJSON_IsObject(v->value) ? gw_json_str(v->value, "b64", NULL) : NULL;
        if (b64) {
            size_t n = 0;
            payload = (char *)gw_base64_decode(b64, &n, false);
            if (!payload) return gw_fail(err, GW_E_IO, 0, "bytes value is not base64");
            len = (int)n;
        } else {
            payload = cJSON_IsString(v->value) ? strdup(v->value->valuestring)
                      : v->value                  ? gw_json_print(v->value)
                                                  : strdup("");
            len = (int)strlen(payload);
        }
    } else {
        payload = gw_mqtt_encode(v, !strcmp(fmt, "raw") ? "raw" : "json", &len);
    }
    int qos = (int)gw_json_num(options, "qos", q->default_qos);
    mosquitto_property *props = NULL;
    if (gw_mqtt_v5(q->cl)) {
        const cJSON *extra = cJSON_GetObjectItem(options, "properties");
        const char *ct = gw_json_str(extra, "content_type", !strcmp(fmt, "json") ? "application/json" : NULL);
        if (ct) mosquitto_property_add_string(&props, MQTT_PROP_CONTENT_TYPE, ct);
        const char *rt = gw_json_str(extra, "response_topic", NULL);
        if (rt && *rt) mosquitto_property_add_string(&props, MQTT_PROP_RESPONSE_TOPIC, rt);
        const char *cd = gw_json_str(extra, "correlation_data", NULL);
        if (cd) {
            size_t n = 0;
            uint8_t *raw = gw_base64_decode(cd, &n, false);
            if (raw) mosquitto_property_add_binary(&props, MQTT_PROP_CORRELATION_DATA, raw, (uint16_t)n);
            else mosquitto_property_add_binary(&props, MQTT_PROP_CORRELATION_DATA, cd, (uint16_t)strlen(cd));
            free(raw);
        }
        const cJSON *it;
        cJSON_ArrayForEach(it, cJSON_GetObjectItem(extra, "user_properties")) if (cJSON_IsString(it))
            mosquitto_property_add_string_pair(&props, MQTT_PROP_USER_PROPERTY, it->string, it->valuestring);
    }
    bool ok = gw_mqtt_publish(q->cl, address, payload, len, qos, gw_json_bool(options, "retain", false), props, err);
    free(payload);
    return ok;
}

const gw_conn_kind gw_kind_mqtt = {
    .kind = "mqtt",
    .offline_queue_key = "max_queue",
    .offline_queue_default = 10000,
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
};
