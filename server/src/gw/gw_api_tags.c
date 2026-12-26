/* /api/v1/tags */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "gw_scopes.h"
#include "gw_api.h"
#include "gw_core.h"
#include "gw_ua.h"
#include "gw_util.h"

static cJSON *tag_json(void *ctx, size_t i) { return gw_tag_to_json(gw_tags_at(ctx, i)); }

static void h_list(gw_gateway *gw, gw_req *req, char **p) {
    size_t n = gw_tags_count(gw->tags);
    const char **names = malloc((n ? n : 1) * sizeof *names);
    for (size_t i = 0; i < n; i++) names[i] = gw_tags_at(gw->tags, i)->name;
    gw_api_list(req, names, n, tag_json, gw->tags);
    free(names);
}

static void h_create(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    gw_tag *t = body && gw_api_check_body(body, "TagIn", &err) ? gw_create_tag(gw, body, &err) : NULL;
    if (!t) gw_http_respond_err(req, &err);
    else gw_http_respond_json(req, 201, gw_tag_to_json(t));
}

static cJSON *result_ok(const char *name, const gw_value *v) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "name", name);
    cJSON_AddTrueToObject(o, "ok");
    gw_value_add_json(o, v);
    return o;
}

static cJSON *result_err(const char *name, gw_err *err) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "name", name);
    cJSON_AddFalseToObject(o, "ok");
    cJSON_AddStringToObject(o, "code", err->code ? err->code : "error");
    cJSON_AddStringToObject(o, "error", err->message ? err->message : "");
    gw_err_clear(err);
    return o;
}

static void h_batch(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    if (!body || !gw_api_check_body(body, "BatchIn", &err)) {
        gw_http_respond_err(req, &err);
        return;
    }
    const cJSON *reads = cJSON_GetObjectItem(body, "reads"), *writes = cJSON_GetObjectItem(body, "writes");
    if (!gw_api_need(gw, req, cJSON_GetArraySize(writes) ? GW_ROLE_OPERATOR : GW_ROLE_VIEWER)) return;
    cJSON *out = cJSON_CreateObject();
    cJSON *results = cJSON_AddArrayToObject(out, "results");
    const cJSON *it;
    cJSON_ArrayForEach(it, reads) {
        gw_tag *t = gw_tags_get(gw->tags, it->valuestring, &err);
        cJSON_AddItemToArray(results, t ? result_ok(it->valuestring, &t->cur) : result_err(it->valuestring, &err));
    }
    cJSON_ArrayForEach(it, writes) {
        const char *name = gw_json_str(it, "name", "");
        gw_value rec;
        gw_tag *t = NULL;
        if (gw_scope_tag_ok(gw, gw_req_token(req), name, &err) && gw_api_record(it, gw_req_token(req), &rec, &err)) {
            t = gw_tags_write(gw->tags, name, &rec, &err);
            gw_value_clear(&rec);
        }
        cJSON_AddItemToArray(results, t ? result_ok(name, &t->cur) : result_err(name, &err));
    }
    gw_http_respond_json(req, 207, out);
}

static void h_get_value(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    gw_tag *t = gw_tags_get(gw->tags, p[0], &err);
    if (!t) {
        gw_http_respond_err(req, &err);
        return;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "name", p[0]);
    gw_value_add_json(o, &t->cur);
    gw_http_respond_json(req, 200, o);
}

static void h_put_value(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    gw_value rec;
    if (!body || !gw_api_check_body(body, "ValueIn", &err) || !gw_scope_tag_ok(gw, gw_req_token(req), p[0], &err) ||
        !gw_api_record(body, gw_req_token(req), &rec, &err)) {
        gw_http_respond_err(req, &err);
        return;
    }
    gw_tag *t = gw_tags_write(gw->tags, p[0], &rec, &err);
    gw_value_clear(&rec);
    if (!t) {
        gw_http_respond_err(req, &err);
        return;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "name", p[0]);
    gw_value_add_json(o, &t->cur);
    gw_http_respond_json(req, 200, o);
}

static bool ts_param(gw_req *req, const char *key, int64_t *out, gw_err *err) {
    const char *v = gw_req_query(req, key);
    *out = 0;
    if (v && !gw_ts_parse_str(v, out)) return gw_fail(err, "invalid_request", 422, "from/to must be RFC 3339");
    return true;
}

static void h_history(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    gw_tag *t = gw_tags_get(gw->tags, p[0], &err);
    int64_t start, end;
    int limit;
    cJSON *items = NULL;
    if (!t || !ts_param(req, "from", &start, &err) || !ts_param(req, "to", &end, &err) ||
        !gw_api_int_param(req, "limit", 1000, 1, 10000, &limit, &err) ||
        !gw_ua_history_read(gw->ua, t, start, end, limit, &items, &err)) {
        gw_http_respond_err(req, &err);
        return;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "name", p[0]);
    cJSON_AddItemToObject(o, "items", items);
    gw_http_respond_json(req, 200, o);
}

static void h_get(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    gw_tag *t = gw_tags_get(gw->tags, p[0], &err);
    if (!t) gw_http_respond_err(req, &err);
    else gw_http_respond_json(req, 200, gw_tag_to_json(t));
}

static void h_replace(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    gw_tag *t = body && gw_api_check_body(body, "TagUpdate", &err) ? gw_replace_tag(gw, p[0], body, &err) : NULL;
    if (!t) gw_http_respond_err(req, &err);
    else gw_http_respond_json(req, 200, gw_tag_to_json(t));
}

static void h_delete(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    if (!gw_delete_tag(gw, p[0], &err)) gw_http_respond_err(req, &err);
    else gw_http_respond_json(req, 204, NULL);
}

const gw_api_route gw_api_tag_routes[] = {
    {"GET", "/api/v1/tags", GW_ROLE_VIEWER, h_list},
    {"POST", "/api/v1/tags", GW_ROLE_ADMIN, h_create},
    {"POST", "/api/v1/tags/values", 0, h_batch},
    {"GET", "/api/v1/tags/{name*}/value", GW_ROLE_VIEWER, h_get_value},
    {"PUT", "/api/v1/tags/{name*}/value", GW_ROLE_OPERATOR, h_put_value},
    {"GET", "/api/v1/tags/{name*}/history", GW_ROLE_VIEWER, h_history},
    {"GET", "/api/v1/tags/{name*}", GW_ROLE_VIEWER, h_get},
    {"PUT", "/api/v1/tags/{name*}", GW_ROLE_ADMIN, h_replace},
    {"DELETE", "/api/v1/tags/{name*}", GW_ROLE_ADMIN, h_delete},
    {NULL, NULL, 0, NULL},
};
