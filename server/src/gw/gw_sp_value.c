/* Sparkplug B metric values and properties; see gw_sp_value.h. */
#define _GNU_SOURCE
#include "gw_sp_value.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_sp_codec.h"
#include "gw_util.h"

/* ---------------------------------------------------------------- helpers */

static int int_bits(int t) {
    switch (t) {
    case GW_SP_INT8: case GW_SP_UINT8: return 8;
    case GW_SP_INT16: case GW_SP_UINT16: return 16;
    case GW_SP_INT32: case GW_SP_UINT32: return 32;
    case GW_SP_INT64: case GW_SP_UINT64: return 64;
    default: return 0;
    }
}

static bool is_unsigned(int t) { return t >= GW_SP_UINT8 && t <= GW_SP_UINT64; }

/* Signed ints travel in unsigned fields; accept both 2^bits and 2^32/2^64 wrapping. */
static int64_t to_signed(uint64_t v, int bits) {
    if (bits == 64) return (int64_t)v;
    if (v >= (1ull << 31)) return (int64_t)v - (int64_t)(1ull << 32); /* sign-extended into 32 bits (Tahu) */
    if (v >= (1ull << (bits - 1))) return (int64_t)v - (int64_t)(1ull << bits);
    return (int64_t)v;
}

static uint64_t to_unsigned(int64_t v, int bits) {
    if (v < 0) return bits == 64 ? (uint64_t)v : (uint64_t)(v + (int64_t)(1ull << 32));
    return (uint64_t)v;
}

bool gw_spv_int_fits(double d) { return d >= -9223372036854775808.0 && d < 18446744073709551616.0; }

/* The field bits of integer d (in range: gw_spv_int_fits) for an integer type of `bits` bits. */
static uint64_t int_field_bits(double d, int bits) {
    return d >= 9223372036854775808.0 ? (uint64_t)d : to_unsigned((int64_t)d, bits);
}

/* Encoding allocates from the arena; running out of memory there is fatal, as for cJSON. */
static void *need(void *p) {
    if (!p) abort();
    return p;
}
static void *ar_alloc(gw_spm_arena *a, size_t n) { return need(gw_spm_alloc(a, n)); }
static void *ar_array(gw_spm_arena *a, size_t n, size_t size) {
    if (size && n > SIZE_MAX / size) abort();
    return ar_alloc(a, n * size);
}
static char *ar_str(gw_spm_arena *a, const char *s) { return need(gw_spm_str(a, s)); }
static char *ar_json(gw_spm_arena *a, const cJSON *v) { /* a non-string value as JSON text */
    char *s = gw_json_print(v);
    char *d = ar_str(a, s);
    free(s);
    return d;
}

bool gw_spv_num_of(const cJSON *v, double *out) {
    if (cJSON_IsNumber(v)) *out = v->valuedouble;
    else if (cJSON_IsBool(v)) *out = cJSON_IsTrue(v) ? 1 : 0;
    else if (cJSON_IsString(v)) {
        char *end;
        *out = strtod(v->valuestring, &end);
        if (end == v->valuestring || *end) return false;
    } else return false;
    return true;
}

bool gw_spv_truthy(const cJSON *v) {
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v);
    if (cJSON_IsNumber(v)) return v->valuedouble != 0;
    if (cJSON_IsString(v)) return *v->valuestring;
    if (cJSON_IsArray(v) || cJSON_IsObject(v)) return v->child != NULL;
    return false;
}

static cJSON *int_json(int64_t v) { return cJSON_CreateNumber((double)v); }
static cJSON *uint_json(uint64_t v) { return cJSON_CreateNumber((double)v); }

cJSON *gw_spv_ts_json(int64_t ms) {
    if (!ms) return cJSON_CreateNull();
    char buf[32];
    return cJSON_CreateString(gw_ts_format(ms, buf));
}

/* An int/long field of a value of type t (DataSet cells and properties). */
static cJSON *int_field(uint64_t u, int t, bool is_long) {
    if (is_long && t == GW_SP_DATETIME) return gw_spv_ts_json((int64_t)u);
    return int_bits(t) && !is_unsigned(t) ? int_json(to_signed(u, int_bits(t))) : uint_json(u);
}

