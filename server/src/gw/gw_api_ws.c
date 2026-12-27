/* /api/v1/ws: one WebSocket for live tag values, reads, writes and method calls.
 *
 * Requests are JSON text frames {"op": ..., "id": ...}; replies echo the id as
 * {"type": "result", "id", "ok": true, ...} or {"type": "error", "id", "code",
 * "message"}. Roles match REST: subscribe and read need viewer, write and call
 * need operator. Tag updates are lossy: when a client's queue (1000 messages)
 * is full its oldest tag update is dropped, and once the queue has drained the
 * client receives {"type": "dropped", "count"}.
 *
 * /api/v1/connectors/{id}/ws belongs to server-mode websocket connectors. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_scopes.h"
#include "gw_api.h"
#include "gw_bus.h"
#include "gw_conns.h"
#include "gw_tags.h"
#include "gw_util.h"

#define PREFIX "/api/v1"
#define WS_MAX_QUEUE (gw_limits.ws_client_queue)

extern const gw_ws_handler gw_kind_ws_server_handler; /* gw_kind_ws.c */

typedef struct {
    gw_gateway *gw;
    gw_wsconn *wc; /* NULL once closed */
    int refs;      /* the connection + pending calls */
    int role;
    const char *token; /* its name, borrowed from the config */
    gw_strv patterns;
    bool events;
    gw_bus_sub *sub;
    size_t dropped;
    uint64_t drop_timer; /* reports `dropped` once the queue has drained */
} ws_client;

static void client_unref(ws_client *c) {
    if (--c->refs) return;
    gw_strv_free(&c->patterns);
    free(c);
}

/* ------------------------------------------------------------------ sending */

static void flush_dropped(ws_client *c) {
    if (!c->dropped || !c->wc || gw_ws_queued(c->wc) > WS_MAX_QUEUE / 2) return;
    char buf[64];
    int n = snprintf(buf, sizeof buf, "{\"type\":\"dropped\",\"count\":%zu}", c->dropped);
    if (gw_ws_send(c->wc, buf, (size_t)n)) c->dropped = 0;
}

static void drop_check(void *arg) {
    ws_client *c = arg;
    flush_dropped(c);
    if (!c->dropped || !c->wc) {
        gw_loop_cancel(c->gw->loop, c->drop_timer);
        c->drop_timer = 0;
        client_unref(c);
    }
}

static void count_drop(ws_client *c) {
    c->dropped++;
    if (!c->drop_timer) {
        c->refs++; /* held by the timer */
        c->drop_timer = gw_loop_timer(c->gw->loop, 200, 200, drop_check, c, NULL);
    }
}

static void send_doc(ws_client *c, cJSON *doc, bool lossy) {
    if (!c->wc) {
        cJSON_Delete(doc);
        return;
    }
    flush_dropped(c);
    char *s = gw_json_print(doc);
    cJSON_Delete(doc);
    if (lossy) {
        int rc = gw_ws_send_lossy(c->wc, s, strlen(s));
        if (rc == 0 || rc == 2) count_drop(c);
    } else if (!gw_ws_send(c->wc, s, strlen(s))) {
        count_drop(c);
    }
    free(s);
}

static cJSON *reply(const cJSON *id, const char *type) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", type);
    cJSON_AddItemToObject(o, "id", id ? cJSON_Duplicate(id, true) : cJSON_CreateNull());
    return o;
}

static void send_error(ws_client *c, const cJSON *id, gw_err *err) {
    cJSON *o = reply(id, "error");
    cJSON_AddStringToObject(o, "code", err->code ? err->code : "error");
    cJSON_AddStringToObject(o, "message", err->message ? err->message : "");
    if (cJSON_GetArraySize(err->errors)) cJSON_AddItemToObject(o, "errors", cJSON_Duplicate(err->errors, true));
    gw_err_clear(err);
    send_doc(c, o, false);
}

static cJSON *result(const cJSON *id) {
    cJSON *o = reply(id, "result");
    cJSON_AddTrueToObject(o, "ok");
    return o;
}

static cJSON *tag_message(const char *name, const gw_value *v) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", "tag");
    cJSON_AddStringToObject(o, "name", name);
    gw_value_add_json(o, v);
    return o;
}

/* ---------------------------------------------------------------- bus events */

static bool matches(ws_client *c, const char *name) {
    for (size_t i = 0; i < c->patterns.n; i++)
        if (gw_glob(c->patterns.v[i], name)) return true;
    return false;
}

