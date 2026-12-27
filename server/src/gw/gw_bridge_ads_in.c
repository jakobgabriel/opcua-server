/* ads-to-opcua: a declared list of TwinCAT symbols as OPC UA variables
 * (spec ads-connector, "Point bridge").
 *
 * Each point {name, address (a symbol path), ...} becomes a bridge-owned tag named
 * by target.name_template. Unlike the S7 bridges this one does not poll: every
 * point is a subscription on the ads connector, which registers an ADS device
 * notification (on change, source.cycle_time_ms) so the PLC sends a value only
 * when it changed. Beyond the PLC's notification limit the connector polls those
 * points itself with batched sum reads. Values pass the bridge pipeline
 * (deadband, min_interval_ms) into the tags.
 *
 * A point's datatype comes from the point (default double): the bridge is
 * configured before the PLC is reached. Points may carry a linear transform
 * (value = raw * scale + offset) on numeric datatypes and are writable from OPC UA
 * when they set writable: true. This bridge is self-contained on purpose: each
 * protocol's bridge evolves on its own.
 *
 * expand: true turns a structure or array symbol into one variable per member,
 * <name>/<member>/<...>, typed from the PLC's datatype table, each its own device
 * notification. The members come from browsing the connector (its symbol and
 * datatype tables in memory) once it is connected, and again after every
 * reconnect, so they follow online changes and downloads (the connector reconnects
 * on a new symbol version). Until then the point has no variables. */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "gw_bridge.h"
#include "gw_tags.h"
#include "gw_write_guard.h"

static const char *const PLACEHOLDERS[] = {"root", "connector", "name", NULL};
#define DEFAULT_TEMPLATE "{root}/{connector}/{name}"

typedef struct {
    gw_bridge *b;
    /* expansion */
    cJSON *leaves;    /* {point name: [{member, address, datatype}]}, in use */
    cJSON *work;      /* the same, being browsed */
    uint64_t exp_gen; /* the browse run; older completions are dropped */
    int exp_pending;
    bool exp_failed;
} pbi;

#define MAX_EXPAND 10000

typedef struct {
    char *address;
    double scale, offset;
    bool transform, writable, integral; /* integral: the datatype holds integers */
    uint64_t sub;                       /* the connector subscription, 0 while not set up */
    void *ctx;                          /* its val_ctx */
} ppoint;

/* ------------------------------------------------------------ points */

static const cJSON *points(const cJSON *spec) {
    return cJSON_GetObjectItem(cJSON_GetObjectItem(spec, "source"), "points");
}

static bool transformed(const cJSON *p) {
    return cJSON_GetObjectItem(p, "scale") || cJSON_GetObjectItem(p, "offset");
}

/* The tag datatype of a point: given, else double. */
static const char *datatype_of(const cJSON *p) { return gw_json_str(p, "datatype", "double"); }

/* Scale and offset apply to number datatypes; integer ones round on write-back. */
static bool numeric(const char *dt) {
    return strcmp(dt, "bool") && strcmp(dt, "string") && strcmp(dt, "datetime") && strcmp(dt, "json") &&
           strcmp(dt, "bytes") && strcmp(dt, "guid") && !strchr(dt, '[');
}
static bool integral(const char *dt) { return gw_starts_with(dt, "int") || gw_starts_with(dt, "uint"); }

/* ------------------------------------------------------------ validation */