/* ---------------------------------------------------------------- decoding values */

static cJSON *dataset_json(const gw_spm_dataset *ds) {
    cJSON *o = cJSON_CreateObject();
    cJSON *cols = cJSON_AddArrayToObject(o, "columns"), *types = cJSON_AddArrayToObject(o, "types"),
          *rows = cJSON_AddArrayToObject(o, "rows");
    for (size_t i = 0; i < ds->n_columns; i++) cJSON_AddItemToArray(cols, cJSON_CreateString(ds->columns[i]));
    for (size_t i = 0; i < ds->n_types; i++) cJSON_AddItemToArray(types, cJSON_CreateString(gw_sp_type_name((int)ds->types[i])));
    for (size_t r = 0; r < ds->n_rows; r++) {
        cJSON *row = cJSON_CreateArray();
        const gw_spm_row *rw = &ds->rows[r];
        for (size_t c = 0; c < rw->n && c < ds->n_types; c++) {
            const gw_spm_value *el = &rw->elements[c];
            int t = (int)ds->types[c];
            cJSON *v;
            switch (el->kind) {
            case GW_SPV_INT: v = int_field(el->i, t, false); break;
            case GW_SPV_LONG: v = int_field(el->l, t, true); break;
            case GW_SPV_FLOAT: v = gw_json_float(el->f); break;
            case GW_SPV_DOUBLE: v = gw_json_float(el->d); break;
            case GW_SPV_BOOL: v = cJSON_CreateBool(el->b); break;
            case GW_SPV_STRING: v = cJSON_CreateString(el->s); break;
            default: v = cJSON_CreateNull(); break;
            }
            cJSON_AddItemToArray(row, v);
        }
        cJSON_AddItemToArray(rows, row);
    }
    return o;
}

static cJSON *template_json(const gw_spm_template *t) {
    cJSON *o = cJSON_CreateObject();
    for (size_t i = 0; i < t->n_metrics; i++) {
        const gw_spm_metric *m = &t->metrics[i];
        const char *name = m->name ? m->name : "";
        cJSON_DeleteItemFromObject(o, name);
        cJSON_AddItemToObject(o, name, m->is_null ? cJSON_CreateNull() : gw_spv_decode(m, m->has_datatype ? (int)m->datatype : -1));
    }
    return o;
}

cJSON *gw_spv_decode(const gw_spm_metric *m, int t) {
    const gw_spm_value *v = &m->v;
    if (m->is_null || v->kind == GW_SPV_NONE || t < 0) return cJSON_CreateNull();
    int bits = int_bits(t);
    switch (v->kind) {
    case GW_SPV_INT:
        if (bits) return is_unsigned(t) ? uint_json(v->i) : int_json(to_signed(v->i, bits));
        if (t == GW_SP_FLOAT || t == GW_SP_DOUBLE) return gw_json_float(v->i);
        if (t == GW_SP_BOOLEAN) return cJSON_CreateBool(v->i != 0);
        return uint_json(v->i);
    case GW_SPV_LONG:
        if (t == GW_SP_DATETIME) return gw_spv_ts_json((int64_t)v->l);
        if (bits) return is_unsigned(t) ? uint_json(v->l) : int_json(to_signed(v->l, bits));
        return uint_json(v->l);
    case GW_SPV_FLOAT: return gw_json_float(v->f);
    case GW_SPV_DOUBLE: return gw_json_float(v->d);
    case GW_SPV_BOOL: return cJSON_CreateBool(v->b);
    case GW_SPV_STRING: return cJSON_CreateString(v->s ? v->s : "");
    case GW_SPV_BYTES:
        if (gw_spv_is_array(t)) return gw_spv_array_decode(t, v->bytes.data, v->bytes.len);
        {
            char *b = gw_base64_encode(v->bytes.data, v->bytes.len, false);
            cJSON *s = cJSON_CreateString(b);
            free(b);
            return s;
        }
    case GW_SPV_DATASET: return dataset_json(v->ds);
    case GW_SPV_TEMPLATE: return template_json(v->tp);
    default: return cJSON_CreateNull();
    }
}

/* ---------------------------------------------------------------- encoding values */