static bool bus_filter(void *ctx, const char *type, const cJSON *data) {
    ws_client *c = ctx;
    if (!strcmp(type, "tag")) return matches(c, gw_json_str(data, "name", ""));
    return c->events && (!strcmp(type, "connector") || !strcmp(type, "bridge"));
}

static void bus_deliver(void *ctx, const char *type, const cJSON *data) {
    ws_client *c = ctx;
    cJSON *o = cJSON_Duplicate(data, true);
    cJSON_DeleteItemFromObject(o, "type");
    cJSON_AddItemToObject(o, "type", cJSON_CreateString(type));
    send_doc(c, o, !strcmp(type, "tag"));
}

/* -------------------------------------------------------------------- ops */

static bool need(ws_client *c, int role, gw_err *err) {
    if (c->role >= role) return true;
    return gw_fail(err, "forbidden", 403, "this needs the %s role", gw_role_name((gw_role)role));
}

static bool string_list(const cJSON *msg, const char *key, bool required, gw_strv *out, gw_err *err) {
    const cJSON *a = cJSON_GetObjectItem(msg, key);
    if (!a && !required) return true;
    bool ok = cJSON_IsArray(a);
    const cJSON *it;
    cJSON_ArrayForEach(it, a) {
        if (!cJSON_IsString(it) || !*it->valuestring) ok = false;
        else if (out) gw_strv_push(out, it->valuestring);
    }
    if (!ok) {
        char *ptr = gw_printf("/%s", key);
        gw_fail_ptr(err, "invalid_request", 422, ptr, "must be a list of non-empty strings", "%s must be a list of non-empty strings", key);
        free(ptr);
    }
    return ok;
}

static void op_subscribe(ws_client *c, const cJSON *id, const cJSON *msg) {
    gw_err err = {0};
    gw_strv added = {0};
    if (!need(c, GW_ROLE_VIEWER, &err) || !string_list(msg, "tags", false, &added, &err)) {
        gw_strv_free(&added);
        send_error(c, id, &err);
        return;
    }
    for (size_t i = 0; i < added.n; i++) {
        bool have = false;
        for (size_t j = 0; j < c->patterns.n; j++) have = have || !strcmp(c->patterns.v[j], added.v[i]);
        if (!have) gw_strv_push(&c->patterns, added.v[i]);
    }
    const cJSON *ev = cJSON_GetObjectItem(msg, "events");
    if (cJSON_IsBool(ev)) c->events = cJSON_IsTrue(ev);
    if (!c->sub) c->sub = gw_bus_subscribe(c->gw->bus, bus_filter, bus_deliver, c);
    /* the current value of every tag the new patterns match */
    cJSON *initial = cJSON_CreateArray();
    size_t n = gw_tags_count(c->gw->tags);
    for (size_t i = 0; i < n; i++) {
        gw_tag *t = gw_tags_at(c->gw->tags, i);
        bool hit = false;
        for (size_t j = 0; j < added.n && !hit; j++) hit = gw_glob(added.v[j], t->name);
        if (hit) cJSON_AddItemToArray(initial, tag_message(t->name, &t->cur));
    }
    cJSON *r = result(id);
    cJSON *pats = cJSON_AddArrayToObject(r, "tags");
    for (size_t j = 0; j < c->patterns.n; j++) cJSON_AddItemToArray(pats, cJSON_CreateString(c->patterns.v[j]));
    cJSON_AddBoolToObject(r, "events", c->events);
    send_doc(c, r, false);
    cJSON *it;
    while ((it = cJSON_DetachItemFromArray(initial, 0))) send_doc(c, it, true);
    cJSON_Delete(initial);
    gw_strv_free(&added);
}