static bool validate(gw_gateway *gw, const cJSON *spec, gw_err *err) {
    const char *tmpl = gw_json_str(cJSON_GetObjectItem(spec, "target"), "name_template", DEFAULT_TEMPLATE);
    char *bad = gw_bridge_check_template(tmpl, PLACEHOLDERS);
    if (bad) {
        gw_fail_ptr(err, "invalid_bridge", 422, "/target/name_template", bad, "unknown placeholders %s", bad);
        free(bad);
        return false;
    }
    if (!strstr(tmpl, "{name}"))
        return gw_fail_ptr(err, "invalid_bridge", 422, "/target/name_template", "needs {name}",
                           "name_template needs {name}");
    const char *conn = gw_json_str(cJSON_GetObjectItem(spec, "source"), "connector", "");
    gw_conn *c = gw_conn_find(gw, conn);
    gw_map *seen = gw_map_new();
    int i = 0;
    const cJSON *p;
    bool ok = true;
    cJSON_ArrayForEach(p, points(spec)) {
        char ptr[64];
        snprintf(ptr, sizeof ptr, "/source/points/%d", i++);
        const char *name = gw_json_str(p, "name", "");
        if (gw_map_has(seen, name)) {
            ok = gw_fail_ptr(err, "invalid_bridge", 422, ptr, "duplicate name", "point name '%s' is used twice", name);
            break;
        }
        gw_map_set(seen, name, (void *)p);
        const char *address = gw_json_str(p, "address", "");
        bool writable = gw_json_bool(p, "writable", false), expand = gw_json_bool(p, "expand", false);
        if (expand && transformed(p)) {
            ok = gw_fail_ptr(err, "invalid_bridge", 422, ptr, "scale and offset do not apply to an expanded point",
                             "point '%s': scale and offset do not apply to an expanded point", name);
            break;
        }
        if (expand && gw_starts_with(address, "ig=")) {
            ok = gw_fail_ptr(err, "invalid_bridge", 422, ptr, "expand needs a symbol",
                             "point '%s': expand needs a symbol name, not an index group and offset", name);
            break;
        }
        gw_err e = {0};
        if (!gw_conn_validate_address(c, address, GW_ADDR_SOURCE, &e) ||
            (writable && !expand && !gw_conn_validate_address(c, address, GW_ADDR_TARGET, &e))) {
            ok = gw_fail_ptr(err, "invalid_bridge", 422, ptr, e.message ? e.message : "invalid address",
                             "point '%s': %s", name, e.message ? e.message : "invalid address");
            gw_err_clear(&e);
            break;
        }
        if (transformed(p) && !numeric(datatype_of(p))) {
            ok = gw_fail_ptr(err, "invalid_bridge", 422, ptr, "scale/offset need a numeric datatype",
                             "point '%s': scale and offset apply to numeric datatypes only", name);
            break;
        }
        if (cJSON_GetObjectItem(p, "scale") && gw_json_num(p, "scale", 1) == 0) {
            ok = gw_fail_ptr(err, "invalid_bridge", 422, ptr, "scale is 0", "point '%s': scale must not be 0", name);
            break;
        }
    }
    gw_map_free(seen);
    return ok;
}

/* ------------------------------------------------------------ subscriptions */

typedef struct {
    gw_bridge *b;
    char *key;
} val_ctx;

static void on_value(gw_gateway *gw, void *ctx, const char *address, gw_value *v, const char *error) {
    (void)gw;
    (void)address;
    val_ctx *c = ctx;
    if (!c->b->running) return;
    gw_bitem *it = gw_bridge_item(c->b, c->key);
    if (!it || it->missing_since) return;
    if (!v || error) {
        gw_bridge_mark_tag(c->b, it->target, GW_Q_BAD, error ? error : "Bad");
        return;
    }
    const ppoint *mp = it->data;
    if (mp->transform && cJSON_IsNumber(v->value))
        gw_value_set(v, cJSON_CreateNumber(v->value->valuedouble * mp->scale + mp->offset));
    if (!v->server_ts) gw_value_stamp(v);
    gw_bridge_feed(c->b, it, v);
}