static int infer_type(const cJSON *v) {
    if (cJSON_IsBool(v)) return GW_SP_BOOLEAN;
    if (cJSON_IsNumber(v)) return gw_json_is_float(v) ? GW_SP_DOUBLE : GW_SP_INT64;
    if (cJSON_IsObject(v)) return GW_SP_TEMPLATE;
    return GW_SP_STRING;
}

static bool encode_cell(gw_spm_arena *a, gw_spm_value *el, int t, const cJSON *v, size_t r, size_t c, char **why) {
    double d = 0;
    if (int_bits(t) || t == GW_SP_FLOAT || t == GW_SP_DOUBLE) {
        if (!gw_spv_num_of(v, &d)) {
            *why = gw_printf("row %zu column %zu is not a number", r, c);
            return false;
        }
    }
    if (int_bits(t)) {
        if (!gw_spv_int_fits(d)) {
            *why = gw_printf("row %zu column %zu is out of range", r, c);
            return false;
        }
        uint64_t u = int_field_bits(d, int_bits(t));
        if (int_bits(t) == 64) el->kind = GW_SPV_LONG, el->l = u;
        else el->kind = GW_SPV_INT, el->i = (uint32_t)u;
    } else if (t == GW_SP_FLOAT) {
        el->kind = GW_SPV_FLOAT, el->f = (float)d;
    } else if (t == GW_SP_DOUBLE) {
        el->kind = GW_SPV_DOUBLE, el->d = d;
    } else if (t == GW_SP_BOOLEAN) {
        el->kind = GW_SPV_BOOL, el->b = gw_spv_truthy(v);
    } else if (t == GW_SP_DATETIME) {
        int64_t ms;
        if (!gw_ts_parse(v, &ms)) {
            *why = gw_printf("row %zu column %zu is not a timestamp", r, c);
            return false;
        }
        el->kind = GW_SPV_LONG, el->l = (uint64_t)ms;
    } else {
        el->kind = GW_SPV_STRING;
        el->s = cJSON_IsString(v) ? ar_str(a, v->valuestring) : ar_json(a, v);
    }
    return true;
}

static bool encode_dataset(gw_spm_arena *a, gw_spm_dataset *ds, const cJSON *doc, char **why) {
    const cJSON *cols = cJSON_GetObjectItem(doc, "columns");
    if (!cJSON_IsObject(doc) || !cJSON_IsArray(cols)) {
        *why = strdup("a DataSet value is {columns, types, rows}");
        return false;
    }
    const cJSON *types = cJSON_GetObjectItem(doc, "types");
    size_t nc = (size_t)cJSON_GetArraySize(cols);
    ds->has_num_of_columns = true;
    ds->num_of_columns = nc;
    ds->n_columns = ds->n_types = nc;
    ds->columns = ar_array(a, nc, sizeof(char *));
    ds->types = ar_array(a, nc, sizeof(uint32_t));
    for (size_t i = 0; i < nc; i++) {
        const cJSON *c = cJSON_GetArrayItem(cols, (int)i);
        ds->columns[i] = cJSON_IsString(c) ? ar_str(a, c->valuestring) : ar_json(a, c);
        const cJSON *tn = cJSON_GetArrayItem(types, (int)i);
        int code = cJSON_IsString(tn) ? gw_sp_type_code(tn->valuestring) : GW_SP_STRING;
        if (code < 0) {
            *why = gw_printf("unknown DataSet column type '%s'", tn->valuestring);
            return false;
        }
        ds->types[i] = (uint32_t)code;
    }
    const cJSON *rows = cJSON_GetObjectItem(doc, "rows");
    ds->n_rows = (size_t)cJSON_GetArraySize(rows);
    ds->rows = ar_array(a, ds->n_rows, sizeof *ds->rows);
    for (size_t r = 0; r < ds->n_rows; r++) {
        const cJSON *row = cJSON_GetArrayItem(rows, (int)r);
        gw_spm_row *rw = &ds->rows[r];
        size_t ne = (size_t)cJSON_GetArraySize(row);
        rw->n = ne > nc ? nc : ne;
        rw->elements = ar_array(a, rw->n, sizeof *rw->elements);
        for (size_t c = 0; c < rw->n; c++)
            if (!encode_cell(a, &rw->elements[c], (int)ds->types[c], cJSON_GetArrayItem(row, (int)c), r, c, why))
                return false;
    }
    return true;
}