static void op_unsubscribe(ws_client *c, const cJSON *id, const cJSON *msg) {
    gw_err err = {0};
    gw_strv removed = {0};
    if (!string_list(msg, "tags", false, &removed, &err)) {
        gw_strv_free(&removed); /* the valid entries before the bad one */
        send_error(c, id, &err);
        return;
    }
    if (!cJSON_GetObjectItem(msg, "tags")) {
        gw_strv_free(&c->patterns); /* everything */
        c->events = false;
    }
    for (size_t i = 0; i < removed.n; i++)
        for (size_t j = 0; j < c->patterns.n; j++)
            if (!strcmp(c->patterns.v[j], removed.v[i])) {
                free(c->patterns.v[j]);
                c->patterns.v[j] = c->patterns.v[--c->patterns.n];
                break;
            }
    const cJSON *ev = cJSON_GetObjectItem(msg, "events");
    if (cJSON_IsBool(ev) && cJSON_IsTrue(ev)) c->events = false;
    cJSON *r = result(id);
    cJSON *pats = cJSON_AddArrayToObject(r, "tags");
    for (size_t j = 0; j < c->patterns.n; j++) cJSON_AddItemToArray(pats, cJSON_CreateString(c->patterns.v[j]));
    cJSON_AddBoolToObject(r, "events", c->events);
    gw_strv_free(&removed);
    send_doc(c, r, false);
}

static void op_read(ws_client *c, const cJSON *id, const cJSON *msg) {
    gw_err err = {0};
    if (!need(c, GW_ROLE_VIEWER, &err) || !string_list(msg, "names", true, NULL, &err)) {
        send_error(c, id, &err);
        return;
    }
    cJSON *r = result(id);
    cJSON *items = cJSON_AddArrayToObject(r, "items");
    const cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(msg, "names")) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", it->valuestring);
        gw_tag *t = gw_tags_get(c->gw->tags, it->valuestring, &err);
        if (t) {
            cJSON_AddTrueToObject(o, "ok");
            gw_value_add_json(o, &t->cur);
        } else {
            cJSON_AddFalseToObject(o, "ok");
            cJSON_AddStringToObject(o, "code", err.code ? err.code : "error");
            cJSON_AddStringToObject(o, "error", err.message ? err.message : "");
            gw_err_clear(&err);
        }
        cJSON_AddItemToArray(items, o);
    }
    send_doc(c, r, false);
}

static void op_write(ws_client *c, const cJSON *id, const cJSON *msg) {
    gw_err err = {0};
    const char *name = gw_json_str(msg, "name", NULL);
    gw_value rec;
    if (!need(c, GW_ROLE_OPERATOR, &err)) {
        send_error(c, id, &err);
        return;
    }
    if (!name || !*name) {
        gw_fail_ptr(&err, "invalid_request", 422, "/name", "required", "name is required");
        send_error(c, id, &err);
        return;
    }
    if (!cJSON_GetObjectItem(msg, "value")) {
        gw_fail_ptr(&err, "invalid_request", 422, "/value", "required", "value is required");
        send_error(c, id, &err);
        return;
    }
    if (!gw_scope_tag_ok(c->gw, c->token, name, &err) || !gw_api_record(msg, c->token, &rec, &err)) {
        send_error(c, id, &err);
        return;
    }
    gw_tag *t = gw_tags_write(c->gw->tags, name, &rec, &err);
    gw_value_clear(&rec);
    if (!t) {
        send_error(c, id, &err);
        return;
    }
    cJSON *r = result(id);
    cJSON_AddStringToObject(r, "name", name);
    gw_value_add_json(r, &t->cur);
    send_doc(c, r, false);
}

typedef struct {
    ws_client *c;
    cJSON *id;
} call_ctx;

static void call_done(gw_gateway *gw, gw_op *op) {
    call_ctx *cc = op->ctx;
    if (op->err.code) {
        send_error(cc->c, cc->id, &op->err);
    } else {
        cJSON *r = result(cc->id);
        const cJSON *it;
        cJSON_ArrayForEach(it, op->result) cJSON_AddItemToObject(r, it->string, cJSON_Duplicate(it, true));
        send_doc(cc->c, r, false);
    }
    client_unref(cc->c);
    cJSON_Delete(cc->id);
    free(cc);
}

