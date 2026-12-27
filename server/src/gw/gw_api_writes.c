/* /api/v1/writes: the write freeze and the writes that wait for a second person; /api/v1/audit/writes: who wrote what to which device. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "gw_api.h"
#include "gw_write_guard.h"
#include "gw_write_holds.h"

#define PREFIX "/api/v1"

static void h_status(gw_gateway *gw, gw_req *req, char **p) {
    (void)p;
    gw_http_respond_json(req, 200, gw_writes_status(gw));
}

static void set_frozen(gw_gateway *gw, gw_req *req, bool frozen) {
    gw_err err = {0};
    size_t len = 0;
    gw_req_body(req, &len);
    cJSON *body = len || frozen ? gw_req_json(req, &err) : NULL;
    if ((!body && err.code) || (body && !gw_api_check_body(body, frozen ? "FreezeIn" : "UnfreezeIn", &err))) {
        gw_http_respond_err(req, &err);
        return;
    }
    char *by = gw_printf("api:%s", gw_req_token(req));
    gw_writes_set_frozen(gw, frozen, by, gw_json_str(body, "reason", NULL));
    free(by);
    gw_http_respond_json(req, 200, gw_writes_status(gw));
}

static void h_freeze(gw_gateway *gw, gw_req *req, char **p) {
    (void)p;
    set_frozen(gw, req, true);
}

static void h_unfreeze(gw_gateway *gw, gw_req *req, char **p) {
    (void)p;
    set_frozen(gw, req, false);
}

static bool time_param(gw_req *req, const char *key, int64_t *out, gw_err *err) {
    const char *v = gw_req_query(req, key);
    if (!v || gw_ts_parse_str(v, out)) return true;
    return gw_fail(err, "invalid_request", 422, "%s must be RFC 3339", key);
}

static void h_audit(gw_gateway *gw, gw_req *req, char **p) {
    (void)p;
    gw_err err = {0};
    gw_audit_query q = {
        .connector = gw_req_query(req, "connector"),
        .address = gw_req_query(req, "address"),
        .origin = gw_req_query(req, "origin"),
        .result = gw_req_query(req, "result"),
    };
    const char *cursor = gw_req_query(req, "cursor");
    bool ok = gw_api_int_param(req, "limit", 100, 1, 1000, &q.limit, &err) && time_param(req, "from", &q.from, &err) &&
              time_param(req, "to", &q.to, &err);
    if (ok && cursor) {
        char *end = NULL;
        q.before = *cursor >= '0' && *cursor <= '9' ? strtoull(cursor, &end, 10) : 0;
        if (!q.before || *end) ok = gw_fail(&err, "invalid_request", 422, "invalid cursor");
    }
    if (!ok) gw_http_respond_err(req, &err);
    else gw_http_respond_json(req, 200, gw_writes_audit(gw, &q));
}

static void h_holds(gw_gateway *gw, gw_req *req, char **p) {
    (void)p;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddItemToObject(o, "items", gw_wholds_list(gw));
    gw_http_respond_json(req, 200, o);
}

static void respond_ok(gw_req *req) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddTrueToObject(o, "ok");
    gw_http_respond_json(req, 200, o);
}

static void confirmed_done(gw_gateway *gw, gw_op *op) {
    (void)gw;
    if (op->err.code) gw_http_respond_err(op->ctx, &op->err);
    else respond_ok(op->ctx);
}

static void h_confirm(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    if (!gw_wholds_confirm(gw, p[0], gw_req_token(req), confirmed_done, req, &err)) gw_http_respond_err(req, &err);
}

static void h_reject(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    size_t len = 0;
    gw_req_body(req, &len);
    cJSON *body = len ? gw_req_json(req, &err) : NULL;
    if (err.code || (body && !gw_api_check_body(body, "HoldRejectIn", &err)) ||
        !gw_wholds_reject(gw, p[0], gw_req_token(req), gw_json_str(body, "reason", NULL), &err))
        gw_http_respond_err(req, &err);
    else respond_ok(req);
}

const gw_api_route gw_api_write_routes[] = {
    {"GET", PREFIX "/writes", GW_ROLE_VIEWER, h_status},
    {"POST", PREFIX "/writes/freeze", GW_ROLE_ADMIN, h_freeze},
    {"POST", PREFIX "/writes/unfreeze", GW_ROLE_ADMIN, h_unfreeze},
    {"GET", PREFIX "/writes/holds", GW_ROLE_OPERATOR, h_holds},
    {"POST", PREFIX "/writes/holds/{hold_id}/confirm", GW_ROLE_OPERATOR, h_confirm},
    {"POST", PREFIX "/writes/holds/{hold_id}/reject", GW_ROLE_OPERATOR, h_reject},
    {"GET", PREFIX "/audit/writes", GW_ROLE_ADMIN, h_audit},
    {NULL, NULL, 0, NULL},
};
