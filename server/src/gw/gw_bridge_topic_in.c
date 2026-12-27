/* mqtt-to-opcua and websocket-to-opcua: a topic tree as OPC UA nodes
 * (specs bridges/mqtt-to-opcua, bridges/websocket).
 *
 * Discovery is event-driven: every concrete topic (WebSocket: channel) that
 * matches source.topics becomes an item (MQTT retained messages included, so a
 * broker's retained tree appears right away). By default an item is a
 * bridge-owned tag under Objects/Hub; with target.connector and target.map the
 * bridge writes into existing nodes of a remote opcua connector instead.
 *
 * The datatype of a tag comes from source.types (first matching glob) or is
 * inferred from the first value; it does not change afterwards (values that do
 * not convert are dropped). Items are kept while silent unless expire_silent.
 *
 * options.commands: OPC UA methods that publish a request {"id", "args"} and,
 * with response_topic, wait for {"id", "status", "outputs"}. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bridges.h"
#include "gw_mqtt.h"
#include "gw_ua.h"
#include "gw_uaconv.h"

static const char *const RESERVED_SUFFIXES[] = {"/$meta", "/$status", "/set", "/set/result", "/$call",
                                                "/$call/result", "/$method", NULL};
static const char *const PLACEHOLDERS[] = {"root", "topic", NULL};

typedef struct tin tin;

typedef struct {
    tin *t;
    size_t idx; /* filter index, or (size_t)-1 for command replies */
} sub_ctx;

typedef struct {
    tin *t;
    const cJSON *cmd;
} cmd_ctx;

typedef struct {
    gw_call *call;
    const cJSON *cmd;
    uint64_t timer;
    char *key;
} pending_call;

struct tin {
    gw_bridge *b;
    bool ws;
    uint64_t *subs;
    sub_ctx **sctx;
    size_t nsubs;
    gw_map *seen;    /* topic -> int64_t* monotonic ms of the last message */
    gw_map *stale;   /* topics marked stale */
    uint64_t stale_timer;
    cmd_ctx *cmds;
    size_t ncmds;
    gw_map *pending; /* "<topic>\x1f<id>" -> pending_call* */
    int64_t cmd_seq;
};

typedef struct {
    char *style; /* envelope | json | raw */
} titem;

static bool map_mode(gw_bridge *b) { return gw_json_str(b->target, "connector", NULL) != NULL; }

/* ------------------------------------------------------------ decoding */

/* A message payload as a value plus the payload style it used. */
static bool decode_payload(const uint8_t *p, size_t n, const char *fmt, const char *extract, gw_value *out,
                           const char **style, char **why) {
    bool utf8 = gw_utf8_valid(p, n);
    char *text = utf8 ? gw_bytes_str((const char *)p, n) : NULL;
    if (gw_str_eq(fmt, "raw")) {
        if (!text) {
            *why = strdup("payload is not UTF-8 text");
            return false;
        }
        gw_value_init(out, cJSON_CreateString(text), GW_Q_GOOD);
        *style = "raw";
        free(text);
        return true;
    }
    cJSON *doc = text ? cJSON_Parse(text) : NULL;
    if (!doc) {
        if (gw_str_eq(fmt, "json")) {
            char shown[41];
            size_t k = 0;
            for (size_t i = 0; i < n && k < 40; i++) shown[k++] = p[i] >= 32 && p[i] < 127 ? (char)p[i] : '?';
            shown[k] = 0;
            *why = gw_printf("payload is not JSON: '%s'", shown);
            free(text);
            return false;
        }
        if (!text) {
            *why = strdup("payload is neither JSON nor UTF-8 text");
            return false;
        }
        gw_value_init(out, cJSON_CreateString(text), GW_Q_GOOD);
        *style = "raw";
        free(text);
        return true;
    }
    free(text);
    cJSON *node = doc;
    if (extract) {
        node = gw_json_pointer(doc, extract);
        if (!node) {
            *why = gw_printf("extract %s not found in the payload", extract);
            cJSON_Delete(doc);
            return false;
        }
    }
    if (cJSON_IsObject(node) && cJSON_GetObjectItem(node, "value")) {
        const char *q = gw_json_str(node, "quality", "good");
        gw_quality qq;
        if (!gw_quality_parse(q, &qq)) qq = GW_Q_BAD;
        gw_value_init(out, cJSON_Duplicate(cJSON_GetObjectItem(node, "value"), true), qq);
        int64_t ts;
        const cJSON *t = cJSON_GetObjectItem(node, "timestamp");
        if (t && !cJSON_IsNull(t) && gw_ts_parse(t, &ts)) out->source_ts = ts;
        const char *st = gw_json_str(node, "status", NULL);
        if (st) out->status_detail = strdup(st);
        *style = "envelope";
    } else {
        gw_value_init(out, cJSON_Duplicate(node, true), GW_Q_GOOD);
        *style = "json";
    }
    cJSON_Delete(doc);
    return true;
}

