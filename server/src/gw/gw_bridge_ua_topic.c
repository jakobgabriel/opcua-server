/* opcua-to-mqtt and opcua-to-websocket: an OPC UA address space as a topic
 * (channel) tree (specs bridges/opcua-to-mqtt, bridges/websocket).
 *
 * Every selected Variable is published to name_template (default
 * {prefix}/{path}) on data change. With options.metadata the bridge keeps a
 * retained <topic>/$meta per item. <prefix>/$status is "online" while the
 * bridge runs and "offline" otherwise: over MQTT a last-will on a session of
 * its own, so a killed gateway is noticed too; over WebSocket a message when
 * the bridge starts and stops. Allow-listed items accept writes on <topic>/set
 * and answer on <topic>/set/result; allow-listed methods are called with
 * <topic>/$call (answer on the MQTT v5 response topic or <topic>/$call/result);
 * events go to <prefix>/<notifier>/$events.
 *
 * Over WebSocket every message is the connector's JSON envelope with the
 * channel in "topic"; over MQTT payloads are bytes as described in the spec. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "gw_bridge_ua.h"
#include "gw_conn.h"
#include "gw_mqtt.h"

static const char *const PLACEHOLDERS[] = {"prefix", "path", "root", "rel", "name", NULL};
#define DEFAULT_TEMPLATE "{prefix}/{path}"
#define STATUS_RETRY_MS 2000

/* ------------------------------------------------------------ $status session (MQTT) */

typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool stop, lost;
    cJSON *config;
    char *client_id, *topic;
    bool v5;
} status_sess;

static void ss_noop(void *ctx, const char *topic, const void *payload, int len, bool retain,
                    const mosquitto_property *props) {
    (void)ctx, (void)topic, (void)payload, (void)len, (void)retain, (void)props;
}

static void ss_lost(void *ctx, const char *reason) {
    (void)reason;
    status_sess *ss = ctx;
    pthread_mutex_lock(&ss->mu);
    ss->lost = true;
    pthread_cond_signal(&ss->cv);
    pthread_mutex_unlock(&ss->mu);
}

/* true when stopping */
static bool ss_pause(status_sess *ss, int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_mutex_lock(&ss->mu);
    while (!ss->stop && pthread_cond_timedwait(&ss->cv, &ss->mu, &ts) == 0) {
    }
    bool stop = ss->stop;
    pthread_mutex_unlock(&ss->mu);
    return stop;
}

static void *ss_run(void *arg) {
    status_sess *ss = arg;
    gw_mqtt_will will = {ss->topic, "offline", 7, 1, true};
    for (;;) {
        pthread_mutex_lock(&ss->mu);
        bool stop = ss->stop;
        ss->lost = false;
        pthread_mutex_unlock(&ss->mu);
        if (stop) break;
        gw_err e = {0};
        gw_mqtt *c = gw_mqtt_open(ss->config, ss->client_id, ss->v5, true, &will, ss_noop, ss_lost, ss, &e);
        gw_err_clear(&e);
        if (!c) { /* the broker is down: the data connector reports it */
            if (ss_pause(ss, STATUS_RETRY_MS)) break;
            continue;
        }
        gw_mqtt_publish_wait(c, ss->topic, "online", 6, 1, true, 5000, NULL);
        pthread_mutex_lock(&ss->mu);
        while (!ss->stop && !ss->lost) pthread_cond_wait(&ss->cv, &ss->mu);
        stop = ss->stop;
        pthread_mutex_unlock(&ss->mu);
        if (stop) { /* a clean stop: say so ourselves (a clean disconnect does not fire the will) */
            gw_mqtt_publish_wait(c, ss->topic, "offline", 7, 1, true, 2000, NULL);
            gw_mqtt_close(c);
            break;
        }
        gw_mqtt_close(c);
        if (ss_pause(ss, STATUS_RETRY_MS)) break;
    }
    cJSON_Delete(ss->config);
    free(ss->client_id);
    free(ss->topic);
    pthread_mutex_destroy(&ss->mu);
    pthread_cond_destroy(&ss->cv);
    free(ss);
    return NULL;
}

/* ------------------------------------------------------------ state */

typedef struct {
    char *topic;
    uint64_t sub;
    void *ctx;
} call_sub;

typedef struct {
    gw_uasrc src; /* first */
    bool ws;
    status_sess *ss;
    gw_map *calls; /* method key -> call_sub* */
} uat;

