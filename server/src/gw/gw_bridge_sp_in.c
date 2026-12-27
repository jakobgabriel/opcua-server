/* sparkplug-to-opcua: Sparkplug B edge nodes as an OPC UA node tree
 * (spec bridges/sparkplug-to-opcua).
 *
 * The bridge listens to the host session of a sparkplug connector (role host
 * or both) through an "events" subscription. Items come from BIRTH
 * certificates only; every metric becomes a bridge-owned tag named by
 * target.name_template. Each edge node and device also gets read-only _Online
 * and _LastBirth tags and a Rebirth() method that sends an NCMD
 * Node Control/Rebirth.
 *
 * The source name of a metric (for include/exclude and write_back.allow) is
 * <group>/<node>[/<device>]/<metric>. Historical metrics go to the OPC UA
 * history of their tag (historizing.enabled). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bridges.h"
#include "gw_fleet.h"
#include "gw_sp_codec.h"
#include "gw_ua.h"
#include "gw_uaconv.h"

static const char *const PLACEHOLDERS[] = {"root", "group", "node", "device", "metric", "uns", NULL};
#define DEFAULT_TEMPLATE "{root}/{group}/{node}/{device}/{metric}"
#define REBIRTH "Node Control/Rebirth"

typedef struct spi spi;

typedef struct {
    spi *t;
    char *group, *node, *device; /* device NULL: node level */
    char *online_tag, *birth_tag;
} sp_status;

struct spi {
    gw_bridge *b;
    uint64_t sub;
    gw_map *status;  /* scope key -> sp_status* */
    gw_map *confirm; /* item key -> gw_strv* of write tokens waiting for the value (write_back.confirm) */
    gw_map *by_scope; /* scope key (g/n or g/n/d) -> gw_map set of item keys */
    gw_map *by_node;  /* g/n -> gw_map set of item keys of the node and its devices */
    uint64_t *replays; /* births-only subscriptions of relocated nodes, dropped by replay_timer */
    size_t nreplays;
    uint64_t replay_timer;
};

typedef struct {
    char *group, *node, *device;
    char *metric;
} sitem;

static char *scope_key(const char *g, const char *n, const char *d) {
    return d ? gw_printf("%s/%s/%s", g, n, d) : gw_printf("%s/%s", g, n);
}

/* ---- the items of a scope, so BIRTH and DEATH need not look at every item of the bridge */

static void index_set(gw_map *idx, const char *scope, const char *key, bool add) {
    gw_map *set = gw_map_get(idx, scope);
    if (add) {
        if (!set) gw_map_set(idx, scope, set = gw_map_new());
        gw_map_set(set, key, idx);
    } else if (set) {
        gw_map_del(set, key);
        if (!gw_map_count(set)) gw_map_free(gw_map_del(idx, scope));
    }
}

static void index_item(spi *t, const char *g, const char *n, const char *d, const char *key, bool add) {
    char *sk = scope_key(g, n, d), *nk = scope_key(g, n, NULL);
    index_set(t->by_scope, sk, key, add);
    index_set(t->by_node, nk, key, add);
    free(sk);
    free(nk);
}

/* the item keys of a scope (node_wide: the node with its devices) */
static gw_strv scope_items(spi *t, const char *g, const char *n, const char *d, bool node_wide) {
    char *sk = scope_key(g, n, node_wide ? NULL : d);
    gw_map *set = gw_map_get(node_wide ? t->by_node : t->by_scope, sk);
    free(sk);
    gw_strv out = {0};
    const char *k;
    void *v;
    for (size_t i = 0; set && gw_map_next(set, &i, &k, &v);) gw_strv_push(&out, k);
    return out;
}

static void index_free(gw_map *idx) {
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(idx, &i, &k, &v);) gw_map_free(v);
    gw_map_free(idx);
}

