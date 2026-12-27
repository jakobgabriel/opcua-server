/* /api/v1/connector-kinds and /api/v1/connectors */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "gw_api.h"
#include "gw_conn.h"
#include "gw_core.h"
#include "gw_util.h"
#include "gw_write_guard.h"

#define PREFIX "/api/v1"

/* ------------------------------------------------------------------ kinds */

static void h_kinds(gw_gateway *gw, gw_req *req, char **p) {
    cJSON *o = cJSON_CreateObject();
    cJSON *items = cJSON_AddArrayToObject(o, "items");
    const cJSON *it;
    cJSON_ArrayForEach(it, gw_connector_kind_docs()) {
        cJSON *d = gw_conn_kind_describe(gw_json_str(it, "id", ""));
        if (d) cJSON_AddItemToArray(items, d);
    }
    gw_http_respond_json(req, 200, o);
}

static void h_kind(gw_gateway *gw, gw_req *req, char **p) {
    cJSON *d = gw_conn_kind_describe(p[0]);
    if (!d) {
        gw_err err = {0};
        gw_fail(&err, "unknown_connector_kind", 422, "no connector kind '%s' is registered", p[0]);
        gw_http_respond_err(req, &err);
        return;
    }
    gw_http_respond_json(req, 200, d);
}

/* -------------------------------------------------------------- connectors */

static cJSON *conn_json(void *ctx, size_t i) { return gw_conn_to_json(gw_conn_at(ctx, i)); }

static void h_list(gw_gateway *gw, gw_req *req, char **p) {
    size_t n = gw_conn_count(gw);
    const char **ids = malloc((n ? n : 1) * sizeof *ids);
    for (size_t i = 0; i < n; i++) ids[i] = gw_conn_id(gw_conn_at(gw, i));
    gw_api_list(req, ids, n, conn_json, gw);
    free(ids);
}

static void respond_conn(gw_req *req, int status, gw_conn *c, gw_err *err) {
    if (!c) gw_http_respond_err(req, err);
    else gw_http_respond_json(req, status, gw_conn_to_json(c));
}

static void h_create(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    gw_conn *c = NULL;
    if (body && gw_api_check_body(body, "ConnectorIn", &err)) {
        c = gw_conns_create(gw, body, "api", &err);
        if (c) gw_state_changed(gw->state);
    }
    respond_conn(req, 201, c, &err);
}

static void h_get(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    respond_conn(req, 200, gw_conn_get(gw, p[0], &err), &err);
}

static void h_replace(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    gw_conn *c = NULL;
    if (body && gw_api_check_body(body, "ConnectorReplace", &err)) {
        cJSON *spec = cJSON_Duplicate(body, true);
        if (cJSON_IsNull(cJSON_GetObjectItem(spec, "kind"))) cJSON_DeleteItemFromObject(spec, "kind");
        c = gw_conns_replace(gw, p[0], spec, &err);
        cJSON_Delete(spec);
    }
    respond_conn(req, 200, c, &err);
}

static void h_patch(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    gw_conn *c = NULL;
    if (body && gw_api_check_body(body, "ConnectorPatch", &err)) {
        cJSON *patch = cJSON_CreateObject();
        const cJSON *it;
        cJSON_ArrayForEach(it, body) if (!cJSON_IsNull(it)) cJSON_AddItemToObject(patch, it->string, cJSON_Duplicate(it, true));
        c = gw_conns_patch(gw, p[0], patch, &err);
        cJSON_Delete(patch);
    }
    respond_conn(req, 200, c, &err);
}

static bool query_bool(gw_req *req, const char *key) {
    const char *v = gw_req_query(req, key);
    return v && (!strcmp(v, "true") || !strcmp(v, "1") || !strcmp(v, "yes") || !strcmp(v, "on"));
}

static void h_delete(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    if (!gw_conns_delete(gw, p[0], query_bool(req, "cascade"), &err)) gw_http_respond_err(req, &err);
    else gw_http_respond(req, 204, NULL, NULL, 0);
}