static uat *st_of(gw_bridge *b) { return b->st; }

static const char *prefix_of(gw_bridge *b, char *buf, size_t n) {
    snprintf(buf, n, "%s", gw_json_str(b->target, "prefix", "opcua"));
    size_t l = strlen(buf);
    while (l && buf[l - 1] == '/') buf[--l] = 0;
    return buf;
}

static gw_strv topic_for(gw_bridge *b, const cJSON *node) {
    char pre[256];
    const cJSON *path = cJSON_GetObjectItem(node, "path");
    gw_strv all = {0}, rel = {0};
    const cJSON *p;
    cJSON_ArrayForEach(p, path) {
        gw_strv_push(&all, p->valuestring);
        if (p != path->child) gw_strv_push(&rel, p->valuestring);
    }
    char *ap = gw_join(&all, "/"), *rp = gw_join(&rel, "/");
    cJSON *vals = cJSON_CreateObject();
    cJSON_AddStringToObject(vals, "prefix", prefix_of(b, pre, sizeof pre));
    cJSON_AddStringToObject(vals, "path", ap);
    cJSON_AddStringToObject(vals, "root", gw_json_str(node, "root_name", ""));
    cJSON_AddStringToObject(vals, "rel", rp);
    cJSON_AddStringToObject(vals, "name", all.n ? all.v[all.n - 1] : "");
    char *missing = NULL;
    gw_strv segs = gw_bridge_expand(gw_json_str(b->target, "name_template", DEFAULT_TEMPLATE), vals, &missing);
    free(missing);
    cJSON_Delete(vals);
    free(ap);
    free(rp);
    gw_strv_free(&all);
    gw_strv_free(&rel);
    return segs;
}

static int qos_of(gw_bridge *b) { return (int)gw_json_num(b->target, "qos", 1); }
static bool retain_of(gw_bridge *b) { return gw_json_bool(b->target, "retain", true); }

/* Options for publishing text (MQTT: the bytes as they are). */
static cJSON *text_opts(gw_bridge *b, bool retain, int qos) {
    cJSON *o = cJSON_CreateObject();
    if (!st_of(b)->ws) {
        cJSON_AddStringToObject(o, "format", "bytes");
        cJSON_AddNumberToObject(o, "qos", qos);
    }
    cJSON_AddBoolToObject(o, "retain", retain);
    return o;
}

/* Publish a JSON document (MQTT: its text; WebSocket: as the value of the envelope).
 * A NULL doc clears a retained MQTT topic (WebSocket: nothing is sent). */
static void publish_doc(gw_bridge *b, const char *topic, cJSON *doc, bool retain, int qos, const char *warn) {
    uat *t = st_of(b);
    gw_value v;
    if (t->ws) {
        if (!doc) return;
        gw_value_init(&v, doc, GW_Q_GOOD);
    } else {
        char *s = doc ? (cJSON_IsString(doc) ? strdup(doc->valuestring) : gw_json_print(doc)) : strdup("");
        cJSON_Delete(doc);
        gw_value_init(&v, cJSON_CreateString(s), GW_Q_GOOD);
        free(s);
    }
    gw_value_stamp(&v);
    gw_bridge_write(b, gw_bridge_dst_conn(b), topic, &v, text_opts(b, retain, qos), warn);
    gw_value_clear(&v);
}

/* ------------------------------------------------------------ $meta */

static cJSON *sorted_copy(const cJSON *o) {
    if (!cJSON_IsObject(o)) return cJSON_Duplicate(o, true);
    gw_strv keys = {0};
    const cJSON *c;
    cJSON_ArrayForEach(c, o) gw_strv_push(&keys, c->string);
    for (size_t i = 1; i < keys.n; i++) /* insertion sort: few keys */
        for (size_t j = i; j > 0 && strcmp(keys.v[j - 1], keys.v[j]) > 0; j--) {
            char *tmp = keys.v[j];
            keys.v[j] = keys.v[j - 1];
            keys.v[j - 1] = tmp;
        }
    cJSON *out = cJSON_CreateObject();
    for (size_t i = 0; i < keys.n; i++) cJSON_AddItemToObject(out, keys.v[i], sorted_copy(cJSON_GetObjectItem(o, keys.v[i])));
    gw_strv_free(&keys);
    return out;
}