static const char *str_or_null(const cJSON *o, const char *k) {
    const cJSON *v = cJSON_GetObjectItem(o, k);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static bool is_control(const char *name) {
    return gw_starts_with(name, "Node Control/") || gw_starts_with(name, "Device Control/");
}

static gw_strv segments(gw_bridge *b, const char *g, const char *n, const char *d, const char *metric) {
    const char *tmpl = gw_json_str(b->target, "name_template", DEFAULT_TEMPLATE);
    char *own = NULL;
    if (!metric) { /* the folder of a node or device: the template up to {metric} */
        const char *m = strstr(tmpl, "{metric}");
        if (m) tmpl = own = strndup(tmpl, (size_t)(m - tmpl));
    }
    cJSON *vals = cJSON_CreateObject();
    cJSON_AddStringToObject(vals, "root", gw_json_str(b->target, "root", "Sparkplug"));
    cJSON_AddStringToObject(vals, "group", g);
    cJSON_AddStringToObject(vals, "node", n);
    if (d) cJSON_AddStringToObject(vals, "device", d);
    else cJSON_AddNullToObject(vals, "device");
    if (metric) cJSON_AddStringToObject(vals, "metric", metric);
    else cJSON_AddNullToObject(vals, "metric");
    /* {uns}: the edge's UNS path from the registry; edges it does not know go below target.unregistered */
    const char *uns = gw_fleet_uns_path(b->gw, g, n);
    char *fallback = uns ? NULL : gw_printf("%s/%s/%s", gw_json_str(b->target, "unregistered", "Unregistered"), g, n);
    cJSON_AddStringToObject(vals, "uns", uns ? uns : fallback);
    free(fallback);
    char *missing = NULL;
    gw_strv segs = gw_bridge_expand(tmpl, vals, &missing);
    free(missing);
    cJSON_Delete(vals);
    free(own);
    return segs;
}

static bool write_allowed(gw_bridge *b, const char *key) {
    if (gw_json_bool(b->options, "include_control", false) && gw_ends_with(key, "/" REBIRTH)) return true;
    const cJSON *wb = cJSON_GetObjectItem(b->options, "write_back");
    return gw_json_bool(wb, "enabled", false) && gw_glob_any(cJSON_GetObjectItem(wb, "allow"), key);
}

/* ------------------------------------------------------------ validation */

static bool validate(gw_gateway *gw, const cJSON *spec, gw_err *err) {
    (void)gw;
    const char *tmpl = gw_json_str(cJSON_GetObjectItem(spec, "target"), "name_template", DEFAULT_TEMPLATE);
    char *bad = gw_bridge_check_template(tmpl, PLACEHOLDERS);
    if (bad) {
        gw_fail_ptr(err, "invalid_bridge", 422, "/target/name_template", bad, "unknown placeholders %s", bad);
        free(bad);
        return false;
    }
    if (!strstr(tmpl, "{metric}"))
        return gw_fail_ptr(err, "invalid_bridge", 422, "/target/name_template", "needs {metric}",
                           "name_template needs {metric}");
    return true;
}

/* ------------------------------------------------------------ tags */

static cJSON *tag_spec(gw_bridge *b, const char *key, const cJSON *metric) {
    const cJSON *props = cJSON_GetObjectItem(metric, "properties");
    const char *unit_prop = gw_json_str(b->options, "eng_unit_property", "engUnit");
    cJSON *spec = cJSON_CreateObject();
    cJSON_AddStringToObject(spec, "datatype", gw_json_str(metric, "datatype", "json"));
    bool ro = cJSON_IsTrue(cJSON_GetObjectItem(props, "readOnly"));
    cJSON_AddStringToObject(spec, "access", write_allowed(b, key) && !ro ? "readwrite" : "read");
    const char *desc = str_or_null(props, "description"), *unit = str_or_null(props, unit_prop);
    if (desc) cJSON_AddStringToObject(spec, "description", desc);
    if (unit) cJSON_AddStringToObject(spec, "unit", unit);
    const cJSON *lo = cJSON_GetObjectItem(props, "engLow"), *hi = cJSON_GetObjectItem(props, "engHigh");
    if (cJSON_IsNumber(lo) && cJSON_IsNumber(hi)) {
        cJSON *eu = cJSON_AddObjectToObject(spec, "eu_range");
        cJSON_AddNumberToObject(eu, "low", lo->valuedouble);
        cJSON_AddNumberToObject(eu, "high", hi->valuedouble);
    }
    return spec;
}

static cJSON *meta_of(gw_bridge *b, const cJSON *metric, const cJSON *spec) {
    cJSON *meta = cJSON_Duplicate(spec, true);
    cJSON_AddStringToObject(meta, "sparkplug_type", gw_json_str(metric, "sparkplug_type", "Unknown"));
    cJSON_AddItemToObject(meta, "alias", cJSON_Duplicate(cJSON_GetObjectItem(metric, "alias"), true));
    const char *unit_prop = gw_json_str(b->options, "eng_unit_property", "engUnit");
    static const char *const MAPPED[] = {"engLow", "engHigh", "description", "readOnly", "Quality", NULL};
    cJSON *others = cJSON_CreateObject();
    const cJSON *p;
    cJSON_ArrayForEach(p, cJSON_GetObjectItem(metric, "properties")) {
        bool mapped = !strcmp(p->string, unit_prop);
        for (size_t i = 0; MAPPED[i] && !mapped; i++) mapped = !strcmp(p->string, MAPPED[i]);
        if (!mapped) cJSON_AddItemToObject(others, p->string, cJSON_Duplicate(p, true));
    }
    if (cJSON_GetArraySize(others)) cJSON_AddItemToObject(meta, "properties", others);
    else cJSON_Delete(others);
    return meta;
}

static bool spec_differs(const gw_tag *t, const cJSON *spec) {
    if (!gw_str_eq(t->datatype, gw_json_str(spec, "datatype", ""))) return true;
    if (t->writable != gw_str_eq(gw_json_str(spec, "access", "readwrite"), "readwrite")) return true;
    if (!gw_str_eq(t->unit, str_or_null(spec, "unit")) || !gw_str_eq(t->description, str_or_null(spec, "description")))
        return true;
    const cJSON *eu = cJSON_GetObjectItem(spec, "eu_range");
    return !eu != !t->has_eu || (eu && (gw_json_num(eu, "low", 0) != t->eu_low || gw_json_num(eu, "high", 0) != t->eu_high));
}

static void replace_tag(gw_bridge *b, gw_tag *t, cJSON *spec /* taken */) {
    if (t->display_path && !cJSON_GetObjectItem(spec, "display_path"))
        cJSON_AddItemToObject(spec, "display_path", cJSON_Duplicate(t->display_path, true));
    gw_err e = {0};
    if (!gw_tags_replace(b->gw->tags, t->name, spec, &e))
        gw_bridge_warn(b, "tag_failed", t->name, "%s", e.message ? e.message : "cannot replace the tag");
    gw_err_clear(&e);
    cJSON_Delete(spec);
}

static bool add_item(gw_bridge *b, gw_bitem *it, const cJSON *found, gw_err *err) {
    const cJSON *metric = cJSON_GetObjectItem(found, "metric");
    sitem *si = calloc(1, sizeof *si);
    si->group = strdup(gw_json_str(found, "group", ""));
    si->node = strdup(gw_json_str(found, "node", ""));
    si->device = str_or_null(found, "device") ? strdup(str_or_null(found, "device")) : NULL;
    si->metric = strdup(gw_json_str(metric, "name", ""));
    it->data = si;
    gw_strv segs = segments(b, si->group, si->node, si->device, si->metric);
    const gw_mapped *m = gw_bridge_assign(b, it->key, &segs);
    gw_strv_free(&segs);
    cJSON *spec = tag_spec(b, it->key, metric);
    size_t slashes = 0;
    for (const char *p = m->name; *p; p++) slashes += *p == '/';
    if ((size_t)cJSON_GetArraySize(m->display) == slashes + 1)
        cJSON_AddItemToObject(spec, "display_path", cJSON_Duplicate(m->display, true));
    gw_tag *tag = gw_bridge_ensure_tag(b, m->name, cJSON_Duplicate(spec, true), err);
    if (!tag) {
        cJSON_Delete(spec);
        return false;
    }
    if (spec_differs(tag, spec)) replace_tag(b, tag, cJSON_Duplicate(spec, true));
    it->target = strdup(m->name);
    it->meta = meta_of(b, metric, spec);
    cJSON_Delete(spec);
    index_item(b->st, si->group, si->node, si->device, it->key, true);
    return true;
}

/* A re-BIRTH: carry over a changed datatype or properties. */
static void update_item(gw_bridge *b, gw_bitem *it, const cJSON *found) {
    const cJSON *metric = cJSON_GetObjectItem(found, "metric");
    cJSON *spec = tag_spec(b, it->key, metric);
    gw_tag *t = gw_tags_find(b->gw->tags, it->target);
    if (t && spec_differs(t, spec)) replace_tag(b, t, cJSON_Duplicate(spec, true));
    cJSON_Delete(it->meta);
    it->meta = meta_of(b, metric, spec);
    cJSON_Delete(spec);
}

static void mark_missing(gw_bridge *b, gw_bitem *it) { gw_bridge_mark_tag(b, it->target, GW_Q_BAD, "BadNodeIdUnknown"); }

static void remove_item(gw_bridge *b, gw_bitem *it) {
    const sitem *si = it->data;
    if (si) index_item(b->st, si->group, si->node, si->device, it->key, false);
    gw_bridge_delete_tag(b, it->target);
}

static void item_free(void *data) {
    sitem *si = data;
    free(si->group);
    free(si->node);
    free(si->device);
    free(si->metric);
    free(si);
}

/* ------------------------------------------------------------ status nodes and Rebirth() */

typedef struct {
    gw_call *call;
} rb_ctx;

static void rebirth_done(gw_bridge *b, void *ctx, gw_op *op) {
    gw_call *call = ctx;
    if (!b) return;
    UA_StatusCode st = UA_STATUSCODE_GOOD;
    if (op->err.code) st = op->err.status == 503 || gw_str_eq(op->err.code, GW_E_IO) ? UA_STATUSCODE_BADNOTCONNECTED
                                                                                  : UA_STATUSCODE_BADCOMMUNICATIONERROR;
    gw_call_done(b->gw->ua, call, st, NULL);
}

static void on_rebirth(void *ctx, gw_call *call, const cJSON *inputs) {
    (void)inputs;
    sp_status *ss = ctx;
    gw_bridge *b = ss->t->b;
    if (!b->running || !b->conn_ok) {
        gw_call_done(b->gw->ua, call, UA_STATUSCODE_BADNOTCONNECTED, NULL);
        return;
    }
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    op->address = gw_printf("%s/%s:%s", ss->group, ss->node, REBIRTH);
    gw_value_init(&op->value, cJSON_CreateTrue(), GW_Q_GOOD);
    gw_bridge_run(b, gw_bridge_src_conn(b), op, rebirth_done, call, NULL);
}

static void status_free(void *arg) {
    sp_status *ss = arg;
    free(ss->group);
    free(ss->node);
    free(ss->device);
    free(ss->online_tag);
    free(ss->birth_tag);
    free(ss);
}

static sp_status *ensure_status(spi *t, const char *g, const char *n, const char *d) {
    gw_bridge *b = t->b;
    char *sk = scope_key(g, n, d);
    sp_status *ss = gw_map_get(t->status, sk);
    if (ss) {
        free(sk);
        return ss;
    }
    ss = calloc(1, sizeof *ss);
    ss->t = t;
    ss->group = strdup(g);
    ss->node = strdup(n);
    ss->device = d ? strdup(d) : NULL;
    static const char *const LEAF[] = {"_Online", "_LastBirth"}, *const DT[] = {"bool", "datetime"};
    bool own_folder = d && !strstr(gw_json_str(b->target, "name_template", DEFAULT_TEMPLATE), "{device}");
    for (int i = 0; i < 2; i++) {
        gw_strv segs = segments(b, g, n, d, NULL);
        if (own_folder) gw_strv_push(&segs, d); /* not the node's folder: a folder of its own */
        gw_strv_push(&segs, LEAF[i]);
        char *src = gw_printf("%s/#%s", sk, LEAF[i]);
        const gw_mapped *m = gw_bridge_assign(b, src, &segs);
        free(src);
        gw_strv_free(&segs);
        cJSON *spec = cJSON_CreateObject();
        cJSON_AddStringToObject(spec, "datatype", DT[i]);
        cJSON_AddStringToObject(spec, "access", "read");
        char *desc = gw_printf("Sparkplug %s %s", d ? "device" : "edge node",
                               i == 0 ? "online state" : "time of the last BIRTH");
        cJSON_AddStringToObject(spec, "description", desc);
        free(desc);
        size_t slashes = 0;
        for (const char *p = m->name; *p; p++) slashes += *p == '/';
        if ((size_t)cJSON_GetArraySize(m->display) == slashes + 1)
            cJSON_AddItemToObject(spec, "display_path", cJSON_Duplicate(m->display, true));
        gw_err e = {0};
        if (!gw_bridge_ensure_tag(b, m->name, spec, &e))
            gw_bridge_warn(b, "tag_failed", m->name, "%s", e.message ? e.message : "cannot create the tag");
        gw_err_clear(&e);
        if (i == 0) ss->online_tag = strdup(m->name);
        else ss->birth_tag = strdup(m->name);
    }
    gw_map_set(t->status, sk, ss);
    char *folder = strdup(ss->online_tag);
    char *slash = strrchr(folder, '/');
    if (slash) *slash = 0;
    else *folder = 0;
    char *desc = gw_printf("Sends an NCMD Node Control/Rebirth to edge node %s/%s", g, n);
    cJSON *none = cJSON_CreateArray();
    gw_method_def def = {.folder = folder, .name = "Rebirth", .description = desc, .owner = b->origin_tag,
                         .inputs = none, .outputs = none, .fn = on_rebirth, .ctx = ss};
    gw_err e = {0};
    if (!gw_ua_add_method(b->gw->ua, &def, &e))
        gw_bridge_warn(b, "method_failed", sk, "%s", e.message ? e.message : "cannot add Rebirth()");
    gw_err_clear(&e);
    cJSON_Delete(none);
    free(desc);
    free(folder);
    free(sk);
    return ss;
}

static void set_online(gw_bridge *b, sp_status *ss, bool online, const char *last_birth) {
    gw_value v;
    gw_value_init(&v, cJSON_CreateBool(online), GW_Q_GOOD);
    gw_value_stamp(&v);
    gw_bridge_write_tag(b, ss->online_tag, &v);
    gw_value_clear(&v);
    if (last_birth) {
        gw_value_init(&v, cJSON_CreateString(last_birth), GW_Q_GOOD);
        gw_value_stamp(&v);
        gw_bridge_write_tag(b, ss->birth_tag, &v);
        gw_value_clear(&v);
    }
}

/* ------------------------------------------------------------ events */

typedef struct {
    const char *g, *n, *d;
    bool node_death; /* every device of the node too */
} scope_match;

static bool scope_hit(const scope_match *s, const char *g, const char *n, const char *d) {
    if (strcmp(s->g, g) || strcmp(s->n, n)) return false;
    return s->node_death || gw_str_eq(s->d, d);
}

static bool record_of(const cJSON *j, gw_value *out) { return gw_value_from_record(j, out); }

static void on_birth(spi *t, const cJSON *ev, const char *g, const char *n, const char *d) {
    gw_bridge *b = t->b;
    bool control = gw_json_bool(b->options, "include_control", false);
    cJSON *found = cJSON_CreateObject();
    const cJSON *m;
    cJSON_ArrayForEach(m, cJSON_GetObjectItem(ev, "metrics")) {
        const char *name = gw_json_str(m, "name", "");
        if (is_control(name) && !control) continue;
        char *key = d ? gw_printf("%s/%s/%s/%s", g, n, d, name) : gw_printf("%s/%s/%s", g, n, name);
        if (!gw_selected(key, cJSON_GetObjectItem(b->source, "include"), cJSON_GetObjectItem(b->source, "exclude"))) {
            free(key);
            continue;
        }
        if (!str_or_null(m, "datatype")) {
            gw_bridge_warn(b, "unsupported_type", key, "metric type %s is not supported",
                           gw_json_str(m, "sparkplug_type", "Unknown"));
            free(key);
            continue;
        }
        cJSON *f = cJSON_AddObjectToObject(found, key);
        cJSON_AddStringToObject(f, "group", g);
        cJSON_AddStringToObject(f, "node", n);
        if (d) cJSON_AddStringToObject(f, "device", d);
        cJSON_AddItemToObject(f, "metric", cJSON_Duplicate(m, true));
        free(key);
    }
    gw_strv cur = scope_items(t, g, n, d, false);
    if (!cJSON_GetArraySize(found) && !cur.n) {
        cJSON_Delete(found);
        return;
    }
    sp_status *ss = ensure_status(t, g, n, d);
    gw_bridge_reconcile_keys(b, found, &cur);
    const cJSON *f;
    cJSON_ArrayForEach(f, found) {
        gw_bitem *it = gw_bridge_item(b, f->string);
        gw_value rec;
        if (it && !it->missing_since && record_of(cJSON_GetObjectItem(cJSON_GetObjectItem(f, "metric"), "record"), &rec)) {
            gw_bridge_feed(b, it, &rec);
            gw_value_clear(&rec);
        }
    }
    cJSON_Delete(found);
    bool online = gw_json_bool(ev, "online", true);
    set_online(b, ss, online, str_or_null(ev, "last_birth"));
    if (!online) { /* replayed state of a scope that is dead now */
        for (size_t i = 0; i < cur.n; i++) {
            gw_bitem *it = gw_map_get(b->items, cur.v[i]);
            if (it) gw_bridge_mark_tag(b, it->target, GW_Q_UNCERTAIN, "UncertainLastUsableValue");
        }
    }
    gw_strv_free(&cur);
    gw_bridge_health(b);
}

static void on_data(spi *t, const cJSON *ev, const char *g, const char *n, const char *d) {
    gw_bridge *b = t->b;
    const cJSON *u;
    gw_map *hist = NULL; /* tag -> cJSON array of records */
    cJSON *hist_doc = NULL;
    cJSON_ArrayForEach(u, cJSON_GetObjectItem(ev, "updates")) {
        const char *name = gw_json_str(u, "name", "");
        char *key = d ? gw_printf("%s/%s/%s/%s", g, n, d, name) : gw_printf("%s/%s/%s", g, n, name);
        gw_bitem *it = gw_bridge_item(b, key);
        free(key);
        if (!it || it->missing_since) continue;
        if (gw_json_bool(u, "historical", false)) {
            if (!hist_doc) {
                hist_doc = cJSON_CreateObject();
                hist = gw_map_new();
            }
            cJSON *arr = cJSON_GetObjectItem(hist_doc, it->target);
            if (!arr) {
                arr = cJSON_AddArrayToObject(hist_doc, it->target);
                gw_map_set(hist, it->target, arr);
            }
            cJSON_AddItemToArray(arr, cJSON_Duplicate(u, true));
            continue;
        }
        gw_value rec;
        if (record_of(u, &rec)) {
            gw_bridge_feed(b, it, &rec);
            gw_value_clear(&rec);
        }
        gw_strv *waiting = gw_map_del(t->confirm, it->key); /* the value came back: the writes are done */
        for (size_t k = 0; waiting && k < waiting->n; k++)
            gw_bridge_write_done(b, strtoull(waiting->v[k], NULL, 10), true, NULL);
        if (waiting) gw_strv_free(waiting);
        free(waiting);
    }
    if (!hist_doc) return;
    const cJSON *arr;
    cJSON_ArrayForEach(arr, hist_doc) {
        gw_tag *tag = gw_tags_find(b->gw->tags, arr->string);
        size_t nrec = (size_t)cJSON_GetArraySize(arr), i = 0;
        gw_value *recs = calloc(nrec ? nrec : 1, sizeof *recs);
        const cJSON *r;
        cJSON_ArrayForEach(r, arr) if (record_of(r, &recs[i])) i++;
        gw_err e = {0};
        if (!tag || !gw_ua_history_insert(b->gw->ua, tag, recs, i, &e)) {
            b->dropped += nrec;
            cJSON *last = cJSON_GetArrayItem(b->warnings, cJSON_GetArraySize(b->warnings) - 1);
            if (!gw_str_eq(gw_json_str(last, "code", NULL), "history_failed"))
                gw_bridge_warn(b, "history_failed", arr->string, "historical values for '%s' dropped: %s", arr->string,
                               e.message ? e.message : "the tag is gone");
        }
        gw_err_clear(&e);
        for (size_t k = 0; k < i; k++) gw_value_clear(&recs[k]);
        free(recs);
    }
    gw_map_free(hist);
    cJSON_Delete(hist_doc);
}

static void on_death(spi *t, const char *g, const char *n, const char *d) {
    gw_bridge *b = t->b;
    scope_match sm = {g, n, d, d == NULL};
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(t->status, &i, &k, &v);) {
        sp_status *ss = v;
        if (scope_hit(&sm, ss->group, ss->node, ss->device)) set_online(b, ss, false, NULL);
    }
    gw_strv cur = scope_items(t, g, n, d, d == NULL);
    for (size_t i = 0; i < cur.n; i++) {
        gw_bitem *it = gw_map_get(b->items, cur.v[i]);
        if (it) gw_bridge_mark_tag(b, it->target, GW_Q_UNCERTAIN, "UncertainLastUsableValue");
    }
    gw_strv_free(&cur);
}