static void set_enabled(gw_gateway *gw, gw_req *req, const char *id, bool on) {
    gw_err err = {0};
    gw_conn *c = gw_conns_set_enabled(gw, id, on, &err);
    if (!c) gw_http_respond_err(req, &err);
    else gw_http_respond_json(req, 200, gw_conn_status(c));
}
static void h_start(gw_gateway *gw, gw_req *req, char **p) { set_enabled(gw, req, p[0], true); }
static void h_stop(gw_gateway *gw, gw_req *req, char **p) { set_enabled(gw, req, p[0], false); }

static void h_status(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    gw_conn *c = gw_conn_get(gw, p[0], &err);
    if (!c) gw_http_respond_err(req, &err);
    else gw_http_respond_json(req, 200, gw_conn_status(c));
}

/* ---- operations: the response is sent when the connector answers */

#define BROWSE_LIMIT_DEFAULT 1000
#define BROWSE_LIMIT_MAX 10000

static void done_browse(gw_gateway *gw, gw_op *op) {
    if (op->err.code) {
        gw_http_respond_err(op->ctx, &op->err);
        return;
    }
    cJSON *o = cJSON_CreateObject();
    if (op->address) cJSON_AddStringToObject(o, "node", op->address);
    else cJSON_AddNullToObject(o, "node");
    cJSON *items = op->result ? op->result : cJSON_CreateArray();
    size_t n = (size_t)cJSON_GetArraySize(items);
    cJSON_AddItemToObject(o, "items", items);
    op->result = NULL;
    cJSON_AddNumberToObject(o, "total", (double)op->total);
    cJSON_AddNumberToObject(o, "offset", (double)op->start);
    cJSON_AddNumberToObject(o, "limit", op->limit);
    size_t next = (size_t)op->start + n;
    if (next < op->total) cJSON_AddNumberToObject(o, "next_offset", (double)next);
    else cJSON_AddNullToObject(o, "next_offset");
    gw_http_respond_json(op->ctx, 200, o);
}

/* A non-negative integer query parameter, or false. */
static bool query_count(gw_req *req, const char *key, long dflt, long max, long *out, gw_err *err) {
    const char *s = gw_req_query(req, key);
    *out = dflt;
    if (!s) return true;
    char *end = NULL;
    long v = strtol(s, &end, 10);
    if (!*s || *end || v < 0 || v > max)
        return gw_fail(err, "invalid_request", 400, "%s must be an integer from 0 to %ld", key, max);
    *out = v;
    return true;
}

static void h_browse(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    gw_conn *c = gw_conn_get(gw, p[0], &err);
    long limit = 0, offset = 0;
    if (!c || !query_count(req, "limit", BROWSE_LIMIT_DEFAULT, BROWSE_LIMIT_MAX, &limit, &err) ||
        !query_count(req, "offset", 0, 1L << 30, &offset, &err)) {
        gw_http_respond_err(req, &err);
        return;
    }
    if (!limit) limit = BROWSE_LIMIT_DEFAULT;
    gw_op *op = gw_op_new(GW_OP_BROWSE, done_browse, req);
    const char *node = gw_req_query(req, "node");
    const char *filter = gw_req_query(req, "filter");
    op->address = node ? strdup(node) : NULL;
    op->filter = filter && *filter ? strdup(filter) : NULL;
    op->limit = (int)limit;
    op->start = offset;
    gw_conn_run(c, op);
}

static void done_read(gw_gateway *gw, gw_op *op) {
    if (op->err.code) {
        gw_http_respond_err(op->ctx, &op->err);
        return;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON *items = cJSON_AddArrayToObject(o, "items");
    for (size_t i = 0; i < op->nvalues && i < op->addresses.n; i++) {
        cJSON *it = cJSON_CreateObject();
        cJSON_AddStringToObject(it, "address", op->addresses.v[i]);
        gw_value_add_json(it, &op->values[i]);
        cJSON_AddItemToArray(items, it);
    }
    gw_http_respond_json(op->ctx, 200, o);
}

static void h_read(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    gw_conn *c = body && gw_api_check_body(body, "ReadIn", &err) ? gw_conn_get(gw, p[0], &err) : NULL;
    if (!c) {
        gw_http_respond_err(req, &err);
        return;
    }
    gw_op *op = gw_op_new(GW_OP_READ, done_read, req);
    const cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(body, "addresses")) {
        if (!gw_conn_validate_address(c, it->valuestring, GW_ADDR_SOURCE, &err)) {
            gw_op_free(op);
            gw_http_respond_err(req, &err);
            return;
        }
        gw_strv_push(&op->addresses, it->valuestring);
    }
    gw_conn_run(c, op);
}

