#define _GNU_SOURCE
#include "gw.h"

#include <stdlib.h>
#include <string.h>

#include "gw_api.h"
#include "gw_bus.h"
#include "gw_cmd_auth.h"
#include "gw_core.h"
#include "gw_device_tags.h"
#include "gw_edge.h"
#include "gw_fleet.h"
#include "gw_http.h"
#include "gw_nodesets.h"
#include "gw_state.h"
#include "gw_ua.h"
#include "gw_util.h"
#include "gw_write_guard.h"

/* ------------------------------------------------------------------ events */

static void publish_tag(void *ctx, gw_tag *tag, const gw_value *rec) {
    gw_gateway *gw = ctx;
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "name", tag->name);
    gw_value_add_json(d, rec);
    gw_bus_publish(gw->bus, "tag", d);
}

/* --------------------------------------------------------------- lifecycle */

gw_gateway *gw_create(UA_Server *server, cJSON *doc, const char *path, gw_err *err) {
    gw_gateway *gw = calloc(1, sizeof *gw);
    if (!gw_config_parse(doc, path, &gw->cfg, err)) {
        cJSON_Delete(doc);
        free(gw);
        return NULL;
    }
    gw->doc = doc;
    gw_limits = gw->cfg.limits;
    gw->server = server;
    gw->ns = UA_Server_addNamespace(server, GW_HUB_NS_URI);
    gw->loop = gw_loop_new();
    gw->tags = gw_tags_new();
    gw->bus = gw_bus_new();
    gw_tag_listener l = {.ctx = gw, .value = publish_tag};
    gw_tags_add_listener(gw->tags, &l);
    gw->device_tags = gw_device_tags_new(gw); /* before the nodes exist */
    gw->ua = gw_ua_new(gw);
    gw->state = gw_state_new(gw);
    gw->cmd_auth = gw_cmd_auth_new();
    gw->nodesets = gw_nodesets_new(gw);
    gw->bindings = gw_bindings_new(gw);
    return gw;
}

typedef struct {
    gw_gateway *gw;
    gw_err *err;
    bool ok;
} start_ctx;

static void load_all(gw_gateway *gw) {
    gw_conns_init(gw);
    gw_routes_init(gw);
    gw_bridges_init(gw);
    const cJSON *items[GW_K__COUNT] = {gw->cfg.connectors, gw->cfg.tags, gw->cfg.routes, gw->cfg.bridges};
    /* tags first; routes and bridges need connectors */
    const gw_kind order[] = {GW_K_TAGS, GW_K_CONNECTORS, GW_K_ROUTES, GW_K_BRIDGES};
    for (size_t i = 0; i < 4; i++) {
        gw_kind k = order[i];
        cJSON *pairs = gw_state_merge(gw->state, k, items[k]);
        const cJSON *p;
        cJSON_ArrayForEach(p, pairs) {
            const cJSON *spec = cJSON_GetArrayItem(p, 0);
            const char *origin = cJSON_GetArrayItem(p, 1)->valuestring;
            gw_err err = {0};
            bool ok;
            switch (k) {
            case GW_K_TAGS: ok = gw_tags_create(gw->tags, spec, origin, &err) != NULL; break;
            case GW_K_CONNECTORS: ok = gw_conns_load(gw, spec, origin, &err); break;
            case GW_K_ROUTES: ok = gw_routes_load(gw, spec, origin, &err); break;
            default: ok = gw_bridges_load(gw, spec, origin, &err); break;
            }
            if (!ok) {
                char *errs = err.errors ? gw_json_print(err.errors) : strdup("");
                GW_ERROR("cannot load %.*s '%s' (%s): %s %s", (int)strlen(gw_kind_name(k)) - 1, gw_kind_name(k),
                         gw_json_str(spec, gw_kind_key(k), "?"), origin, err.message ? err.message : "", errs);
                free(errs);
            }
            gw_err_clear(&err);
        }
        cJSON_Delete(pairs);
    }
}

static void start_on_loop(void *arg) {
    start_ctx *s = arg;
    gw_gateway *gw = s->gw;
    gw_ua_start(gw->ua);
    load_all(gw);
    gw_nodesets_start(gw);
    s->ok = gw_fleet_start(gw, s->err) && gw_edge_start(gw, s->err);
    gw_writes_warn_open(gw);
}

