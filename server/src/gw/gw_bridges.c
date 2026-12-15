/* Bridges: the runtime shared by every bridge type, the manager and /api/v1/bridges.
 * See gw_bridge.h. Gateway thread only. */
#define _GNU_SOURCE
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_api.h"
#include "gw_bridge.h"
#include "gw_ua.h"
#include "gw_bus.h"
#include "gw_core.h"
#include "gw_schema.h"
#include "gw_tags.h"

#define MAX_WARNINGS 20
#define MAX_INFLIGHT (gw_limits.bridge_max_inflight)
#define WATCH_MS 200

static const gw_bridge_type *const TYPES[] = {&gw_bridge_ua_mqtt, &gw_bridge_mqtt_in, &gw_bridge_sp_in,
                                              &gw_bridge_ua_sp, &gw_bridge_ua_ws, &gw_bridge_ws_in, &gw_bridge_mb_in,
                                              &gw_bridge_s7_in, &gw_bridge_s7plus_in, &gw_bridge_ads_in,
                                              &gw_bridge_fins_in, &gw_bridge_cip_in, &gw_bridge_melsec_in, NULL};

struct gw_bridges {
    gw_bridge **v; /* sorted by id */
    size_t n;
    uint64_t next_uid;
};

static gw_bridges *mgr(gw_gateway *gw) {
    if (!gw->bridges) gw->bridges = calloc(1, sizeof(gw_bridges));
    return gw->bridges;
}

static const gw_bridge_type *type_of(const char *name) {
    for (size_t i = 0; TYPES[i]; i++)
        if (gw_str_eq(TYPES[i]->type, name)) return TYPES[i];
    return NULL;
}

static gw_bridge *find(gw_gateway *gw, const char *id) {
    gw_bridges *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++)
        if (!strcmp(m->v[i]->id, id)) return m->v[i];
    return NULL;
}

gw_bridge *gw_bridge_by_uid(gw_gateway *gw, uint64_t uid) {
    gw_bridges *m = gw->bridges;
    for (size_t i = 0; m && i < m->n; i++)
        if (m->v[i]->uid == uid) return m->v[i];
    return NULL;
}

static const char *STATE_NAMES[] = {"starting", "running", "degraded", "stopped", "failed"};

/* ------------------------------------------------------------ small helpers */

const char *gw_bridge_src_conn(const gw_bridge *b) { return gw_json_str(b->source, "connector", NULL); }
const char *gw_bridge_dst_conn(const gw_bridge *b) { return gw_json_str(b->target, "connector", NULL); }
double gw_bridge_opt_num(const gw_bridge *b, const char *key, double def) { return gw_json_num(b->options, key, def); }

bool gw_bridge_connector_active(gw_bridge *b, const char *id) {
    gw_conn *c = id ? gw_conn_find(b->gw, id) : NULL;
    return c && gw_conn_active(c);
}

bool gw_bridge_is_ws(gw_bridge *b, const char *conn_id) {
    gw_conn *c = conn_id ? gw_conn_find(b->gw, conn_id) : NULL;
    return c && gw_str_eq(gw_conn_kind_name(c), "websocket");
}

cJSON *gw_bridge_store(gw_bridge *b) {
    cJSON *all = b->gw->state->bridge_store;
    cJSON *s = cJSON_GetObjectItem(all, b->id);
    if (!cJSON_IsObject(s)) {
        cJSON_DeleteItemFromObject(all, b->id);
        s = cJSON_AddObjectToObject(all, b->id);
    }
    return s;
}

void gw_bridge_store_changed(gw_bridge *b) { gw_state_changed(b->gw->state); }

/* ------------------------------------------------------------ naming */

char *gw_sanitize_segment(gw_sanitize s, const char *seg) {
    char *out = strdup(seg);
    for (char *p = out; *p; p++) {
        unsigned char c = (unsigned char)*p;
        switch (s) {
        case GW_SAN_MQTT:
            if (c == '+' || c == '#') *p = '_';
            break;
        case GW_SAN_SPARKPLUG:
            if (c == '/' || c == '+' || c == '#') *p = '_';
            break;
        case GW_SAN_TAG:
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
                *p = '_';
            break;
        }
    }
    if (s == GW_SAN_TAG && !*out) {
        free(out);
        out = strdup("_");
    }
    return out;
}

gw_strv gw_bridge_expand(const char *tmpl, const cJSON *values, char **missing) {
    gw_sb sb = {0};
    *missing = NULL;
    for (const char *p = tmpl; *p;) {
        if (*p == '{') {
            const char *e = p + 1;
            while ((*e >= 'a' && *e <= 'z') || *e == '_') e++;
            if (*e == '}' && e > p + 1) {
                char *key = strndup(p + 1, (size_t)(e - p - 1));
                const cJSON *v = cJSON_GetObjectItem(values, key);
                if (!v) {
                    *missing = key;
                    gw_sb_free(&sb);
                    return (gw_strv){0};
                }
                if (cJSON_IsString(v)) gw_sb_add(&sb, v->valuestring);
                free(key);
                p = e + 1;
                continue;
            }
        }
        gw_sb_addc(&sb, *p++);
    }
    char *s = gw_sb_take(&sb);
    gw_strv out = gw_split(s, '/', true);
    free(s);
    return out;
}

char *gw_bridge_check_template(const char *tmpl, const char *const *allowed) {
    gw_sb bad = {0};
    for (const char *p = tmpl; *p; p++) {
        if (*p != '{') continue;
        const char *e = p + 1;
        while ((*e >= 'a' && *e <= 'z') || *e == '_') e++;
        if (*e != '}' || e == p + 1) continue;
        char *key = strndup(p + 1, (size_t)(e - p - 1));
        bool ok = false;
        for (size_t i = 0; allowed[i] && !ok; i++) ok = !strcmp(allowed[i], key);
        if (!ok) gw_sb_addf(&bad, "%s{%s}", bad.len ? ", " : "", key);
        free(key);
    }
    if (!bad.len) {
        gw_sb_free(&bad);
        return NULL;
    }
    gw_sb msg = {0};
    gw_sb_addf(&msg, "unknown placeholder(s) %s; available: ", bad.buf);
    for (size_t i = 0; allowed[i]; i++) gw_sb_addf(&msg, "%s{%s}", i ? ", " : "", allowed[i]);
    gw_sb_free(&bad);
    return gw_sb_take(&msg);
}

static void mapped_free(gw_mapped *m) {
    if (!m) return;
    free((char *)m->name);
    cJSON_Delete(m->display);
    free(m);
}

const gw_mapped *gw_bridge_mapped(gw_bridge *b, const char *source) { return gw_map_get(b->by_source, source); }

const gw_mapped *gw_bridge_assign(gw_bridge *b, const char *source, const gw_strv *segments) {
    gw_mapped *m = gw_map_get(b->by_source, source);
    if (m) return m;
    gw_sb base_sb = {0};
    cJSON *display = cJSON_CreateArray();
    for (size_t i = 0; i < segments->n; i++) {
        if (!*segments->v[i]) continue;
        char *c = gw_sanitize_segment(b->type->sanitize, segments->v[i]);
        if (base_sb.len) gw_sb_addc(&base_sb, '/');
        gw_sb_add(&base_sb, c);
        free(c);
        cJSON_AddItemToArray(display, cJSON_CreateString(segments->v[i]));
    }
    char *base = gw_sb_take(&base_sb);
    const char *prev = gw_json_str(b->remembered, source, NULL);
    size_t bl = strlen(base);
    char *name;
    if (prev && !gw_map_has(b->taken, prev) &&
        (!strcmp(prev, base) || (!strncmp(prev, base, bl) && prev[bl] == '_'))) {
        name = strdup(prev);
    } else {
        name = strdup(base);
        for (int n = 2;; n++) {
            const char *owner = gw_map_get(b->reserved, name);
            bool reserved = owner && strcmp(owner, source);
            if (!gw_map_has(b->taken, name) && !reserved) break;
            free(name);
            name = gw_printf("%s_%d", base, n);
        }
    }
    bool collision = strcmp(name, base) != 0;
    m = calloc(1, sizeof *m);
    m->name = name;
    m->display = display;
    gw_map_set(b->by_source, source, m);
    gw_map_set(b->taken, name, m);
    if (collision) {
        gw_bridge_warn(b, "name_collision", source, "'%s' maps to a name already in use; using '%s'", source, name);
        if (!gw_str_eq(prev, name)) {
            cJSON_DeleteItemFromObject(b->remembered, source);
            cJSON_AddStringToObject(b->remembered, source, name);
            gw_map_set(b->reserved, name, cJSON_GetObjectItem(b->remembered, source)->string);
            gw_bridge_store_changed(b);
        }
    }
    free(base);
    return m;
}

