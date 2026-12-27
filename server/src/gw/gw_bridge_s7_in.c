/* s7-to-opcua: a declared list of S7 points as OPC UA variables
 * (spec s7-connectors, "Point bridges").
 *
 * S7comm carries no symbols, so the items are the configured points: each point
 * {name, address, ...} becomes a bridge-owned tag named by
 * target.name_template. Every poll_interval_ms the bridge reads all points with
 * ONE connector read, which the s7 kind batches into ranges and multi-variable
 * requests. Values pass the bridge pipeline (deadband, min_interval_ms) into the
 * tags.
 *
 * Points may carry a linear transform (value = raw * scale + offset) and are
 * writable from OPC UA when they set writable: true (not inputs); a write is
 * transformed back and rounded for integer types. This bridge is self-contained
 * on purpose: each protocol's bridge evolves on its own.
 *
 * expand: true turns a point with an array or UDT address into one typed variable per
 * member, <name>/<member>/<...> (axis.pos -> axis/pos, vals[1] -> vals/1), from the
 * connector's UDT layouts. The members are separate points with absolute addresses,
 * which the s7 kind batches into the same ranges; they follow layout changes of the
 * connector (PUT /connectors/{id}/udts/...). */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bridge.h"
#include "gw_s7.h"
#include "gw_tags.h"
#include "gw_write_guard.h"

static const char *const PLACEHOLDERS[] = {"root", "connector", "name", NULL};
#define DEFAULT_TEMPLATE "{root}/{connector}/{name}"

typedef struct {
    gw_bridge *b;
    uint64_t timer;
    bool inflight;
    uint64_t polls, poll_errors;
    const cJSON *seen_config; /* the connector config the points were expanded with */
} pbi;

#define MAX_EXPAND 10000

typedef struct {
    char *address;
    double scale, offset;
    bool transform, writable, integral; /* integral: the S7 type holds integers */
} ppoint;

/* ------------------------------------------------------------ points */

static const cJSON *points(const cJSON *spec) {
    return cJSON_GetObjectItem(cJSON_GetObjectItem(spec, "source"), "points");
}

static bool transformed(const cJSON *p) {
    return cJSON_GetObjectItem(p, "scale") || cJSON_GetObjectItem(p, "offset");
}

/* The tag datatype of a point: given, else from the S7 type (double when transformed). */
static const char *datatype_of(const cJSON *p, const s7_addr *a) {
    const char *dt = gw_json_str(p, "datatype", NULL);
    if (dt) return dt;
    if (transformed(p) && s7_is_numeric(a)) return "double";
    return s7_datatype(a);
}