static void watch(gw_bridge *b, gw_bitem *it) {
    ppoint *mp = it->data;
    if (!mp || mp->sub || !b->set_up) return;
    const cJSON *src = cJSON_GetObjectItem(b->spec, "source");
    cJSON *opts = cJSON_CreateObject();
    const char *rate = gw_json_str(it->spec, "rate", NULL);
    const cJSON *cycle = rate ? cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItem(src, "rates"), rate) : cJSON_GetObjectItem(src, "cycle_time_ms");
    if (cycle) cJSON_AddNumberToObject(opts, "cycle_time_ms", cycle->valuedouble);
    if (cJSON_GetObjectItem(src, "mode")) cJSON_AddStringToObject(opts, "ads_mode", gw_json_str(src, "mode", ""));
    val_ctx *c = calloc(1, sizeof *c);
    c->b = b;
    c->key = strdup(it->key);
    mp->sub = gw_bridge_subscribe(b, gw_bridge_src_conn(b), mp->address, opts, on_value, c);
    cJSON_Delete(opts);
    if (!mp->sub) {
        free(c->key);
        free(c);
        gw_bridge_mark_tag(b, it->target, GW_Q_BAD, "BadNodeIdUnknown");
        return;
    }
    mp->ctx = c;
}

static void unwatch(gw_bridge *b, ppoint *mp) {
    if (!mp) return;
    if (mp->sub) gw_conn_unsubscribe(b->gw, mp->sub);
    mp->sub = 0;
    val_ctx *c = mp->ctx;
    if (c) {
        free(c->key);
        free(c);
    }
    mp->ctx = NULL;
}

/* ------------------------------------------------------------ expansion */

/* "motor.speed" -> "motor/speed", "[2]" -> "2", "[0,1]" -> "0/1", "[1].speed" -> "1/speed" */
static char *member_path(const char *m) {
    gw_sb sb = {0};
    for (const char *p = m; *p; p++) {
        if (*p == ']') continue;
        char c = *p == '.' || *p == '[' || *p == ',' ? '/' : *p;
        if (c == '/' && (sb.len == 0 || sb.buf[sb.len - 1] == '/')) continue;
        gw_sb_addc(&sb, c);
    }
    return gw_sb_take(&sb);
}

/* The bridge's items: the points, expanded ones replaced by the members found so far. */
static cJSON *items_of(gw_bridge *b) {
    pbi *t = b->st;
    cJSON *found = cJSON_CreateObject();
    const cJSON *p;
    cJSON_ArrayForEach(p, points(b->spec)) {
        const char *name = gw_json_str(p, "name", "");
        if (!gw_json_bool(p, "expand", false)) {
            cJSON_AddItemToObject(found, name, cJSON_Duplicate(p, true));
            continue;
        }
        const cJSON *leaf;
        cJSON_ArrayForEach(leaf, cJSON_GetObjectItem(t->leaves, name)) {
            const char *member = gw_json_str(leaf, "member", "");
            char *path = member_path(member), *key = gw_printf("%s/%s", name, path);
            cJSON *q = cJSON_Duplicate(p, true);
            static const char *const DROP[] = {"name", "address", "expand", "datatype", "unit", "eu_range", NULL};
            for (size_t i = 0; DROP[i]; i++) cJSON_DeleteItemFromObject(q, DROP[i]);
            cJSON_AddStringToObject(q, "name", key);
            cJSON_AddStringToObject(q, "address", gw_json_str(leaf, "address", ""));
            cJSON_AddStringToObject(q, "datatype", gw_json_str(leaf, "datatype", "double"));
            cJSON_AddStringToObject(q, "member", member);
            if (!cJSON_GetObjectItem(found, key)) cJSON_AddItemToObject(found, key, q);
            else cJSON_Delete(q);
            free(path);
            free(key);
        }
    }
    return found;
}


static void reconcile_items(gw_bridge *b) {
    cJSON *found = items_of(b);
    gw_bridge_reconcile(b, found, NULL, NULL);
    cJSON_Delete(found);
}

typedef struct {
    uint64_t gen;
    char *point, *base; /* base: the point's address, members are what follows it */
} exp_ctx;

static void exp_ctx_free(void *arg) {
    exp_ctx *x = arg;
    free(x->point);
    free(x->base);
    free(x);
}

static size_t leaf_count(const pbi *t) {
    size_t n = 0;
    const cJSON *a;
    cJSON_ArrayForEach(a, t->work) n += (size_t)cJSON_GetArraySize(a);
    return n;
}