static void done_ok(gw_gateway *gw, gw_op *op) {
    if (op->err.code) {
        gw_http_respond_err(op->ctx, &op->err);
        return;
    }
    cJSON *hold = gw_op_take_hold(op);
    cJSON *o = hold ? hold : cJSON_CreateObject();
    if (!hold) cJSON_AddTrueToObject(o, "ok");
    if (op->superseded) cJSON_AddTrueToObject(o, "superseded");
    gw_http_respond_json(op->ctx, hold ? 202 : 200, o);
}

static void h_write(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    gw_conn *c = body && gw_api_check_body(body, "WriteIn", &err) ? gw_conn_get(gw, p[0], &err) : NULL;
    const char *address = gw_json_str(body, "address", "");
    gw_value rec;
    if (!c || !gw_conn_validate_address(c, address, GW_ADDR_TARGET, &err) || !gw_api_record(body, gw_req_token(req), &rec, &err)) {
        gw_http_respond_err(req, &err);
        return;
    }
    gw_op *op = gw_op_new(GW_OP_WRITE, done_ok, req);
    op->address = strdup(address);
    op->value = rec;
    const cJSON *opts = cJSON_GetObjectItem(body, "options");
    op->options = cJSON_IsObject(opts) ? cJSON_Duplicate(opts, true) : cJSON_CreateObject();
    gw_op_may_hold(op);
    gw_conn_run(c, op);
}

static void done_result(gw_gateway *gw, gw_op *op) {
    if (op->err.code) {
        gw_http_respond_err(op->ctx, &op->err);
        return;
    }
    gw_http_respond_json(op->ctx, 200, op->result ? op->result : cJSON_CreateObject());
    op->result = NULL;
}

static void h_call(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    gw_conn *c = body && gw_api_check_body(body, "CallIn", &err) ? gw_conn_get(gw, p[0], &err) : NULL;
    const char *method = gw_json_str(body, "method", "");
    const char *object = gw_json_str(body, "object", NULL);
    if (!c || !gw_conn_validate_address(c, method, GW_ADDR_METHOD, &err) ||
        (object && !gw_conn_validate_address(c, object, GW_ADDR_TARGET, &err))) {
        gw_http_respond_err(req, &err);
        return;
    }
    gw_op *op = gw_op_new(GW_OP_CALL, done_result, req);
    op->address = strdup(method);
    op->object = object ? strdup(object) : NULL;
    gw_value_set_by(&op->value, "api", gw_req_token(req));
    const cJSON *args = cJSON_GetObjectItem(body, "args");
    op->args = args ? cJSON_Duplicate(args, true) : cJSON_CreateArray();
    op->options = cJSON_CreateObject();
    const cJSON *t = cJSON_GetObjectItem(body, "timeout_ms");
    if (cJSON_IsNumber(t)) cJSON_AddNumberToObject(op->options, "timeout_ms", t->valuedouble);
    gw_conn_run(c, op);
}

static void h_node(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    gw_conn *c = gw_conn_get(gw, p[0], &err);
    const char *address = gw_req_query(req, "address");
    if (c && !address) gw_fail_ptr(&err, "invalid_request", 422, "/query/address", "required", "address is required");
    if (!c || !address || !gw_conn_validate_address(c, address, GW_ADDR_SOURCE, &err)) {
        gw_http_respond_err(req, &err);
        return;
    }
    gw_op *op = gw_op_new(GW_OP_DESCRIBE, done_result, req);
    op->address = strdup(address);
    gw_conn_run(c, op);
}

static bool ts_param(gw_req *req, const char *key, int64_t *out, gw_err *err) {
    const char *v = gw_req_query(req, key);
    *out = 0;
    if (v && !gw_ts_parse_str(v, out)) return gw_fail(err, "invalid_request", 422, "from/to must be RFC 3339");
    return true;
}

static void done_history(gw_gateway *gw, gw_op *op) {
    if (op->err.code) {
        gw_http_respond_err(op->ctx, &op->err);
        return;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "address", op->address);
    cJSON *items = cJSON_AddArrayToObject(o, "items");
    for (size_t i = 0; i < op->nvalues; i++) cJSON_AddItemToArray(items, gw_value_to_json(&op->values[i]));
    gw_http_respond_json(op->ctx, 200, o);
}