static bool encode_template(gw_spm_arena *a, gw_spm_value *out, const cJSON *v, char **why) {
    if (!cJSON_IsObject(v)) {
        *why = strdup("a Template value is an object of member values");
        return false;
    }
    gw_spm_template *tp = ar_alloc(a, sizeof *tp);
    tp->n_metrics = (size_t)cJSON_GetArraySize(v);
    tp->metrics = ar_array(a, tp->n_metrics, sizeof *tp->metrics);
    size_t i = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, v) {
        gw_spm_metric *sub = &tp->metrics[i++];
        sub->name = ar_str(a, it->string);
        if (!gw_spv_encode(a, sub, infer_type(it), it, why)) return false;
    }
    out->kind = GW_SPV_TEMPLATE;
    out->tp = tp;
    return true;
}

bool gw_spv_encode(gw_spm_arena *a, gw_spm_metric *m, int t, const cJSON *v, char **why) {
    gw_spm_value *out = &m->v;
    m->has_datatype = true;
    m->datatype = (uint32_t)t;
    if (!v || cJSON_IsNull(v)) {
        m->is_null = true;
        return true;
    }
    double d;
    int bits = int_bits(t);
    if (bits) {
        if (!gw_spv_num_of(v, &d) || d != floor(d)) {
            *why = gw_printf("%s needs an integer", gw_sp_type_name(t));
            return false;
        }
        if (!gw_spv_int_fits(d)) {
            *why = gw_printf("%s value %g is out of range", gw_sp_type_name(t), d);
            return false;
        }
        uint64_t u = int_field_bits(d, bits);
        if (bits == 64) out->kind = GW_SPV_LONG, out->l = u;
        else out->kind = GW_SPV_INT, out->i = (uint32_t)u;
        return true;
    }
    switch (t) {
    case GW_SP_FLOAT:
    case GW_SP_DOUBLE:
        if (!gw_spv_num_of(v, &d)) {
            *why = gw_printf("%s needs a number", gw_sp_type_name(t));
            return false;
        }
        if (t == GW_SP_FLOAT) out->kind = GW_SPV_FLOAT, out->f = (float)d;
        else out->kind = GW_SPV_DOUBLE, out->d = d;
        return true;
    case GW_SP_BOOLEAN: out->kind = GW_SPV_BOOL, out->b = gw_spv_truthy(v); return true;
    case GW_SP_STRING:
    case GW_SP_TEXT:
    case GW_SP_UUID:
        out->kind = GW_SPV_STRING;
        out->s = cJSON_IsString(v) ? ar_str(a, v->valuestring) : ar_json(a, v);
        return true;
    case GW_SP_DATETIME: {
        int64_t ms;
        if (!gw_ts_parse(v, &ms)) {
            char *s = gw_json_print(v);
            *why = gw_printf("%s is not a timestamp", s);
            free(s);
            return false;
        }
        out->kind = GW_SPV_LONG, out->l = (uint64_t)ms;
        return true;
    }
    case GW_SP_BYTES: {
        size_t n = 0;
        uint8_t *b = cJSON_IsString(v) ? gw_base64_decode(v->valuestring, &n, false) : NULL;
        if (!b) {
            *why = strdup("Bytes needs a base64 string");
            return false;
        }
        out->kind = GW_SPV_BYTES;
        out->bytes.data = (uint8_t *)need(gw_spm_strn(a, b, n));
        out->bytes.len = n;
        free(b);
        return true;
    }
    case GW_SP_DATASET:
        out->kind = GW_SPV_DATASET;
        out->ds = ar_alloc(a, sizeof *out->ds);
        return encode_dataset(a, out->ds, v, why);
    case GW_SP_TEMPLATE: return encode_template(a, out, v, why);
    default:
        if (gw_spv_is_array(t)) {
            if (!cJSON_IsArray(v)) {
                *why = gw_printf("%s needs a list", gw_sp_type_name(t));
                return false;
            }
            size_t n = 0;
            uint8_t *b = gw_spv_array_encode(a, t, v, &n, why);
            if (!b) return false;
            out->kind = GW_SPV_BYTES;
            out->bytes.data = b;
            out->bytes.len = n;
            return true;
        }
        *why = gw_printf("cannot encode Sparkplug datatype %s", gw_sp_type_name(t));
        return false;
    }
}

