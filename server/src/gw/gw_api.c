#define _GNU_SOURCE
#include "gw_api.h"
#include "gw_nodesets.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bus.h"
#include "gw_core.h"
#include "gw_schema.h"
#include "gw_ua.h"
#include "gw_util.h"
#include "gw_write_guard.h"

#define PREFIX "/api/v1"

/* ------------------------------------------------------------------ helpers */

int gw_api_role_of(gw_gateway *gw, const char *bearer, const char **name, gw_err *err) {
    *name = "anonymous";
    if (bearer) {
        char hex[65];
        gw_sha256_hex(bearer, hex);
        int role = GW_ROLE_NONE;
        for (int i = 0; i < gw->cfg.ntokens; i++)
            if (gw_consttime_eq(gw->cfg.tokens[i].sha256, hex)) {
                role = gw->cfg.tokens[i].role;
                *name = gw->cfg.tokens[i].name;
            }
        if (role) return role;
        gw_fail(err, "unauthorized", 401, "invalid token");
        return GW_ROLE_NONE;
    }
    if (gw->cfg.allow_anonymous) return GW_ROLE_ADMIN;
    gw_fail(err, "unauthorized", 401, "missing bearer token");
    return GW_ROLE_NONE;
}

static const char *bearer_of(gw_req *req) {
    const char *h = gw_req_header(req, "authorization");
    if (!h || strncasecmp(h, "bearer ", 7) != 0) return NULL;
    h += 7;
    while (*h == ' ') h++;
    return h;
}

bool gw_api_need(gw_gateway *gw, gw_req *req, int role) {
    gw_err err = {0};
    int have = gw_req_role(req);
    if (!have) {
        const char *name;
        have = gw_api_role_of(gw, bearer_of(req), &name, &err);
        if (!have) {
            gw_http_add_header(req, "www-authenticate", "Bearer");
            gw_http_respond_err(req, &err);
            return false;
        }
        gw_req_set_auth(req, have, name);
    }
    if (have < role) {
        gw_fail(&err, "forbidden", 403, "this needs the %s role", gw_role_name((gw_role)role));
        gw_http_respond_err(req, &err);
        return false;
    }
    return true;
}

static cJSON *g_openapi;
static const cJSON *openapi_doc(void) {
    if (!g_openapi) g_openapi = cJSON_Parse(gw_openapi_json());
    return g_openapi;
}

bool gw_api_check_body(const cJSON *body, const char *component, gw_err *err) {
    const cJSON *root = openapi_doc();
    const cJSON *schema;
    char ptr[160];
    snprintf(ptr, sizeof ptr, "/components/schemas/%s", component);
    schema = gw_json_pointer((cJSON *)root, ptr);
    if (!schema) return true;
    cJSON *errs = gw_schema_validate(root, schema, body, "");
    bool ok = cJSON_GetArraySize(errs) == 0;
    if (!ok) {
        gw_fail(err, "invalid_request", 422, "request does not match the API schema");
        err->errors = errs;
    } else {
        cJSON_Delete(errs);
    }
    return ok;
}

bool gw_api_int_param(gw_req *req, const char *key, int def, int min, int max, int *out, gw_err *err) {
    const char *v = gw_req_query(req, key);
    if (!v) {
        *out = def;
        return true;
    }
    char *end;
    long n = strtol(v, &end, 10);
    if (!*v || *end) {
        char *p = gw_printf("/%s", key);
        gw_fail_ptr(err, "invalid_request", 422, p, "must be an integer", "request does not match the API schema");
        free(p);
        return false;
    }
    if (n < min || n > max) {
        char *p = gw_printf("/%s", key), *m = gw_printf("%d..%d", min, max);
        gw_fail_ptr(err, "invalid_request", 422, p, m, "%s must be between %d and %d", key, min, max);
        free(p);
        free(m);
        return false;
    }
    *out = (int)n;
    return true;
}