static void browse_node(gw_bridge *b, const char *point, const char *base, const char *address);

/* A member's name: its address after the point's ("GVL.motor" + "GVL.motor.speed" -> "speed",
 * "GVL.levels" + "GVL.levels[2]" -> "[2]"). */
static const char *member_of(const char *base, const char *address) {
    size_t n = strlen(base);
    if (!strncasecmp(address, base, n)) address += n; /* symbol names are case-insensitive */
    return *address == '.' ? address + 1 : address;
}

static void exp_done(gw_bridge *b, void *ctx, gw_op *op) {
    exp_ctx *x = ctx;
    if (!b || !b->st) return;
    pbi *t = b->st;
    if (x->gen != t->exp_gen) return;
    t->exp_pending--;
    if (op->err.code) {
        t->exp_failed = true;
        gw_bridge_warn(b, "expand", x->point, "%s", op->err.message ? op->err.message : "browse failed");
    } else {
        cJSON *leaves = cJSON_GetObjectItem(t->work, x->point);
        const cJSON *it;
        cJSON_ArrayForEach(it, op->result) {
            const char *addr = gw_json_str(it, "address", "");
            if (leaf_count(t) + (size_t)t->exp_pending >= MAX_EXPAND) {
                gw_bridge_warn(b, "expand", x->point, "more than %d members: the rest is left out", MAX_EXPAND);
                break;
            }
            if (gw_json_bool(it, "has_children", false)) {
                browse_node(b, x->point, x->base, addr);
            } else {
                cJSON *l = cJSON_CreateObject();
                cJSON_AddStringToObject(l, "member", member_of(x->base, addr));
                cJSON_AddStringToObject(l, "address", addr);
                const char *dt = gw_json_str(it, "datatype", NULL);
                cJSON_AddStringToObject(l, "datatype", dt ? dt : "double");
                cJSON_AddItemToArray(leaves, l);
            }
        }
    }
    if (t->exp_pending) return;
    if (!t->exp_failed) {
        cJSON *a;
        cJSON_ArrayForEach(a, t->work) if (!cJSON_GetArraySize(a))
            gw_bridge_warn(b, "expand", a->string, "has no members: expand needs a structure or array");
        cJSON_Delete(t->leaves);
        t->leaves = t->work;
        t->work = NULL;
        reconcile_items(b);
        gw_bridge_health(b);
    }
}

static void browse_node(gw_bridge *b, const char *point, const char *base, const char *address) {
    pbi *t = b->st;
    gw_op *op = gw_op_new(GW_OP_BROWSE, NULL, NULL);
    op->address = strdup(address);
    exp_ctx *x = calloc(1, sizeof *x);
    x->gen = t->exp_gen;
    x->point = strdup(point);
    x->base = strdup(base);
    t->exp_pending++;
    gw_bridge_run(b, gw_bridge_src_conn(b), op, exp_done, x, exp_ctx_free);
}

/* Browse the expanded points' members (connected only). */
static void expand_points(gw_bridge *b) {
    pbi *t = b->st;
    if (!gw_bridge_connector_active(b, gw_bridge_src_conn(b))) return;
    t->exp_gen++;
    t->exp_pending = 0;
    t->exp_failed = false;
    cJSON_Delete(t->work);
    t->work = cJSON_CreateObject();
    const cJSON *p;
    cJSON_ArrayForEach(p, points(b->spec)) {
        if (!gw_json_bool(p, "expand", false)) continue;
        const char *name = gw_json_str(p, "name", ""), *address = gw_json_str(p, "address", "");
        cJSON_AddArrayToObject(t->work, name);
        browse_node(b, name, address, address);
    }
}

/* ------------------------------------------------------------ items */