static void op_call(ws_client *c, const cJSON *id, const cJSON *msg) {
    gw_err err = {0};
    if (!need(c, GW_ROLE_OPERATOR, &err)) {
        send_error(c, id, &err);
        return;
    }
    const char *cid = gw_json_str(msg, "connector", NULL), *method = gw_json_str(msg, "method", NULL),
               *object = gw_json_str(msg, "object", NULL);
    const cJSON *args = cJSON_GetObjectItem(msg, "args");
    if (!cid || !method) {
        gw_fail_ptr(&err, "invalid_request", 422, cid ? "/method" : "/connector", "required", "%s is required",
                    cid ? "method" : "connector");
    } else if (args && !cJSON_IsArray(args) && !cJSON_IsObject(args)) {
        gw_fail_ptr(&err, "invalid_request", 422, "/args", "must be a list or an object", "args must be a list or an object");
    }
    gw_conn *conn = err.code ? NULL : gw_conn_get(c->gw, cid, &err);
    if (!conn || !gw_conn_validate_address(conn, method, GW_ADDR_METHOD, &err) ||
        (object && !gw_conn_validate_address(conn, object, GW_ADDR_TARGET, &err))) {
        send_error(c, id, &err);
        return;
    }
    call_ctx *cc = calloc(1, sizeof *cc);
    cc->c = c;
    cc->id = id ? cJSON_Duplicate(id, true) : NULL;
    c->refs++;
    gw_op *op = gw_op_new(GW_OP_CALL, call_done, cc);
    gw_value_set_by(&op->value, "api", c->token);
    op->address = strdup(method);
    op->object = object ? strdup(object) : NULL;
    op->args = args ? cJSON_Duplicate(args, true) : cJSON_CreateArray();
    op->options = cJSON_CreateObject();
    const cJSON *t = cJSON_GetObjectItem(msg, "timeout_ms");
    if (cJSON_IsNumber(t)) cJSON_AddNumberToObject(op->options, "timeout_ms", t->valuedouble);
    gw_conn_run(conn, op);
}

/* ---------------------------------------------------------------- handler */

static const char *bearer(gw_req *req) {
    const char *h = gw_req_header(req, "authorization");
    if (h && !strncasecmp(h, "bearer ", 7)) {
        h += 7;
        while (*h == ' ') h++;
        return h;
    }
    return gw_req_query(req, "access_token");
}

static int api_accept(gw_gateway *gw, gw_req *req, void **ctx_out) {
    gw_err err = {0};
    const char *name;
    int role = gw_api_role_of(gw, bearer(req), &name, &err);
    gw_err_clear(&err);
    if (!role) return 401;
    ws_client *c = calloc(1, sizeof *c);
    c->gw = gw;
    c->role = role;
    c->token = name;
    c->refs = 1;
    *ctx_out = c;
    return 0;
}

static void api_open(gw_gateway *gw, gw_wsconn *wc, void *ctx) {
    ws_client *c = ctx;
    c->wc = wc;
    gw_ws_set_max_queue(wc, WS_MAX_QUEUE);
}

static void api_message(gw_gateway *gw, gw_wsconn *wc, void *ctx, const char *text, size_t len) {
    ws_client *c = ctx;
    if (!c->wc) c->wc = wc;
    cJSON *msg = cJSON_ParseWithLength(text, len);
    gw_err err = {0};
    if (!cJSON_IsObject(msg)) {
        gw_fail(&err, "invalid_request", 400, "messages must be JSON objects");
        send_error(c, NULL, &err);
        cJSON_Delete(msg);
        return;
    }
    const cJSON *id = cJSON_GetObjectItem(msg, "id");
    const char *op = gw_json_str(msg, "op", "");
    if (!strcmp(op, "subscribe")) op_subscribe(c, id, msg);
    else if (!strcmp(op, "unsubscribe")) op_unsubscribe(c, id, msg);
    else if (!strcmp(op, "read")) op_read(c, id, msg);
    else if (!strcmp(op, "write")) op_write(c, id, msg);
    else if (!strcmp(op, "call")) op_call(c, id, msg);
    else if (!strcmp(op, "ping")) send_doc(c, result(id), false);
    else {
        gw_fail_ptr(&err, "invalid_request", 422, "/op", "unknown op",
                    "unknown op '%s' (subscribe, unsubscribe, read, write, call, ping)", op);
        send_error(c, id, &err);
    }
    cJSON_Delete(msg);
}

static void api_closed(gw_gateway *gw, gw_wsconn *wc, void *ctx) {
    ws_client *c = ctx;
    if (c->sub) gw_bus_unsubscribe(gw->bus, c->sub);
    c->sub = NULL;
    c->wc = NULL;
    client_unref(c);
}

static const gw_ws_handler API_WS = {api_accept, api_open, api_message, api_closed};

const gw_ws_handler *gw_api_ws_route(gw_gateway *gw, const char *path) {
    if (!strcmp(path, PREFIX "/ws")) return &API_WS;
    if (gw_starts_with(path, PREFIX "/connectors/") && gw_ends_with(path, "/ws")) return &gw_kind_ws_server_handler;
    return NULL;
}