static char *encode_like(const cJSON *value, const char *style) {
    if (gw_str_eq(style, "raw")) return cJSON_IsString(value) ? strdup(value->valuestring) : gw_json_print(value);
    if (gw_str_eq(style, "envelope")) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddItemToObject(o, "value", value ? cJSON_Duplicate(value, true) : cJSON_CreateNull());
        cJSON_AddStringToObject(o, "quality", "good");
        char ts[32];
        cJSON_AddStringToObject(o, "timestamp", gw_ts_format(gw_now_ms(), ts));
        char *s = gw_json_print(o);
        cJSON_Delete(o);
        return s;
    }
    return value ? gw_json_print(value) : strdup("null");
}

static bool topic_matches(const char *pattern, const char *topic) {
    if (!gw_topic_has_wildcard(pattern)) return !strcmp(pattern, topic);
    return gw_topic_match(pattern, topic);
}

static const char *filter_of(const cJSON *f) { return cJSON_IsString(f) ? f->valuestring : gw_json_str(f, "filter", ""); }

/* The extract pointer of the first filter that selects topic; *ok false when none does. */
static const char *accept_topic(gw_bridge *b, const char *topic, bool *ok) {
    *ok = false;
    const cJSON *ex = cJSON_GetObjectItem(b->source, "exclude"), *e;
    cJSON_ArrayForEach(e, ex) if (cJSON_IsString(e) && (gw_glob(e->valuestring, topic) || topic_matches(e->valuestring, topic)))
        return NULL;
    const cJSON *f;
    cJSON_ArrayForEach(f, cJSON_GetObjectItem(b->source, "topics")) {
        const char *flt = filter_of(f);
        if (!topic_matches(flt, topic)) continue;
        const char *suffix = NULL;
        for (size_t i = 0; RESERVED_SUFFIXES[i] && !suffix; i++)
            if (gw_ends_with(topic, RESERVED_SUFFIXES[i])) suffix = RESERVED_SUFFIXES[i];
        if (suffix) { /* reserved topics only when the filter names that level literally */
            gw_strv lv = gw_split(flt, '/', false);
            bool named = false;
            for (size_t i = 0; i < lv.n && !named; i++) named = !strcmp(lv.v[i], suffix + 1);
            gw_strv_free(&lv);
            if (!named) continue;
        }
        *ok = true;
        return cJSON_IsObject(f) ? gw_json_str(f, "extract", NULL) : NULL;
    }
    return NULL;
}

static char *datatype_for(gw_bridge *b, const char *topic, const cJSON *value) {
    const cJSON *t;
    cJSON_ArrayForEach(t, cJSON_GetObjectItem(b->source, "types")) if (cJSON_IsString(t) &&
                                                                       (gw_glob(t->string, topic) ||
                                                                        topic_matches(t->string, topic)))
        return strdup(t->valuestring);
    return gw_datatype_name(gw_infer_datatype(value));
}

/* ------------------------------------------------------------ validation */

static bool bad(gw_err *err, const char *pointer, char *msg) {
    gw_fail_ptr(err, "invalid_bridge", 422, pointer, msg, "%s", msg);
    free(msg);
    return false;
}