/* ---------------------------------------------------------------- properties */

cJSON *gw_spv_props_json(const gw_spm_pset *ps) {
    cJSON *o = cJSON_CreateObject();
    if (!ps) return o;
    for (size_t i = 0; i < ps->n_keys && i < ps->n_values; i++) {
        const gw_spm_pvalue *pv = &ps->values[i];
        int t = pv->has_type ? (int)pv->type : -1;
        cJSON *v;
        if (pv->is_null) {
            v = cJSON_CreateNull();
        } else {
            switch (pv->v.kind) {
            case GW_SPV_INT: v = int_field(pv->v.i, t, false); break;
            case GW_SPV_LONG: v = int_field(pv->v.l, t, true); break;
            case GW_SPV_FLOAT: v = gw_json_float(pv->v.f); break;
            case GW_SPV_DOUBLE: v = gw_json_float(pv->v.d); break;
            case GW_SPV_BOOL: v = cJSON_CreateBool(pv->v.b); break;
            case GW_SPV_STRING: v = cJSON_CreateString(pv->v.s); break;
            case GW_SPV_PSET: v = gw_spv_props_json(pv->v.ps); break;
            case GW_SPV_PSETLIST:
                v = cJSON_CreateArray();
                for (size_t j = 0; j < pv->v.psl->n; j++) cJSON_AddItemToArray(v, gw_spv_props_json(&pv->v.psl->sets[j]));
                break;
            default: v = cJSON_CreateNull(); break;
            }
        }
        cJSON_DeleteItemFromObject(o, ps->keys[i]);
        cJSON_AddItemToObject(o, ps->keys[i], v);
    }
    return o;
}

gw_spm_pset *gw_spv_props_encode(gw_spm_arena *a, const cJSON *props) {
    gw_spm_pset *ps = ar_alloc(a, sizeof *ps);
    size_t n = (size_t)cJSON_GetArraySize(props), i = 0;
    ps->n_keys = ps->n_values = n;
    ps->keys = ar_array(a, n, sizeof(char *));
    ps->values = ar_array(a, n, sizeof *ps->values);
    const cJSON *v;
    cJSON_ArrayForEach(v, props) {
        gw_spm_pvalue *pv = &ps->values[i];
        ps->keys[i++] = ar_str(a, v->string);
        pv->has_type = true;
        if (cJSON_IsNull(v)) {
            pv->type = GW_SP_STRING;
            pv->is_null = true;
        } else if (cJSON_IsBool(v)) {
            pv->type = GW_SP_BOOLEAN;
            pv->v.kind = GW_SPV_BOOL, pv->v.b = cJSON_IsTrue(v);
        } else if (cJSON_IsNumber(v) && !gw_json_is_float(v) && v->valuedouble >= -9223372036854775808.0 &&
                   v->valuedouble < 9223372036854775808.0) {
            double d = v->valuedouble;
            if (d >= -2147483648.0 && d < 2147483648.0) {
                pv->type = GW_SP_INT32;
                pv->v.kind = GW_SPV_INT, pv->v.i = (uint32_t)to_unsigned((int64_t)d, 32);
            } else {
                pv->type = GW_SP_INT64;
                pv->v.kind = GW_SPV_LONG, pv->v.l = to_unsigned((int64_t)d, 64);
            }
        } else if (cJSON_IsNumber(v)) {
            pv->type = GW_SP_DOUBLE;
            pv->v.kind = GW_SPV_DOUBLE, pv->v.d = v->valuedouble;
        } else if (cJSON_IsObject(v)) {
            pv->type = GW_SP_PROPERTYSET;
            pv->v.kind = GW_SPV_PSET, pv->v.ps = gw_spv_props_encode(a, v);
        } else {
            pv->type = GW_SP_STRING;
            pv->v.kind = GW_SPV_STRING;
            pv->v.s = cJSON_IsString(v) ? ar_str(a, v->valuestring) : ar_json(a, v);
        }
    }
    return ps;
}