static void on_event(gw_gateway *gw, void *ctx, const char *address, gw_value *v, const char *error) {
    (void)gw;
    (void)address;
    spi *t = ctx;
    if (!v || error || !t->b->running || !cJSON_IsObject(v->value)) return;
    const cJSON *ev = v->value;
    const char *type = gw_json_str(ev, "event", ""), *g = str_or_null(ev, "group"), *n = str_or_null(ev, "node"),
               *d = str_or_null(ev, "device");
    if (!g || !n) return;
    if (!strcmp(type, "birth")) on_birth(t, ev, g, n, d);
    else if (!strcmp(type, "data")) on_data(t, ev, g, n, d);
    else if (!strcmp(type, "death")) on_death(t, g, n, d);
}

/* ------------------------------------------------------------ data and write-back */

static bool forward(gw_bridge *b, gw_bitem *it, const gw_value *rec, uint64_t token, gw_err *err) {
    (void)token;
    (void)err;
    if (!gw_tags_find(b->gw->tags, it->target)) return true;
    if (gw_str_eq(rec->status_detail, "stale")) {
        gw_value v;
        gw_value_copy(&v, rec);
        v.quality = GW_Q_UNCERTAIN;
        free(v.status_detail);
        v.status_detail = strdup("UncertainLastUsableValue");
        gw_bridge_write_tag(b, it->target, &v);
        gw_value_clear(&v);
    } else {
        gw_bridge_write_tag(b, it->target, rec);
    }
    return true;
}