static bool parse_point(const cJSON *p, s7_addr *a, gw_err *err) {
    const char *address = gw_json_str(p, "address", "");
    char *why = NULL;
    /* UDT layouts belong to the connector, which validated the address: any UDT name
     * parses here, as a json point */
    if (!s7_parse_address_udt(address, S7_UDTS_ANY, a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    return true;
}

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
        gw_err e = {0};
        if (expand) {
            s7_addr a;
            bool composite = parse_point(p, &a, &e) && s7_is_composite(&a);
            gw_err_clear(&e);
            const char *why = !composite ? "expand needs an array or UDT address"
                              : transformed(p) ? "scale and offset do not apply to an expanded point"
                              : writable && a.area == S7_I ? "inputs are written by the process image, not by clients"
                                                           : NULL;
            if (why) {
                ok = gw_fail_ptr(err, "invalid_bridge", 422, ptr, why, "point '%s': %s", name, why);
                break;
            }
        }
        if (!gw_conn_validate_address(c, address, GW_ADDR_SOURCE, &e) ||
            (writable && !expand && !gw_conn_validate_address(c, address, GW_ADDR_TARGET, &e))) {
            ok = gw_fail_ptr(err, "invalid_bridge", 422, ptr, e.message ? e.message : "invalid address",
                             "point '%s': %s", name, e.message ? e.message : "invalid address");
            gw_err_clear(&e);
            break;
        }
        s7_addr a;
        bool parsed = parse_point(p, &a, &e);
        gw_err_clear(&e);
        if (parsed && transformed(p) && !s7_is_numeric(&a)) {
            ok = gw_fail_ptr(err, "invalid_bridge", 422, ptr, "scale/offset need a numeric type",
                             "point '%s': scale and offset apply to numeric types only", name);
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

/* ------------------------------------------------------------ expansion */

/* "axis.pos" -> "axis/pos", "vals[1]" -> "vals/1", "grid[0,1]" -> "grid/0/1", "[2].speed" -> "2/speed" */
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

/* The bridge's items: the points, expanded ones replaced by their members. */
static cJSON *items_of(gw_bridge *b) {
    pbi *t = b->st;
    gw_conn *c = gw_conn_find(b->gw, gw_bridge_src_conn(b));
    const cJSON *config = c ? gw_conn_config(c) : NULL;
    t->seen_config = config;
    s7_udts *udts = NULL;
    bool loaded = false;
    cJSON *found = cJSON_CreateObject();
    const cJSON *p;
    cJSON_ArrayForEach(p, points(b->spec)) {
        const char *name = gw_json_str(p, "name", "");
        if (!gw_json_bool(p, "expand", false)) {
            cJSON_AddItemToObject(found, name, cJSON_Duplicate(p, true));
            continue;
        }
        if (!loaded) {
            loaded = true;
            const cJSON *u = cJSON_GetObjectItem(config, "udts");
            char *why = NULL, *where = NULL;
            if (u && !(udts = s7_udts_load(u, &why, &where)))
                gw_bridge_warn(b, "udts", NULL, "the connector's UDTs do not load: %s", why);
            free(why);
            free(where);
        }
        s7_addr a;
        char *why = NULL;
        if (!s7_parse_address_udt(gw_json_str(p, "address", ""), udts, &a, &why)) {
            gw_bridge_warn(b, "expand", name, "%s", why);
            free(why);
            continue;
        }
        cJSON *members = s7_struct_members(&a, MAX_EXPAND), *m;
        if (cJSON_GetArraySize(members) >= MAX_EXPAND)
            gw_bridge_warn(b, "expand", name, "more than %d members: the first %d are expanded", MAX_EXPAND, MAX_EXPAND);
        cJSON_ArrayForEach(m, members) {
            const char *member = gw_json_str(m, "name", "");
            char *path = member_path(member), *key = gw_printf("%s/%s", name, path);
            cJSON *q = cJSON_Duplicate(p, true);
            static const char *const DROP[] = {"name", "address", "expand", "datatype", "unit", "eu_range", NULL};
            for (size_t i = 0; DROP[i]; i++) cJSON_DeleteItemFromObject(q, DROP[i]);
            cJSON_AddStringToObject(q, "name", key);
            cJSON_AddStringToObject(q, "address", gw_json_str(m, "address", ""));
            cJSON_AddStringToObject(q, "member", member);
            if (!cJSON_GetObjectItem(found, key)) cJSON_AddItemToObject(found, key, q);
            else cJSON_Delete(q);
            free(path);
            free(key);
        }
        cJSON_Delete(members);
    }
    s7_udts_free(udts);
    return found;
}

static void reconcile_items(gw_bridge *b) {
    cJSON *found = items_of(b);
    gw_bridge_reconcile(b, found, NULL, NULL);
    cJSON_Delete(found);
}

/* ------------------------------------------------------------ items */

static cJSON *tag_spec(gw_bridge *b, const cJSON *p, const s7_addr *a) {
    cJSON *spec = cJSON_CreateObject();
    cJSON_AddStringToObject(spec, "datatype", datatype_of(p, a));
    bool w = gw_bridge_point_writable(b, p, true) && !s7_not_writable(a);
    cJSON_AddStringToObject(spec, "access", w ? "readwrite" : "read");
    static const char *const COPY[] = {"unit", "description", "eu_range", NULL};
    for (size_t i = 0; COPY[i]; i++) {
        const cJSON *v = cJSON_GetObjectItem(p, COPY[i]);
        if (v) cJSON_AddItemToObject(spec, COPY[i], cJSON_Duplicate(v, true));
    }
    return spec;
}

static bool add_item(gw_bridge *b, gw_bitem *it, const cJSON *p, gw_err *err) {
    s7_addr a;
    if (!parse_point(p, &a, err)) return false;
    ppoint *mp = calloc(1, sizeof *mp);
    mp->address = strdup(gw_json_str(p, "address", ""));
    mp->transform = transformed(p);
    mp->scale = gw_json_num(p, "scale", 1);
    mp->offset = gw_json_num(p, "offset", 0);
    mp->writable = gw_bridge_point_writable(b, p, false);
    mp->integral = s7_is_integral(&a);
    it->data = mp;
    cJSON *vals = cJSON_CreateObject();
    cJSON_AddStringToObject(vals, "root", gw_json_str(b->target, "root", "S7"));
    cJSON_AddStringToObject(vals, "connector", gw_bridge_src_conn(b));
    cJSON_AddStringToObject(vals, "name", it->key);
    char *missing = NULL;
    gw_strv segs = gw_bridge_expand(gw_json_str(b->target, "name_template", DEFAULT_TEMPLATE), vals, &missing);
    free(missing);
    cJSON_Delete(vals);
    const gw_mapped *m = gw_bridge_assign(b, it->key, &segs);
    gw_strv_free(&segs);
    cJSON *spec = tag_spec(b, p, &a);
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
    if (cJSON_IsString(cJSON_GetObjectItem(p, "member")))
        cJSON_AddStringToObject(it->meta, "member", cJSON_GetObjectItem(p, "member")->valuestring);
    if (mp->transform) {
        cJSON_AddNumberToObject(it->meta, "scale", mp->scale);
        cJSON_AddNumberToObject(it->meta, "offset", mp->offset);
    }
    cJSON_Delete(spec);
    return true;
}

static void item_free(void *data) {
    ppoint *mp = data;
    if (!mp) return;
    free(mp->address);
    free(mp);
}

/* A member whose spec changed (an expanded UDT's layout changed): address, datatype
 * and tag follow. */
static void update_item(gw_bridge *b, gw_bitem *it, const cJSON *spec) {
    if (cJSON_Compare(it->spec, spec, true)) return;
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
static void remove_item(gw_bridge *b, gw_bitem *it) { gw_bridge_delete_tag(b, it->target); }

/* ------------------------------------------------------------ polling */

typedef struct {
    gw_strv keys;
} poll_ctx;

static void poll_ctx_free(void *arg) {
    poll_ctx *p = arg;
    gw_strv_free(&p->keys);
    free(p);
}

static void poll_done(gw_bridge *b, void *ctx, gw_op *op) {
    poll_ctx *pc = ctx;
    if (!b) return;
    pbi *t = b->st;
    t->inflight = false;
    if (op->err.code) {
        t->poll_errors++;
        return; /* the connector reports its own state; connectors_changed marks the tags */
    }
    for (size_t i = 0; i < pc->keys.n && i < op->nvalues; i++) {
        gw_bitem *it = gw_bridge_item(b, pc->keys.v[i]);
        if (!it || it->missing_since) continue;
        const ppoint *mp = it->data;
        gw_value *v = &op->values[i];
        if (mp->transform && cJSON_IsNumber(v->value))
            gw_value_set(v, cJSON_CreateNumber(v->value->valuedouble * mp->scale + mp->offset));
        gw_value_stamp(v);
        gw_bridge_feed(b, it, v);
    }
}

static void poll_now(gw_bridge *b) {
    pbi *t = b->st;
    if (t->inflight || !b->running || !gw_bridge_connector_active(b, gw_bridge_src_conn(b))) return;
    gw_conn *c = gw_conn_find(b->gw, gw_bridge_src_conn(b));
    if (c && gw_conn_config(c) != t->seen_config) reconcile_items(b); /* the connector's config (UDTs) changed */
    gw_op *op = gw_op_new(GW_OP_READ, NULL, NULL);
    op->poll = true;
    poll_ctx *pc = calloc(1, sizeof *pc);
    gw_strv keys = gw_map_keys_sorted(b->items);
    for (size_t i = 0; i < keys.n; i++) {
        gw_bitem *it = gw_map_get(b->items, keys.v[i]);
        if (it->missing_since) continue;
        gw_strv_push(&pc->keys, it->key);
        gw_strv_push(&op->addresses, ((ppoint *)it->data)->address);
    }
    gw_strv_free(&keys);
    if (!pc->keys.n) {
        gw_op_free(op);
        poll_ctx_free(pc);
        return;
    }
    t->inflight = true;
    t->polls++;
    gw_bridge_run(b, gw_bridge_src_conn(b), op, poll_done, pc, poll_ctx_free);
}

typedef struct {
    gw_gateway *gw;
    uint64_t uid;
} uid_ref;

static void tick(void *arg) {
    uid_ref *u = arg;
    gw_bridge *b = gw_bridge_by_uid(u->gw, u->uid);
    if (b && b->st) poll_now(b);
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
    wb_ctx *w = ctx;
    if (b) gw_bridge_write_done(b, w->token, !op->err.code, op->err.message);
    if (b && !op->err.code) poll_now(b); /* read the value back rather than wait for the next poll */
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
    pbi *t = b->st;
    reconcile_items(b);
    const cJSON *src = cJSON_GetObjectItem(b->spec, "source");
    gw_conn *c = gw_conn_find(b->gw, gw_bridge_src_conn(b));
    double iv = gw_json_num(src, "poll_interval_ms", gw_json_num(c ? gw_conn_config(c) : NULL, "poll_interval_ms", 1000));
    uid_ref *u = malloc(sizeof *u);
    *u = (uid_ref){b->gw, b->uid};
    t->timer = gw_loop_timer(b->gw->loop, 0, (int64_t)iv, tick, u, free);
    gw_bridge_health(b);
}

static void teardown(gw_bridge *b) {
    pbi *t = b->st;
    gw_loop_cancel(b->gw->loop, t->timer);
    t->timer = 0;
    t->inflight = false;
}

static void fini(gw_bridge *b) {
    free(b->st);
    b->st = NULL;
}

static void connectors_changed(gw_bridge *b, bool ok) {
    if (ok) {
        poll_now(b);
        return;
    }
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);)
        gw_bridge_mark_tag(b, ((gw_bitem *)v)->target, GW_Q_UNCERTAIN, "UncertainLastUsableValue");
}

const gw_bridge_type gw_bridge_s7_in = {
    .type = "s7-to-opcua",
    .source_kinds = {"s7", NULL},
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
    .update_item = update_item,
    .mark_missing = mark_missing,
    .item_free = item_free,
    .connectors_changed = connectors_changed,
    .forward = forward,
    .deliver_write = deliver_write,
    .write_allowed = write_allowed,
};