bool gw_start(gw_gateway *gw, gw_err *err) {
    if (!gw->cfg.ntokens && !gw->cfg.allow_anonymous)
        return gw_fail_ptr(err, "invalid_config", 422, "/hub/auth", "no tokens configured",
                           "the API needs hub.auth.tokens (or hub.auth.allow_anonymous: true)");
    if (gw->cfg.allow_anonymous) GW_WARN("hub.auth.allow_anonymous is true: the API accepts requests without a token");
    if (!gw_writes_init(gw, err)) return false;
    gw->started_ms = gw_now_ms();
    if (!gw_loop_start(gw->loop)) return gw_fail(err, "internal", 500, "cannot start the gateway thread");
    start_ctx s = {.gw = gw, .err = err};
    gw_loop_call(gw->loop, start_on_loop, &s);
    gw->http = gw_http_start(gw, gw->cfg.host, gw->cfg.port, gw_api_handle, gw_api_ws_route, err);
    if (!gw->http) return false;
    GW_INFO("API listening on http://%s:%d/api/v1", gw->cfg.host, gw->cfg.port);
    return s.ok;
}

static void stop_on_loop(void *arg) {
    gw_gateway *gw = arg;
    gw_state_flush(gw->state);
    gw_edge_shutdown(gw);
    gw_fleet_shutdown(gw);
    gw_bridges_shutdown(gw);
    gw_routes_shutdown(gw);
    gw_conns_shutdown(gw);
    gw_ua_stop(gw->ua);
}

void gw_stop(gw_gateway *gw) {
    if (!gw) return;
    gw_http_stop(gw->http);
    gw->http = NULL;
    gw_loop_call(gw->loop, stop_on_loop, gw);
    gw->stopping = true;
    gw_loop_stop(gw->loop);
}

void gw_free(gw_gateway *gw) {
    if (!gw) return;
    gw_edge_free(gw);
    gw_fleet_free(gw);
    gw_cmd_auth_free(gw->cmd_auth);
    gw_bindings_free(gw->bindings);
    gw_nodesets_free(gw->nodesets);
    gw_writes_free(gw);
    gw_state_free(gw->state);
    gw_ua_free(gw->ua);
    gw_tags_free(gw->tags);
    gw_bus_free(gw->bus);
    gw_device_tags_free(gw->device_tags);
    gw_loop_free(gw->loop);
    gw_config_clear(&gw->cfg);
    cJSON_Delete(gw->doc);
    free(gw->local_url);
    free(gw->local_user);
    free(gw->local_password);
    free(gw->local_policy);
    free(gw->local_mode);
    free(gw->local_cert);
    free(gw->local_key);
    free(gw);
}

/* -------------------------------------------------------------- operations */

bool gw_check_deletable(gw_gateway *gw, gw_kind kind, const char *origin, const char *what, gw_err *err) {
    if (gw_str_eq(origin, "builtin")) return gw_fail(err, "builtin", 409, "%s is built in and cannot be deleted", what);
    if (gw_str_eq(origin, "config") && !gw->cfg.persist)
        return gw_fail(err, "declared_in_config", 409,
                       "%s is declared in the config file; remove it there (or enable hub.persist)", what);
    if (kind != GW_K_TAGS && (gw_starts_with(origin, "bridge:") || gw_starts_with(origin, "route:")))
        return gw_fail(err, "managed", 409, "%s is managed by %s", what, origin);
    return gw_check_editable(origin, what, err);
}

bool gw_check_editable(const char *origin, const char *what, gw_err *err) {
    if (gw_str_eq(origin, GW_ORIGIN_EDGE))
        return gw_fail(err, "managed", 409, "%s is managed by the edge config from the central registry", what);
    return true;
}

gw_tag *gw_create_tag(gw_gateway *gw, const cJSON *spec, gw_err *err) {
    gw_tag *t = gw_tags_create(gw->tags, spec, "api", err);
    if (t) gw_state_changed(gw->state);
    return t;
}