typedef struct {
    uint64_t token;
    char *key;
} wb_ctx;

static void wb_free(void *arg) {
    wb_ctx *w = arg;
    free(w->key);
    free(w);
}

static void wb_done(gw_bridge *b, void *ctx, gw_op *op) {
    wb_ctx *w = ctx;
    if (!b) return;
    gw_bitem *it = gw_bridge_item(b, w->key);
    const sitem *si = it ? it->data : NULL;
    bool control = si && !si->device && !strcmp(si->metric, REBIRTH);
    if (!op->err.code && control && it->has_last)
        gw_bridge_write_tag(b, it->target, &it->last); /* a control write is a trigger, not a value */
    if (!op->err.code && it && !control && gw_json_bool(cJSON_GetObjectItem(b->options, "write_back"), "confirm", false)) {
        /* done when the edge reports the value (DDATA/NDATA), or failed by write_back.timeout_ms */
        spi *t = b->st;
        gw_strv *waiting = gw_map_get(t->confirm, it->key);
        if (!waiting) {
            waiting = calloc(1, sizeof *waiting);
            gw_map_set(t->confirm, it->key, waiting);
        }
        if (waiting->n < 64) {
            char tk[24];
            snprintf(tk, sizeof tk, "%llu", (unsigned long long)w->token);
            gw_strv_push(waiting, tk);
        }
        return;
    }
    gw_bridge_write_done(b, w->token, !op->err.code, op->err.message);
}