static void h_history(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    gw_conn *c = gw_conn_get(gw, p[0], &err);
    const char *address = gw_req_query(req, "address");
    int64_t start = 0, end = 0;
    int limit = 1000;
    if (c && !address) gw_fail_ptr(&err, "invalid_request", 422, "/query/address", "required", "address is required");
    if (!c || !address || !gw_conn_validate_address(c, address, GW_ADDR_SOURCE, &err) ||
        !ts_param(req, "from", &start, &err) || !ts_param(req, "to", &end, &err) ||
        !gw_api_int_param(req, "limit", 1000, 1, 10000, &limit, &err)) {
        gw_http_respond_err(req, &err);
        return;
    }
    gw_op *op = gw_op_new(GW_OP_HISTORY, done_history, req);
    op->address = strdup(address);
    op->start = start;
    op->end = end;
    op->limit = limit;
    gw_conn_run(c, op);
}

/* ---- events: SSE of a connector's event subscription */

typedef struct {
    gw_gateway *gw;
    gw_stream *stream;
    uint64_t key;
} ev_client;

static void ev_sink(gw_gateway *gw, void *ctx, const char *address, gw_value *v, const char *error) {
    ev_client *e = ctx;
    if (!v) return;
    char *s = v->value ? gw_json_print(v->value) : strdup("null");
    gw_stream_send(e->stream, "opcua-event", s);
    free(s);
}

static void ev_closed(void *ctx) {
    ev_client *e = ctx;
    gw_conn_unsubscribe(e->gw, e->key);
    gw_stream_close(e->stream);
    free(e);
}

static void h_events(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    gw_conn *c = gw_conn_get(gw, p[0], &err);
    if (c && !gw_conn_has(c, GW_CAP_EVENTS))
        gw_fail(&err, "capability_not_supported", 409, "connector '%s' (kind %s) does not support events", p[0],
                gw_conn_kind_name(c));
    const char *node = gw_req_query(req, "node");
    char *address = gw_printf("events:%s", node ? node : "i=2253");
    int sev = 0;
    if (err.code || !gw_conn_validate_address(c, address, GW_ADDR_SOURCE, &err) ||
        !gw_api_int_param(req, "min_severity", 0, 0, 1000, &sev, &err)) {
        free(address);
        gw_http_respond_err(req, &err);
        return;
    }
    double hb = 15;
    const char *hbs = gw_req_query(req, "heartbeat_s");
    if (hbs) hb = atof(hbs);
    if (hb <= 0) hb = 15;
    cJSON *opts = cJSON_CreateObject();
    cJSON_AddNumberToObject(opts, "min_severity", sev);
    ev_client *e = calloc(1, sizeof *e);
    e->gw = gw;
    e->key = gw_conn_subscribe(c, address, opts, ev_sink, e, &err);
    cJSON_Delete(opts);
    free(address);
    if (!e->key) {
        free(e);
        gw_http_respond_err(req, &err);
        return;
    }
    e->stream = gw_http_stream(req, (int)(hb + 0.5), 1000, ev_closed, e);
}

/* ---- inbound webhook; the kind authenticates it (X-Hub-Token) */