static bool validate(gw_gateway *gw, const cJSON *spec, gw_err *err) {
    const cJSON *src = cJSON_GetObjectItem(spec, "source"), *tgt = cJSON_GetObjectItem(spec, "target");
    int i = 0;
    const cJSON *f;
    cJSON_ArrayForEach(f, cJSON_GetObjectItem(src, "topics")) {
        const char *flt = filter_of(f);
        const char *why = gw_mqtt_check_topic(flt, true);
        char ptr[64];
        snprintf(ptr, sizeof ptr, "/source/topics/%d", i);
        if (why) return bad(err, ptr, gw_printf("topic filter '%s': %s", flt, why));
        const char *ex = cJSON_IsObject(f) ? gw_json_str(f, "extract", NULL) : NULL;
        if (ex && *ex && *ex != '/') {
            snprintf(ptr, sizeof ptr, "/source/topics/%d/extract", i);
            return bad(err, ptr, strdup("extract is a JSON pointer such as /value"));
        }
        i++;
    }
    const char *tc = gw_json_str(tgt, "connector", NULL);
    const cJSON *map = cJSON_GetObjectItem(tgt, "map");
    if (tc) {
        gw_conn *c = gw_conn_find(gw, tc);
        if (!c) return bad(err, "/target/connector", gw_printf("unknown connector '%s'", tc));
        if (!gw_str_eq(gw_conn_kind_name(c), "opcua"))
            return bad(err, "/target/connector",
                       gw_printf("connector '%s' is a '%s' connector; this bridge needs opcua", tc, gw_conn_kind_name(c)));
        if (!cJSON_GetArraySize(map)) return bad(err, "/target/map", strdup("target.connector needs a map of topic -> NodeId"));
        const cJSON *m;
        cJSON_ArrayForEach(m, map) {
            gw_err e = {0};
            if (!cJSON_IsString(m) || !gw_conn_validate_address(c, m->valuestring, GW_ADDR_TARGET, &e)) {
                char *esc = gw_json_pointer_escape(m->string);
                char *ptr = gw_printf("/target/map/%s", esc);
                bool r = bad(err, ptr, strdup(e.message ? e.message : "invalid NodeId"));
                free(esc);
                free(ptr);
                gw_err_clear(&e);
                return r;
            }
        }
    } else if (map) {
        return bad(err, "/target/connector", strdup("target.map needs target.connector"));
    }
    gw_map *seen = gw_map_new();
    i = 0;
    const cJSON *cmd;
    bool ok = true;
    cJSON_ArrayForEach(cmd, cJSON_GetObjectItem(cJSON_GetObjectItem(spec, "options"), "commands")) {
        char ptr[64];
        snprintf(ptr, sizeof ptr, "/options/commands/%d/name", i);
        const char *name = gw_json_str(cmd, "name", "");
        bool path_ok = *name && !strstr(name, "//") && name[0] != '/' && name[strlen(name) - 1] != '/';
        if (!path_ok) {
            ok = bad(err, ptr, strdup("a command name is a path such as Line1/Mixer/Start"));
            break;
        }
        if (gw_map_has(seen, name)) {
            ok = bad(err, ptr, gw_printf("command %s is defined twice", name));
            break;
        }
        gw_map_set(seen, name, seen);
        static const char *const KEYS[] = {"request_topic", "response_topic"};
        for (int k = 0; k < 2 && ok; k++) {
            const char *t = gw_json_str(cmd, KEYS[k], NULL);
            const char *why = t ? gw_mqtt_check_topic(t, false) : NULL;
            if (why) {
                snprintf(ptr, sizeof ptr, "/options/commands/%d/%s", i, KEYS[k]);
                ok = bad(err, ptr, gw_printf("%s '%s': %s", KEYS[k], t, why));
            }
        }
        gw_map *names = gw_map_new();
        const cJSON *a;
        cJSON_ArrayForEach(a, cJSON_GetObjectItem(cmd, "inputs")) {
            const char *n = gw_json_str(a, "name", "");
            if (ok && gw_map_has(names, n)) {
                snprintf(ptr, sizeof ptr, "/options/commands/%d/inputs", i);
                ok = bad(err, ptr, strdup("input names must be unique"));
            }
            gw_map_set(names, n, names);
        }
        gw_map_free(names);
        if (!ok) break;
        i++;
    }
    gw_map_free(seen);
    return ok;
}

/* ------------------------------------------------------------ commands */

static void call_finish(tin *t, const char *pkey, UA_StatusCode status, const cJSON *outputs) {
    pending_call *pc = gw_map_del(t->pending, pkey);
    if (!pc) return;
    gw_loop_cancel(t->b->gw->loop, pc->timer);
    gw_call_done(t->b->gw->ua, pc->call, status, outputs);
    free(pc->key);
    free(pc);
}

typedef struct {
    gw_gateway *gw;
    uint64_t uid;
    char *pkey;
} call_timeout_ctx;

static void ct_free(void *arg) {
    call_timeout_ctx *c = arg;
    free(c->pkey);
    free(c);
}

static void call_timeout(void *arg) {
    call_timeout_ctx *c = arg;
    gw_bridge *b = gw_bridge_by_uid(c->gw, c->uid);
    if (!b || !b->st) return;
    tin *t = b->st;
    pending_call *pc = gw_map_get(t->pending, c->pkey);
    if (pc) pc->timer = 0;
    call_finish(t, c->pkey, UA_STATUSCODE_BADTIMEOUT, NULL);
}

typedef struct {
    char *pkey; /* NULL: no response expected */
} pub_ctx;

static void pub_free(void *arg) {
    pub_ctx *p = arg;
    free(p->pkey);
    free(p);
}

static void request_published(gw_bridge *b, void *ctx, gw_op *op) {
    pub_ctx *p = ctx;
    if (!b || !p->pkey) return;
    tin *t = b->st;
    if (op->err.code) call_finish(t, p->pkey, UA_STATUSCODE_BADNOTCONNECTED, NULL);
}

static void request_published_noreply(gw_bridge *b, void *ctx, gw_op *op) {
    gw_call *call = ctx;
    if (!b) return;
    gw_call_done(b->gw->ua, call, op->err.code ? UA_STATUSCODE_BADNOTCONNECTED : UA_STATUSCODE_GOOD, NULL);
}