static cJSON *tag_spec(gw_bridge *b, const cJSON *p) {
    cJSON *spec = cJSON_CreateObject();
    cJSON_AddStringToObject(spec, "datatype", datatype_of(p));
    bool w = gw_bridge_point_writable(b, p, true);
    cJSON_AddStringToObject(spec, "access", w ? "readwrite" : "read");
    static const char *const COPY[] = {"unit", "description", "eu_range", NULL};
    for (size_t i = 0; COPY[i]; i++) {
        const cJSON *v = cJSON_GetObjectItem(p, COPY[i]);
        if (v) cJSON_AddItemToObject(spec, COPY[i], cJSON_Duplicate(v, true));
    }
    return spec;
}

static bool add_item(gw_bridge *b, gw_bitem *it, const cJSON *p, gw_err *err) {
    ppoint *mp = calloc(1, sizeof *mp);
    mp->address = strdup(gw_json_str(p, "address", ""));
    mp->transform = transformed(p);
    mp->scale = gw_json_num(p, "scale", 1);
    mp->offset = gw_json_num(p, "offset", 0);
    mp->writable = gw_bridge_point_writable(b, p, false);
    mp->integral = integral(datatype_of(p));
    it->data = mp;
    cJSON *vals = cJSON_CreateObject();
    cJSON_AddStringToObject(vals, "root", gw_json_str(b->target, "root", "ADS"));
    cJSON_AddStringToObject(vals, "connector", gw_bridge_src_conn(b));
    cJSON_AddStringToObject(vals, "name", it->key);
    char *missing = NULL;
    gw_strv segs = gw_bridge_expand(gw_json_str(b->target, "name_template", DEFAULT_TEMPLATE), vals, &missing);
    free(missing);
    cJSON_Delete(vals);
    const gw_mapped *m = gw_bridge_assign(b, it->key, &segs);
    gw_strv_free(&segs);
    cJSON *spec = tag_spec(b, p);
    size_t slashes = 0;
    for (const char *q = m->name; *q; q++) slashes += *q == '/';
    if ((size_t)cJSON_GetArraySize(m->display) == slashes + 1)
        cJSON_AddItemToObject(spec, "display_path", cJSON_Duplicate(m->display, true));
    gw_tag *tag = gw_bridge_ensure_tag(b, m->name, cJSON_Duplicate(spec, true), err);
    if (!tag) {
        cJSON_Delete(spec);
        return false;
    }
    if (!gw_str_eq(tag->datatype, gw_json_str(spec, "datatype", "")) ||
        tag->writable != gw_str_eq(gw_json_str(spec, "access", ""), "readwrite")) {
        gw_err e = {0};
        if (!gw_tags_replace(b->gw->tags, tag->name, cJSON_Duplicate(spec, true), &e))
            gw_bridge_warn(b, "tag_failed", tag->name, "%s", e.message ? e.message : "cannot replace the tag");
        gw_err_clear(&e);
    }
    it->target = strdup(m->name);
    it->meta = cJSON_Duplicate(spec, true);
    cJSON_AddStringToObject(it->meta, "address", mp->address);
    const char *member = gw_json_str(p, "member", NULL);
    if (member) cJSON_AddStringToObject(it->meta, "member", member);
    if (mp->transform) {
        cJSON_AddNumberToObject(it->meta, "scale", mp->scale);
        cJSON_AddNumberToObject(it->meta, "offset", mp->offset);
    }
    cJSON_Delete(spec);
    watch(b, it);
    return true;
}

static void item_free(void *data) {
    ppoint *mp = data;
    if (!mp) return;
    if (mp->ctx) { /* unsubscribed by remove_item or teardown before; only the context is left */
        free(((val_ctx *)mp->ctx)->key);
        free(mp->ctx);
    }
    free(mp->address);
    free(mp);
}

/* A member whose spec changed (a structure changed in an online change): address,
 * datatype, subscription and tag follow. */
static void update_item(gw_bridge *b, gw_bitem *it, const cJSON *spec) {
    if (cJSON_Compare(it->spec, spec, true)) return;
    unwatch(b, it->data);
    item_free(it->data);
    it->data = NULL;
    free(it->target);
    it->target = NULL;
    cJSON_Delete(it->meta);
    it->meta = NULL;
    gw_err e = {0};
    if (!add_item(b, it, spec, &e)) gw_bridge_warn(b, "update", it->key, "%s", e.message ? e.message : "cannot update");
    gw_err_clear(&e);
}