static void done_inbound(gw_gateway *gw, gw_op *op) {
    if (op->err.code) {
        gw_http_respond_err(op->ctx, &op->err);
        return;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddTrueToObject(o, "accepted");
    gw_http_respond_json(op->ctx, 202, o);
}

static void h_inbound(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    gw_conn *c = gw_conn_get(gw, p[0], &err);
    if (!c) {
        gw_http_respond_err(req, &err);
        return;
    }
    size_t len = 0;
    const char *raw = gw_req_body(req, &len);
    cJSON *body = raw && len ? cJSON_ParseWithLength(raw, len) : NULL;
    if (!body) {
        gw_fail(&err, "invalid_request", 400, "body must be JSON");
        gw_http_respond_err(req, &err);
        return;
    }
    gw_op *op = gw_op_new(GW_OP_INBOUND, done_inbound, req);
    op->address = gw_printf("/%s", p[1]);
    op->body = body;
    op->headers = cJSON_Duplicate(gw_req_headers(req), true);
    gw_conn_run(c, op);
}

/* Config resources of a kind (s7: udts): /connectors/{cid}/{res}[/{item}] */
static void resource(gw_gateway *gw, gw_req *req, const char *cid, const char *res, const char *item) {
    gw_err err = {0};
    const char *method = gw_req_method(req);
    if (!strcmp(method, "HEAD")) method = "GET";
    size_t len = 0;
    const char *raw = gw_req_body(req, &len);
    char *text = raw ? gw_bytes_str(raw, len) : strdup("");
    const char *ct = gw_req_header(req, "content-type");
    cJSON *json = NULL;
    if (len && ct && strstr(ct, "json")) {
        json = gw_req_json(req, &err);
        if (!json) {
            free(text);
            gw_http_respond_err(req, &err);
            return;
        }
    }
    cJSON *out = NULL;
    int st = gw_conns_resource(gw, cid, res, method, item, json, text, &out, &err);
    free(text);
    if (!st) gw_http_respond_err(req, &err);
    else if (!out) gw_http_respond(req, st, NULL, NULL, 0);
    else {
        char *b = cJSON_PrintUnformatted(out);
        gw_http_respond(req, st, "application/json", b, strlen(b));
    }
    cJSON_Delete(out);
}

static void h_res_list(gw_gateway *gw, gw_req *req, char **p) { resource(gw, req, p[0], p[1], NULL); }
static void h_res_item(gw_gateway *gw, gw_req *req, char **p) { resource(gw, req, p[0], p[1], p[2]); }

const gw_api_route gw_api_connector_routes[] = {
    {"GET", PREFIX "/connector-kinds", GW_ROLE_VIEWER, h_kinds},
    {"GET", PREFIX "/connector-kinds/{kind}", GW_ROLE_VIEWER, h_kind},
    {"GET", PREFIX "/connectors", GW_ROLE_VIEWER, h_list},
    {"POST", PREFIX "/connectors", GW_ROLE_ADMIN, h_create},
    {"GET", PREFIX "/connectors/{cid}", GW_ROLE_VIEWER, h_get},
    {"PUT", PREFIX "/connectors/{cid}", GW_ROLE_ADMIN, h_replace},
    {"PATCH", PREFIX "/connectors/{cid}", GW_ROLE_ADMIN, h_patch},
    {"DELETE", PREFIX "/connectors/{cid}", GW_ROLE_ADMIN, h_delete},
    {"POST", PREFIX "/connectors/{cid}/start", GW_ROLE_ADMIN, h_start},
    {"POST", PREFIX "/connectors/{cid}/stop", GW_ROLE_ADMIN, h_stop},
    {"GET", PREFIX "/connectors/{cid}/status", GW_ROLE_VIEWER, h_status},
    {"GET", PREFIX "/connectors/{cid}/browse", GW_ROLE_VIEWER, h_browse},
    {"POST", PREFIX "/connectors/{cid}/read", GW_ROLE_VIEWER, h_read},
    {"POST", PREFIX "/connectors/{cid}/write", GW_ROLE_OPERATOR, h_write},
    {"POST", PREFIX "/connectors/{cid}/call", GW_ROLE_OPERATOR, h_call},
    {"GET", PREFIX "/connectors/{cid}/node", GW_ROLE_VIEWER, h_node},
    {"GET", PREFIX "/connectors/{cid}/history", GW_ROLE_VIEWER, h_history},
    {"GET", PREFIX "/connectors/{cid}/events", GW_ROLE_VIEWER, h_events},
    {"POST", PREFIX "/connectors/{cid}/inbound/{path*}", 0, h_inbound},
    /* last: config resources of a kind, after every fixed path */
    {"GET", PREFIX "/connectors/{cid}/{res}", GW_ROLE_VIEWER, h_res_list},
    {"GET", PREFIX "/connectors/{cid}/{res}/{item}", GW_ROLE_VIEWER, h_res_item},
    {"PUT", PREFIX "/connectors/{cid}/{res}/{item}", GW_ROLE_ADMIN, h_res_item},
    {"DELETE", PREFIX "/connectors/{cid}/{res}/{item}", GW_ROLE_ADMIN, h_res_item},
    {NULL, NULL, 0, NULL},
};
