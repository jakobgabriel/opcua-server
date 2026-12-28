/* unitronics-to-opcua: a declared list of Unitronics PLC points as OPC UA variables (spec
 * unitronics-connector, "PLC point bridge").
 *
 * PCOM cannot browse a PLC, so the items are the configured points: each point {name, address, ...}
 * becomes a bridge-owned tag named by target.name_template. The runtime polls them at their rates,
 * and the unitronics kind batches a read into as few requests as the addresses allow. Values pass the
 * bridge pipeline (deadband, min_interval_ms) into the tags.
 *
 * Points may carry a linear transform (value = raw * scale + offset) and are writable from OPC UA
 * when they set writable: true (not inputs, timers, counters and system floats); a write is
 * transformed back and rounded for integer types. */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bridge.h"
#include "gw_unitronics.h"

static const char *const PLACEHOLDERS[] = {"root", "connector", "name", NULL};
#define DEFAULT_TEMPLATE "{root}/{connector}/{name}"

typedef struct {
    char *address;
    double scale, offset;
    bool transform, writable, integral; /* integral: the type holds integers */
} spoint;

/* ------------------------------------------------------------ points */

static const cJSON *points(const cJSON *spec) {
    return cJSON_GetObjectItem(cJSON_GetObjectItem(spec, "source"), "points");
}

static bool transformed(const cJSON *p) {
    return cJSON_GetObjectItem(p, "scale") || cJSON_GetObjectItem(p, "offset");
}

/* The tag datatype of a point: given, else from the address type (double when transformed). */
static const char *datatype_of(const cJSON *p, const un_addr *a) {
    const char *dt = gw_json_str(p, "datatype", NULL);
    if (dt) return dt;
    if (transformed(p) && a->type != UN_BOOL) return "double";
    switch (a->type) {
    case UN_BOOL: return "bool";
    case UN_I16: return "int16";
    case UN_U16: return "uint16";
    case UN_I32: return "int32";
    case UN_U32: return "uint32";
    case UN_F32: return "float";
    }
    return "double";
}