void gw_bridge_release(gw_bridge *b, const char *source) {
    gw_mapped *m = gw_map_del(b->by_source, source);
    if (m) {
        gw_map_del(b->taken, m->name);
        mapped_free(m);
    }
    const char *prev = gw_json_str(b->remembered, source, NULL);
    if (prev) {
        gw_map_del(b->reserved, prev);
        cJSON_DeleteItemFromObject(b->remembered, source);
        gw_bridge_store_changed(b);
    }
}

/* ------------------------------------------------------------ status */

static cJSON *status_json(gw_bridge *b) {
    cJSON *o = cJSON_CreateObject();
    char ts[32];
    cJSON_AddStringToObject(o, "id", b->id);
    cJSON_AddStringToObject(o, "state", STATE_NAMES[b->state]);
    cJSON_AddStringToObject(o, "since", gw_ts_format(b->since, ts));
    if (b->reason) cJSON_AddStringToObject(o, "reason", b->reason);
    else cJSON_AddNullToObject(o, "reason");
    cJSON_AddNumberToObject(o, "items", (double)gw_map_count(b->items));
    cJSON_AddNumberToObject(o, "items_skipped", (double)gw_map_count(b->skipped));
    cJSON_AddNumberToObject(o, "forwarded", (double)b->forwarded);
    cJSON_AddNumberToObject(o, "dropped", (double)b->dropped);
    cJSON_AddNumberToObject(o, "writes_forwarded", (double)b->writes_forwarded);
    cJSON_AddNumberToObject(o, "writes_rejected", (double)b->writes_rejected);
    cJSON_AddNumberToObject(o, "events_dropped", (double)b->events_dropped);
    if (b->last_rescan) cJSON_AddStringToObject(o, "last_rescan", gw_ts_format(b->last_rescan, ts));
    else cJSON_AddNullToObject(o, "last_rescan");
    cJSON_AddItemToObject(o, "warnings", cJSON_Duplicate(b->warnings, true));
    return o;
}

static cJSON *bridge_json(gw_bridge *b) {
    cJSON *o = cJSON_Duplicate(b->spec, true);
    cJSON_DeleteItemFromObject(o, "enabled");
    cJSON_AddBoolToObject(o, "enabled", b->enabled);
    cJSON_AddStringToObject(o, "origin", b->origin);
    cJSON *st = status_json(b);
    cJSON *it;
    cJSON_ArrayForEach(it, st) {
        cJSON_DeleteItemFromObject(o, it->string);
        cJSON_AddItemToObject(o, it->string, cJSON_Duplicate(it, true));
    }
    cJSON_Delete(st);
    return o;
}

static void set_state(gw_bridge *b, gw_bridge_state s, const char *reason) {
    bool changed = s != b->state || !gw_str_eq(reason, b->reason);
    b->state = s;
    free(b->reason);
    b->reason = reason ? strdup(reason) : NULL;
    if (!changed) return;
    b->since = gw_now_ms();
    GW_INFO("bridge %s -> %s%s%s%s", b->id, STATE_NAMES[s], reason ? " (" : "", reason ? reason : "", reason ? ")" : "");
    gw_bus_publish(b->gw->bus, "bridge", status_json(b));
}

void gw_bridge_warn(gw_bridge *b, const char *code, const char *item, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = NULL;
    if (vasprintf(&msg, fmt, ap) < 0) msg = NULL;
    va_end(ap);
    cJSON *w = cJSON_CreateObject();
    char ts[32];
    cJSON_AddStringToObject(w, "code", code);
    cJSON_AddStringToObject(w, "message", msg ? msg : "");
    cJSON_AddStringToObject(w, "ts", gw_ts_format(gw_now_ms(), ts));
    if (item) cJSON_AddStringToObject(w, "item", item);
    while (cJSON_GetArraySize(b->warnings) >= MAX_WARNINGS) cJSON_DeleteItemFromArray(b->warnings, 0);
    cJSON_AddItemToArray(b->warnings, w);
    GW_WARN("bridge %s: %s: %s", b->id, code, msg ? msg : "");
    free(msg);
    cJSON *ev = status_json(b);
    cJSON_AddItemToObject(ev, "warning", cJSON_Duplicate(w, true));
    gw_bus_publish(b->gw->bus, "bridge", ev);
}

static const char *last_warning_code(gw_bridge *b) {
    cJSON *w = cJSON_GetArrayItem(b->warnings, cJSON_GetArraySize(b->warnings) - 1);
    return gw_json_str(w, "code", NULL);
}

static char *down_connectors(gw_bridge *b) {
    gw_sb sb = {0};
    const char *ids[2] = {gw_bridge_src_conn(b), gw_bridge_dst_conn(b)};
    for (int i = 0; i < 2; i++) {
        if (!ids[i] || (i == 1 && gw_str_eq(ids[0], ids[1]))) continue;
        gw_conn *c = gw_conn_find(b->gw, ids[i]);
        if (c && !gw_conn_active(c)) gw_sb_addf(&sb, "%s%s", sb.len ? ", " : "", ids[i]);
    }
    if (!sb.len) {
        gw_sb_free(&sb);
        return NULL;
    }
    return gw_sb_take(&sb);
}

void gw_bridge_health(gw_bridge *b) {
    if (b->state == GW_BS_STOPPED || b->state == GW_BS_FAILED) return;
    char *down = down_connectors(b);
    const char *r = NULL;
    if (down) {
        char *why = gw_printf("connector %s not running", down);
        set_state(b, GW_BS_DEGRADED, why);
        free(why);
    } else if (gw_map_count(b->skipped)) {
        char *why = gw_printf("max_items reached (%zu skipped)", gw_map_count(b->skipped));
        set_state(b, GW_BS_DEGRADED, why);
        free(why);
    } else if (b->type->degraded_reason && (r = b->type->degraded_reason(b))) {
        set_state(b, GW_BS_DEGRADED, r);
    } else if (b->state != GW_BS_STARTING) {
        set_state(b, GW_BS_RUNNING, NULL);
    }
    free(down);
}

/* ------------------------------------------------------------ items */

gw_bitem *gw_bridge_item(gw_bridge *b, const char *key) { return gw_map_get(b->items, key); }

gw_bitem *gw_bridge_item_for_target(gw_bridge *b, const char *target) {
    const char *k;
    void *v;
    for (size_t it = 0; gw_map_next(b->items, &it, &k, &v);)
        if (gw_str_eq(((gw_bitem *)v)->target, target)) return v;
    return NULL;
}

static void item_free(gw_bridge *b, gw_bitem *it) {
    gw_loop_cancel(b->gw->loop, it->held_timer);
    if (b->type->item_free && it->data) b->type->item_free(it->data);
    free(it->key);
    free(it->target);
    cJSON_Delete(it->meta);
    cJSON_Delete(it->spec);
    cJSON_Delete(it->sent_value);
    if (it->has_last) gw_value_clear(&it->last);
    free(it);
}