static void publish_meta(gw_bridge *b, gw_bitem *it) {
    if (!gw_json_bool(b->options, "metadata", true)) return;
    gw_uaitem *ui = it->data;
    cJSON *doc = sorted_copy(it->meta);
    char *payload = gw_json_print(doc);
    if (gw_str_eq(ui->meta_sent, payload)) {
        free(payload);
        cJSON_Delete(doc);
        return;
    }
    free(ui->meta_sent);
    ui->meta_sent = payload;
    char *topic = gw_printf("%s/$meta", it->target);
    publish_doc(b, topic, doc, true, qos_of(b), "forward_failed");
    free(topic);
}

/* ------------------------------------------------------------ /set */

typedef struct {
    gw_bridge *b;
    char *key;
} set_ctx;

typedef struct {
    char *key;
    char *target;
} set_done_ctx;

static void sd_free(void *arg) {
    set_done_ctx *c = arg;
    free(c->key);
    free(c->target);
    free(c);
}

static void set_written(gw_bridge *b, void *ctx, const char *status) {
    set_done_ctx *c = ctx;
    bool ok = !strcmp(status, "Good");
    if (ok) {
        b->writes_forwarded++;
    } else {
        b->writes_rejected++;
        gw_bridge_warn(b, "write_failed", c->key, "set on '%s' failed: %s", c->target, status);
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", ok);
    cJSON_AddStringToObject(r, "status", status);
    char *topic = gw_printf("%s/set/result", c->target);
    publish_doc(b, topic, r, false, qos_of(b), NULL);
    free(topic);
}

/* The value of a /set message: a JSON value, a {"value": ...} envelope or plain text. */
static cJSON *decode_set(const uint8_t *p, size_t n) {
    char *text = gw_bytes_str((const char *)p, n);
    cJSON *doc = cJSON_Parse(text);
    if (!doc) {
        cJSON *s = cJSON_CreateString(text);
        free(text);
        return s;
    }
    free(text);
    if (cJSON_IsObject(doc) && cJSON_GetObjectItem(doc, "value")) {
        cJSON *v = cJSON_DetachItemFromObject(doc, "value");
        cJSON_Delete(doc);
        return v;
    }
    return doc;
}

static bool message_bytes(const gw_value *v, uint8_t **p, size_t *n) {
    const char *b64 = cJSON_IsObject(v->value) ? gw_json_str(v->value, "payload", NULL) : NULL;
    if (!b64 || gw_json_bool(v->value, "retain", false)) return false; /* a retained command is stale: never replay it */
    *p = gw_base64_decode(b64, n, false);
    return *p != NULL;
}

static void on_set(gw_gateway *gw, void *ctx, const char *address, gw_value *v, const char *error) {
    (void)gw;
    (void)address;
    set_ctx *c = ctx;
    gw_bridge *b = c->b;
    if (!v || error || !b->running) return;
    gw_bitem *it = gw_bridge_item(b, c->key);
    if (!it || !gw_bridge_write_allowed(b, it->key)) return;
    uint8_t *p;
    size_t n;
    if (!message_bytes(v, &p, &n)) return;
    cJSON *value = decode_set(p, n);
    free(p);
    set_done_ctx *d = calloc(1, sizeof *d);
    d->key = strdup(it->key);
    d->target = strdup(it->target);
    gw_uasrc_write(b, it->key, value, set_written, d, sd_free);
    cJSON_Delete(value);
}

static void watch_set(gw_bridge *b, gw_bitem *it) {
    gw_uaitem *ui = it->data;
    set_ctx *c = calloc(1, sizeof *c);
    c->b = b;
    c->key = strdup(it->key);
    cJSON *opts = cJSON_CreateObject();
    cJSON_AddStringToObject(opts, "format", "message");
    cJSON_AddNumberToObject(opts, "qos", qos_of(b));
    char *topic = gw_printf("%s/set", it->target);
    ui->set_sub = gw_bridge_subscribe(b, gw_bridge_dst_conn(b), topic, opts, on_set, c);
    free(topic);
    cJSON_Delete(opts);
    ui->set_ctx = c;
}

static void unwatch_set(gw_bridge *b, gw_bitem *it) {
    gw_uaitem *ui = it->data;
    if (!ui) return;
    if (ui->set_sub) gw_conn_unsubscribe(b->gw, ui->set_sub);
    ui->set_sub = 0;
    set_ctx *c = ui->set_ctx;
    if (c) {
        free(c->key);
        free(c);
    }
    ui->set_ctx = NULL;
}

/* ------------------------------------------------------------ items */

static bool add_item(gw_bridge *b, gw_bitem *it, const cJSON *node, gw_err *err) {
    (void)err;
    gw_strv segs = topic_for(b, node);
    const gw_mapped *m = gw_bridge_assign(b, it->key, &segs);
    gw_strv_free(&segs);
    gw_uasrc_new_item(it, node);
    it->target = strdup(m->name);
    it->meta = gw_uasrc_meta(node);
    gw_uasrc_watch(b, it);
    publish_meta(b, it);
    if (gw_bridge_write_allowed(b, it->key)) watch_set(b, it);
    return true;
}

static void update_item(gw_bridge *b, gw_bitem *it, const cJSON *node) {
    gw_uaitem *ui = it->data;
    bool moved = !gw_str_eq(gw_json_str(node, "address", ""), gw_json_str(ui->node, "address", ""));
    cJSON_Delete(ui->node);
    ui->node = cJSON_Duplicate(node, true);
    cJSON_Delete(it->meta);
    it->meta = gw_uasrc_meta(node);
    if (moved) {
        gw_uasrc_unwatch(b, it);
        gw_uasrc_watch(b, it);
    }
    publish_meta(b, it);
}

static void restored_item(gw_bridge *b, gw_bitem *it, const cJSON *node) {
    (void)node;
    if (it->has_last) gw_bridge_feed(b, it, &it->last);
}

static void publish_record(gw_bridge *b, const char *topic, const gw_value *rec, const char *warn) {
    uat *t = st_of(b);
    if (t->ws) {
        gw_bridge_write(b, gw_bridge_dst_conn(b), topic, rec, cJSON_CreateObject(), warn);
        return;
    }
    int len = 0;
    char *payload = gw_mqtt_encode(rec, gw_json_str(b->target, "format", "json"), &len);
    gw_value v;
    gw_value_init(&v, cJSON_CreateString(payload), GW_Q_GOOD);
    gw_bridge_write(b, gw_bridge_dst_conn(b), topic, &v, text_opts(b, retain_of(b), qos_of(b)), warn);
    gw_value_clear(&v);
    free(payload);
}

static void mark_missing(gw_bridge *b, gw_bitem *it) {
    gw_value v;
    gw_value_init(&v, it->has_last && it->last.value ? cJSON_Duplicate(it->last.value, true) : NULL, GW_Q_BAD);
    v.status_detail = strdup("BadNodeIdUnknown");
    gw_value_stamp(&v);
    publish_record(b, it->target, &v, NULL);
    gw_value_clear(&v);
}

static void remove_item(gw_bridge *b, gw_bitem *it) {
    gw_uasrc_unwatch(b, it);
    unwatch_set(b, it);
    if (st_of(b)->ws) return;
    if (retain_of(b)) publish_doc(b, it->target, NULL, true, qos_of(b), NULL); /* clears the retained value */
    if (gw_json_bool(b->options, "metadata", true)) {
        char *topic = gw_printf("%s/$meta", it->target);
        publish_doc(b, topic, NULL, true, qos_of(b), NULL);
        free(topic);
    }
}

static void item_free(void *data) {
    gw_uaitem *ui = data;
    if (ui && ui->set_ctx) { /* an item freed without remove_item */
        set_ctx *c = ui->set_ctx;
        free(c->key);
        free(c);
        ui->set_ctx = NULL;
    }
    gw_uasrc_item_free(data);
}

static void connectors_changed(gw_bridge *b, bool ok) {
    if (!ok) return;
    /* the broker may have lost retained metadata (no persistence): publish it again */
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);) {
        gw_bitem *it = v;
        gw_uaitem *ui = it->data;
        free(ui->meta_sent);
        ui->meta_sent = NULL;
        publish_meta(b, it);
    }
}