static void deliver_write(gw_bridge *b, gw_bitem *it, const gw_value *rec, uint64_t token) {
    const sitem *si = it->data;
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    op->address = si->device ? gw_printf("%s/%s/%s:%s", si->group, si->node, si->device, si->metric)
                             : gw_printf("%s/%s:%s", si->group, si->node, si->metric);
    gw_value_copy(&op->value, rec);
    wb_ctx *w = calloc(1, sizeof *w);
    w->token = token;
    w->key = strdup(it->key);
    gw_bridge_run(b, gw_bridge_src_conn(b), op, wb_done, w, wb_free);
}

/* ------------------------------------------------------------ relocation */

/* The replayed BIRTHs of a relocated node (its DATA keeps coming through the main subscription). */
static void on_replay(gw_gateway *gw, void *ctx, const char *address, gw_value *v, const char *error) {
    if (!v || error || !cJSON_IsObject(v->value) || strcmp(gw_json_str(v->value, "event", ""), "birth")) return;
    on_event(gw, ctx, address, v, error);
}

static void drop_replays(spi *t) {
    for (size_t i = 0; i < t->nreplays; i++) gw_conn_unsubscribe(t->b->gw, t->replays[i]);
    free(t->replays);
    t->replays = NULL;
    t->nreplays = 0;
    if (t->replay_timer) gw_loop_cancel(t->b->gw->loop, t->replay_timer);
    t->replay_timer = 0;
}