static cJSON *item_json(gw_bitem *it) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "source", it->key);
    cJSON_AddStringToObject(o, "target", it->target ? it->target : "");
    cJSON_AddStringToObject(o, "state", it->missing_since ? "missing" : "active");
    cJSON_AddNumberToObject(o, "forwarded", (double)it->forwarded);
    cJSON_AddItemToObject(o, "last", it->has_last ? gw_value_to_json(&it->last) : cJSON_CreateNull());
    cJSON_AddItemToObject(o, "$meta", it->meta ? cJSON_Duplicate(it->meta, true) : cJSON_CreateObject());
    return o;
}

gw_bitem *gw_bridge_admit(gw_bridge *b, const char *key, const cJSON *spec) {
    gw_bitem *it = gw_map_get(b->items, key);
    if (it) return it;
    int max = (int)gw_bridge_opt_num(b, "max_items", 10000);
    if ((int)gw_map_count(b->items) >= max) {
        if (!gw_map_has(b->skipped, key)) {
            gw_map_set(b->skipped, key, b);
            if (gw_map_count(b->skipped) == 1)
                gw_bridge_warn(b, "max_items", key, "max_items (%d) reached; further items are skipped", max);
            gw_bridge_health(b);
        }
        return NULL;
    }
    it = calloc(1, sizeof *it);
    it->key = strdup(key);
    it->spec = b->type->no_item_spec ? NULL : cJSON_Duplicate(spec, true);
    gw_err err = {0};
    if (!b->type->add_item(b, it, spec, &err)) {
        if (err.message) gw_bridge_warn(b, "item_failed", key, "%s", err.message);
        gw_err_clear(&err);
        item_free(b, it);
        return NULL;
    }
    if (!it->meta) it->meta = cJSON_CreateObject();
    gw_map_set(b->items, key, it);
    if (gw_map_del(b->skipped, key)) gw_bridge_health(b);
    return it;
}

static void remove_one(gw_bridge *b, gw_bitem *it) {
    if (b->type->remove_item) b->type->remove_item(b, it);
    gw_map_del(b->items, it->key);
    gw_bridge_release(b, it->key);
    item_free(b, it);
}

void gw_bridge_remove_item(gw_bridge *b, gw_bitem *it) { remove_one(b, it); }

static void expire(gw_bridge *b) {
    if (!b->has_missing) return; /* nothing to look at: no scan of every item */
    int64_t grace = (int64_t)(gw_bridge_opt_num(b, "remove_grace_s", 60) * 1000);
    int64_t now = gw_mono_ms();
    gw_strv keys = gw_map_keys_sorted(b->items);
    bool removed = false, still = false;
    for (size_t i = 0; i < keys.n; i++) {
        gw_bitem *it = gw_map_get(b->items, keys.v[i]);
        if (it && it->missing_since && now - it->missing_since >= grace) {
            remove_one(b, it);
            removed = true;
        } else if (it && it->missing_since) {
            still = true;
        }
    }
    b->has_missing = still;
    gw_strv_free(&keys);
    if (removed && gw_map_count(b->skipped)) gw_bridge_request_resync(b); /* room for skipped items */
}

/* cur: the keys of the items in scope (only these can go missing); full: a whole scan */
static void reconcile(gw_bridge *b, const cJSON *found, const gw_strv *cur, bool full) {
    gw_strv keys = {0};
    const cJSON *f;
    cJSON_ArrayForEach(f, found) gw_strv_push(&keys, f->string);
    gw_map *fset = gw_map_new();
    for (size_t i = 0; i < keys.n; i++) gw_map_set(fset, keys.v[i], b);
    /* sorted, so collision suffixes go to the later names */
    gw_map *tmp = gw_map_new();
    for (size_t i = 0; i < keys.n; i++) gw_map_set(tmp, keys.v[i], b);
    gw_strv sorted = gw_map_keys_sorted(tmp);
    gw_map_free(tmp);
    for (size_t i = 0; i < sorted.n; i++) {
        const cJSON *spec = cJSON_GetObjectItem(found, sorted.v[i]);
        gw_bitem *it = gw_map_get(b->items, sorted.v[i]);
        if (!it) {
            gw_bridge_admit(b, sorted.v[i], spec);
            continue;
        }
        if (it->missing_since) {
            it->missing_since = 0;
            if (b->type->restored_item) b->type->restored_item(b, it, spec);
        }
        if (b->type->update_item) b->type->update_item(b, it, spec);
        if (!b->type->no_item_spec) {
            cJSON_Delete(it->spec);
            it->spec = cJSON_Duplicate(spec, true);
        }
    }
    for (size_t i = 0; i < cur->n; i++) {
        gw_bitem *it = gw_map_get(b->items, cur->v[i]);
        if (!it || gw_map_has(fset, cur->v[i])) continue;
        if (!it->missing_since) {
            it->missing_since = gw_mono_ms();
            b->has_missing = true;
            if (b->type->mark_missing) b->type->mark_missing(b, it);
            if (!b->scans) gw_bridge_request_resync(b); /* so the removal grace is timed */
        }
    }
    if (full) { /* a full scan: forget skipped items that are gone */
        gw_strv sk = gw_map_keys_sorted(b->skipped);
        for (size_t i = 0; i < sk.n; i++)
            if (!gw_map_has(fset, sk.v[i])) gw_map_del(b->skipped, sk.v[i]);
        gw_strv_free(&sk);
    }
    gw_strv_free(&sorted);
    gw_strv_free(&keys);
    gw_map_free(fset);
    expire(b);
}

void gw_bridge_reconcile(gw_bridge *b, const cJSON *found, bool (*in_scope)(void *ctx, gw_bitem *it), void *ctx) {
    gw_strv cur = {0};
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);)
        if (!in_scope || in_scope(ctx, v)) gw_strv_push(&cur, k);
    reconcile(b, found, &cur, !in_scope);
    gw_strv_free(&cur);
}

void gw_bridge_reconcile_keys(gw_bridge *b, const cJSON *found, const gw_strv *current) {
    reconcile(b, found, current, false);
}

/* ------------------------------------------------------------ main loop */

static void schedule_rescan(gw_bridge *b, int64_t delay_ms);

static void rescan_fire(void *arg) {
    gw_gateway *gw = ((void **)arg)[0];
    uint64_t uid = (uint64_t)(uintptr_t)((void **)arg)[1];
    gw_bridge *b = gw_bridge_by_uid(gw, uid);
    if (!b || !b->running || !b->set_up) return;
    b->rescan_timer = 0;
    if (b->scanning) {
        b->rescan_again = true;
        return;
    }
    b->scanning = true;
    if (b->scans && b->type->scan) b->type->scan(b);
    else {
        if (b->type->scan) b->type->scan(b);
        else gw_bridge_scan_done(b, NULL);
    }
}

void gw_bridge_scan_done(gw_bridge *b, const cJSON *found) {
    b->scanning = false;
    b->last_rescan = gw_now_ms();
    if (found) gw_bridge_reconcile(b, found, NULL, NULL);
    else expire(b);
    if (b->type->after_rescan) b->type->after_rescan(b);
    gw_bridge_health(b);
    if (b->rescan_again) {
        b->rescan_again = false;
        schedule_rescan(b, 0);
        return;
    }
    double interval = gw_bridge_opt_num(b, "rescan_interval_s", 300);
    double grace = gw_bridge_opt_num(b, "remove_grace_s", 60);
    double timeout = interval > 0 && b->scans ? interval : -1;
    bool missing = false;
    const char *k;
    void *v;
    for (size_t it = 0; gw_map_next(b->items, &it, &k, &v);)
        if (((gw_bitem *)v)->missing_since) missing = true;
    if (missing) {
        double t = grace / 4 > 0.05 ? grace / 4 : 0.05;
        double base = timeout >= 0 ? timeout : grace;
        timeout = base < t ? base : t;
    }
    if (timeout >= 0) schedule_rescan(b, (int64_t)(timeout * 1000));
}

static void schedule_rescan(gw_bridge *b, int64_t delay_ms) {
    gw_loop_cancel(b->gw->loop, b->rescan_timer);
    void **arg = malloc(2 * sizeof *arg);
    arg[0] = b->gw;
    arg[1] = (void *)(uintptr_t)b->uid;
    b->rescan_timer = gw_loop_timer(b->gw->loop, delay_ms, 0, rescan_fire, arg, free);
}

