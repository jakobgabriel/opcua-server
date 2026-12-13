/* Sparkplug B 3.0 codec; see gw_sp_codec.h. Encoding rules (Sparkplug B 3.0,
 * as Eclipse Tahu writes them): signed integers travel in unsigned fields (both wrappings are
 * accepted), arrays are packed little-endian, BooleanArray carries a 4-byte
 * count and MSB-first bits, StringArray NUL-terminated strings. */
#define _GNU_SOURCE
#include "gw_sp_codec.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"
#include "sparkplug/sparkplug_b.pb-c.h"

typedef Org__Eclipse__Tahu__Protobuf__Payload SpPayload;
typedef Org__Eclipse__Tahu__Protobuf__Payload__Metric SpMetric;
typedef Org__Eclipse__Tahu__Protobuf__Payload__PropertySet SpPropSet;
typedef Org__Eclipse__Tahu__Protobuf__Payload__PropertySetList SpPropSetList;
typedef Org__Eclipse__Tahu__Protobuf__Payload__PropertyValue SpPropValue;
typedef Org__Eclipse__Tahu__Protobuf__Payload__DataSet SpDataSet;
typedef Org__Eclipse__Tahu__Protobuf__Payload__DataSet__Row SpRow;
typedef Org__Eclipse__Tahu__Protobuf__Payload__DataSet__DataSetValue SpDsValue;
typedef Org__Eclipse__Tahu__Protobuf__Payload__Template SpTemplate;

#define MV(x) ORG__ECLIPSE__TAHU__PROTOBUF__PAYLOAD__METRIC__VALUE_##x
#define PV(x) ORG__ECLIPSE__TAHU__PROTOBUF__PAYLOAD__PROPERTY_VALUE__VALUE_##x
#define DV(x) ORG__ECLIPSE__TAHU__PROTOBUF__PAYLOAD__DATA_SET__DATA_SET_VALUE__VALUE_##x

/* ---------------------------------------------------------------- datatypes */

static const char *const NAMES[GW_SP__COUNT] = {
    "Unknown",     "Int8",        "Int16",        "Int32",        "Int64",       "UInt8",       "UInt16",
    "UInt32",      "UInt64",      "Float",        "Double",       "Boolean",     "String",      "DateTime",
    "Text",        "UUID",        "DataSet",      "Bytes",        "File",        "Template",    "PropertySet",
    "PropertySetList", "Int8Array", "Int16Array", "Int32Array",   "Int64Array",  "UInt8Array",  "UInt16Array",
    "UInt32Array", "UInt64Array", "FloatArray",   "DoubleArray",  "BooleanArray", "StringArray", "DateTimeArray",
};

static const char *const TAG_TYPES[GW_SP__COUNT] = {
    [GW_SP_INT8] = "int8",           [GW_SP_INT16] = "int16",           [GW_SP_INT32] = "int32",
    [GW_SP_INT64] = "int64",         [GW_SP_UINT8] = "uint8",           [GW_SP_UINT16] = "uint16",
    [GW_SP_UINT32] = "uint32",       [GW_SP_UINT64] = "uint64",         [GW_SP_FLOAT] = "float",
    [GW_SP_DOUBLE] = "double",       [GW_SP_BOOLEAN] = "bool",          [GW_SP_STRING] = "string",
    [GW_SP_TEXT] = "string",         [GW_SP_DATETIME] = "datetime",     [GW_SP_UUID] = "guid",
    [GW_SP_BYTES] = "bytes",         [GW_SP_DATASET] = "json",          [GW_SP_TEMPLATE] = "json",
    [GW_SP_INT8ARRAY] = "int8[]",    [GW_SP_INT16ARRAY] = "int16[]",    [GW_SP_INT32ARRAY] = "int32[]",
    [GW_SP_INT64ARRAY] = "int64[]",  [GW_SP_UINT8ARRAY] = "uint8[]",    [GW_SP_UINT16ARRAY] = "uint16[]",
    [GW_SP_UINT32ARRAY] = "uint32[]", [GW_SP_UINT64ARRAY] = "uint64[]", [GW_SP_FLOATARRAY] = "float[]",
    [GW_SP_DOUBLEARRAY] = "double[]", [GW_SP_BOOLEANARRAY] = "bool[]",  [GW_SP_STRINGARRAY] = "string[]",
    [GW_SP_DATETIMEARRAY] = "datetime[]",
};

const char *gw_sp_type_name(int code) { return code >= 0 && code < GW_SP__COUNT ? NAMES[code] : "Unknown"; }

int gw_sp_type_code(const char *name) {
    for (int i = 0; i < GW_SP__COUNT; i++)
        if (name && !strcmp(NAMES[i], name)) return i;
    return -1;
}

const char *gw_sp_tag_datatype(int code) { return code >= 0 && code < GW_SP__COUNT ? TAG_TYPES[code] : NULL; }

bool gw_sp_unsupported(int code) {
    return code == GW_SP_UNKNOWN || code == GW_SP_FILE || code == GW_SP_PROPERTYSET || code == GW_SP_PROPERTYSETLIST ||
           code < 0 || code >= GW_SP__COUNT;
}