static void replays_done(void *arg) {
    spi *t = arg;
    t->replay_timer = 0; /* fired: nothing to cancel */
    drop_replays(t);
}

/* The registry moved edge node `node` (any group) to another UNS path: remove what this bridge
 * placed for it (tags, _Online/_LastBirth, Rebirth()) and place it again from the connector's
 * replay of its BIRTHs. The other nodes' tags are not touched. */
static void relocate(gw_bridge *b, const char *node) {
    spi *t = b->st;
    const char *k;
    void *v;
    gw_strv keys = {0};
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);) {
        const sitem *si = ((gw_bitem *)v)->data;
        if (si && !strcmp(si->node, node)) gw_strv_push(&keys, k);
    }
    for (size_t i = 0; i < keys.n; i++) {
        gw_bitem *it = gw_map_get(b->items, keys.v[i]);
        if (it) gw_bridge_remove_item(b, it);
    }
    gw_strv_free(&keys);
    for (size_t i = 0; gw_map_next(t->status, &i, &k, &v);) {
        const sp_status *ss = v;
        if (!strcmp(ss->node, node)) gw_strv_push(&keys, k);
    }
    for (size_t i = 0; i < keys.n; i++) {
        sp_status *ss = gw_map_del(t->status, keys.v[i]);
        if (!ss) continue;
        if (ss->online_tag) {
            char *folder = strdup(ss->online_tag), *slash = strrchr(folder, '/');
            if (slash) *slash = 0;
            else *folder = 0;
            gw_ua_remove_method(b->gw->ua, folder, "Rebirth"); /* its context is ss */
            free(folder);
            gw_bridge_delete_tag(b, ss->online_tag);
        }
        if (ss->birth_tag) gw_bridge_delete_tag(b, ss->birth_tag);
        static const char *const LEAF[] = {"_Online", "_LastBirth"};
        for (int j = 0; j < 2; j++) {
            char *src = gw_printf("%s/#%s", keys.v[i], LEAF[j]);
            gw_bridge_release(b, src);
            free(src);
        }
        status_free(ss);
    }
    gw_strv_free(&keys);
    char *addr = gw_printf("+/%s:#", node);
    cJSON *opts = cJSON_CreateObject();
    cJSON_AddStringToObject(opts, "format", "events");
    uint64_t sub = gw_bridge_subscribe(b, gw_bridge_src_conn(b), addr, opts, on_replay, t);
    cJSON_Delete(opts);
    free(addr);
    if (sub) {
        t->replays = realloc(t->replays, (t->nreplays + 1) * sizeof *t->replays);
        t->replays[t->nreplays++] = sub;
        if (!t->replay_timer) t->replay_timer = gw_loop_timer(b->gw->loop, 3000, 0, replays_done, t, NULL);
    }
    gw_bridge_health(b);
}