void gw_bridge_request_resync(gw_bridge *b) {
    if (!b->running || !b->set_up) return;
    if (b->scanning) {
        b->rescan_again = true;
        return;
    }
    schedule_rescan(b, 0);
}

static void debounce_fire(void *arg) {
    gw_gateway *gw = ((void **)arg)[0];
    gw_bridge *b = gw_bridge_by_uid(gw, (uint64_t)(uintptr_t)((void **)arg)[1]);
    if (!b) return;
    b->debounce_timer = 0;
    gw_bridge_request_resync(b);
}

void gw_bridge_resync_soon(gw_bridge *b, int delay_ms) {
    gw_loop_cancel(b->gw->loop, b->debounce_timer);
    void **arg = malloc(2 * sizeof *arg);
    arg[0] = b->gw;
    arg[1] = (void *)(uintptr_t)b->uid;
    b->debounce_timer = gw_loop_timer(b->gw->loop, delay_ms, 0, debounce_fire, arg, free);
}

static bool connectors_ok(gw_bridge *b) {
    char *down = down_connectors(b);
    free(down);
    return down == NULL;
}

static void watch_tick(void *arg) {
    gw_gateway *gw = ((void **)arg)[0];
    gw_bridge *b = gw_bridge_by_uid(gw, (uint64_t)(uintptr_t)((void **)arg)[1]);
    if (!b || !b->running) return;
    bool ok = connectors_ok(b);
    if (!b->set_up) {
        if (!ok) {
            char *down = down_connectors(b);
            char *why = gw_printf("waiting for connector %s", down);
            set_state(b, GW_BS_STARTING, why);
            free(why);
            free(down);
            return;
        }
        b->set_up = true;
        b->conn_ok = true;
        if (b->type->setup) b->type->setup(b);
        if (b->state == GW_BS_FAILED) return;
        set_state(b, GW_BS_RUNNING, NULL);
        schedule_rescan(b, 0);
        return;
    }
    if (ok != b->conn_ok) {
        b->conn_ok = ok;
        if (b->type->connectors_changed) b->type->connectors_changed(b, ok);
        if (ok) gw_bridge_request_resync(b);
    }
    gw_bridge_health(b);
}

static void bridge_start(gw_bridge *b) {
    if (b->running) return;
    b->running = true;
    b->set_up = false;
    set_state(b, GW_BS_STARTING, NULL);
    void **arg = malloc(2 * sizeof *arg);
    arg[0] = b->gw;
    arg[1] = (void *)(uintptr_t)b->uid;
    b->watch_timer = gw_loop_timer(b->gw->loop, 0, WATCH_MS, watch_tick, arg, free);
}

static void pending_writes_clear(gw_bridge *b);

static void bridge_stop(gw_bridge *b) {
    if (!b->running) {
        set_state(b, GW_BS_STOPPED, NULL);
        return;
    }
    b->running = false;
    gw_loop_cancel(b->gw->loop, b->watch_timer);
    gw_loop_cancel(b->gw->loop, b->rescan_timer);
    gw_loop_cancel(b->gw->loop, b->debounce_timer);
    b->watch_timer = b->rescan_timer = b->debounce_timer = 0;
    const char *k;
    void *v;
    for (size_t it = 0; gw_map_next(b->items, &it, &k, &v);) {
        gw_bitem *item = v;
        gw_loop_cancel(b->gw->loop, item->held_timer);
        item->held_timer = 0;
    }
    if (b->set_up && b->type->teardown) b->type->teardown(b);
    b->set_up = false;
    b->scanning = b->rescan_again = false;
    pending_writes_clear(b);
    gw_ua_remove_methods_of(b->gw->ua, b->origin_tag);
    set_state(b, GW_BS_STOPPED, NULL);
}

/* Stop and remove everything the bridge created (its tags, for bridges into OPC UA). */
static void bridge_destroy(gw_bridge *b) {
    bridge_stop(b);
    gw_strv keys = gw_map_keys_sorted(b->items);
    for (size_t i = 0; i < keys.n; i++) {
        gw_bitem *it = gw_map_get(b->items, keys.v[i]);
        if (b->type->remove_item) b->type->remove_item(b, it);
        gw_map_del(b->items, keys.v[i]);
        item_free(b, it);
    }
    gw_strv_free(&keys);
    if (b->type->owns_tags) {
        gw_strv names = {0};
        for (size_t i = 0; i < gw_tags_count(b->gw->tags); i++) {
            gw_tag *t = gw_tags_at(b->gw->tags, i);
            if (gw_str_eq(t->origin, b->origin_tag)) gw_strv_push(&names, t->name);
        }
        for (size_t i = 0; i < names.n; i++) gw_bridge_delete_tag(b, names.v[i]);
        gw_strv_free(&names);
    }
}

static void bridge_free(gw_bridge *b) {
    if (b->type->fini) b->type->fini(b);
    const char *k;
    void *v;
    for (size_t it = 0; gw_map_next(b->items, &it, &k, &v);) item_free(b, v);
    gw_map_free(b->items);
    gw_map_free(b->skipped);
    for (size_t it = 0; gw_map_next(b->by_source, &it, &k, &v);) mapped_free(v);
    gw_map_free(b->by_source);
    gw_map_free(b->taken);
    gw_map_free(b->reserved);
    gw_map_free(b->writes);
    cJSON_Delete(b->warnings);
    cJSON_Delete(b->spec);
    free(b->id);
    free(b->origin);
    free(b->origin_tag);
    free(b->reason);
    free(b);
}

/* ------------------------------------------------------------ pipeline */

static bool passes_deadband(gw_bridge *b, gw_bitem *it, const gw_value *rec) {
    const cJSON *db = cJSON_GetObjectItem(b->options, "deadband");
    if (!db || !it->has_sent || rec->quality != GW_Q_GOOD) return true;
    const cJSON *prev = it->sent_value, *val = rec->value;
    bool pn = cJSON_IsNumber(prev), vn = cJSON_IsNumber(val);
    if (!pn || !vn) return !gw_json_equal(prev, val);
    double diff = fabs(val->valuedouble - prev->valuedouble);
    const cJSON *abs_ = cJSON_GetObjectItem(db, "absolute");
    if (abs_) return diff >= abs_->valuedouble;
    return diff >= fabs(prev->valuedouble) * gw_json_num(db, "percent", 0) / 100;
}

static void send_value(gw_bridge *b, gw_bitem *it, const gw_value *rec) {
    it->has_sent = true;
    it->sent_t = gw_mono_ms();
    cJSON_Delete(it->sent_value);
    it->sent_value = rec->value ? cJSON_Duplicate(rec->value, true) : cJSON_CreateNull();
    if (b->inflight >= MAX_INFLIGHT) {
        b->dropped++;
        return;
    }
    uint64_t token = ++b->next_token;
    gw_err err = {0};
    b->inflight++;
    bool done = b->type->forward(b, it, rec, token, &err);
    if (done || err.code) {
        char *key = strdup(it->key);
        gw_bridge_forward_done(b->gw, b->uid, key, token, rec, !err.code, err.message);
        free(key);
    }
    gw_err_clear(&err);
}

void gw_bridge_forward_done(gw_gateway *gw, uint64_t uid, const char *key, uint64_t token, const gw_value *rec,
                            bool ok, const char *error) {
    gw_bridge *b = gw_bridge_by_uid(gw, uid);
    if (!b) return;
    if (b->inflight > 0) b->inflight--;
    if (!ok) {
        b->dropped++;
        if (!gw_str_eq(last_warning_code(b), "forward_failed"))
            gw_bridge_warn(b, "forward_failed", key, "%s", error ? error : "forward failed");
        return;
    }
    gw_bitem *it = gw_map_get(b->items, key);
    if (it && rec) {
        if (it->has_last) gw_value_clear(&it->last);
        gw_value_copy(&it->last, rec);
        it->has_last = true;
        it->forwarded++;
    }
    b->forwarded++;
}