/* ------------------------------------------------------------ data */

static bool forward(gw_bridge *b, gw_bitem *it, const gw_value *rec, uint64_t token, gw_err *err) {
    (void)err;
    uat *t = st_of(b);
    if (t->ws) {
        gw_bridge_forward_write(b, it, gw_bridge_dst_conn(b), it->target, rec, cJSON_CreateObject(), token);
        return false;
    }
    int len = 0;
    char *payload = gw_mqtt_encode(rec, gw_json_str(b->target, "format", "json"), &len);
    gw_value v;
    gw_value_copy(&v, rec);
    gw_value_set(&v, cJSON_CreateString(payload));
    free(payload);
    gw_bridge_forward_write(b, it, gw_bridge_dst_conn(b), it->target, &v, text_opts(b, retain_of(b), qos_of(b)), token);
    gw_value_clear(&v);
    return false;
}

/* ------------------------------------------------------------ methods: <topic>/$call */

typedef struct {
    gw_bridge *b;
    char *key, *topic;
} cs_ctx;

typedef struct {
    char *key, *topic;
    cJSON *id;
    char *response_topic, *correlation;
} call_reply;

static void cr_free(void *arg) {
    call_reply *r = arg;
    free(r->key);
    free(r->topic);
    cJSON_Delete(r->id);
    free(r->response_topic);
    free(r->correlation);
    free(r);
}

