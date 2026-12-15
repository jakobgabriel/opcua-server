/* Sparkplug B array datatypes (Int8Array ... DateTimeArray), carried in bytes_value; see
 * gw_sp_value.h for the encoding rules. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "gw_sp_codec.h"
#include "gw_sp_value.h"
#include "gw_util.h"

static void *ar_array(gw_spm_arena *a, size_t n, size_t size) {
    void *p = size && n > SIZE_MAX / size ? NULL : gw_spm_alloc(a, n * size);
    if (!p) abort(); /* running out of memory while encoding is fatal, as for cJSON */
    return p;
}

static cJSON *int_json(int64_t v) { return cJSON_CreateNumber((double)v); }
static cJSON *uint_json(uint64_t v) { return cJSON_CreateNumber((double)v); }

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

bool gw_spv_is_array(int t) { return t >= GW_SP_INT8ARRAY && t <= GW_SP_DATETIMEARRAY; }

cJSON *gw_spv_array_decode(int t, const uint8_t *raw, size_t len) {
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
        for (size_t i = 0; i <= len; i++)
            if (i == len ? start < len : !raw[i]) { /* the last string may be unterminated */
                char *s = gw_bytes_str((const char *)raw + start, i - start);
                cJSON_AddItemToArray(out, cJSON_CreateString(s));
                free(s);
                start = i + 1;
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
        case GW_SP_DATETIMEARRAY: e = gw_spv_ts_json((int64_t)u); break;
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

uint8_t *gw_spv_array_encode(gw_spm_arena *a, int t, const cJSON *values, size_t *len, char **why) {
    size_t n = (size_t)cJSON_GetArraySize(values);
    if (t == GW_SP_BOOLEANARRAY) {
        *len = 4 + (n + 7) / 8;
        uint8_t *b = ar_array(a, *len, 1);
        wr_le(b, (uint64_t)n, 4);
        size_t i = 0;
        const cJSON *it;
        cJSON_ArrayForEach(it, values) {
            if (gw_spv_truthy(it)) b[4 + i / 8] |= (uint8_t)(0x80 >> (i % 8));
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
        uint8_t *b = ar_array(a, sb.len, 1);
        if (sb.len) memcpy(b, sb.buf, sb.len);
        gw_sb_free(&sb);
        return b;
    }
    size_t sz = elem_size(t), i = 0;
    *len = sz * n;
    uint8_t *b = ar_array(a, n, sz);
    const cJSON *it;
    cJSON_ArrayForEach(it, values) {
        uint64_t u;
        double d;
        if (t == GW_SP_DATETIMEARRAY) {
            int64_t ms;
            if (!gw_ts_parse(it, &ms)) {
                *why = gw_printf("element %zu is not a timestamp", i);
                return NULL;
            }
            u = (uint64_t)ms;
        } else if (!gw_spv_num_of(it, &d)) {
            *why = gw_printf("element %zu is not a number", i);
            return NULL;
        } else if (t == GW_SP_FLOATARRAY) {
            float f = (float)d;
            uint32_t bits;
            memcpy(&bits, &f, 4);
            u = bits;
        } else if (t == GW_SP_DOUBLEARRAY) {
            memcpy(&u, &d, 8);
        } else {
            if (!gw_spv_int_fits(d)) {
                *why = gw_printf("element %zu is out of range", i);
                return NULL;
            }
            u = d >= 9223372036854775808.0 ? (uint64_t)d : (uint64_t)(int64_t)d;
        }
        wr_le(b + i * sz, u, sz);
        i++;
    }
    return b;
}