typedef struct {
    gw_gateway *gw;
    uint64_t uid;
    char *key;
    gw_value rec;
} held_ctx;

static void held_cleanup(void *arg) {
    held_ctx *h = arg;
    gw_value_clear(&h->rec);
    free(h->key);
    free(h);
}

static void held_fire(void *arg) {
    held_ctx *h = arg;
    gw_bridge *b = gw_bridge_by_uid(h->gw, h->uid);
    gw_bitem *it = b && b->running ? gw_map_get(b->items, h->key) : NULL;
    if (!it) return;
    it->held_timer = 0;
    send_value(b, it, &h->rec);
}

void gw_bridge_feed(gw_bridge *b, gw_bitem *it, const gw_value *rec) {
    if (!b->running || !it) return;
    if (!passes_deadband(b, it, rec)) return;
    int64_t mi = (int64_t)gw_bridge_opt_num(b, "min_interval_ms", 0);
    int64_t now = gw_mono_ms();
    if (mi > 0 && it->has_sent && now - it->sent_t < mi) {
        if (it->held_timer) {
            gw_loop_cancel(b->gw->loop, it->held_timer);
            b->dropped++;
        }
        held_ctx *h = calloc(1, sizeof *h);
        h->gw = b->gw;
        h->uid = b->uid;
        h->key = strdup(it->key);
        gw_value_copy(&h->rec, rec);
        it->held_timer = gw_loop_timer(b->gw->loop, mi - (now - it->sent_t), 0, held_fire, h, held_cleanup);
        return;
    }
    send_value(b, it, rec);
}

/* ------------------------------------------------------------ connector operations */

typedef struct {
    gw_gateway *gw;
    uint64_t uid;
    gw_bridge_op_cb cb;
    void *ctx;
    void (*ctx_free)(void *);
} op_tramp;

static void op_done(gw_gateway *gw, gw_op *op) {
    op_tramp *t = op->ctx;
    gw_bridge *b = gw_bridge_by_uid(t->gw, t->uid);
    if (b && !b->running) b = NULL;
    if (t->cb) t->cb(b, t->ctx, op);
    if (t->ctx_free) t->ctx_free(t->ctx);
    free(t);
}

void gw_bridge_run(gw_bridge *b, const char *conn_id, gw_op *op, gw_bridge_op_cb cb, void *ctx, void (*ctx_free)(void *)) {
    op_tramp *t = calloc(1, sizeof *t);
    *t = (op_tramp){b->gw, b->uid, cb, ctx, ctx_free};
    op->done = op_done;
    op->ctx = t;
    op->gw = b->gw;
    gw_conn *c = conn_id ? gw_conn_find(b->gw, conn_id) : NULL;
    if (!c) {
        gw_conn_unavailable(&op->err, conn_id ? conn_id : "", "is not defined");
        op_done(b->gw, op);
        gw_op_free(op);
        return;
    }
    gw_conn_run(c, op);
}

typedef struct {
    char *key;
    uint64_t token;
    gw_value rec;
} fwd_ctx;

static void fwd_free(void *arg) {
    fwd_ctx *f = arg;
    free(f->key);
    gw_value_clear(&f->rec);
    free(f);
}

static void fwd_cb(gw_bridge *b, void *ctx, gw_op *op) {
    fwd_ctx *f = ctx;
    if (!b) return;
    gw_bridge_forward_done(b->gw, b->uid, f->key, f->token, &f->rec, !op->err.code, op->err.message);
}

void gw_bridge_forward_write(gw_bridge *b, gw_bitem *item, const char *conn_id, const char *address,
                             const gw_value *v, cJSON *options, uint64_t token) {
    fwd_ctx *f = calloc(1, sizeof *f);
    f->key = strdup(item->key);
    f->token = token;
    gw_value_copy(&f->rec, v);
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    op->address = strdup(address);
    gw_value_copy(&op->value, v);
    op->options = options;
    gw_bridge_run(b, conn_id, op, fwd_cb, f, fwd_free);
}

static void write_cb(gw_bridge *b, void *ctx, gw_op *op) {
    if (b && op->err.code && ctx)
        gw_bridge_warn(b, ctx, op->address, "%s: %s", op->address, op->err.message ? op->err.message : "failed");
}

void gw_bridge_write(gw_bridge *b, const char *conn_id, const char *address, const gw_value *v, cJSON *options,
                     const char *warn_code) {
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    op->address = strdup(address);
    gw_value_copy(&op->value, v);
    op->options = options;
    gw_bridge_run(b, conn_id, op, write_cb, (void *)warn_code, NULL);
}

uint64_t gw_bridge_subscribe(gw_bridge *b, const char *conn_id, const char *address, const cJSON *options,
                             gw_conn_sink sink, void *ctx) {
    gw_err err = {0};
    gw_conn *c = gw_conn_get(b->gw, conn_id, &err);
    uint64_t key = c ? gw_conn_subscribe(c, address, options, sink, ctx, &err) : 0;
    if (!key) gw_bridge_warn(b, "subscribe_failed", address, "%s", err.message ? err.message : "subscribe failed");
    gw_err_clear(&err);
    return key;
}

/* ------------------------------------------------------------ tags */

gw_tag *gw_bridge_ensure_tag(gw_bridge *b, const char *name, cJSON *spec, gw_err *err) {
    gw_tag *t = gw_tags_find(b->gw->tags, name);
    if (t) {
        cJSON_Delete(spec);
        if (!gw_str_eq(t->origin, b->origin_tag)) {
            gw_fail(err, "name_conflict", 409, "tag '%s' exists and is not owned by this bridge", name);
            return NULL;
        }
        return t;
    }
    cJSON_DeleteItemFromObject(spec, "name");
    cJSON_AddStringToObject(spec, "name", name);
    t = gw_tags_create(b->gw->tags, spec, b->origin_tag, err);
    cJSON_Delete(spec);
    return t;
}

void gw_bridge_write_tag(gw_bridge *b, const char *name, const gw_value *rec) {
    gw_value v;
    gw_value_copy(&v, rec);
    gw_value_set_origin(&v, b->origin_tag);
    if (!v.server_ts) gw_value_stamp(&v);
    gw_err err = {0};
    gw_tags_write(b->gw->tags, name, &v, &err);
    gw_err_clear(&err);
    gw_value_clear(&v);
}

void gw_bridge_mark_tag(gw_bridge *b, const char *name, gw_quality q, const char *detail) {
    gw_tag *t = gw_tags_find(b->gw->tags, name);
    if (!t) return;
    gw_value v;
    gw_value_init(&v, t->cur.value ? cJSON_Duplicate(t->cur.value, true) : NULL, q);
    int64_t src = t->cur.source_ts;
    gw_value_stamp(&v);
    if (src) v.source_ts = src;
    v.status_detail = detail ? strdup(detail) : NULL;
    gw_bridge_write_tag(b, name, &v);
    gw_value_clear(&v);
}

void gw_bridge_delete_tag(gw_bridge *b, const char *name) {
    gw_err err = {0};
    if (gw_tags_find(b->gw->tags, name)) gw_tags_delete(b->gw->tags, name, &err);
    gw_err_clear(&err);
}

/* ------------------------------------------------------------ write-back */

bool gw_bridge_write_allowed(gw_bridge *b, const char *key) {
    if (b->type->write_allowed) return b->type->write_allowed(b, key);
    const cJSON *wb = cJSON_GetObjectItem(b->options, "write_back");
    return gw_json_bool(wb, "enabled", false) && gw_glob_any(cJSON_GetObjectItem(wb, "allow"), key);
}

typedef struct {
    gw_gateway *gw;
    uint64_t uid, token;
    char *key, *tag;
    uint64_t timer;
} pending_write;

static void pw_free(pending_write *p) {
    free(p->key);
    free(p->tag);
    free(p);
}