static void call_result(gw_bridge *b, void *ctx, const cJSON *result) {
    call_reply *r = ctx;
    cJSON *doc = cJSON_CreateObject();
    cJSON_AddItemToObject(doc, "id", r->id ? cJSON_Duplicate(r->id, true) : cJSON_CreateNull());
    const cJSON *c;
    cJSON_ArrayForEach(c, result) cJSON_AddItemToObject(doc, c->string, cJSON_Duplicate(c, true));
    if (r->response_topic && !st_of(b)->ws) {
        char *s = gw_json_print(doc);
        cJSON_Delete(doc);
        gw_value v;
        gw_value_init(&v, cJSON_CreateString(s), GW_Q_GOOD);
        free(s);
        cJSON *o = text_opts(b, false, 1);
        cJSON *props = cJSON_AddObjectToObject(o, "properties");
        cJSON_AddNullToObject(props, "response_topic");
        cJSON_AddStringToObject(props, "content_type", "application/json");
        if (r->correlation) cJSON_AddStringToObject(props, "correlation_data", r->correlation);
        gw_bridge_write(b, gw_bridge_dst_conn(b), r->response_topic, &v, o, "forward_failed");
        gw_value_clear(&v);
    } else {
        char *topic = gw_printf("%s/$call/result", r->topic);
        publish_doc(b, topic, doc, false, 1, "forward_failed");
        free(topic);
    }
}

static void on_call(gw_gateway *gw, void *ctx, const char *address, gw_value *v, const char *error) {
    (void)gw;
    (void)address;
    cs_ctx *c = ctx;
    gw_bridge *b = c->b;
    if (!v || error || !b->running) return;
    const char *rt = cJSON_IsObject(v->value) ? gw_json_str(v->value, "response_topic", NULL) : NULL;
    const char *cd = cJSON_IsObject(v->value) ? gw_json_str(v->value, "correlation_data", NULL) : NULL;
    uint8_t *p;
    size_t n;
    if (!message_bytes(v, &p, &n)) return;
    char *text = gw_bytes_str((const char *)p, n);
    free(p);
    cJSON *req = n ? cJSON_Parse(text) : cJSON_CreateObject();
    free(text);
    call_reply *r = calloc(1, sizeof *r);
    r->key = strdup(c->key);
    r->topic = strdup(c->topic);
    r->response_topic = rt ? strdup(rt) : NULL;
    r->correlation = cd ? strdup(cd) : NULL;
    if (!cJSON_IsObject(req)) {
        cJSON *res = cJSON_CreateObject();
        cJSON_AddStringToObject(res, "status", "BadDecodingError");
        cJSON_AddObjectToObject(res, "outputs");
        cJSON_AddArrayToObject(res, "output_list");
        call_result(b, r, res);
        cJSON_Delete(res);
        cr_free(r);
        cJSON_Delete(req);
        return;
    }
    const cJSON *id = cJSON_GetObjectItem(req, "id");
    r->id = id ? cJSON_Duplicate(id, true) : NULL;
    gw_uasrc_call(b, c->key, cJSON_GetObjectItem(req, "args"), call_result, r, cr_free);
    cJSON_Delete(req);
}

typedef struct {
    char *topic;
} sig_pub;

static void sp_free(void *arg) {
    sig_pub *s = arg;
    free(s->topic);
    free(s);
}

static void sig_ready(gw_bridge *b, void *ctx, const cJSON *sig, const char *error) {
    sig_pub *s = ctx;
    if (!sig) {
        gw_bridge_warn(b, "method_failed", s->topic, "cannot read the signature of %s: %s", s->topic, error);
        return;
    }
    char *topic = gw_printf("%s/$method", s->topic);
    publish_doc(b, topic, cJSON_Duplicate(sig, true), true, qos_of(b), "forward_failed");
    free(topic);
}

