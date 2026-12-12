/* Point bridges: a declared list of points of a polled connector as OPC UA
 * variables. modbus-to-opcua (spec bridges/modbus-to-opcua) and s7-to-opcua
 * share this code; a profile per type tells what an address holds.
 *
 * These protocols are not browsed for values, so the items are the configured
 * points: each point {name, address, ...} becomes a bridge-owned tag named by
 * target.name_template. Every poll_interval_ms the bridge reads all points with
 * ONE connector read, which the kind batches into as few requests as the
 * address layout allows. Values pass the bridge pipeline (deadband,
 * min_interval_ms) into the tags.
 *
 * Points may carry a linear transform (value = raw * scale + offset) and are
 * writable from OPC UA when they set writable: true (where the address can be
 * written); a write is transformed back and rounded for integer types. */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bridge.h"
#include "gw_modbus.h"
#include "gw_s7.h"
#include "gw_tags.h"

static const char *const PLACEHOLDERS[] = {"root", "connector", "name", NULL};
#define DEFAULT_TEMPLATE "{root}/{connector}/{name}"

typedef struct {
    gw_bridge *b;
    uint64_t timer;
    bool inflight;
    uint64_t polls, poll_errors;
} mbi;

typedef struct {
    char *address;
    double scale, offset;
    bool transform, writable, integral; /* integral: the register type holds integers */
} mpoint;

/* ------------------------------------------------------------ points */

static const cJSON *points(const cJSON *spec) {
    return cJSON_GetObjectItem(cJSON_GetObjectItem(spec, "source"), "points");
}

static bool transformed(const cJSON *p) {
    return cJSON_GetObjectItem(p, "scale") || cJSON_GetObjectItem(p, "offset");
}

/* What an address holds, as far as the bridge cares. */
typedef struct {
    const char *datatype; /* default tag datatype */
    bool numeric;         /* scale/offset apply */
    bool integral;        /* write-back rounds */
    bool writable;        /* the address can be written */
} point_info;