static void restore(gw_bridge *b, gw_bitem *it, const char *tag) {
    if (!it || !it->has_last) return;
    gw_bridge_write_tag(b, tag, &it->last);
}

static char *token_key(uint64_t token) { return gw_printf("%llu", (unsigned long long)token); }

void gw_bridge_write_done(gw_bridge *b, uint64_t token, bool ok, const char *message) {
    char *tk = token_key(token);
    pending_write *p = gw_map_del(b->writes, tk);
    free(tk);
    if (!p) return; /* timed out meanwhile */
    gw_loop_cancel(b->gw->loop, p->timer);
    gw_bitem *it = gw_map_get(b->items, p->key);
    if (ok) {
        b->writes_forwarded++;
    } else {
        gw_bridge_warn(b, "write_failed", p->key, "write to '%s' failed: %s", p->tag, message ? message : "failed");
        restore(b, it, p->tag);
    }
    pw_free(p);
}

static void write_timeout(void *arg) {
    pending_write *q = arg;
    gw_bridge *b = gw_bridge_by_uid(q->gw, q->uid);
    if (!b) return;
    char *tk = token_key(q->token);
    pending_write *p = gw_map_del(b->writes, tk);
    free(tk);
    if (!p) return;
    double s = gw_json_num(cJSON_GetObjectItem(b->options, "write_back"), "timeout_ms", 5000) / 1000;
    gw_bridge_warn(b, "write_failed", p->key, "write to '%s' failed: not confirmed within %g s", p->tag, s);
    restore(b, gw_map_get(b->items, p->key), p->tag);
    pw_free(p);
}

static void pending_writes_clear(gw_bridge *b) {
    const char *k;
    void *v;
    gw_strv keys = {0};
    for (size_t it = 0; gw_map_next(b->writes, &it, &k, &v);) gw_strv_push(&keys, k);
    for (size_t i = 0; i < keys.n; i++) {
        pending_write *p = gw_map_del(b->writes, keys.v[i]);
        gw_loop_cancel(b->gw->loop, p->timer);
        pw_free(p);
    }
    gw_strv_free(&keys);
}

static void tag_written(gw_bridge *b, gw_tag *tag, const gw_value *rec) {
    if (gw_str_eq(rec->origin, b->origin_tag) || !b->set_up) return;
    gw_bitem *it = gw_bridge_item_for_target(b, tag->name);
    if (!it) return;
    if (!gw_bridge_write_allowed(b, it->key) || !b->type->deliver_write) {
        b->writes_rejected++;
        gw_bridge_warn(b, "write_rejected", it->key, "write to '%s' is not allowed by write_back", tag->name);
        restore(b, it, tag->name);
        return;
    }
    pending_write *p = calloc(1, sizeof *p);
    p->gw = b->gw;
    p->uid = b->uid;
    p->token = ++b->next_token;
    p->key = strdup(it->key);
    p->tag = strdup(tag->name);
    char *tk = token_key(p->token);
    gw_map_set(b->writes, tk, p);
    free(tk);
    int64_t timeout = (int64_t)gw_json_num(cJSON_GetObjectItem(b->options, "write_back"), "timeout_ms", 5000);
    p->timer = gw_loop_timer(b->gw->loop, timeout, 0, write_timeout, p, NULL);
    b->type->deliver_write(b, it, rec, p->token);
}

static gw_bridge *owner_of(gw_gateway *gw, const gw_tag *tag) {
    if (!gw_starts_with(tag->origin, "bridge:")) return NULL;
    return find(gw, tag->origin + 7);
}

static void on_tag_value(void *ctx, gw_tag *tag, const gw_value *rec) {
    gw_gateway *gw = ctx;
    gw_bridge *b = owner_of(gw, tag);
    if (b && b->enabled && b->running) tag_written(b, tag, rec);
}

/* Bridges reading this server (the "local" connector) rescan when tags come and go. */
static void local_changed(gw_gateway *gw, gw_tag *tag) {
    gw_bridges *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++) {
        gw_bridge *b = m->v[i];
        if (b->running && b->scans && gw_str_eq(gw_bridge_src_conn(b), GW_BUILTIN_LOCAL_ID) &&
            !gw_str_eq(tag->origin, b->origin_tag))
            gw_bridge_resync_soon(b, 500);
    }
}

static void on_tag_created(void *ctx, gw_tag *tag) { local_changed(ctx, tag); }
static void on_tag_deleted(void *ctx, gw_tag *tag) { local_changed(ctx, tag); }

/* ------------------------------------------------------------ validation */