static bool tag_editable(gw_tag *t, gw_err *err) {
    if (gw_starts_with(t->origin, "bridge:"))
        return gw_fail(err, "managed_by_bridge", 409, "tag '%s' is managed by %s", t->name, t->origin);
    return true;
}

gw_tag *gw_replace_tag(gw_gateway *gw, const char *name, const cJSON *spec, gw_err *err) {
    gw_tag *t = gw_tags_get(gw->tags, name, err);
    if (!t || !tag_editable(t, err)) return NULL;
    t = gw_tags_replace(gw->tags, name, spec, err);
    if (t) gw_state_edited(gw->state, GW_K_TAGS, name, t->origin);
    return t;
}

bool gw_delete_tag(gw_gateway *gw, const char *name, gw_err *err) {
    gw_tag *t = gw_tags_get(gw->tags, name, err);
    if (!t || !tag_editable(t, err)) return false;
    char *what = gw_printf("tag '%s'", name);
    bool ok = gw_check_deletable(gw, GW_K_TAGS, t->origin, what, err);
    free(what);
    if (!ok) return false;
    char *origin = strdup(t->origin), *nm = strdup(name);
    ok = gw_tags_delete(gw->tags, name, err);
    if (ok) gw_state_deleted(gw->state, GW_K_TAGS, nm, origin);
    free(origin);
    free(nm);
    return ok;
}

cJSON *gw_readiness(gw_gateway *gw, bool *ready) {
    cJSON *failing = cJSON_CreateArray();
    gw_conns_readiness(gw, failing);
    gw_bridges_readiness(gw, failing);
    *ready = cJSON_GetArraySize(failing) == 0;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ready", *ready);
    cJSON_AddItemToObject(o, "failing", failing);
    return o;
}

cJSON *gw_snapshot(gw_gateway *gw) {
    cJSON *doc = cJSON_CreateObject();
    cJSON_AddNumberToObject(doc, "version", 1);
    gw_conns_snapshot(gw, doc);
    cJSON *tags = cJSON_AddArrayToObject(doc, "tags");
    for (size_t i = 0; i < gw_tags_count(gw->tags); i++) {
        gw_tag *t = gw_tags_at(gw->tags, i);
        if (gw_state_is_kept(gw->state, GW_K_TAGS, t->name, t->origin)) cJSON_AddItemToArray(tags, gw_tag_spec(t));
    }
    gw_routes_snapshot(gw, doc);
    gw_bridges_snapshot(gw, doc);
    gw_nodesets_snapshot(gw, doc);
    gw_bindings_snapshot(gw, doc);
    cJSON *deleted = cJSON_AddObjectToObject(doc, "deleted");
    for (int k = 0; k < GW_K__COUNT; k++) {
        gw_strv *v = &gw->state->deleted[k];
        cJSON *a = cJSON_AddArrayToObject(deleted, gw_kind_name((gw_kind)k));
        /* sorted */
        for (size_t i = 0; i < v->n; i++) {
            cJSON *s = cJSON_CreateString(v->v[i]);
            cJSON *it = a->child;
            int pos = 0;
            while (it && strcmp(it->valuestring, v->v[i]) < 0) {
                it = it->next;
                pos++;
            }
            cJSON_InsertItemInArray(a, pos, s);
        }
    }
    cJSON *extra = cJSON_AddObjectToObject(doc, "extra");
    gw_writes_snapshot(gw, extra);
    cJSON *cs = cJSON_AddObjectToObject(extra, "connector_state");
    const cJSON *it;
    cJSON_ArrayForEach(it, gw->state->connector_store) if (cJSON_GetArraySize(it) > 0)
        cJSON_AddItemToObject(cs, it->string, cJSON_Duplicate(it, true));
    cJSON *bs = cJSON_AddObjectToObject(extra, "bridge_state");
    cJSON_ArrayForEach(it, gw->state->bridge_store) {
        bool any = false;
        const cJSON *x;
        cJSON_ArrayForEach(x, it) any = any || cJSON_GetArraySize(x) > 0;
        if (any) cJSON_AddItemToObject(bs, it->string, cJSON_Duplicate(it, true));
    }
    return doc;
}