static void on_command(void *ctx, gw_call *call, const cJSON *inputs) {
    cmd_ctx *cc = ctx;
    tin *t = cc->t;
    gw_bridge *b = t->b;
    if (!b->running || !b->set_up) {
        gw_call_done(b->gw->ua, call, UA_STATUSCODE_BADNOTCONNECTED, NULL);
        return;
    }
    const cJSON *cmd = cc->cmd;
    int64_t id = ++t->cmd_seq;
    cJSON *req = cJSON_CreateObject();
    if (t->ws) cJSON_AddStringToObject(req, "topic", gw_json_str(cmd, "request_topic", "")); /* the channel */
    cJSON_AddNumberToObject(req, "id", (double)id);
    cJSON *args = cJSON_AddObjectToObject(req, "args");
    int i = 0;
    const cJSON *a;
    cJSON_ArrayForEach(a, cJSON_GetObjectItem(cmd, "inputs")) {
        const cJSON *v = cJSON_GetArrayItem(inputs, i++);
        cJSON_AddItemToObject(args, gw_json_str(a, "name", ""), v ? cJSON_Duplicate(v, true) : cJSON_CreateNull());
    }
    char *payload = gw_json_print(req);
    cJSON_Delete(req);
    const char *reply = gw_json_str(cmd, "response_topic", NULL);
    gw_value v;
    gw_value_init(&v, cJSON_CreateString(payload), GW_Q_GOOD);
    free(payload);
    cJSON *opts = cJSON_CreateObject();
    cJSON_AddStringToObject(opts, "format", "bytes");
    cJSON_AddFalseToObject(opts, "retain");
    cJSON_AddNumberToObject(opts, "qos", gw_json_num(cmd, "qos", 1));
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    op->address = strdup(gw_json_str(cmd, "request_topic", ""));
    op->value = v;
    op->options = opts;
    if (!reply) {
        gw_bridge_run(b, gw_bridge_src_conn(b), op, request_published_noreply, call, NULL);
        return;
    }
    pending_call *pc = calloc(1, sizeof *pc);
    pc->call = call;
    pc->cmd = cmd;
    pc->key = gw_printf("%s\x1f%lld", reply, (long long)id);
    gw_map_set(t->pending, pc->key, pc);
    call_timeout_ctx *tc = calloc(1, sizeof *tc);
    *tc = (call_timeout_ctx){b->gw, b->uid, strdup(pc->key)};
    pc->timer = gw_loop_timer(b->gw->loop, (int64_t)gw_json_num(cmd, "timeout_ms", 10000), 0, call_timeout, tc, ct_free);
    pub_ctx *p = calloc(1, sizeof *p);
    p->pkey = strdup(pc->key);
    gw_bridge_run(b, gw_bridge_src_conn(b), op, request_published, p, pub_free);
}

static void on_reply(tin *t, const char *topic, const uint8_t *payload, size_t n) {
    if (!n) return;
    char *text = gw_bytes_str((const char *)payload, n);
    cJSON *doc = cJSON_Parse(text);
    free(text);
    const cJSON *id = cJSON_GetObjectItem(doc, "id");
    if (!cJSON_IsObject(doc) || !cJSON_IsNumber(id)) {
        cJSON_Delete(doc);
        return;
    }
    char *pkey = gw_printf("%s\x1f%lld", topic, (long long)id->valuedouble);
    pending_call *pc = gw_map_get(t->pending, pkey);
    if (!pc) {
        free(pkey);
        cJSON_Delete(doc);
        return;
    }
    const char *status = gw_json_str(doc, "status", "Good");
    UA_StatusCode code = UA_STATUSCODE_GOOD;
    if (strcmp(status, "Good")) {
        if (!(gw_starts_with(status, "Bad") || gw_starts_with(status, "Uncertain")) || !gw_ua_status_parse(status, &code))
            code = UA_STATUSCODE_BADUNEXPECTEDERROR;
        call_finish(t, pkey, code, NULL);
        free(pkey);
        cJSON_Delete(doc);
        return;
    }
    const cJSON *outs = cJSON_GetObjectItem(doc, "outputs");
    cJSON *list = cJSON_CreateArray();
    int i = 0;
    const cJSON *a;
    bool ok = true;
    cJSON_ArrayForEach(a, cJSON_GetObjectItem(pc->cmd, "outputs")) {
        const cJSON *v = cJSON_IsObject(outs) ? cJSON_GetObjectItem(outs, gw_json_str(a, "name", ""))
                         : cJSON_IsArray(outs) ? cJSON_GetArrayItem(outs, i)
                                               : NULL;
        i++;
        if (!v || cJSON_IsNull(v)) {
            cJSON_AddItemToArray(list, cJSON_CreateNull());
            continue;
        }
        gw_datatype dt;
        gw_err e = {0};
        cJSON *c = gw_datatype_parse(gw_json_str(a, "datatype", "json"), &dt) ? gw_coerce(v, dt, &e) : NULL;
        gw_err_clear(&e);
        if (!c) {
            ok = false;
            break;
        }
        cJSON_AddItemToArray(list, c);
    }
    call_finish(t, pkey, ok ? UA_STATUSCODE_GOOD : UA_STATUSCODE_BADTYPEMISMATCH, ok ? list : NULL);
    cJSON_Delete(list);
    free(pkey);
    cJSON_Delete(doc);
}