static bool invalid(gw_err *err, const char *pointer, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static bool invalid(gw_err *err, const char *pointer, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *msg = NULL;
    if (vasprintf(&msg, fmt, ap) < 0) msg = NULL;
    va_end(ap);
    if (pointer && *pointer) gw_fail_ptr(err, "invalid_bridge", 422, pointer, msg, "%s", msg);
    else gw_fail(err, "invalid_bridge", 422, "%s", msg);
    free(msg);
    return false;
}

static bool in_list(const char *const *list, const char *v) {
    for (size_t i = 0; list[i]; i++)
        if (gw_str_eq(list[i], v)) return true;
    return false;
}

static char *join_list(const char *const *list) {
    gw_sb sb = {0};
    for (size_t i = 0; list[i]; i++) gw_sb_addf(&sb, "%s%s", i ? " or " : "", list[i]);
    return gw_sb_take(&sb);
}

static bool check_connector(gw_gateway *gw, const char *id, const char *const *kinds, const char *const *roles,
                            const char *pointer, gw_err *err) {
    gw_conn *c = id ? gw_conn_find(gw, id) : NULL;
    if (!c) return invalid(err, pointer, "unknown connector '%s'", id ? id : "");
    if (!in_list(kinds, gw_conn_kind_name(c))) {
        char *k = join_list(kinds);
        invalid(err, pointer, "connector '%s' is a '%s' connector; this bridge needs %s", id, gw_conn_kind_name(c), k);
        free(k);
        return false;
    }
    const char *role = gw_json_str(gw_conn_config(c), "role", "");
    if (roles[0] && !in_list(roles, role)) {
        char *r = join_list(roles);
        invalid(err, pointer, "connector '%s' has role '%s'; this bridge needs %s", id, role, r);
        free(r);
        return false;
    }
    return true;
}

static const cJSON *bridge_schema(void) {
    static cJSON *s;
    if (!s) s = cJSON_Parse("{\"$ref\": \"#/$defs/bridge\"}");
    return s;
}

static const gw_bridge_type *validate(gw_gateway *gw, const cJSON *spec, gw_err *err) {
    if (!cJSON_IsObject(spec)) {
        invalid(err, NULL, "a bridge is an object");
        return NULL;
    }
    cJSON *errors = gw_schema_validate(gw_main_schema(), bridge_schema(), spec, "");
    if (cJSON_GetArraySize(errors)) {
        gw_fail(err, "invalid_bridge", 422, "bridge does not match the schema");
        err->errors = errors;
        return NULL;
    }
    cJSON_Delete(errors);
    const gw_bridge_type *t = type_of(gw_json_str(spec, "type", ""));
    if (!t) {
        invalid(err, "/type", "unknown bridge type");
        return NULL;
    }
    const cJSON *src = cJSON_GetObjectItem(spec, "source"), *dst = cJSON_GetObjectItem(spec, "target");
    if (!check_connector(gw, gw_json_str(src, "connector", NULL), t->source_kinds, t->source_roles,
                         "/source/connector", err))
        return NULL;
    if (t->target_kinds[0] && !check_connector(gw, gw_json_str(dst, "connector", NULL), t->target_kinds,
                                               t->target_roles, "/target/connector", err))
        return NULL;
    if (t->placeholders) {
        const char *tmpl = gw_json_str(dst, "name_template", t->default_template);
        char *why = gw_bridge_check_template(tmpl, t->placeholders);
        if (why) {
            invalid(err, "/target/name_template", "%s", why);
            free(why);
            return NULL;
        }
    }
    if (t->validate && !t->validate(gw, spec, err)) return NULL;
    return t;
}

/* ------------------------------------------------------------ manager */

static void insert_sorted(gw_bridges *m, gw_bridge *b) {
    m->v = realloc(m->v, (m->n + 1) * sizeof *m->v);
    size_t i = m->n;
    while (i > 0 && strcmp(m->v[i - 1]->id, b->id) > 0) {
        m->v[i] = m->v[i - 1];
        i--;
    }
    m->v[i] = b;
    m->n++;
}

static void remove_from(gw_bridges *m, gw_bridge *b) {
    for (size_t i = 0; i < m->n; i++)
        if (m->v[i] == b) {
            memmove(&m->v[i], &m->v[i + 1], (m->n - i - 1) * sizeof *m->v);
            m->n--;
            return;
        }
}

static const cJSON *obj_or_empty(cJSON *spec, const char *key) {
    cJSON *o = cJSON_GetObjectItem(spec, key);
    if (!cJSON_IsObject(o)) {
        cJSON_DeleteItemFromObject(spec, key);
        o = cJSON_AddObjectToObject(spec, key);
    }
    return o;
}

static gw_bridge *build(gw_gateway *gw, const cJSON *spec_in, const char *origin, gw_err *err) {
    const gw_bridge_type *t = validate(gw, spec_in, err);
    if (!t) return NULL;
    gw_bridge *b = calloc(1, sizeof *b);
    b->gw = gw;
    b->uid = ++mgr(gw)->next_uid;
    b->type = t;
    b->spec = cJSON_Duplicate(spec_in, true);
    b->id = strdup(gw_json_str(b->spec, "id", ""));
    b->enabled = gw_json_bool(b->spec, "enabled", true);
    cJSON_DeleteItemFromObject(b->spec, "enabled");
    b->source = obj_or_empty(b->spec, "source");
    b->target = obj_or_empty(b->spec, "target");
    b->options = obj_or_empty(b->spec, "options");
    b->origin = strdup(origin);
    b->origin_tag = gw_printf("bridge:%s", b->id);
    b->state = GW_BS_STOPPED;
    b->since = gw_now_ms();
    b->items = gw_map_new();
    b->skipped = gw_map_new();
    b->by_source = gw_map_new();
    b->taken = gw_map_new();
    b->reserved = gw_map_new();
    b->writes = gw_map_new();
    b->warnings = cJSON_CreateArray();
    b->scans = t->scans;
    cJSON *store = gw_bridge_store(b);
    b->remembered = cJSON_GetObjectItem(store, "names");
    if (!cJSON_IsObject(b->remembered)) {
        cJSON_DeleteItemFromObject(store, "names");
        b->remembered = cJSON_AddObjectToObject(store, "names");
    }
    cJSON *r;
    cJSON_ArrayForEach(r, b->remembered) if (cJSON_IsString(r)) gw_map_set(b->reserved, r->valuestring, r->string);
    if (t->init) t->init(b);
    return b;
}

static gw_bridge *create(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err) {
    const char *id = gw_json_str(spec, "id", NULL);
    if (id && find(gw, id)) {
        char *what = gw_printf("bridge '%s'", id);
        gw_already_exists(err, what);
        free(what);
        return NULL;
    }
    gw_bridge *b = build(gw, spec, origin, err);
    if (!b) return NULL;
    insert_sorted(mgr(gw), b);
    if (b->enabled) bridge_start(b);
    return b;
}

static void drop_store(gw_bridge *b) {
    cJSON *all = b->gw->state->bridge_store;
    if (cJSON_GetObjectItem(all, b->id)) {
        cJSON_DeleteItemFromObject(all, b->id);
        gw_state_changed(b->gw->state);
    }
}

bool gw_bridges_load(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err) {
    return create(gw, spec, origin, err) != NULL;
}

void gw_bridges_init(gw_gateway *gw) {
    mgr(gw);
    gw_tag_listener l = {.ctx = gw, .created = on_tag_created, .deleted = on_tag_deleted, .value = on_tag_value};
    gw_tags_add_listener(gw->tags, &l);
}

void gw_bridges_shutdown(gw_gateway *gw) {
    gw_bridges *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++) bridge_stop(m->v[i]);
    for (size_t i = 0; i < m->n; i++) bridge_free(m->v[i]);
    free(m->v);
    free(m);
    gw->bridges = NULL;
}

void gw_bridges_snapshot(gw_gateway *gw, cJSON *doc) {
    cJSON *a = cJSON_AddArrayToObject(doc, "bridges");
    gw_bridges *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++) {
        gw_bridge *b = m->v[i];
        if (!gw_state_is_kept(gw->state, GW_K_BRIDGES, b->id, b->origin)) continue;
        cJSON *o = cJSON_Duplicate(b->spec, true);
        cJSON_AddBoolToObject(o, "enabled", b->enabled);
        cJSON_AddItemToArray(a, o);
    }
}

void gw_bridges_readiness(gw_gateway *gw, cJSON *failing) {
    gw_bridges *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++)
        if (m->v[i]->enabled && m->v[i]->state == GW_BS_FAILED) {
            char *s = gw_printf("bridge:%s", m->v[i]->id);
            cJSON_AddItemToArray(failing, cJSON_CreateString(s));
            free(s);
        }
}

bool gw_bridges_check_connector(gw_gateway *gw, const char *id, gw_err *err) {
    gw_bridges *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++) {
        gw_bridge *b = m->v[i];
        if (!gw_str_eq(gw_bridge_src_conn(b), id) && !gw_str_eq(gw_bridge_dst_conn(b), id)) continue;
        gw_err e = {0};
        if (!validate(gw, b->spec, &e)) {
            gw_fail(err, "in_use", 409, "bridge '%s' would no longer work: %s", b->id, e.message ? e.message : "invalid");
            gw_err_clear(&e);
            return false;
        }
    }
    return true;
}

cJSON *gw_bridges_using_connector(gw_gateway *gw, const char *id) {
    cJSON *a = cJSON_CreateArray();
    gw_bridges *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++)
        if (gw_str_eq(gw_bridge_src_conn(m->v[i]), id) || gw_str_eq(gw_bridge_dst_conn(m->v[i]), id))
            cJSON_AddItemToArray(a, cJSON_CreateString(m->v[i]->id));
    return a;
}

bool gw_bridges_delete(gw_gateway *gw, const char *id, bool force, gw_err *err) {
    gw_bridge *b = find(gw, id);
    if (!b) {
        char *what = gw_printf("bridge '%s'", id);
        gw_not_found(err, what);
        free(what);
        return false;
    }
    if (!force) {
        char *what = gw_printf("bridge '%s'", id);
        bool ok = gw_check_deletable(gw, GW_K_BRIDGES, b->origin, what, err);
        free(what);
        if (!ok) return false;
    }
    bridge_destroy(b);
    remove_from(mgr(gw), b);
    drop_store(b);
    char *bid = strdup(b->id), *origin = strdup(b->origin);
    bridge_free(b);
    gw_state_deleted(gw->state, GW_K_BRIDGES, bid, origin);
    free(bid);
    free(origin);
    return true;
}

/* ------------------------------------------------------------ managed */

bool gw_bridges_check(gw_gateway *gw, const cJSON *spec, gw_err *err) {
    (void)gw;
    if (!cJSON_IsObject(spec)) return invalid(err, NULL, "a bridge is an object"), false;
    cJSON *errors = gw_schema_validate(gw_main_schema(), bridge_schema(), spec, "");
    if (cJSON_GetArraySize(errors)) {
        gw_fail(err, "invalid_bridge", 422, "bridge does not match the schema");
        err->errors = errors;
        return false;
    }
    cJSON_Delete(errors);
    const gw_bridge_type *t = type_of(gw_json_str(spec, "type", ""));
    if (!t) return invalid(err, "/type", "unknown bridge type"), false;
    if (t->placeholders) {
        char *why = gw_bridge_check_template(gw_json_str(cJSON_GetObjectItem(spec, "target"), "name_template",
                                                         t->default_template),
                                             t->placeholders);
        if (why) {
            invalid(err, "/target/name_template", "%s", why);
            free(why);
            return false;
        }
    }
    return true;
}