/* ------------------------------------------------------------ lifecycle */

static void init(gw_bridge *b) {
    spi *t = calloc(1, sizeof *t);
    t->b = b;
    t->status = gw_map_new();
    t->confirm = gw_map_new();
    t->by_scope = gw_map_new();
    t->by_node = gw_map_new();
    b->st = t;
}

static void setup(gw_bridge *b) {
    spi *t = b->st;
    cJSON *opts = cJSON_CreateObject();
    cJSON_AddStringToObject(opts, "format", "events");
    t->sub = gw_bridge_subscribe(b, gw_bridge_src_conn(b), "+/+:#", opts, on_event, t);
    cJSON_Delete(opts);
}

static void clear_confirm(spi *t) {
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(t->confirm, &i, &k, &v);) {
        gw_strv_free(v);
        free(v);
    }
    gw_map_free(t->confirm);
    t->confirm = gw_map_new();
}

static void clear_status(spi *t) {
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(t->status, &i, &k, &v);) status_free(v);
    gw_map_free(t->status);
    t->status = gw_map_new();
}

static void teardown(gw_bridge *b) {
    spi *t = b->st;
    drop_replays(t);
    if (t->sub) gw_conn_unsubscribe(b->gw, t->sub);
    t->sub = 0;
    gw_ua_remove_methods_of(b->gw->ua, b->origin_tag); /* Rebirth() goes with the bridge; back with the BIRTHs */
    clear_status(t);
    clear_confirm(t);
}