void gw_api_list(gw_req *req, const char *const *names, size_t n, cJSON *(*to_json)(void *ctx, size_t i), void *ctx) {
    gw_err err = {0};
    int limit;
    const char *lim = gw_req_query(req, "limit");
    if (lim) {
        char *end;
        long l = strtol(lim, &end, 10);
        if (!*lim || *end) {
            gw_fail_ptr(&err, "invalid_request", 422, "/limit", "must be an integer", "request does not match the API schema");
            gw_http_respond_err(req, &err);
            return;
        }
        limit = (int)(l > 100000 ? 100000 : l < -1 ? -1 : l);
    } else {
        limit = 100;
    }
    size_t *page, npage;
    char *next;
    if (!gw_paginate(names, n, limit, gw_req_query(req, "cursor"), gw_req_query(req, "prefix"), &page, &npage, &next,
                     &err)) {
        gw_http_respond_err(req, &err);
        return;
    }
    cJSON *out = cJSON_CreateObject();
    cJSON *items = cJSON_AddArrayToObject(out, "items");
    for (size_t i = 0; i < npage; i++) cJSON_AddItemToArray(items, to_json(ctx, page[i]));
    if (next) cJSON_AddStringToObject(out, "next_cursor", next);
    else cJSON_AddNullToObject(out, "next_cursor");
    free(next);
    free(page);
    gw_http_respond_json(req, 200, out);
}

bool gw_api_record(const cJSON *body, const char *token, gw_value *out, gw_err *err) {
    gw_quality q = GW_Q_GOOD;
    const char *qs = gw_json_str(body, "quality", NULL);
    if (qs && !gw_quality_parse(qs, &q))
        return gw_fail_ptr(err, "invalid_request", 422, "/quality", "good, uncertain or bad", "unknown quality");
    int64_t ts = 0;
    const char *tss = gw_json_str(body, "source_ts", NULL);
    if (tss && *tss && !gw_ts_parse_str(tss, &ts))
        return gw_fail_ptr(err, "invalid_request", 422, "/source_ts", "not RFC 3339", "source_ts is not RFC 3339");
    gw_value_init(out, gw_json_dup(cJSON_GetObjectItem(body, "value")), q);
    if (out->value && cJSON_IsNull(out->value)) {
        cJSON_Delete(out->value);
        out->value = NULL;
    }
    out->source_ts = ts;
    out->origin = strdup("api");
    gw_value_set_by(out, "api", token);
    gw_value_stamp(out);
    return true;
}

/* ------------------------------------------------------------------ health */

static void h_healthz(gw_gateway *gw, gw_req *req, char **p) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "status", "ok");
    if (gw_writes_frozen(gw)) cJSON_AddTrueToObject(o, "writes_frozen");
    gw_http_respond_json(req, 200, o);
}

static void h_readyz(gw_gateway *gw, gw_req *req, char **p) {
    bool ready;
    cJSON *o = gw_readiness(gw, &ready);
    gw_http_respond_json(req, ready ? 200 : 503, o);
}

static void h_openapi(gw_gateway *gw, gw_req *req, char **p) {
    const char *s = gw_openapi_json();
    gw_http_respond(req, 200, "application/json", strdup(s), strlen(s));
}

static void h_docs(gw_gateway *gw, gw_req *req, char **p) {
    if (!gw->cfg.docs_ui) {
        gw_err err = {0};
        gw_fail(&err, "not_found", 404, "Not Found");
        gw_http_respond_err(req, &err);
        return;
    }
    const char *html =
        "<!DOCTYPE html><html><head><title>opcua-server API</title>"
        "<link rel=\"stylesheet\" href=\"https://cdn.jsdelivr.net/npm/swagger-ui-dist@5/swagger-ui.css\"></head>"
        "<body><div id=\"swagger-ui\"></div>"
        "<script src=\"https://cdn.jsdelivr.net/npm/swagger-ui-dist@5/swagger-ui-bundle.js\"></script>"
        "<script>SwaggerUIBundle({url:'" PREFIX "/openapi.json',dom_id:'#swagger-ui'});</script></body></html>";
    gw_http_respond(req, 200, "text/html; charset=utf-8", strdup(html), strlen(html));
}

/* ---------------------------------------------------------------- stream */

typedef struct {
    gw_gateway *gw;
    gw_stream *stream;
    gw_bus_sub *sub;
    gw_strv patterns; /* empty: all */
} sse_client;

static bool sse_filter(void *ctx, const char *type, const cJSON *data) {
    sse_client *c = ctx;
    if (strcmp(type, "tag") || !c->patterns.n) return true;
    const char *name = gw_json_str(data, "name", "");
    for (size_t i = 0; i < c->patterns.n; i++)
        if (gw_glob(c->patterns.v[i], name)) return true;
    return false;
}

static void sse_deliver(void *ctx, const char *type, const cJSON *data) {
    sse_client *c = ctx;
    char *s = gw_json_print(data);
    gw_stream_send(c->stream, type, s);
    free(s);
}

static void sse_closed(void *ctx) {
    sse_client *c = ctx;
    gw_bus_unsubscribe(c->gw->bus, c->sub);
    gw_stream_close(c->stream);
    gw_strv_free(&c->patterns);
    free(c);
}