/* ------------------------------------------------------------ messages */

static bool message_payload(const gw_value *v, uint8_t **p, size_t *n, bool *retain) {
    const char *b64 = cJSON_IsObject(v->value) ? gw_json_str(v->value, "payload", NULL) : NULL;
    if (!b64) return false;
    *p = gw_base64_decode(b64, n, false);
    *retain = gw_json_bool(v->value, "retain", false);
    return *p != NULL;
}

static void on_message(gw_gateway *gw, void *ctx, const char *topic, gw_value *v, const char *error) {
    sub_ctx *sc = ctx;
    tin *t = sc->t;
    gw_bridge *b = t->b;
    if (!v || !b->running) return;
    uint8_t *payload;
    size_t n;
    bool retain;
    if (!message_payload(v, &payload, &n, &retain)) return;
    if (sc->idx == (size_t)-1) {
        on_reply(t, topic, payload, n);
        free(payload);
        return;
    }
    bool ok;
    const char *extract = accept_topic(b, topic, &ok);
    if (!ok || (map_mode(b) && !cJSON_GetObjectItem(cJSON_GetObjectItem(b->target, "map"), topic)) || (!n && retain)) {
        free(payload); /* not selected, not mapped, or a cleared retained message */
        return;
    }
    gw_value rec;
    const char *style;
    char *why = NULL;
    bool decoded = decode_payload(payload, n, gw_json_str(b->source, "format", "auto"), extract, &rec, &style, &why);
    free(payload);
    if (!decoded) {
        b->dropped++;
        cJSON *last = cJSON_GetArrayItem(b->warnings, cJSON_GetArraySize(b->warnings) - 1);
        if (!gw_str_eq(gw_json_str(last, "code", NULL), "decode_failed"))
            gw_bridge_warn(b, "decode_failed", topic, "%s", why);
        free(why);
        return;
    }
    gw_value_stamp(&rec);
    int64_t *seen = gw_map_get(t->seen, topic);
    if (!seen) {
        seen = malloc(sizeof *seen);
        gw_map_set(t->seen, topic, seen);
    }
    *seen = gw_mono_ms();
    gw_map_del(t->stale, topic); /* fresh again: the new value carries its own quality */
    gw_bitem *it = gw_bridge_item(b, topic);
    if (it && it->missing_since) {
        it->missing_since = 0;
    } else if (!it) {
        cJSON *spec = cJSON_CreateObject();
        cJSON_AddItemToObject(spec, "value", rec.value ? cJSON_Duplicate(rec.value, true) : cJSON_CreateNull());
        cJSON_AddStringToObject(spec, "format", style);
        it = gw_bridge_admit(b, topic, spec);
        cJSON_Delete(spec);
    }
    if (it) gw_bridge_feed(b, it, &rec);
    gw_value_clear(&rec);
}

/* ------------------------------------------------------------ items */

static bool add_item(gw_bridge *b, gw_bitem *it, const cJSON *spec, gw_err *err) {
    const char *style = gw_json_str(spec, "format", "json");
    titem *ti = calloc(1, sizeof *ti);
    ti->style = strdup(style);
    it->data = ti;
    it->meta = cJSON_CreateObject();
    if (map_mode(b)) {
        const char *nid = gw_json_str(cJSON_GetObjectItem(b->target, "map"), it->key, "");
        it->target = strdup(nid);
        cJSON_AddStringToObject(it->meta, "node_id", nid);
        cJSON_AddStringToObject(it->meta, "format", style);
        return true;
    }
    cJSON *vals = cJSON_CreateObject();
    cJSON_AddStringToObject(vals, "root", gw_json_str(b->target, "root", b->type == &gw_bridge_ws_in ? "WebSocket" : "MQTT"));
    cJSON_AddStringToObject(vals, "topic", it->key);
    char *missing = NULL;
    gw_strv segs = gw_bridge_expand(gw_json_str(b->target, "name_template", "{root}/{topic}"), vals, &missing);
    cJSON_Delete(vals);
    free(missing);
    const gw_mapped *m = gw_bridge_assign(b, it->key, &segs);
    gw_strv_free(&segs);
    const cJSON *value = cJSON_GetObjectItem(spec, "value");
    char *datatype = datatype_for(b, it->key, value);
    bool allowed = gw_bridge_write_allowed(b, it->key);
    cJSON *ts = cJSON_CreateObject();
    cJSON_AddStringToObject(ts, "datatype", datatype);
    cJSON_AddStringToObject(ts, "access", allowed ? "readwrite" : "read");
    size_t slashes = 0;
    for (const char *p = m->name; *p; p++) slashes += *p == '/';
    if ((size_t)cJSON_GetArraySize(m->display) == slashes + 1)
        cJSON_AddItemToObject(ts, "display_path", cJSON_Duplicate(m->display, true));
    char *desc = gw_printf("%s %s %s", b->type == &gw_bridge_ws_in ? "WebSocket" : "MQTT",
                           b->type == &gw_bridge_ws_in ? "channel" : "topic", it->key);
    cJSON_AddStringToObject(ts, "description", desc);
    free(desc);
    gw_tag *tag = gw_bridge_ensure_tag(b, m->name, ts, err);
    free(datatype);
    if (!tag) return false;
    it->target = strdup(tag->name);
    cJSON_AddStringToObject(it->meta, "datatype", tag->datatype);
    cJSON_AddStringToObject(it->meta, "format", style);
    cJSON_AddBoolToObject(it->meta, "writable", allowed);
    return true;
}