int gw_sp_type_for_tag(gw_datatype dt, bool *lossy) {
    static const int SCALAR[GW_DT__COUNT] = {
        [GW_DT_BOOL] = GW_SP_BOOLEAN,   [GW_DT_INT8] = GW_SP_INT8,     [GW_DT_INT16] = GW_SP_INT16,
        [GW_DT_INT32] = GW_SP_INT32,    [GW_DT_INT64] = GW_SP_INT64,   [GW_DT_UINT8] = GW_SP_UINT8,
        [GW_DT_UINT16] = GW_SP_UINT16,  [GW_DT_UINT32] = GW_SP_UINT32, [GW_DT_UINT64] = GW_SP_UINT64,
        [GW_DT_FLOAT] = GW_SP_FLOAT,    [GW_DT_DOUBLE] = GW_SP_DOUBLE, [GW_DT_STRING] = GW_SP_STRING,
        [GW_DT_DATETIME] = GW_SP_DATETIME, [GW_DT_GUID] = GW_SP_UUID,  [GW_DT_BYTES] = GW_SP_BYTES,
    };
    static const int ARRAY[GW_DT__COUNT] = {
        [GW_DT_BOOL] = GW_SP_BOOLEANARRAY,  [GW_DT_INT8] = GW_SP_INT8ARRAY,     [GW_DT_INT16] = GW_SP_INT16ARRAY,
        [GW_DT_INT32] = GW_SP_INT32ARRAY,   [GW_DT_INT64] = GW_SP_INT64ARRAY,   [GW_DT_UINT8] = GW_SP_UINT8ARRAY,
        [GW_DT_UINT16] = GW_SP_UINT16ARRAY, [GW_DT_UINT32] = GW_SP_UINT32ARRAY, [GW_DT_UINT64] = GW_SP_UINT64ARRAY,
        [GW_DT_FLOAT] = GW_SP_FLOATARRAY,   [GW_DT_DOUBLE] = GW_SP_DOUBLEARRAY, [GW_DT_STRING] = GW_SP_STRINGARRAY,
        [GW_DT_DATETIME] = GW_SP_DATETIMEARRAY,
    };
    int code = dt.scalar < GW_DT__COUNT ? (dt.array ? ARRAY : SCALAR)[dt.scalar] : 0;
    if (lossy) *lossy = code == 0;
    return code ? code : GW_SP_STRING;
}

const char *gw_sp_check_id(const char *id) {
    if (!id || !*id) return "must not be empty";
    if (strpbrk(id, "/+#")) return "must not contain '/', '+' or '#'";
    return NULL;
}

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

/* ---------------------------------------------------------------- arena */

typedef struct {
    void **p;
    size_t n, cap;
} arena;

static void *ar_keep(arena *a, void *p) {
    if (a->n == a->cap) {
        a->cap = a->cap ? a->cap * 2 : 32;
        a->p = realloc(a->p, a->cap * sizeof *a->p);
    }
    a->p[a->n++] = p;
    return p;
}
static void *ar_alloc(arena *a, size_t n) { return ar_keep(a, calloc(1, n ? n : 1)); }
static char *ar_str(arena *a, const char *s) { return ar_keep(a, strdup(s ? s : "")); }
static void ar_free(arena *a) {
    for (size_t i = 0; i < a->n; i++) free(a->p[i]);
    free(a->p);
}

/* ---------------------------------------------------------------- numbers */

static bool num_of(const cJSON *v, double *out) {
    if (cJSON_IsNumber(v)) *out = v->valuedouble;
    else if (cJSON_IsBool(v)) *out = cJSON_IsTrue(v) ? 1 : 0;
    else if (cJSON_IsString(v)) {
        char *end;
        *out = strtod(v->valuestring, &end);
        if (end == v->valuestring || *end) return false;
    } else return false;
    return true;
}

static bool truthy(const cJSON *v) {
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v);
    if (cJSON_IsNumber(v)) return v->valuedouble != 0;
    if (cJSON_IsString(v)) return *v->valuestring;
    if (cJSON_IsArray(v) || cJSON_IsObject(v)) return v->child != NULL;
    return false;
}

static cJSON *int_json(int64_t v) { return cJSON_CreateNumber((double)v); }
static cJSON *uint_json(uint64_t v) { return cJSON_CreateNumber((double)v); }

static cJSON *ts_json(int64_t ms) {
    if (!ms) return cJSON_CreateNull();
    char buf[32];
    return cJSON_CreateString(gw_ts_format(ms, buf));
}

/* ---------------------------------------------------------------- arrays */

static size_t elem_size(int t) {
    switch (t) {
    case GW_SP_INT8ARRAY: case GW_SP_UINT8ARRAY: return 1;
    case GW_SP_INT16ARRAY: case GW_SP_UINT16ARRAY: return 2;
    case GW_SP_INT32ARRAY: case GW_SP_UINT32ARRAY: case GW_SP_FLOATARRAY: return 4;
    default: return 8;
    }
}