static void unwatch_call(gw_bridge *b, const char *key) {
    uat *t = st_of(b);
    call_sub *cs = gw_map_del(t->calls, key);
    if (!cs) return;
    if (cs->sub) gw_conn_unsubscribe(b->gw, cs->sub);
    cs_ctx *c = cs->ctx;
    free(c->key);
    free(c->topic);
    free(c);
    char *mk = gw_printf("$method:%s", key);
    gw_bridge_release(b, mk);
    free(mk);
    if (gw_uasrc_method_allowed(b, key) && !t->ws) {
        char *topic = gw_printf("%s/$method", cs->topic);
        publish_doc(b, topic, NULL, true, qos_of(b), NULL);
        free(topic);
    }
    free(cs->topic);
    free(cs);
}

static void methods_changed(gw_bridge *b) {
    uat *t = st_of(b);
    gw_strv cur = gw_map_keys_sorted(t->calls);
    for (size_t i = 0; i < cur.n; i++)
        if (!gw_map_has(t->src.methods, cur.v[i])) unwatch_call(b, cur.v[i]);
    gw_strv_free(&cur);
    gw_strv keys = gw_map_keys_sorted(t->src.methods);
    for (size_t i = 0; i < keys.n; i++) {
        const char *key = keys.v[i];
        if (gw_map_has(t->calls, key)) continue;
        const cJSON *node = gw_map_get(t->src.methods, key);
        gw_strv segs = topic_for(b, node);
        char *mk = gw_printf("$method:%s", key);
        const gw_mapped *m = gw_bridge_assign(b, mk, &segs);
        free(mk);
        gw_strv_free(&segs);
        call_sub *cs = calloc(1, sizeof *cs);
        cs->topic = strdup(m->name);
        cs_ctx *c = calloc(1, sizeof *c);
        c->b = b;
        c->key = strdup(key);
        c->topic = strdup(m->name);
        cs->ctx = c;
        cJSON *opts = cJSON_CreateObject();
        cJSON_AddStringToObject(opts, "format", "message");
        cJSON_AddNumberToObject(opts, "qos", 1);
        char *topic = gw_printf("%s/$call", m->name);
        cs->sub = gw_bridge_subscribe(b, gw_bridge_dst_conn(b), topic, opts, on_call, c);
        free(topic);
        cJSON_Delete(opts);
        gw_map_set(t->calls, key, cs);
        if (gw_uasrc_method_allowed(b, key)) {
            sig_pub *s = calloc(1, sizeof *s);
            s->topic = strdup(m->name);
            gw_uasrc_signature(b, key, sig_ready, s, sp_free);
        }
    }
    gw_strv_free(&keys);
}

/* ------------------------------------------------------------ events */

static void event_written(gw_bridge *b, void *ctx, gw_op *op) {
    (void)ctx;
    if (b) gw_uasrc_event_sent(b, !op->err.code);
}

static void send_event(gw_bridge *b, const char *name, const gw_value *rec) {
    uat *t = st_of(b);
    char pre[256];
    char *topic = gw_printf("%s/%s/$events", prefix_of(b, pre, sizeof pre), name);
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    op->address = topic;
    int qos = (int)gw_json_num(cJSON_GetObjectItem(b->options, "events"), "qos", 1);
    op->options = text_opts(b, false, qos);
    cJSON_AddFalseToObject(op->options, "queue");
    if (t->ws) {
        gw_value_copy(&op->value, rec);
    } else {
        char *s = rec->value ? gw_json_print(rec->value) : strdup("null");
        gw_value_init(&op->value, cJSON_CreateString(s), GW_Q_GOOD);
        free(s);
    }
    gw_bridge_run(b, gw_bridge_dst_conn(b), op, event_written, NULL, NULL);
}

static const gw_uasrc_hooks HOOKS = {methods_changed, NULL, send_event};

/* ------------------------------------------------------------ lifecycle */

static void init(gw_bridge *b) {
    uat *t = calloc(1, sizeof *t);
    b->st = t;
    gw_uasrc_init(&t->src, b, &HOOKS);
    t->calls = gw_map_new();
}