static void item_free(void *data) {
    titem *ti = data;
    free(ti->style);
    free(ti);
}

static void remove_item(gw_bridge *b, gw_bitem *it) {
    tin *t = b->st;
    free(gw_map_del(t->seen, it->key));
    gw_map_del(t->stale, it->key);
    if (!map_mode(b)) gw_bridge_delete_tag(b, it->target);
}

static void mark_missing(gw_bridge *b, gw_bitem *it) {
    if (!map_mode(b)) gw_bridge_mark_tag(b, it->target, GW_Q_BAD, "BadNoCommunication");
}

/* expire_silent: items silent for rescan_interval_s start the removal grace. */
static void scan(gw_bridge *b) {
    tin *t = b->st;
    if (gw_json_bool(b->options, "expire_silent", false)) {
        int64_t limit = (int64_t)(gw_bridge_opt_num(b, "rescan_interval_s", 300) * 1000), now = gw_mono_ms();
        gw_strv keys = gw_map_keys_sorted(b->items);
        for (size_t i = 0; i < keys.n; i++) {
            gw_bitem *it = gw_bridge_item(b, keys.v[i]);
            int64_t *seen = gw_map_get(t->seen, it->key);
            if (!it->missing_since && now - (seen ? *seen : now) >= limit) {
                it->missing_since = now;
                b->has_missing = true;
                mark_missing(b, it);
            }
        }
        gw_strv_free(&keys);
    }
    gw_bridge_scan_done(b, NULL);
}

static void stale_tick(void *arg) {
    gw_gateway *gw = ((void **)arg)[0];
    gw_bridge *b = gw_bridge_by_uid(gw, (uint64_t)(uintptr_t)((void **)arg)[1]);
    if (!b || !b->running || !b->st) return;
    tin *t = b->st;
    int64_t after = (int64_t)(gw_bridge_opt_num(b, "stale_after_s", 0) * 1000), now = gw_mono_ms();
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);) {
        gw_bitem *it = v;
        int64_t *seen = gw_map_get(t->seen, k);
        if (!seen || it->missing_since) continue;
        if (now - *seen >= after) {
            if (!gw_map_has(t->stale, k)) {
                gw_map_set(t->stale, k, t);
                if (!map_mode(b)) gw_bridge_mark_tag(b, it->target, GW_Q_UNCERTAIN, "UncertainLastUsableValue");
            }
        } else {
            gw_map_del(t->stale, k);
        }
    }
}

/* ------------------------------------------------------------ data */

static bool forward(gw_bridge *b, gw_bitem *it, const gw_value *rec, uint64_t token, gw_err *err) {
    if (map_mode(b)) {
        gw_bridge_forward_write(b, it, gw_bridge_dst_conn(b), it->target, rec, NULL, token);
        return false;
    }
    gw_tag *tag = gw_tags_find(b->gw->tags, it->target);
    if (!tag) return true;
    gw_err e = {0};
    cJSON *value = rec->value ? gw_coerce(rec->value, tag->dt, &e) : cJSON_CreateNull();
    gw_err_clear(&e);
    if (!value) { /* the datatype is fixed: a value that does not fit is dropped */
        char *shown = rec->value ? gw_json_print(rec->value) : strdup("null");
        if (strlen(shown) > 60) shown[60] = 0;
        gw_fail(err, "type_mismatch", 422, "value %s does not fit %s; dropped", shown, tag->datatype);
        free(shown);
        return false;
    }
    gw_value v;
    gw_value_copy(&v, rec);
    gw_value_set(&v, value);
    gw_bridge_write_tag(b, it->target, &v);
    gw_value_clear(&v);
    return true;
}