static void fini(gw_bridge *b) {
    spi *t = b->st;
    drop_replays(t);
    clear_status(t);
    gw_map_free(t->status);
    clear_confirm(t);
    gw_map_free(t->confirm);
    index_free(t->by_scope);
    index_free(t->by_node);
    free(t);
    b->st = NULL;
}

static void connectors_changed(gw_bridge *b, bool ok) {
    if (ok) return; /* the subscription replays the new session's BIRTHs */
    spi *t = b->st;
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(t->status, &i, &k, &v);) set_online(b, v, false, NULL);
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);)
        gw_bridge_mark_tag(b, ((gw_bitem *)v)->target, GW_Q_UNCERTAIN, "UncertainLastUsableValue");
}

const gw_bridge_type gw_bridge_sp_in = {
    .type = "sparkplug-to-opcua",
    .source_kinds = {"sparkplug", NULL},
    .source_roles = {"host", "both", NULL},
    .owns_tags = true,
    .no_item_spec = true, /* the BIRTH metric with its record and properties: large and never needed again */
    .sanitize = GW_SAN_TAG,
    .placeholders = PLACEHOLDERS,
    .default_template = DEFAULT_TEMPLATE,
    .validate = validate,
    .init = init,
    .fini = fini,
    .setup = setup,
    .teardown = teardown,
    .add_item = add_item,
    .update_item = update_item,
    .remove_item = remove_item,
    .mark_missing = mark_missing,
    .item_free = item_free,
    .connectors_changed = connectors_changed,
    .forward = forward,
    .deliver_write = deliver_write,
    .write_allowed = write_allowed,
    .relocate = relocate,
};