static void discard(gw_bridge *b) {
    bridge_destroy(b);
    remove_from(mgr(b->gw), b);
    drop_store(b);
    bridge_free(b);
}

bool gw_bridges_put(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err) {
    gw_bridge *old = find(gw, gw_json_str(spec, "id", ""));
    if (old && !gw_str_eq(old->origin, origin)) {
        char *what = gw_printf("bridge '%s'", old->id);
        gw_already_exists(err, what);
        free(what);
        return false;
    }
    if (old && cJSON_Compare(old->spec, spec, true)) return true;
    if (!validate(gw, spec, err)) return false;
    if (old) discard(old);
    return create(gw, spec, origin, err) != NULL;
}

void gw_bridges_relocate(gw_gateway *gw, const char *type, const char *template_part, const char *key) {
    gw_bridges *m = mgr(gw);
    gw_strv rebuild = {0};
    for (size_t i = 0; i < m->n; i++) {
        gw_bridge *b = m->v[i];
        const char *tmpl = gw_json_str(b->target, "name_template", b->type->default_template);
        if (!gw_str_eq(b->type->type, type) || (template_part && !(tmpl && strstr(tmpl, template_part)))) continue;
        if (b->type->relocate) {
            if (b->running) b->type->relocate(b, key);
        } else {
            gw_strv_push(&rebuild, b->id);
        }
    }
    for (size_t i = 0; i < rebuild.n; i++) {
        gw_bridge *b = find(gw, rebuild.v[i]);
        if (!b) continue;
        cJSON *spec = cJSON_Duplicate(b->spec, true);
        char *origin = strdup(b->origin);
        discard(b);
        gw_err err = {0};
        if (!create(gw, spec, origin, &err)) GW_ERROR("cannot rebuild bridge '%s': %s", rebuild.v[i], err.message);
        gw_err_clear(&err);
        cJSON_Delete(spec);
        free(origin);
    }
    gw_strv_free(&rebuild);
}

void gw_bridges_visit(gw_gateway *gw, const char *type, gw_bridge_visit_fn fn, void *ctx) {
    gw_bridges *m = mgr(gw);
    for (size_t i = 0; m && i < m->n; i++) {
        gw_bridge *b = m->v[i];
        if (gw_str_eq(b->type->type, type))
            fn(ctx, b->id, b->target, gw_json_str(b->target, "name_template", b->type->default_template));
    }
}

/* ------------------------------------------------------------ API */

static cJSON *bridge_json_at(void *ctx, size_t i) { return bridge_json(mgr(ctx)->v[i]); }

static gw_bridge *get_or_404(gw_gateway *gw, gw_req *req, const char *id) {
    gw_bridge *b = find(gw, id);
    if (!b) {
        gw_err err = {0};
        char *what = gw_printf("bridge '%s'", id);
        gw_not_found(&err, what);
        free(what);
        gw_http_respond_err(req, &err);
    }
    return b;
}

static void h_list(gw_gateway *gw, gw_req *req, char **p) {
    gw_bridges *m = mgr(gw);
    const char **ids = malloc((m->n ? m->n : 1) * sizeof *ids);
    for (size_t i = 0; i < m->n; i++) ids[i] = m->v[i]->id;
    gw_api_list(req, ids, m->n, bridge_json_at, gw);
    free(ids);
}

static void h_create(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    gw_bridge *b = body ? create(gw, body, "api", &err) : NULL;
    if (!b) {
        gw_http_respond_err(req, &err);
        return;
    }
    gw_state_changed(gw->state);
    gw_http_respond_json(req, 201, bridge_json(b));
}

static void h_get(gw_gateway *gw, gw_req *req, char **p) {
    gw_bridge *b = get_or_404(gw, req, p[0]);
    if (b) gw_http_respond_json(req, 200, bridge_json(b));
}

static void h_replace(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    if (!body) {
        gw_http_respond_err(req, &err);
        return;
    }
    gw_bridge *old = get_or_404(gw, req, p[0]);
    if (!old) return;
    {
        char *what = gw_printf("bridge '%s'", old->id);
        bool ok = gw_check_editable(old->origin, what, &err);
        free(what);
        if (!ok) {
            gw_http_respond_err(req, &err);
            return;
        }
    }
    cJSON *spec = cJSON_Duplicate(body, true);
    if (cJSON_IsObject(spec)) {
        cJSON_DeleteItemFromObject(spec, "id");
        cJSON_AddStringToObject(spec, "id", old->id);
    }
    if (!gw_str_eq(gw_json_str(spec, "type", NULL), old->type->type)) {
        invalid(&err, "/type", "the type of a bridge cannot change");
        cJSON_Delete(spec);
        gw_http_respond_err(req, &err);
        return;
    }
    if (!validate(gw, spec, &err)) {
        cJSON_Delete(spec);
        gw_http_respond_err(req, &err);
        return;
    }
    /* the new definition may select and name items differently: start from scratch */
    char *origin = strdup(old->origin);
    bridge_destroy(old);
    remove_from(mgr(gw), old);
    drop_store(old);
    bridge_free(old);
    gw_bridge *b = create(gw, spec, origin, &err);
    cJSON_Delete(spec);
    if (!b) {
        free(origin);
        gw_http_respond_err(req, &err);
        return;
    }
    if (gw_str_eq(origin, "config")) gw_state_edited(gw->state, GW_K_BRIDGES, b->id, origin);
    else gw_state_changed(gw->state);
    free(origin);
    gw_http_respond_json(req, 200, bridge_json(b));
}

static void h_delete(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    if (!gw_bridges_delete(gw, p[0], false, &err)) gw_http_respond_err(req, &err);
    else gw_http_respond(req, 204, NULL, NULL, 0);
}

static void h_resync(gw_gateway *gw, gw_req *req, char **p) {
    gw_bridge *b = get_or_404(gw, req, p[0]);
    if (!b) return;
    if (!b->enabled) {
        gw_err err = {0};
        gw_fail(&err, "bridge_disabled", 409, "bridge '%s' is disabled", b->id);
        gw_http_respond_err(req, &err);
        return;
    }
    gw_bridge_request_resync(b);
    gw_http_respond_json(req, 202, status_json(b));
}

typedef struct {
    gw_bridge *b;
    gw_strv keys;
} items_ctx;

static cJSON *item_json_at(void *ctx, size_t i) {
    items_ctx *c = ctx;
    return item_json(gw_map_get(c->b->items, c->keys.v[i]));
}

static void h_items(gw_gateway *gw, gw_req *req, char **p) {
    gw_bridge *b = get_or_404(gw, req, p[0]);
    if (!b) return;
    items_ctx c = {b, gw_map_keys_sorted(b->items)};
    gw_api_list(req, (const char *const *)c.keys.v, c.keys.n, item_json_at, &c);
    gw_strv_free(&c.keys);
}

const gw_api_route gw_api_bridge_routes[] = {
    {"GET", "/api/v1/bridges", GW_ROLE_VIEWER, h_list},
    {"POST", "/api/v1/bridges", GW_ROLE_ADMIN, h_create},
    {"GET", "/api/v1/bridges/{bid}", GW_ROLE_VIEWER, h_get},
    {"PUT", "/api/v1/bridges/{bid}", GW_ROLE_ADMIN, h_replace},
    {"DELETE", "/api/v1/bridges/{bid}", GW_ROLE_ADMIN, h_delete},
    {"POST", "/api/v1/bridges/{bid}/resync", GW_ROLE_OPERATOR, h_resync},
    {"GET", "/api/v1/bridges/{bid}/items", GW_ROLE_VIEWER, h_items},
    {NULL, NULL, 0, NULL},
};