typedef struct {
    uint64_t token;
    char *key;
    gw_value rec;
} wb_ctx;

static void wb_free(void *arg) {
    wb_ctx *w = arg;
    free(w->key);
    gw_value_clear(&w->rec);
    free(w);
}

static void wb_done(gw_bridge *b, void *ctx, gw_op *op) {
    wb_ctx *w = ctx;
    if (!b) return;
    gw_bitem *it = gw_bridge_item(b, w->key);
    if (!op->err.code && it) { /* the published value is what the node shows until the topic says otherwise */
        if (it->has_last) gw_value_clear(&it->last);
        gw_value_copy(&it->last, &w->rec);
        gw_value_set_origin(&it->last, b->origin_tag);
        it->has_last = true;
    }
    gw_bridge_write_done(b, w->token, !op->err.code, op->err.message);
}

static void deliver_write(gw_bridge *b, gw_bitem *it, const gw_value *rec, uint64_t token) {
    titem *ti = it->data;
    const char *suffix = gw_json_str(cJSON_GetObjectItem(b->options, "write_back"), "topic_suffix", "");
    char *topic = gw_printf("%s%s", it->key, suffix);
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    op->address = topic;
    cJSON *opts = cJSON_CreateObject();
    if (b->type == &gw_bridge_ws_in && !gw_str_eq(ti->style, "raw")) {
        gw_value_copy(&op->value, rec); /* the connector's own message envelope, with the channel */
    } else {
        char *payload = encode_like(rec->value, ti->style);
        gw_value_init(&op->value, cJSON_CreateString(payload), GW_Q_GOOD);
        free(payload);
        cJSON_AddStringToObject(opts, "format", "bytes");
        cJSON_AddFalseToObject(opts, "retain");
    }
    op->options = opts;
    wb_ctx *w = calloc(1, sizeof *w);
    w->token = token;
    w->key = strdup(it->key);
    gw_value_copy(&w->rec, rec);
    gw_bridge_run(b, gw_bridge_src_conn(b), op, wb_done, w, wb_free);
}

/* ------------------------------------------------------------ lifecycle */

static void init(gw_bridge *b) {
    tin *t = calloc(1, sizeof *t);
    t->b = b;
    t->ws = b->type == &gw_bridge_ws_in;
    t->seen = gw_map_new();
    t->stale = gw_map_new();
    t->pending = gw_map_new();
    b->st = t;
    b->scans = gw_json_bool(b->options, "expire_silent", false);
}

static void add_sub(tin *t, const char *filter, size_t idx) {
    sub_ctx *sc = calloc(1, sizeof *sc);
    sc->t = t;
    sc->idx = idx;
    cJSON *opts = cJSON_CreateObject();
    cJSON_AddStringToObject(opts, "format", "message");
    uint64_t key = gw_bridge_subscribe(t->b, gw_bridge_src_conn(t->b), filter, opts, on_message, sc);
    cJSON_Delete(opts);
    t->subs = realloc(t->subs, (t->nsubs + 1) * sizeof *t->subs);
    t->sctx = realloc(t->sctx, (t->nsubs + 1) * sizeof *t->sctx);
    t->subs[t->nsubs] = key;
    t->sctx[t->nsubs++] = sc;
}