static void setup(gw_bridge *b) {
    uat *t = st_of(b);
    t->ws = gw_bridge_is_ws(b, gw_bridge_dst_conn(b));
    char pre[256];
    char *status = gw_printf("%s/$status", prefix_of(b, pre, sizeof pre));
    if (t->ws) {
        publish_doc(b, status, cJSON_CreateString("online"), true, 1, NULL);
        free(status);
    } else {
        gw_conn *c = gw_conn_find(b->gw, gw_bridge_dst_conn(b));
        const cJSON *cfg = c ? gw_conn_config(c) : NULL;
        status_sess *ss = calloc(1, sizeof *ss);
        pthread_mutex_init(&ss->mu, NULL);
        pthread_cond_init(&ss->cv, NULL);
        ss->config = cJSON_Duplicate(cfg, true);
        const char *cid = gw_json_str(cfg, "client_id", NULL);
        char *base = cid && *cid ? strdup(cid) : gw_printf("opcua-server-%s", gw_bridge_dst_conn(b));
        ss->client_id = gw_printf("%s-%s-status", base, b->id);
        if (strlen(ss->client_id) > 128) ss->client_id[128] = 0;
        free(base);
        ss->topic = status;
        ss->v5 = gw_str_eq(gw_json_str(cfg, "protocol_version", "5"), "5");
        pthread_t th;
        if (pthread_create(&th, NULL, ss_run, ss) == 0) {
            pthread_detach(th);
            t->ss = ss;
        } else {
            cJSON_Delete(ss->config);
            free(ss->client_id);
            free(ss->topic);
            free(ss);
        }
    }
    gw_uasrc_setup(b);
}

static void teardown(gw_bridge *b) {
    uat *t = st_of(b);
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);) unwatch_set(b, v);
    gw_strv keys = gw_map_keys_sorted(t->calls);
    for (size_t i = 0; i < keys.n; i++) unwatch_call(b, keys.v[i]);
    gw_strv_free(&keys);
    if (t->ss) {
        pthread_mutex_lock(&t->ss->mu);
        t->ss->stop = true;
        pthread_cond_signal(&t->ss->cv);
        pthread_mutex_unlock(&t->ss->mu);
        t->ss = NULL; /* the thread says offline and frees the session */
    } else if (t->ws) {
        char pre[256];
        char *status = gw_printf("%s/$status", prefix_of(b, pre, sizeof pre));
        publish_doc(b, status, cJSON_CreateString("offline"), true, 1, NULL);
        free(status);
    }
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);) gw_uasrc_unwatch(b, v);
    gw_uasrc_teardown(b);
}

static void fini(gw_bridge *b) {
    uat *t = st_of(b);
    gw_map_free(t->calls);
    gw_uasrc_fini(&t->src);
    free(t);
    b->st = NULL;
}

static void scan(gw_bridge *b) { gw_uasrc_scan(b); }

static bool validate(gw_gateway *gw, const cJSON *spec, gw_err *err) { return gw_uasrc_validate(gw, spec, err); }

#define UA_TOPIC_TYPE(NAME, TYPE, KIND, SAN)                                                                         \
    const gw_bridge_type NAME = {                                                                                    \
        .type = TYPE,                                                                                                \
        .source_kinds = {"opcua", NULL},                                                                             \
        .target_kinds = {KIND, NULL},                                                                                \
        .sanitize = SAN,                                                                                             \
        .scans = true,                                                                                               \
        .placeholders = PLACEHOLDERS,                                                                                \
        .default_template = DEFAULT_TEMPLATE,                                                                        \
        .validate = validate,                                                                                        \
        .init = init,                                                                                                \
        .fini = fini,                                                                                                \
        .setup = setup,                                                                                              \
        .teardown = teardown,                                                                                        \
        .scan = scan,                                                                                                \
        .add_item = add_item,                                                                                        \
        .update_item = update_item,                                                                                  \
        .remove_item = remove_item,                                                                                  \
        .mark_missing = mark_missing,                                                                                \
        .restored_item = restored_item,                                                                              \
        .item_free = item_free,                                                                                      \
        .connectors_changed = connectors_changed,                                                                    \
        .forward = forward,                                                                                          \
    }

UA_TOPIC_TYPE(gw_bridge_ua_mqtt, "opcua-to-mqtt", "mqtt", GW_SAN_MQTT);
UA_TOPIC_TYPE(gw_bridge_ua_ws, "opcua-to-websocket", "websocket", GW_SAN_MQTT);