/* A changed point (same name) after a bridge update is re-created by the runtime;
 * nothing to carry over here. */
static void mark_missing(gw_bridge *b, gw_bitem *it) { gw_bridge_mark_tag(b, it->target, GW_Q_BAD, "BadNodeIdUnknown"); }
static void remove_item(gw_bridge *b, gw_bitem *it) {
    unwatch(b, it->data);
    gw_bridge_delete_tag(b, it->target);
}

/* ------------------------------------------------------------ data and write-back */

static bool forward(gw_bridge *b, gw_bitem *it, const gw_value *rec, uint64_t token, gw_err *err) {
    (void)token;
    (void)err;
    if (gw_tags_find(b->gw->tags, it->target)) gw_bridge_write_tag(b, it->target, rec);
    return true;
}

static bool write_allowed(gw_bridge *b, const char *key) {
    gw_bitem *it = gw_bridge_item(b, key);
    return it && it->data && ((ppoint *)it->data)->writable;
}

typedef struct {
    uint64_t token;
} wb_ctx;

static void wb_done(gw_bridge *b, void *ctx, gw_op *op) {
    wb_ctx *w = ctx; /* the new value comes back as a notification */
    if (b) gw_bridge_write_done(b, w->token, !op->err.code, op->err.message);
}

static void deliver_write(gw_bridge *b, gw_bitem *it, const gw_value *rec, uint64_t token) {
    const ppoint *mp = it->data;
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    op->address = strdup(mp->address);
    gw_value_copy(&op->value, rec);
    if (mp->transform && cJSON_IsNumber(rec->value)) {
        double raw = (rec->value->valuedouble - mp->offset) / mp->scale;
        if (mp->integral) raw = round(raw);
        gw_value_set(&op->value, cJSON_CreateNumber(raw));
    }
    wb_ctx *w = calloc(1, sizeof *w);
    w->token = token;
    gw_bridge_run(b, gw_bridge_src_conn(b), op, wb_done, w, free);
}

/* ------------------------------------------------------------ lifecycle */

static void init(gw_bridge *b) {
    pbi *t = calloc(1, sizeof *t);
    t->b = b;
    b->st = t;
}

static void setup(gw_bridge *b) {
    reconcile_items(b);
    expand_points(b);
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);) /* items kept from before a stop */
        if (!((gw_bitem *)v)->missing_since) watch(b, v);
    gw_bridge_health(b);
}

static void teardown(gw_bridge *b) {
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);) unwatch(b, ((gw_bitem *)v)->data);
}

static void fini(gw_bridge *b) {
    pbi *t = b->st;
    cJSON_Delete(t->leaves);
    cJSON_Delete(t->work);
    free(b->st);
    b->st = NULL;
}

/* The connector keeps its subscriptions over a reconnect and sends the values again. */
static void connectors_changed(gw_bridge *b, bool ok) {
    if (ok) {
        expand_points(b); /* again: an online change or download may have changed the types */
        return;
    }
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);)
        gw_bridge_mark_tag(b, ((gw_bitem *)v)->target, GW_Q_UNCERTAIN, "UncertainLastUsableValue");
}

const gw_bridge_type gw_bridge_ads_in = {
    .type = "ads-to-opcua",
    .source_kinds = {"ads", NULL},
    .owns_tags = true,
    .sanitize = GW_SAN_TAG,
    .placeholders = PLACEHOLDERS,
    .default_template = DEFAULT_TEMPLATE,
    .validate = validate,
    .init = init,
    .fini = fini,
    .setup = setup,
    .teardown = teardown,
    .add_item = add_item,
    .remove_item = remove_item,
    .mark_missing = mark_missing,
    .item_free = item_free,
    .update_item = update_item,
    .connectors_changed = connectors_changed,
    .forward = forward,
    .deliver_write = deliver_write,
    .write_allowed = write_allowed,
};
