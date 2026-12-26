#define _GNU_SOURCE
#include "gw_value.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

static const char *QNAMES[] = {"good", "uncertain", "bad"};

const char *gw_quality_name(gw_quality q) { return (unsigned)q < 3 ? QNAMES[q] : "bad"; }

bool gw_quality_parse(const char *s, gw_quality *q) {
    for (int i = 0; i < 3; i++)
        if (s && strcmp(s, QNAMES[i]) == 0) {
            *q = (gw_quality)i;
            return true;
        }
    return false;
}

void gw_value_init(gw_value *v, cJSON *value, gw_quality q) {
    memset(v, 0, sizeof *v);
    v->value = value;
    v->quality = q;
}

void gw_value_clear(gw_value *v) {
    if (!v) return;
    cJSON_Delete(v->value);
    free(v->status_detail);
    free(v->origin);
    free(v->by);
    memset(v, 0, sizeof *v);
}

void gw_value_copy(gw_value *dst, const gw_value *src) {
    *dst = *src;
    dst->value = gw_json_dup(src->value);
    dst->status_detail = gw_strdup(src->status_detail);
    dst->origin = gw_strdup(src->origin);
    dst->by = gw_strdup(src->by);
}

void gw_value_stamp(gw_value *v) {
    v->server_ts = gw_now_ms();
    if (!v->source_ts) v->source_ts = v->server_ts;
}

void gw_value_set(gw_value *v, cJSON *value) {
    cJSON_Delete(v->value);
    v->value = value;
}

void gw_value_set_origin(gw_value *v, const char *origin) {
    free(v->origin);
    v->origin = gw_strdup(origin);
}

void gw_value_set_by(gw_value *v, const char *kind, const char *name) {
    free(v->by);
    v->by = gw_printf("%s:%s", kind, name ? name : "");
}

static void add_ts(cJSON *obj, const char *key, int64_t ms) {
    char buf[32];
    if (ms) cJSON_AddStringToObject(obj, key, gw_ts_format(ms, buf));
    else cJSON_AddNullToObject(obj, key);
}

void gw_value_add_json(cJSON *obj, const gw_value *v) {
    cJSON_AddItemToObject(obj, "value", v->value ? cJSON_Duplicate(v->value, true) : cJSON_CreateNull());
    cJSON_AddStringToObject(obj, "quality", gw_quality_name(v->quality));
    add_ts(obj, "source_ts", v->source_ts);
    add_ts(obj, "server_ts", v->server_ts);
    if (v->status_detail && *v->status_detail) cJSON_AddStringToObject(obj, "status_detail", v->status_detail);
}

cJSON *gw_value_to_json(const gw_value *v) {
    cJSON *o = cJSON_CreateObject();
    gw_value_add_json(o, v);
    return o;
}

bool gw_value_from_json(cJSON *doc, gw_value *out, gw_err *err) {
    if (cJSON_IsObject(doc) && cJSON_GetObjectItemCaseSensitive(doc, "value")) {
        gw_quality q = GW_Q_GOOD;
        cJSON *qj = cJSON_GetObjectItemCaseSensitive(doc, "quality");
        if (qj && !(cJSON_IsString(qj) && gw_quality_parse(qj->valuestring, &q))) {
            char *s = gw_json_print(qj);
            gw_fail(err, "invalid_value", 422, "unknown quality %s", s);
            free(s);
            cJSON_Delete(doc);
            return false;
        }
        int64_t ts = 0;
        cJSON *tj = cJSON_GetObjectItemCaseSensitive(doc, "timestamp");
        if (tj && !cJSON_IsNull(tj) && !gw_ts_parse(tj, &ts)) {
            char *s = gw_json_print(tj);
            gw_fail(err, "invalid_value", 422, "timestamp %s is not RFC 3339 or epoch", s);
            free(s);
            cJSON_Delete(doc);
            return false;
        }
        cJSON *val = cJSON_DetachItemFromObjectCaseSensitive(doc, "value");
        cJSON_Delete(doc);
        gw_value_init(out, val, q);
        out->source_ts = ts;
        return true;
    }
    gw_value_init(out, doc, GW_Q_GOOD);
    return true;
}