static void h_stream(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    double hb = 15;
    const char *hbs = gw_req_query(req, "heartbeat_s");
    if (hbs) hb = atof(hbs);
    if (hb <= 0) hb = 15;
    sse_client *c = calloc(1, sizeof *c);
    c->gw = gw;
    const char *tags = gw_req_query(req, "tags");
    if (tags) {
        gw_strv parts = gw_split(tags, ',', true);
        for (size_t i = 0; i < parts.n; i++) {
            char *t = parts.v[i];
            while (*t == ' ') t++;
            size_t n = strlen(t);
            while (n && t[n - 1] == ' ') t[--n] = 0;
            if (*t) gw_strv_push(&c->patterns, t);
        }
        gw_strv_free(&parts);
    }
    (void)err;
    c->stream = gw_http_stream(req, (int)(hb + 0.5), 1000, sse_closed, c);
    c->sub = gw_bus_subscribe(gw->bus, sse_filter, sse_deliver, c);
}

/* ------------------------------------------------------------------ router */

static const gw_api_route BASE_ROUTES[] = {
    {"GET", "/healthz", 0, h_healthz},
    {"GET", "/readyz", 0, h_readyz},
    {"GET", PREFIX "/openapi.json", 0, h_openapi},
    {"GET", PREFIX "/docs", 0, h_docs},
    {"GET", PREFIX "/stream", GW_ROLE_VIEWER, h_stream},
    {NULL, NULL, 0, NULL},
};

#define NTABLES 9
static const gw_api_route *TABLES[NTABLES];

/* Match pattern against path; fills params (malloc'd) on success. */
static bool match(const char *pattern, const char *path, char **params, int *np) {
    gw_strv ps = gw_split(pattern, '/', true), xs = gw_split(path, '/', true);
    bool ok = true;
    *np = 0;
    size_t i = 0, j = 0;
    for (; ok && i < ps.n; i++) {
        const char *seg = ps.v[i];
        size_t sl = strlen(seg);
        if (seg[0] == '{' && sl > 2 && seg[sl - 2] == '*') {
            size_t tail = ps.n - i - 1;
            if (xs.n < j + tail + 1) {
                ok = false;
                break;
            }
            size_t end = xs.n - tail;
            gw_sb sb = {0};
            for (size_t k = j; k < end; k++) {
                if (k > j) gw_sb_addc(&sb, '/');
                gw_sb_add(&sb, xs.v[k]);
            }
            params[(*np)++] = gw_sb_take(&sb);
            j = end;
        } else if (seg[0] == '{') {
            if (j >= xs.n) ok = false;
            else params[(*np)++] = strdup(xs.v[j++]);
        } else {
            if (j >= xs.n || strcmp(seg, xs.v[j])) ok = false;
            else j++;
        }
    }
    if (ok && j != xs.n) ok = false;
    if (!ok)
        for (int k = 0; k < *np; k++) free(params[k]);
    gw_strv_free(&ps);
    gw_strv_free(&xs);
    return ok;
}

void gw_api_handle(gw_gateway *gw, gw_req *req) {
    TABLES[0] = BASE_ROUTES;
    TABLES[1] = gw_api_tag_routes;
    TABLES[2] = gw_api_connector_routes;
    TABLES[3] = gw_api_route_routes;
    TABLES[4] = gw_api_bridge_routes;
    TABLES[5] = gw_api_nodeset_routes;
    TABLES[6] = gw_api_binding_routes;
    TABLES[7] = gw_api_fleet_routes;
    TABLES[8] = gw_api_write_routes;
    const char *path = gw_req_path(req), *method = gw_req_method(req);
    bool path_matched = false;
    for (size_t t = 0; t < NTABLES; t++)
        for (const gw_api_route *r = TABLES[t]; r && r->method; r++) {
            char *params[8];
            int np;
            if (!match(r->pattern, path, params, &np)) continue;
            if (strcmp(r->method, method) && !(!strcmp(method, "HEAD") && !strcmp(r->method, "GET"))) {
                path_matched = true;
                for (int k = 0; k < np; k++) free(params[k]);
                continue;
            }
            if (!r->role || gw_api_need(gw, req, r->role)) r->fn(gw, req, params);
            for (int k = 0; k < np; k++) free(params[k]);
            return;
        }
    gw_err err = {0};
    if (path_matched) gw_fail(&err, "method_not_allowed", 405, "Method Not Allowed");
    else gw_fail(&err, "not_found", 404, "Not Found");
    gw_http_respond_err(req, &err);
}