static bool parse_point(const cJSON *p, un_addr *a, gw_err *err) {
    const char *address = gw_json_str(p, "address", "");
    char *why = NULL;
    if (!un_parse_address(address, a, &why)) {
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
        bool writable = gw_json_bool(p, "writable", false);
        gw_err e = {0};
        if (!gw_conn_validate_address(c, address, GW_ADDR_SOURCE, &e) ||
            (writable && !gw_conn_validate_address(c, address, GW_ADDR_TARGET, &e))) {
            ok = gw_fail_ptr(err, "invalid_bridge", 422, ptr, e.message ? e.message : "invalid address",
                             "point '%s': %s", name, e.message ? e.message : "invalid address");
            gw_err_clear(&e);
            break;
        }
        un_addr a;
        parse_point(p, &a, &e);
        gw_err_clear(&e);
        if (transformed(p) && a.type == UN_BOOL) {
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

/* ------------------------------------------------------------ items */

static cJSON *tag_spec(gw_bridge *b, const cJSON *p, const un_addr *a) {
    cJSON *spec = cJSON_CreateObject();
    cJSON_AddStringToObject(spec, "datatype", datatype_of(p, a));
    bool w = gw_bridge_point_writable(b, p, true) && !un_why_readonly(a);
    cJSON_AddStringToObject(spec, "access", w ? "readwrite" : "read");
    static const char *const COPY[] = {"unit", "description", "eu_range", NULL};
    for (size_t i = 0; COPY[i]; i++) {
        const cJSON *v = cJSON_GetObjectItem(p, COPY[i]);
        if (v) cJSON_AddItemToObject(spec, COPY[i], cJSON_Duplicate(v, true));
    }
    return spec;
}

static bool add_item(gw_bridge *b, gw_bitem *it, const cJSON *p, gw_err *err) {
    un_addr a;
    if (!parse_point(p, &a, err)) return false;
    spoint *sp = calloc(1, sizeof *sp);
    sp->address = strdup(gw_json_str(p, "address", ""));
    sp->transform = transformed(p);
    sp->scale = gw_json_num(p, "scale", 1);
    sp->offset = gw_json_num(p, "offset", 0);
    sp->writable = gw_bridge_point_writable(b, p, false);
    sp->integral = a.type != UN_F32;
    it->data = sp;
    cJSON *vals = cJSON_CreateObject();
    cJSON_AddStringToObject(vals, "root", gw_json_str(b->target, "root", "Unitronics"));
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
        if (!gw_bridge_replace_tag(b, tag->name, cJSON_Duplicate(spec, true), &e))
            gw_bridge_warn(b, "tag_failed", tag->name, "%s", e.message ? e.message : "cannot replace the tag");
        gw_err_clear(&e);
    }
    it->target = strdup(m->name);
    it->meta = cJSON_Duplicate(spec, true);
    cJSON_AddStringToObject(it->meta, "address", sp->address);
    if (sp->transform) {
        cJSON_AddNumberToObject(it->meta, "scale", sp->scale);
        cJSON_AddNumberToObject(it->meta, "offset", sp->offset);
    }
    cJSON_Delete(spec);
    return true;
}

static void item_free(void *data) {
    spoint *sp = data;
    if (!sp) return;
    free(sp->address);
    free(sp);
}

/* A changed point (same name) after a bridge update is re-created by the runtime;
 * nothing to carry over here. */
static void mark_missing(gw_bridge *b, gw_bitem *it) { gw_bridge_mark_tag(b, it->target, GW_Q_BAD, "BadNodeIdUnknown"); }
static void remove_item(gw_bridge *b, gw_bitem *it) { gw_bridge_delete_tag(b, it->target); }

/* ------------------------------------------------------------ data and write-back */

static gw_poll_point poll_point(const gw_bitem *it) {
    const spoint *sp = it->data;
    return (gw_poll_point){sp->address, sp->transform, sp->scale, sp->offset};
}

static bool forward(gw_bridge *b, gw_bitem *it, const gw_value *rec, uint64_t token, gw_err *err) {
    (void)token;
    (void)err;
    if (gw_bridge_find_tag(b, it->target)) gw_bridge_write_tag(b, it->target, rec);
    return true;
}

static bool write_allowed(gw_bridge *b, const char *key) {
    gw_bitem *it = gw_bridge_item(b, key);
    return it && it->data && ((spoint *)it->data)->writable;
}

typedef struct {
    uint64_t token;
} wb_ctx;

static void wb_done(gw_bridge *b, void *ctx, gw_op *op) {
    wb_ctx *w = ctx;
    if (b) gw_bridge_write_done(b, w->token, !op->err.code, op->err.message);
}

static void deliver_write(gw_bridge *b, gw_bitem *it, const gw_value *rec, uint64_t token) {
    const spoint *sp = it->data;
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    op->address = strdup(sp->address);
    gw_value_copy(&op->value, rec);
    if (sp->transform && cJSON_IsNumber(rec->value)) {
        double raw = (rec->value->valuedouble - sp->offset) / sp->scale;
        if (sp->integral) raw = round(raw);
        gw_value_set(&op->value, cJSON_CreateNumber(raw));
    }
    wb_ctx *w = calloc(1, sizeof *w);
    w->token = token;
    gw_bridge_run(b, gw_bridge_src_conn(b), op, wb_done, w, free);
}

/* ------------------------------------------------------------ lifecycle */

static void setup(gw_bridge *b) {
    cJSON *found = cJSON_CreateObject();
    const cJSON *p;
    cJSON_ArrayForEach(p, points(b->spec))
        cJSON_AddItemToObject(found, gw_json_str(p, "name", ""), cJSON_Duplicate(p, true));
    gw_bridge_reconcile(b, found, NULL, NULL);
    cJSON_Delete(found);
    gw_bridge_health(b);
}

const gw_bridge_type gw_bridge_unitronics_in = {
    .type = "unitronics-to-opcua",
    .source_kinds = {"unitronics", NULL},
    .owns_tags = true,
    .sanitize = GW_SAN_TAG,
    .placeholders = PLACEHOLDERS,
    .default_template = DEFAULT_TEMPLATE,
    .validate = validate,
    .setup = setup,
    .add_item = add_item,
    .remove_item = remove_item,
    .mark_missing = mark_missing,
    .item_free = item_free,
    .poll_point = poll_point,
    .forward = forward,
    .deliver_write = deliver_write,
    .write_allowed = write_allowed,
};