bool gw_value_from_record(const cJSON *rec, gw_value *out) {
    if (!cJSON_IsObject(rec)) return false;
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(rec, "value");
    gw_quality q = GW_Q_GOOD;
    const cJSON *qj = cJSON_GetObjectItemCaseSensitive(rec, "quality");
    if (cJSON_IsString(qj) && !gw_quality_parse(qj->valuestring, &q)) q = GW_Q_BAD;
    gw_value_init(out, v && !cJSON_IsNull(v) ? cJSON_Duplicate(v, true) : NULL, q);
    int64_t ts;
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(rec, "source_ts");
    if (t && !cJSON_IsNull(t) && gw_ts_parse(t, &ts)) out->source_ts = ts;
    t = cJSON_GetObjectItemCaseSensitive(rec, "server_ts");
    if (t && !cJSON_IsNull(t) && gw_ts_parse(t, &ts)) out->server_ts = ts;
    const cJSON *d = cJSON_GetObjectItemCaseSensitive(rec, "status_detail");
    if (cJSON_IsString(d)) out->status_detail = strdup(d->valuestring);
    return true;
}

/* ------------------------------------------------------------- datatypes */

static const char *SNAMES[GW_DT__COUNT] = {"bool",   "int8",   "int16",  "int32",  "int64",    "uint8",
                                           "uint16", "uint32", "uint64", "float",  "double",   "string",
                                           "datetime", "guid", "bytes",  "json"};

const char *gw_scalar_name(gw_scalar s) { return (unsigned)s < GW_DT__COUNT ? SNAMES[s] : "json"; }

bool gw_datatype_parse(const char *s, gw_datatype *dt) {
    if (!s) return false;
    size_t n = strlen(s);
    bool arr = n > 2 && strcmp(s + n - 2, "[]") == 0;
    if (arr) n -= 2;
    for (int i = 0; i < GW_DT__COUNT; i++)
        if (strlen(SNAMES[i]) == n && strncmp(s, SNAMES[i], n) == 0) {
            dt->scalar = (gw_scalar)i;
            dt->array = arr;
            return true;
        }
    return false;
}

char *gw_datatype_name(gw_datatype dt) { return gw_printf("%s%s", gw_scalar_name(dt.scalar), dt.array ? "[]" : ""); }

static const struct {
    double lo, hi;
} RANGES[] = {
    [GW_DT_INT8] = {-128.0, 127.0},
    [GW_DT_INT16] = {-32768.0, 32767.0},
    [GW_DT_INT32] = {-2147483648.0, 2147483647.0},
    [GW_DT_INT64] = {-9223372036854775808.0, 9223372036854775807.0},
    [GW_DT_UINT8] = {0, 255.0},
    [GW_DT_UINT16] = {0, 65535.0},
    [GW_DT_UINT32] = {0, 4294967295.0},
    [GW_DT_UINT64] = {0, 18446744073709551615.0},
};

static bool is_int_scalar(gw_scalar s) { return s >= GW_DT_INT8 && s <= GW_DT_UINT64; }

/* Trim surrounding whitespace into a malloc'd copy. */
static char *trimmed(const char *s) {
    while (isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1])) n--;
    return strndup(s, n);
}

/* Number parsing: accepts decimal/exponent forms, inf, nan; no hex. */
static bool parse_float(const char *s, double *out) {
    char *t = trimmed(s);
    bool ok = false;
    if (*t && !(t[0] == '0' && (t[1] == 'x' || t[1] == 'X')) && !strpbrk(t, "xXpP")) {
        char *end;
        errno = 0;
        double d = strtod(t, &end);
        ok = *end == 0 && end != t;
        if (ok) *out = d;
    }
    free(t);
    return ok;
}

static bool to_int(const cJSON *v, gw_scalar s, double *out) {
    double d;
    if (cJSON_IsBool(v)) return false;
    if (cJSON_IsNumber(v)) {
        d = v->valuedouble;
        if (!isfinite(d) || d != floor(d)) return false;
    } else if (cJSON_IsString(v)) {
        char *t = trimmed(v->valuestring);
        /* int(x, 10): optional sign, digits, single underscores between digits */
        const char *p = t;
        bool neg = false;
        if (*p == '+' || *p == '-') neg = *p++ == '-';
        bool digits_ok = isdigit((unsigned char)*p);
        long double acc = 0;
        for (const char *q = p; digits_ok && *q; q++) {
            if (isdigit((unsigned char)*q)) acc = acc * 10 + (*q - '0');
            else if (*q == '_' && q > p && isdigit((unsigned char)q[1])) continue;
            else digits_ok = false;
        }
        if (digits_ok) {
            d = (double)(neg ? -acc : acc);
            /* exact range check for 64-bit bounds on the text */
            free(t);
            if (d < RANGES[s].lo || d > RANGES[s].hi) return false;
            *out = d;
            return true;
        }
        free(t);
        if (!parse_float(v->valuestring, &d) || !isfinite(d) || d != floor(d)) return false;
    } else {
        return false;
    }
    if (d < RANGES[s].lo || d > RANGES[s].hi) return false;
    *out = d;
    return true;
}