static uint64_t rd_le(const uint8_t *p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static void wr_le(uint8_t *p, uint64_t v, size_t n) {
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static bool is_array_type(int t) { return t >= GW_SP_INT8ARRAY && t <= GW_SP_DATETIMEARRAY; }

static cJSON *decode_array(int t, const uint8_t *raw, size_t len) {
    cJSON *out = cJSON_CreateArray();
    if (t == GW_SP_BOOLEANARRAY) {
        if (len < 4) return out;
        uint32_t count = (uint32_t)rd_le(raw, 4);
        for (uint32_t i = 0; i < count && 4 + i / 8 < len; i++)
            cJSON_AddItemToArray(out, cJSON_CreateBool(raw[4 + i / 8] & (0x80 >> (i % 8))));
        return out;
    }
    if (t == GW_SP_STRINGARRAY) {
        size_t start = 0;
        for (size_t i = 0; i < len; i++)
            if (!raw[i]) {
                char *s = gw_bytes_str((const char *)raw + start, i - start);
                cJSON_AddItemToArray(out, cJSON_CreateString(s));
                free(s);
                start = i + 1;
            }
        if (start < len) { /* unterminated last string */
            char *s = gw_bytes_str((const char *)raw + start, len - start);
            cJSON_AddItemToArray(out, cJSON_CreateString(s));
            free(s);
        }
        return out;
    }
    size_t sz = elem_size(t);
    for (size_t off = 0; off + sz <= len; off += sz) {
        uint64_t u = rd_le(raw + off, sz);
        cJSON *e;
        switch (t) {
        case GW_SP_FLOATARRAY: {
            uint32_t b = (uint32_t)u;
            float f;
            memcpy(&f, &b, 4);
            e = gw_json_float(f);
            break;
        }
        case GW_SP_DOUBLEARRAY: {
            double d;
            memcpy(&d, &u, 8);
            e = gw_json_float(d);
            break;
        }
        case GW_SP_DATETIMEARRAY: e = ts_json((int64_t)u); break;
        case GW_SP_INT8ARRAY: e = int_json((int8_t)u); break;
        case GW_SP_INT16ARRAY: e = int_json((int16_t)u); break;
        case GW_SP_INT32ARRAY: e = int_json((int32_t)u); break;
        case GW_SP_INT64ARRAY: e = int_json((int64_t)u); break;
        default: e = uint_json(u); break;
        }
        cJSON_AddItemToArray(out, e);
    }
    return out;
}

static uint8_t *encode_array(arena *a, int t, const cJSON *values, size_t *len, char **why) {
    int n = cJSON_GetArraySize(values);
    if (t == GW_SP_BOOLEANARRAY) {
        *len = 4 + ((size_t)n + 7) / 8;
        uint8_t *b = ar_alloc(a, *len);
        wr_le(b, (uint64_t)n, 4);
        int i = 0;
        const cJSON *it;
        cJSON_ArrayForEach(it, values) {
            if (truthy(it)) b[4 + i / 8] |= (uint8_t)(0x80 >> (i % 8));
            i++;
        }
        return b;
    }
    if (t == GW_SP_STRINGARRAY) {
        gw_sb sb = {0};
        const cJSON *it;
        cJSON_ArrayForEach(it, values) {
            if (cJSON_IsString(it)) gw_sb_add(&sb, it->valuestring);
            else {
                char *s = gw_json_print(it);
                gw_sb_add(&sb, s);
                free(s);
            }
            gw_sb_addc(&sb, 0);
        }
        *len = sb.len;
        uint8_t *b = ar_alloc(a, sb.len);
        if (sb.len) memcpy(b, sb.buf, sb.len);
        gw_sb_free(&sb);
        return b;
    }
    size_t sz = elem_size(t);
    *len = sz * (size_t)n;
    uint8_t *b = ar_alloc(a, *len);
    int i = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, values) {
        uint64_t u;
        double d;
        if (t == GW_SP_DATETIMEARRAY) {
            int64_t ms;
            if (!gw_ts_parse(it, &ms)) {
                *why = gw_printf("element %d is not a timestamp", i);
                return NULL;
            }
            u = (uint64_t)ms;
        } else if (!num_of(it, &d)) {
            *why = gw_printf("element %d is not a number", i);
            return NULL;
        } else if (t == GW_SP_FLOATARRAY) {
            float f = (float)d;
            uint32_t bits;
            memcpy(&bits, &f, 4);
            u = bits;
        } else if (t == GW_SP_DOUBLEARRAY) {
            memcpy(&u, &d, 8);
        } else {
            u = (uint64_t)(int64_t)d;
            if (d >= 9223372036854775808.0) u = (uint64_t)d;
        }
        wr_le(b + (size_t)i * sz, u, sz);
        i++;
    }
    return b;
}

/* ---------------------------------------------------------------- values */

static cJSON *decode_value(const SpMetric *m, int t);

static cJSON *dataset_json(const SpDataSet *ds) {
    cJSON *o = cJSON_CreateObject();
    cJSON *cols = cJSON_AddArrayToObject(o, "columns"), *types = cJSON_AddArrayToObject(o, "types"),
          *rows = cJSON_AddArrayToObject(o, "rows");
    for (size_t i = 0; i < ds->n_columns; i++) cJSON_AddItemToArray(cols, cJSON_CreateString(ds->columns[i]));
    for (size_t i = 0; i < ds->n_types; i++) cJSON_AddItemToArray(types, cJSON_CreateString(gw_sp_type_name((int)ds->types[i])));
    for (size_t r = 0; r < ds->n_rows; r++) {
        cJSON *row = cJSON_CreateArray();
        const SpRow *rw = ds->rows[r];
        for (size_t c = 0; c < rw->n_elements && c < ds->n_types; c++) {
            const SpDsValue *el = rw->elements[c];
            int t = (int)ds->types[c];
            cJSON *v;
            switch (el->value_case) {
            case DV(INT_VALUE):
                v = int_bits(t) && !is_unsigned(t) ? int_json(to_signed(el->int_value, int_bits(t))) : uint_json(el->int_value);
                break;
            case DV(LONG_VALUE):
                v = t == GW_SP_DATETIME ? ts_json((int64_t)el->long_value)
                    : int_bits(t) && !is_unsigned(t) ? int_json(to_signed(el->long_value, int_bits(t)))
                                                     : uint_json(el->long_value);
                break;
            case DV(FLOAT_VALUE): v = gw_json_float(el->float_value); break;
            case DV(DOUBLE_VALUE): v = gw_json_float(el->double_value); break;
            case DV(BOOLEAN_VALUE): v = cJSON_CreateBool(el->boolean_value); break;
            case DV(STRING_VALUE): v = cJSON_CreateString(el->string_value); break;
            default: v = cJSON_CreateNull(); break;
            }
            cJSON_AddItemToArray(row, v);
        }
        cJSON_AddItemToArray(rows, row);
    }
    return o;
}

static cJSON *template_json(const SpTemplate *t) {
    cJSON *o = cJSON_CreateObject();
    for (size_t i = 0; i < t->n_metrics; i++) {
        const SpMetric *m = t->metrics[i];
        cJSON_DeleteItemFromObject(o, m->name ? m->name : "");
        cJSON_AddItemToObject(o, m->name ? m->name : "",
                              m->has_is_null && m->is_null ? cJSON_CreateNull()
                                                          : decode_value(m, m->has_datatype ? (int)m->datatype : -1));
    }
    return o;
}

static cJSON *decode_value(const SpMetric *m, int t) {
    if ((m->has_is_null && m->is_null) || m->value_case == MV(_NOT_SET) || t < 0) return cJSON_CreateNull();
    int bits = int_bits(t);
    switch (m->value_case) {
    case MV(INT_VALUE):
        if (bits) return is_unsigned(t) ? uint_json(m->int_value) : int_json(to_signed(m->int_value, bits));
        if (t == GW_SP_FLOAT || t == GW_SP_DOUBLE) return gw_json_float(m->int_value);
        if (t == GW_SP_BOOLEAN) return cJSON_CreateBool(m->int_value != 0);
        return uint_json(m->int_value);
    case MV(LONG_VALUE):
        if (t == GW_SP_DATETIME) return ts_json((int64_t)m->long_value);
        if (bits) return is_unsigned(t) ? uint_json(m->long_value) : int_json(to_signed(m->long_value, bits));
        return uint_json(m->long_value);
    case MV(FLOAT_VALUE): return gw_json_float(m->float_value);
    case MV(DOUBLE_VALUE): return gw_json_float(m->double_value);
    case MV(BOOLEAN_VALUE): return cJSON_CreateBool(m->boolean_value);
    case MV(STRING_VALUE): return cJSON_CreateString(m->string_value ? m->string_value : "");
    case MV(BYTES_VALUE):
        if (is_array_type(t)) return decode_array(t, m->bytes_value.data, m->bytes_value.len);
        {
            char *b = gw_base64_encode(m->bytes_value.data, m->bytes_value.len, false);
            cJSON *s = cJSON_CreateString(b);
            free(b);
            return s;
        }
    case MV(DATASET_VALUE): return dataset_json(m->dataset_value);
    case MV(TEMPLATE_VALUE): return template_json(m->template_value);
    default: return cJSON_CreateNull();
    }
}

static int infer_type(const cJSON *v) {
    if (cJSON_IsBool(v)) return GW_SP_BOOLEAN;
    if (cJSON_IsNumber(v)) return gw_json_is_float(v) ? GW_SP_DOUBLE : GW_SP_INT64;
    if (cJSON_IsObject(v)) return GW_SP_TEMPLATE;
    return GW_SP_STRING;
}

static bool encode_value(arena *a, SpMetric *m, int t, const cJSON *v, char **why);

static bool encode_dataset(arena *a, SpDataSet *ds, const cJSON *doc, char **why) {
    const cJSON *cols = cJSON_GetObjectItem(doc, "columns");
    if (!cJSON_IsObject(doc) || !cJSON_IsArray(cols)) {
        *why = strdup("a DataSet value is {columns, types, rows}");
        return false;
    }
    const cJSON *types = cJSON_GetObjectItem(doc, "types");
    size_t nc = (size_t)cJSON_GetArraySize(cols);
    ds->has_num_of_columns = true;
    ds->num_of_columns = nc;
    ds->n_columns = nc;
    ds->columns = ar_alloc(a, nc * sizeof(char *));
    ds->n_types = nc;
    ds->types = ar_alloc(a, nc * sizeof(uint32_t));
    for (size_t i = 0; i < nc; i++) {
        const cJSON *c = cJSON_GetArrayItem(cols, (int)i);
        if (cJSON_IsString(c)) ds->columns[i] = ar_str(a, c->valuestring);
        else ds->columns[i] = ar_keep(a, gw_json_print(c));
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
    ds->rows = ar_alloc(a, ds->n_rows * sizeof(SpRow *));
    for (size_t r = 0; r < ds->n_rows; r++) {
        const cJSON *row = cJSON_GetArrayItem(rows, (int)r);
        SpRow *rw = ar_alloc(a, sizeof *rw);
        org__eclipse__tahu__protobuf__payload__data_set__row__init(rw);
        ds->rows[r] = rw;
        size_t ne = (size_t)cJSON_GetArraySize(row);
        if (ne > nc) ne = nc;
        rw->n_elements = ne;
        rw->elements = ar_alloc(a, ne * sizeof(SpDsValue *));
        for (size_t c = 0; c < ne; c++) {
            const cJSON *v = cJSON_GetArrayItem(row, (int)c);
            SpDsValue *el = ar_alloc(a, sizeof *el);
            org__eclipse__tahu__protobuf__payload__data_set__data_set_value__init(el);
            rw->elements[c] = el;
            int t = (int)ds->types[c];
            double d = 0;
            if (int_bits(t)) {
                if (!num_of(v, &d)) {
                    *why = gw_printf("row %zu column %zu is not a number", r, c);
                    return false;
                }
                uint64_t u = to_unsigned((int64_t)d, int_bits(t));
                if (int_bits(t) == 64) el->value_case = DV(LONG_VALUE), el->long_value = u;
                else el->value_case = DV(INT_VALUE), el->int_value = (uint32_t)u;
            } else if (t == GW_SP_FLOAT || t == GW_SP_DOUBLE) {
                if (!num_of(v, &d)) {
                    *why = gw_printf("row %zu column %zu is not a number", r, c);
                    return false;
                }
                if (t == GW_SP_FLOAT) el->value_case = DV(FLOAT_VALUE), el->float_value = (float)d;
                else el->value_case = DV(DOUBLE_VALUE), el->double_value = d;
            } else if (t == GW_SP_BOOLEAN) {
                el->value_case = DV(BOOLEAN_VALUE);
                el->boolean_value = truthy(v);
            } else if (t == GW_SP_DATETIME) {
                int64_t ms;
                if (!gw_ts_parse(v, &ms)) {
                    *why = gw_printf("row %zu column %zu is not a timestamp", r, c);
                    return false;
                }
                el->value_case = DV(LONG_VALUE);
                el->long_value = (uint64_t)ms;
            } else {
                el->value_case = DV(STRING_VALUE);
                el->string_value = cJSON_IsString(v) ? ar_str(a, v->valuestring) : ar_keep(a, gw_json_print(v));
            }
        }
    }
    return true;
}

static bool encode_value(arena *a, SpMetric *m, int t, const cJSON *v, char **why) {
    m->has_datatype = true;
    m->datatype = (uint32_t)t;
    if (!v || cJSON_IsNull(v)) {
        m->has_is_null = m->is_null = true;
        return true;
    }
    double d;
    int bits = int_bits(t);
    if (bits) {
        if (!num_of(v, &d) || d != floor(d)) {
            *why = gw_printf("%s needs an integer", gw_sp_type_name(t));
            return false;
        }
        uint64_t u = d >= 9223372036854775808.0 ? (uint64_t)d : to_unsigned((int64_t)d, bits);
        if (bits == 64) m->value_case = MV(LONG_VALUE), m->long_value = u;
        else m->value_case = MV(INT_VALUE), m->int_value = (uint32_t)u;
        return true;
    }
    switch (t) {
    case GW_SP_FLOAT:
    case GW_SP_DOUBLE:
        if (!num_of(v, &d)) {
            *why = gw_printf("%s needs a number", gw_sp_type_name(t));
            return false;
        }
        if (t == GW_SP_FLOAT) m->value_case = MV(FLOAT_VALUE), m->float_value = (float)d;
        else m->value_case = MV(DOUBLE_VALUE), m->double_value = d;
        return true;
    case GW_SP_BOOLEAN:
        m->value_case = MV(BOOLEAN_VALUE);
        m->boolean_value = truthy(v);
        return true;
    case GW_SP_STRING:
    case GW_SP_TEXT:
    case GW_SP_UUID:
        m->value_case = MV(STRING_VALUE);
        m->string_value = cJSON_IsString(v) ? ar_str(a, v->valuestring) : ar_keep(a, gw_json_print(v));
        return true;
    case GW_SP_DATETIME: {
        int64_t ms;
        if (!gw_ts_parse(v, &ms)) {
            char *s = gw_json_print(v);
            *why = gw_printf("%s is not a timestamp", s);
            free(s);
            return false;
        }
        m->value_case = MV(LONG_VALUE);
        m->long_value = (uint64_t)ms;
        return true;
    }
    case GW_SP_BYTES: {
        size_t n = 0;
        uint8_t *b = cJSON_IsString(v) ? gw_base64_decode(v->valuestring, &n, false) : NULL;
        if (!b) {
            *why = strdup("Bytes needs a base64 string");
            return false;
        }
        ar_keep(a, b);
        m->value_case = MV(BYTES_VALUE);
        m->bytes_value.data = b;
        m->bytes_value.len = n;
        return true;
    }
    case GW_SP_DATASET: {
        SpDataSet *ds = ar_alloc(a, sizeof *ds);
        org__eclipse__tahu__protobuf__payload__data_set__init(ds);
        if (!encode_dataset(a, ds, v, why)) return false;
        m->value_case = MV(DATASET_VALUE);
        m->dataset_value = ds;
        return true;
    }
    case GW_SP_TEMPLATE: {
        if (!cJSON_IsObject(v)) {
            *why = strdup("a Template value is an object of member values");
            return false;
        }
        SpTemplate *tp = ar_alloc(a, sizeof *tp);
        org__eclipse__tahu__protobuf__payload__template__init(tp);
        tp->n_metrics = (size_t)cJSON_GetArraySize(v);
        tp->metrics = ar_alloc(a, tp->n_metrics * sizeof(SpMetric *));
        size_t i = 0;
        const cJSON *it;
        cJSON_ArrayForEach(it, v) {
            SpMetric *sub = ar_alloc(a, sizeof *sub);
            org__eclipse__tahu__protobuf__payload__metric__init(sub);
            sub->name = ar_str(a, it->string);
            if (!encode_value(a, sub, infer_type(it), it, why)) return false;
            tp->metrics[i++] = sub;
        }
        m->value_case = MV(TEMPLATE_VALUE);
        m->template_value = tp;
        return true;
    }
    default:
        if (is_array_type(t)) {
            if (!cJSON_IsArray(v)) {
                *why = gw_printf("%s needs a list", gw_sp_type_name(t));
                return false;
            }
            size_t n = 0;
            uint8_t *b = encode_array(a, t, v, &n, why);
            if (!b) return false;
            m->value_case = MV(BYTES_VALUE);
            m->bytes_value.data = b;
            m->bytes_value.len = n;
            return true;
        }
        *why = gw_printf("cannot encode Sparkplug datatype %s", gw_sp_type_name(t));
        return false;
    }
}

/* ---------------------------------------------------------------- properties */

static cJSON *props_json(const SpPropSet *ps) {
    cJSON *o = cJSON_CreateObject();
    if (!ps) return o;
    for (size_t i = 0; i < ps->n_keys && i < ps->n_values; i++) {
        const SpPropValue *pv = ps->values[i];
        int t = pv->has_type ? (int)pv->type : -1;
        cJSON *v;
        if (pv->has_is_null && pv->is_null) {
            v = cJSON_CreateNull();
        } else {
            switch (pv->value_case) {
            case PV(INT_VALUE):
                v = int_bits(t) && !is_unsigned(t) ? int_json(to_signed(pv->int_value, int_bits(t))) : uint_json(pv->int_value);
                break;
            case PV(LONG_VALUE):
                v = t == GW_SP_DATETIME ? ts_json((int64_t)pv->long_value)
                    : int_bits(t) && !is_unsigned(t) ? int_json(to_signed(pv->long_value, int_bits(t)))
                                                     : uint_json(pv->long_value);
                break;
            case PV(FLOAT_VALUE): v = gw_json_float(pv->float_value); break;
            case PV(DOUBLE_VALUE): v = gw_json_float(pv->double_value); break;
            case PV(BOOLEAN_VALUE): v = cJSON_CreateBool(pv->boolean_value); break;
            case PV(STRING_VALUE): v = cJSON_CreateString(pv->string_value); break;
            case PV(PROPERTYSET_VALUE): v = props_json(pv->propertyset_value); break;
            case PV(PROPERTYSETS_VALUE):
                v = cJSON_CreateArray();
                for (size_t j = 0; pv->propertysets_value && j < pv->propertysets_value->n_propertyset; j++)
                    cJSON_AddItemToArray(v, props_json(pv->propertysets_value->propertyset[j]));
                break;
            default: v = cJSON_CreateNull(); break;
            }
        }
        cJSON_DeleteItemFromObject(o, ps->keys[i]);
        cJSON_AddItemToObject(o, ps->keys[i], v);
    }
    return o;
}

static SpPropSet *props_encode(arena *a, const cJSON *props) {
    SpPropSet *ps = ar_alloc(a, sizeof *ps);
    org__eclipse__tahu__protobuf__payload__property_set__init(ps);
    size_t n = (size_t)cJSON_GetArraySize(props);
    ps->n_keys = ps->n_values = n;
    ps->keys = ar_alloc(a, n * sizeof(char *));
    ps->values = ar_alloc(a, n * sizeof(SpPropValue *));
    size_t i = 0;
    const cJSON *v;
    cJSON_ArrayForEach(v, props) {
        SpPropValue *pv = ar_alloc(a, sizeof *pv);
        org__eclipse__tahu__protobuf__payload__property_value__init(pv);
        pv->has_type = true;
        ps->keys[i] = ar_str(a, v->string);
        ps->values[i++] = pv;
        if (cJSON_IsNull(v)) {
            pv->type = GW_SP_STRING;
            pv->has_is_null = pv->is_null = true;
        } else if (cJSON_IsBool(v)) {
            pv->type = GW_SP_BOOLEAN;
            pv->value_case = PV(BOOLEAN_VALUE);
            pv->boolean_value = cJSON_IsTrue(v);
        } else if (cJSON_IsNumber(v) && !gw_json_is_float(v)) {
            double d = v->valuedouble;
            if (d >= -2147483648.0 && d < 2147483648.0) {
                pv->type = GW_SP_INT32;
                pv->value_case = PV(INT_VALUE);
                pv->int_value = (uint32_t)to_unsigned((int64_t)d, 32);
            } else {
                pv->type = GW_SP_INT64;
                pv->value_case = PV(LONG_VALUE);
                pv->long_value = to_unsigned((int64_t)d, 64);
            }
        } else if (cJSON_IsNumber(v)) {
            pv->type = GW_SP_DOUBLE;
            pv->value_case = PV(DOUBLE_VALUE);
            pv->double_value = v->valuedouble;
        } else if (cJSON_IsObject(v)) {
            pv->type = GW_SP_PROPERTYSET;
            pv->value_case = PV(PROPERTYSET_VALUE);
            pv->propertyset_value = props_encode(a, v);
        } else {
            pv->type = GW_SP_STRING;
            pv->value_case = PV(STRING_VALUE);
            pv->string_value = cJSON_IsString(v) ? ar_str(a, v->valuestring) : ar_keep(a, gw_json_print(v));
        }
    }
    return ps;
}

gw_quality gw_sp_quality(const cJSON *props, const char *prop_name) {
    const cJSON *q = cJSON_GetObjectItem(props, prop_name ? prop_name : "Quality");
    if (!q || cJSON_IsNull(q)) return GW_Q_GOOD;
    if (cJSON_IsNumber(q) && q->valuedouble == 192) return GW_Q_GOOD;
    if (cJSON_IsNumber(q) && q->valuedouble == 500) return GW_Q_UNCERTAIN;
    return GW_Q_BAD;
}

int gw_sp_quality_code(gw_quality q) { return q == GW_Q_GOOD ? 192 : q == GW_Q_UNCERTAIN ? 500 : 0; }

void gw_sp_metric_record(const gw_sp_metric *m, const char *quality_prop, gw_value *out) {
    if (m->is_null) gw_value_init(out, NULL, GW_Q_UNCERTAIN);
    else gw_value_init(out, cJSON_Duplicate(m->value, true), gw_sp_quality(m->properties, quality_prop));
    out->source_ts = m->ts;
}

/* ---------------------------------------------------------------- payloads */

bool gw_sp_decode(const void *data, size_t len, gw_sp_type_lookup lookup, void *ctx, gw_sp_payload *out) {
    memset(out, 0, sizeof *out);
    out->seq = -1;
    SpPayload *p = org__eclipse__tahu__protobuf__payload__unpack(NULL, len, data);
    if (!p) return false;
    out->ts = p->has_timestamp && p->timestamp <= (uint64_t)GW_TS_MAX ? (int64_t)p->timestamp : 0;
    out->seq = p->has_seq ? (int)(p->seq % 256) : -1;
    out->uuid = p->uuid ? strdup(p->uuid) : NULL;
    out->n = p->n_metrics;
    out->m = calloc(out->n ? out->n : 1, sizeof *out->m);
    for (size_t i = 0; i < p->n_metrics; i++) {
        const SpMetric *m = p->metrics[i];
        gw_sp_metric *mv = &out->m[i];
        mv->name = m->name ? strdup(m->name) : NULL;
        mv->has_alias = m->has_alias;
        mv->alias = m->alias;
        mv->datatype = m->has_datatype ? (int)m->datatype : lookup ? lookup(ctx, m->name, m->has_alias, m->alias) : -1;
        mv->properties = props_json(m->properties);
        mv->is_null = m->has_is_null && m->is_null;
        mv->is_historical = m->has_is_historical && m->is_historical;
        mv->is_transient = m->has_is_transient && m->is_transient;
        mv->value = mv->datatype < 0 || gw_sp_unsupported(mv->datatype) ? cJSON_CreateNull() : decode_value(m, mv->datatype);
        mv->ts = m->has_timestamp && m->timestamp <= (uint64_t)GW_TS_MAX ? (int64_t)m->timestamp : out->ts;
    }
    org__eclipse__tahu__protobuf__payload__free_unpacked(p, NULL);
    return true;
}

int gw_sp_peek_seq(const void *data, size_t len) {
    SpPayload *p = org__eclipse__tahu__protobuf__payload__unpack(NULL, len, data);
    if (!p) return -1;
    int seq = p->has_seq ? (int)(p->seq % 256) : -1;
    org__eclipse__tahu__protobuf__payload__free_unpacked(p, NULL);
    return seq;
}

void gw_sp_payload_clear(gw_sp_payload *p) {
    for (size_t i = 0; i < p->n; i++) {
        free(p->m[i].name);
        cJSON_Delete(p->m[i].value);
        cJSON_Delete(p->m[i].properties);
    }
    free(p->m);
    free(p->uuid);
    memset(p, 0, sizeof *p);
}

uint8_t *gw_sp_encode(const gw_sp_out *metrics, size_t n, int seq, int64_t ts, size_t *len, char **why) {
    arena a = {0};
    SpPayload p = ORG__ECLIPSE__TAHU__PROTOBUF__PAYLOAD__INIT;
    p.has_timestamp = true;
    p.timestamp = (uint64_t)(ts ? ts : gw_now_ms());
    if (seq >= 0) {
        p.has_seq = true;
        p.seq = (uint64_t)seq;
    }
    p.n_metrics = n;
    p.metrics = ar_alloc(&a, n * sizeof(SpMetric *));
    for (size_t i = 0; i < n; i++) {
        const gw_sp_out *om = &metrics[i];
        SpMetric *m = ar_alloc(&a, sizeof *m);
        org__eclipse__tahu__protobuf__payload__metric__init(m);
        p.metrics[i] = m;
        if (om->name) m->name = ar_str(&a, om->name);
        if (om->has_alias) m->has_alias = true, m->alias = om->alias;
        if (om->ts) m->has_timestamp = true, m->timestamp = (uint64_t)om->ts;
        char *w = NULL;
        if (!encode_value(&a, m, om->datatype, om->value, &w)) {
            *why = gw_printf("metric %s: %s", om->name ? om->name : "(alias)", w);
            free(w);
            ar_free(&a);
            return NULL;
        }
        if (om->without_type) m->has_datatype = false;
        if (om->historical) m->has_is_historical = m->is_historical = true;
        if (cJSON_GetArraySize(om->properties)) m->properties = props_encode(&a, om->properties);
    }
    *len = org__eclipse__tahu__protobuf__payload__get_packed_size(&p);
    uint8_t *buf = malloc(*len ? *len : 1);
    org__eclipse__tahu__protobuf__payload__pack(&p, buf);
    ar_free(&a);
    return buf;
}

/* ---------------------------------------------------------------- topics */

static const char *const MESSAGE_TYPES[] = {"NBIRTH", "NDEATH", "DBIRTH", "DDEATH", "NDATA", "DDATA", "NCMD", "DCMD"};

bool gw_sp_parse_topic(const char *topic, gw_sp_topic *out) {
    memset(out, 0, sizeof *out);
    gw_strv p = gw_split(topic, '/', false);
    bool ok = false;
    if (p.n >= 3 && !strcmp(p.v[0], GW_SP_NAMESPACE)) {
        if (!strcmp(p.v[1], "STATE") && p.n == 3) {
            strcpy(out->type, "STATE");
            out->host_id = strdup(p.v[2]);
            ok = true;
        } else if (p.n == 4 || p.n == 5) {
            bool known = false;
            for (size_t i = 0; i < sizeof MESSAGE_TYPES / sizeof *MESSAGE_TYPES; i++)
                known = known || !strcmp(p.v[2], MESSAGE_TYPES[i]);
            bool device = p.n == 5;
            if (known && (p.v[2][0] == 'D') == device) {
                snprintf(out->type, sizeof out->type, "%s", p.v[2]);
                out->group = strdup(p.v[1]);
                out->node = strdup(p.v[3]);
                out->device = device ? strdup(p.v[4]) : NULL;
                ok = true;
            }
        }
    }
    gw_strv_free(&p);
    return ok;
}

void gw_sp_topic_clear(gw_sp_topic *t) {
    free(t->group);
    free(t->node);
    free(t->device);
    free(t->host_id);
    memset(t, 0, sizeof *t);
}

char *gw_sp_topic_str(const char *type, const char *group, const char *node, const char *device) {
    return device ? gw_printf("%s/%s/%s/%s/%s", GW_SP_NAMESPACE, group, type, node, device)
                  : gw_printf("%s/%s/%s/%s", GW_SP_NAMESPACE, group, type, node);
}

char *gw_sp_state_topic(const char *host_id) { return gw_printf("%s/STATE/%s", GW_SP_NAMESPACE, host_id); }

char *gw_sp_state_payload(bool online, int64_t ts) {
    return gw_printf("{\"online\": %s, \"timestamp\": %lld}", online ? "true" : "false", (long long)(ts ? ts : gw_now_ms()));
}