static void setup(gw_bridge *b) {
    tin *t = b->st;
    size_t i = 0;
    const cJSON *f;
    cJSON_ArrayForEach(f, cJSON_GetObjectItem(b->source, "topics")) add_sub(t, filter_of(f), i++);
    if (gw_bridge_opt_num(b, "stale_after_s", 0) > 0) {
        double after = gw_bridge_opt_num(b, "stale_after_s", 0);
        double every = after / 4 > 0.05 ? after / 4 : 0.05;
        if (every > 1) every = 1;
        void **arg = malloc(2 * sizeof *arg);
        arg[0] = b->gw;
        arg[1] = (void *)(uintptr_t)b->uid;
        t->stale_timer = gw_loop_timer(b->gw->loop, (int64_t)(every * 1000), (int64_t)(every * 1000), stale_tick, arg, free);
    }
    /* commands */
    const cJSON *cmds = cJSON_GetObjectItem(b->options, "commands");
    gw_map *replies = gw_map_new();
    const cJSON *c;
    cJSON_ArrayForEach(c, cmds) {
        const char *rt = gw_json_str(c, "response_topic", NULL);
        if (rt && !gw_map_has(replies, rt)) {
            gw_map_set(replies, rt, t);
            add_sub(t, rt, (size_t)-1);
        }
    }
    gw_map_free(replies);
    t->ncmds = (size_t)cJSON_GetArraySize(cmds);
    t->cmds = calloc(t->ncmds + 1, sizeof *t->cmds);
    const char *root = gw_json_str(b->target, "root", t->ws ? "WebSocket" : "MQTT");
    i = 0;
    cJSON_ArrayForEach(c, cmds) {
        t->cmds[i] = (cmd_ctx){t, c};
        char *full = gw_printf("%s/%s", root, gw_json_str(c, "name", ""));
        char *slash = strrchr(full, '/');
        *slash = 0;
        cJSON *in = cJSON_CreateArray(), *out = cJSON_CreateArray();
        const cJSON *a;
        cJSON_ArrayForEach(a, cJSON_GetObjectItem(c, "inputs")) {
            cJSON *p = cJSON_CreateArray();
            cJSON_AddItemToArray(p, cJSON_CreateString(gw_json_str(a, "name", "")));
            cJSON_AddItemToArray(p, cJSON_CreateString(gw_json_str(a, "datatype", "json")));
            cJSON_AddItemToArray(in, p);
        }
        cJSON_ArrayForEach(a, cJSON_GetObjectItem(c, "outputs")) {
            cJSON *p = cJSON_CreateArray();
            cJSON_AddItemToArray(p, cJSON_CreateString(gw_json_str(a, "name", "")));
            cJSON_AddItemToArray(p, cJSON_CreateString(gw_json_str(a, "datatype", "json")));
            cJSON_AddItemToArray(out, p);
        }
        char *desc = gw_json_str(c, "description", NULL)
                         ? strdup(gw_json_str(c, "description", NULL))
                         : gw_printf("Publishes a request to %s %s", t->ws ? "WebSocket channel" : "MQTT topic",
                                     gw_json_str(c, "request_topic", ""));
        gw_method_def def = {.folder = full, .name = slash + 1, .description = desc, .owner = b->origin_tag,
                             .inputs = in, .outputs = out, .fn = on_command, .ctx = &t->cmds[i]};
        gw_err err = {0};
        if (!gw_ua_add_method(b->gw->ua, &def, &err))
            gw_bridge_warn(b, "method_failed", gw_json_str(c, "name", ""), "%s", err.message ? err.message : "failed");
        gw_err_clear(&err);
        cJSON_Delete(in);
        cJSON_Delete(out);
        free(desc);
        free(full);
        i++;
    }
}

static void teardown(gw_bridge *b) {
    tin *t = b->st;
    for (size_t i = 0; i < t->nsubs; i++) {
        if (t->subs[i]) gw_conn_unsubscribe(b->gw, t->subs[i]);
        free(t->sctx[i]);
    }
    free(t->subs);
    free(t->sctx);
    t->subs = NULL;
    t->sctx = NULL;
    t->nsubs = 0;
    gw_loop_cancel(b->gw->loop, t->stale_timer);
    t->stale_timer = 0;
    gw_strv keys = gw_map_keys_sorted(t->pending);
    for (size_t i = 0; i < keys.n; i++) call_finish(t, keys.v[i], UA_STATUSCODE_BADSHUTDOWN, NULL);
    gw_strv_free(&keys);
    gw_ua_remove_methods_of(b->gw->ua, b->origin_tag);
    free(t->cmds);
    t->cmds = NULL;
    t->ncmds = 0;
}

static void fini(gw_bridge *b) {
    tin *t = b->st;
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(t->seen, &i, &k, &v);) free(v);
    gw_map_free(t->seen);
    gw_map_free(t->stale);
    gw_map_free(t->pending);
    free(t);
    b->st = NULL;
}

#define TOPIC_IN_TYPE(NAME, TYPE, KIND)                                                                              \
    const gw_bridge_type NAME = {                                                                                    \
        .type = TYPE,                                                                                                \
        .source_kinds = {KIND, NULL},                                                                                \
        .target_kinds = {NULL},                                                                                      \
        .owns_tags = true,                                                                                           \
        .sanitize = GW_SAN_TAG,                                                                                      \
        .scans = false,                                                                                              \
        .placeholders = PLACEHOLDERS,                                                                                \
        .default_template = "{root}/{topic}",                                                                        \
        .validate = validate,                                                                                        \
        .init = init,                                                                                                \
        .fini = fini,                                                                                                \
        .setup = setup,                                                                                              \
        .teardown = teardown,                                                                                        \
        .scan = scan,                                                                                                \
        .add_item = add_item,                                                                                        \
        .remove_item = remove_item,                                                                                  \
        .mark_missing = mark_missing,                                                                                \
        .item_free = item_free,                                                                                      \
        .forward = forward,                                                                                          \
        .deliver_write = deliver_write,                                                                              \
    }

TOPIC_IN_TYPE(gw_bridge_mqtt_in, "mqtt-to-opcua", "mqtt");
TOPIC_IN_TYPE(gw_bridge_ws_in, "websocket-to-opcua", "websocket");