static cJSON *coerce_scalar(const cJSON *v, gw_scalar s) {
    switch (s) {
    case GW_DT_JSON:
        return cJSON_Duplicate(v, true);
    case GW_DT_BOOL:
        if (cJSON_IsBool(v)) return cJSON_CreateBool(cJSON_IsTrue(v));
        if (cJSON_IsNumber(v) && (v->valuedouble == 0 || v->valuedouble == 1)) return cJSON_CreateBool(v->valuedouble == 1);
        if (cJSON_IsString(v)) {
            char *t = trimmed(v->valuestring);
            for (char *c = t; *c; c++) *c = (char)tolower((unsigned char)*c);
            int r = !strcmp(t, "true") || !strcmp(t, "1") ? 1 : !strcmp(t, "false") || !strcmp(t, "0") ? 0 : -1;
            free(t);
            if (r >= 0) return cJSON_CreateBool(r);
        }
        return NULL;
    case GW_DT_FLOAT:
    case GW_DT_DOUBLE: {
        double d;
        if (cJSON_IsNumber(v)) return gw_json_float(v->valuedouble);
        if (cJSON_IsString(v) && parse_float(v->valuestring, &d)) return gw_json_float(d);
        return NULL;
    }
    case GW_DT_STRING:
        if (cJSON_IsString(v)) return cJSON_CreateString(v->valuestring);
        if (cJSON_IsBool(v) || cJSON_IsNumber(v)) {
            char *s2 = gw_json_print(v);
            cJSON *out = cJSON_CreateString(s2);
            free(s2);
            return out;
        }
        return NULL;
    case GW_DT_DATETIME: {
        int64_t ms;
        if (cJSON_IsBool(v) || !gw_ts_parse(v, &ms)) return NULL;
        char buf[32];
        return cJSON_CreateString(gw_ts_format(ms, buf));
    }
    case GW_DT_GUID: {
        if (!cJSON_IsString(v) || !gw_is_uuid(v->valuestring)) return NULL;
        char buf[37];
        gw_uuid_lower(v->valuestring, buf);
        return cJSON_CreateString(buf);
    }
    case GW_DT_BYTES: {
        if (!cJSON_IsString(v)) return NULL;
        size_t n;
        uint8_t *b = gw_base64_decode(v->valuestring, &n, false);
        if (!b) return NULL;
        free(b);
        return cJSON_CreateString(v->valuestring);
    }
    default:
        if (is_int_scalar(s)) {
            double d;
            if (!to_int(v, s, &d)) return NULL;
            return cJSON_CreateNumber(d);
        }
        return NULL;
    }
}

cJSON *gw_coerce(const cJSON *in, gw_datatype dt, gw_err *err) {
    if (!in || cJSON_IsNull(in)) return cJSON_CreateNull();
    cJSON *out = NULL;
    if (dt.array) {
        if (cJSON_IsArray(in)) {
            out = cJSON_CreateArray();
            const cJSON *it;
            cJSON_ArrayForEach(it, in) {
                cJSON *c = coerce_scalar(it, dt.scalar);
                if (!c) {
                    cJSON_Delete(out);
                    out = NULL;
                    break;
                }
                cJSON_AddItemToArray(out, c);
            }
        }
    } else {
        out = coerce_scalar(in, dt.scalar);
    }
    if (!out) {
        char *s = gw_json_print(in);
        char *name = gw_datatype_name(dt);
        gw_fail(err, "type_mismatch", 422, "value %.80s cannot be converted to %s", s, name);
        free(s);
        free(name);
    }
    return out;
}

gw_datatype gw_infer_datatype(const cJSON *v) {
    gw_datatype dt = {GW_DT_JSON, false};
    if (cJSON_IsBool(v)) dt.scalar = GW_DT_BOOL;
    else if (gw_json_is_int(v) && !gw_json_is_float(v) && fabs(v->valuedouble) < 9.2e18) dt.scalar = GW_DT_INT64;
    else if (cJSON_IsNumber(v)) dt.scalar = GW_DT_DOUBLE;
    else if (cJSON_IsString(v)) dt.scalar = GW_DT_STRING;
    return dt;
}