static bool probe_modbus(const cJSON *config, const char *address, point_info *pi, gw_err *err) {
    mb_defaults d = {.unit = (int)gw_json_num(config, "unit_id", 1),
                     .base = (int)gw_json_num(config, "address_base", 0),
                     .order = gw_json_str(config, "byte_order", "abcd")};
    mb_addr a;
    char *why = NULL;
    if (!mb_parse_address(address, &d, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    static const char *const DT[] = {[MB_BOOL] = "bool",   [MB_I16] = "int16",  [MB_U16] = "uint16",
                                     [MB_I32] = "int32",   [MB_U32] = "uint32", [MB_I64] = "int64",
                                     [MB_U64] = "uint64",  [MB_F32] = "float",  [MB_F64] = "double",
                                     [MB_STRING] = "string"};
    pi->datatype = DT[a.type];
    pi->numeric = a.type != MB_STRING && a.type != MB_BOOL;
    pi->integral = a.type != MB_F32 && a.type != MB_F64;
    pi->writable = a.table == MB_COIL || a.table == MB_HR;
    return true;
}

static bool probe_s7(const cJSON *config, const char *address, point_info *pi, gw_err *err) {
    (void)config;
    s7_addr a;
    char *why = NULL;
    if (!s7_parse_address(address, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    pi->datatype = s7_datatype(&a);
    pi->numeric = s7_is_numeric(&a);
    pi->integral = s7_is_integral(&a);
    pi->writable = !s7_not_writable(&a);
    return true;
}

/* s7plus: symbols are typed by the PLC, which only a live connection can ask, so the
 * datatype comes from the point (default double) and the PLC decides what it takes. */
static bool probe_symbolic(const cJSON *config, const char *address, point_info *pi, gw_err *err) {
    (void)config;
    (void)address;
    (void)err;
    pi->datatype = NULL; /* from the point */
    pi->writable = true;
    return true;
}

typedef struct {
    const char *type, *root;
    bool (*probe)(const cJSON *config, const char *address, point_info *pi, gw_err *err);
} profile;

static const profile PROFILES[] = {
    {"modbus-to-opcua", "Modbus", probe_modbus},
    {"s7-to-opcua", "S7", probe_s7},
    {"s7plus-to-opcua", "S7", probe_symbolic},
};

static const profile *profile_of(const char *type) {
    for (size_t i = 0; i < sizeof PROFILES / sizeof *PROFILES; i++)
        if (gw_str_eq(PROFILES[i].type, type)) return &PROFILES[i];
    return &PROFILES[0];
}

static bool parse_point(gw_gateway *gw, const char *type, const char *conn, const cJSON *p, point_info *pi, gw_err *err) {
    gw_conn *c = gw_conn_find(gw, conn);
    if (!profile_of(type)->probe(c ? gw_conn_config(c) : NULL, gw_json_str(p, "address", ""), pi, err)) return false;
    if (!pi->datatype) {
        const char *dt = gw_json_str(p, "datatype", "double");
        pi->datatype = dt;
        pi->numeric = strcmp(dt, "bool") && strcmp(dt, "string") && strcmp(dt, "datetime") && strcmp(dt, "json") &&
                      strcmp(dt, "bytes") && strcmp(dt, "guid") && !strchr(dt, '[');
        pi->integral = gw_starts_with(dt, "int") || gw_starts_with(dt, "uint");
    }
    return true;
}

/* The tag datatype of a point: given, else from the address (double when transformed). */
static const char *datatype_of(const cJSON *p, const point_info *pi) {
    const char *dt = gw_json_str(p, "datatype", NULL);
    if (dt) return dt;
    if (transformed(p) && pi->numeric) return "double";
    return pi->datatype;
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
        bool writable = gw_json_bool(p, "writable", false);
        gw_err e = {0};
        if (!gw_conn_validate_address(c, address, GW_ADDR_SOURCE, &e) ||
            (writable && !gw_conn_validate_address(c, address, GW_ADDR_TARGET, &e))) {
            ok = gw_fail_ptr(err, "invalid_bridge", 422, ptr, e.message ? e.message : "invalid address",
                             "point '%s': %s", name, e.message ? e.message : "invalid address");
            gw_err_clear(&e);
            break;
        }
        point_info pi = {0};
        parse_point(gw, gw_json_str(spec, "type", ""), conn, p, &pi, &e);
        gw_err_clear(&e);
        if (transformed(p) && !pi.numeric) {
            ok = gw_fail_ptr(err, "invalid_bridge", 422, ptr, "scale/offset need a numeric type",
                             "point '%s': scale and offset apply to numeric values only", name);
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

/* ------------------------------------------------------------ items */

static cJSON *tag_spec(gw_bridge *b, const cJSON *p, const point_info *pi) {
    cJSON *spec = cJSON_CreateObject();
    cJSON_AddStringToObject(spec, "datatype", datatype_of(p, pi));
    bool w = gw_json_bool(p, "writable", false) && pi->writable;
    cJSON_AddStringToObject(spec, "access", w ? "readwrite" : "read");
    static const char *const COPY[] = {"unit", "description", "eu_range", NULL};
    for (size_t i = 0; COPY[i]; i++) {
        const cJSON *v = cJSON_GetObjectItem(p, COPY[i]);
        if (v) cJSON_AddItemToObject(spec, COPY[i], cJSON_Duplicate(v, true));
    }
    (void)b;
    return spec;
}

static bool add_item(gw_bridge *b, gw_bitem *it, const cJSON *p, gw_err *err) {
    point_info pi = {0};
    if (!parse_point(b->gw, b->type->type, gw_bridge_src_conn(b), p, &pi, err)) return false;
    mpoint *mp = calloc(1, sizeof *mp);
    mp->address = strdup(gw_json_str(p, "address", ""));
    mp->transform = transformed(p);
    mp->scale = gw_json_num(p, "scale", 1);
    mp->offset = gw_json_num(p, "offset", 0);
    mp->writable = gw_json_bool(p, "writable", false);
    mp->integral = pi.integral;
    it->data = mp;
    cJSON *vals = cJSON_CreateObject();
    cJSON_AddStringToObject(vals, "root", gw_json_str(b->target, "root", profile_of(b->type->type)->root));
    cJSON_AddStringToObject(vals, "connector", gw_bridge_src_conn(b));
    cJSON_AddStringToObject(vals, "name", it->key);
    char *missing = NULL;
    gw_strv segs = gw_bridge_expand(gw_json_str(b->target, "name_template", DEFAULT_TEMPLATE), vals, &missing);
    free(missing);
    cJSON_Delete(vals);
    const gw_mapped *m = gw_bridge_assign(b, it->key, &segs);
    gw_strv_free(&segs);
    cJSON *spec = tag_spec(b, p, &pi);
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
    if (mp->transform) {
        cJSON_AddNumberToObject(it->meta, "scale", mp->scale);
        cJSON_AddNumberToObject(it->meta, "offset", mp->offset);
    }
    cJSON_Delete(spec);
    return true;
}

static void item_free(void *data) {
    mpoint *mp = data;
    if (!mp) return;
    free(mp->address);
    free(mp);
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
    mbi *t = b->st;
    t->inflight = false;
    if (op->err.code) {
        t->poll_errors++;
        return; /* the connector reports its own state; connectors_changed marks the tags */
    }
    for (size_t i = 0; i < pc->keys.n && i < op->nvalues; i++) {
        gw_bitem *it = gw_bridge_item(b, pc->keys.v[i]);
        if (!it || it->missing_since) continue;
        const mpoint *mp = it->data;
        gw_value *v = &op->values[i];
        if (mp->transform && cJSON_IsNumber(v->value))
            gw_value_set(v, cJSON_CreateNumber(v->value->valuedouble * mp->scale + mp->offset));
        gw_value_stamp(v);
        gw_bridge_feed(b, it, v);
    }
}

static void poll_now(gw_bridge *b) {
    mbi *t = b->st;
    if (t->inflight || !b->running || !gw_bridge_connector_active(b, gw_bridge_src_conn(b))) return;
    gw_op *op = gw_op_new(GW_OP_READ, NULL, NULL);
    poll_ctx *pc = calloc(1, sizeof *pc);
    gw_strv keys = gw_map_keys_sorted(b->items);
    for (size_t i = 0; i < keys.n; i++) {
        gw_bitem *it = gw_map_get(b->items, keys.v[i]);
        if (it->missing_since) continue;
        gw_strv_push(&pc->keys, it->key);
        gw_strv_push(&op->addresses, ((mpoint *)it->data)->address);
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
    return it && it->data && ((mpoint *)it->data)->writable;
}

typedef struct {
    uint64_t token;
} wb_ctx;

static void wb_done(gw_bridge *b, void *ctx, gw_op *op) {
    wb_ctx *w = ctx;
    if (b) gw_bridge_write_done(b, w->token, !op->err.code, op->err.message);
    if (b && !op->err.code) poll_now(b); /* read the register back rather than wait for the next poll */
}

static void deliver_write(gw_bridge *b, gw_bitem *it, const gw_value *rec, uint64_t token) {
    const mpoint *mp = it->data;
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
    mbi *t = calloc(1, sizeof *t);
    t->b = b;
    b->st = t;
}

static void setup(gw_bridge *b) {
    mbi *t = b->st;
    cJSON *found = cJSON_CreateObject();
    const cJSON *p;
    cJSON_ArrayForEach(p, points(b->spec))
        cJSON_AddItemToObject(found, gw_json_str(p, "name", ""), cJSON_Duplicate(p, true));
    gw_bridge_reconcile(b, found, NULL, NULL);
    cJSON_Delete(found);
    const cJSON *src = cJSON_GetObjectItem(b->spec, "source");
    gw_conn *c = gw_conn_find(b->gw, gw_bridge_src_conn(b));
    double iv = gw_json_num(src, "poll_interval_ms", gw_json_num(c ? gw_conn_config(c) : NULL, "poll_interval_ms", 1000));
    uid_ref *u = malloc(sizeof *u);
    *u = (uid_ref){b->gw, b->uid};
    t->timer = gw_loop_timer(b->gw->loop, 0, (int64_t)iv, tick, u, free);
    gw_bridge_health(b);
}

static void teardown(gw_bridge *b) {
    mbi *t = b->st;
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

const gw_bridge_type gw_bridge_mb_in = {
    .type = "modbus-to-opcua",
    .source_kinds = {"modbus", NULL},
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
    .connectors_changed = connectors_changed,
    .forward = forward,
    .deliver_write = deliver_write,
    .write_allowed = write_allowed,
};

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
    .mark_missing = mark_missing,
    .item_free = item_free,
    .connectors_changed = connectors_changed,
    .forward = forward,
    .deliver_write = deliver_write,
    .write_allowed = write_allowed,
};

const gw_bridge_type gw_bridge_s7plus_in = {
    .type = "s7plus-to-opcua",
    .source_kinds = {"s7plus", NULL},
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
    .connectors_changed = connectors_changed,
    .forward = forward,
    .deliver_write = deliver_write,
    .write_allowed = write_allowed,
};
