/* Modbus addressing and register codec (see gw_modbus.h). */
#define _GNU_SOURCE
#include "gw_modbus.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

static const char *const TABLES[] = {"coil", "di", "ir", "hr"};

static const struct {
    const char *name;
    mb_type type;
    int regs;
} TYPES[] = {
    {"bool", MB_BOOL, 1},    {"int16", MB_I16, 1},   {"uint16", MB_U16, 1},  {"int32", MB_I32, 2},
    {"uint32", MB_U32, 2},   {"int64", MB_I64, 4},   {"uint64", MB_U64, 4},  {"float32", MB_F32, 2},
    {"float64", MB_F64, 4},
};

const char *mb_table_name(mb_table t) { return TABLES[t]; }
bool mb_is_bit_table(mb_table t) { return t == MB_COIL || t == MB_DI; }

int mb_count(const mb_addr *a) {
    if (a->type == MB_STRING) return (a->strlen + 1) / 2;
    for (size_t i = 0; i < sizeof TYPES / sizeof *TYPES; i++)
        if (TYPES[i].type == a->type) return TYPES[i].regs;
    return 1;
}

bool mb_parse_order(const char *s, bool *byte_swap, bool *word_swap) {
    static const char *const ORDERS[] = {"abcd", "cdab", "badc", "dcba"};
    for (int i = 0; i < 4; i++)
        if (!strcmp(s, ORDERS[i])) {
            *word_swap = i == 1 || i == 3;
            *byte_swap = i == 2 || i == 3;
            return true;
        }
    return false;
}

/* A decimal integer in [lo, hi]; false otherwise. */
static bool parse_int(const char *s, long lo, long hi, long *out) {
    if (!*s) return false;
    for (const char *p = s; *p; p++)
        if (!isdigit((unsigned char)*p)) return false;
    errno = 0;
    long v = strtol(s, NULL, 10);
    if (errno || v < lo || v > hi) return false;
    *out = v;
    return true;
}

static bool fail(char **why, char *msg) {
    *why = msg;
    return false;
}

bool mb_parse_address(const char *address, const mb_defaults *d, mb_addr *out, char **why) {
    memset(out, 0, sizeof *out);
    *why = NULL;
    gw_strv parts = gw_split(address, ':', false);
    bool ok = false;
    gw_strv loc = {0};
    if (parts.n < 1 || parts.n > 3) {
        fail(why, strdup("expected [<unit>/]<table>/<offset>[:<type>[:<order>]]"));
        goto done;
    }
    loc = gw_split(parts.v[0], '/', false);
    if (loc.n != 2 && loc.n != 3) {
        fail(why, strdup("expected [<unit>/]<table>/<offset>, e.g. 1/hr/100"));
        goto done;
    }
    long v;
    size_t k = 0;
    out->unit = d && d->unit >= 0 ? d->unit : 1;
    if (loc.n == 3) {
        if (!parse_int(loc.v[0], 0, 255, &v)) {
            fail(why, gw_printf("unit '%s' is not a number from 0 to 255", loc.v[0]));
            goto done;
        }
        out->unit = (int)v;
        k = 1;
    }
    int t = -1;
    for (int i = 0; i < 4; i++)
        if (!strcmp(loc.v[k], TABLES[i])) t = i;
    if (t < 0) {
        fail(why, gw_printf("unknown table '%s' (use coil, di, ir or hr)", loc.v[k]));
        goto done;
    }
    out->table = (mb_table)t;
    int base = d ? d->base : 0;
    char *off = loc.v[k + 1], *dot = strchr(off, '.');
    bool bits = mb_is_bit_table(out->table);
    if (dot) { /* a bit of a register */
        *dot = 0;
        if (bits) {
            fail(why, gw_printf("%s holds single bits already; '.<bit>' is for ir and hr", TABLES[t]));
            goto done;
        }
        if (!parse_int(dot + 1, 0, 15, &v)) {
            fail(why, gw_printf("bit '%s' is not a number from 0 to 15", dot + 1));
            goto done;
        }
        out->has_bit = true;
        out->bit = (int)v;
    }
    if (!parse_int(off, base, 65535 + base, &v)) {
        fail(why, gw_printf("offset '%s' is not a number from %d to %d", off, base, 65535 + base));
        goto done;
    }
    out->offset = (int)v - base;

    out->type = bits || out->has_bit ? MB_BOOL : MB_U16;
    if (parts.n >= 2 && *parts.v[1]) {
        const char *ty = parts.v[1];
        bool known = false;
        for (size_t i = 0; i < sizeof TYPES / sizeof *TYPES; i++)
            if (!strcmp(ty, TYPES[i].name)) {
                out->type = TYPES[i].type;
                known = true;
            }
        if (!known && !strncmp(ty, "string", 6)) {
            if (!parse_int(ty + 6, 1, 250, &v)) {
                fail(why, gw_printf("'%s': a string needs its length in bytes, 1 to 250 (e.g. string16)", ty));
                goto done;
            }
            out->type = MB_STRING;
            out->strlen = (int)v;
            known = true;
        }
        if (!known) {
            fail(why, gw_printf("unknown type '%s' (use bool, int16, uint16, int32, uint32, int64, uint64, float32, "
                                "float64 or string<n>)",
                                ty));
            goto done;
        }
    }
    if (bits && out->type != MB_BOOL) {
        fail(why, gw_printf("%s holds single bits; its type is bool", TABLES[t]));
        goto done;
    }
    if (!bits && !out->has_bit && out->type == MB_BOOL) {
        fail(why, gw_printf("%s holds 16-bit registers; use a numeric or string type, or <offset>.<bit> for one bit",
                            TABLES[t]));
        goto done;
    }
    if (out->has_bit && out->type != MB_BOOL) {
        fail(why, strdup("a register bit is of type bool"));
        goto done;
    }
    const char *order = parts.n == 3 ? parts.v[2] : d && d->order ? d->order : "abcd";
    if (parts.n == 3 && (bits || out->has_bit)) {
        fail(why, strdup("a byte order applies to registers only"));
        goto done;
    }
    if (!mb_parse_order(order, &out->byte_swap, &out->word_swap)) {
        fail(why, gw_printf("unknown byte order '%s' (use abcd, cdab, badc or dcba)", order));
        goto done;
    }
    if (out->offset + mb_count(out) - 1 > 65535) {
        fail(why, strdup("the value runs past offset 65535"));
        goto done;
    }
    ok = true;
done:
    gw_strv_free(&loc);
    gw_strv_free(&parts);
    return ok;
}

/* ------------------------------------------------------------------ codec */

/* Canonical big-endian bytes <-> registers, applying the address's order. Strings
 * keep their word order: only byte_swap applies to them. */
static void bytes_to_regs(const mb_addr *a, const uint8_t *b, int n, uint16_t *regs) {
    bool ws = a->word_swap && a->type != MB_STRING;
    for (int i = 0; i < n; i++) {
        uint16_t w = (uint16_t)(b[2 * i] << 8 | b[2 * i + 1]);
        if (a->byte_swap) w = (uint16_t)(w << 8 | w >> 8);
        regs[ws ? n - 1 - i : i] = w;
    }
}

static void regs_to_bytes(const mb_addr *a, const uint16_t *regs, int n, uint8_t *b) {
    bool ws = a->word_swap && a->type != MB_STRING;
    for (int i = 0; i < n; i++) {
        uint16_t w = regs[ws ? n - 1 - i : i];
        if (a->byte_swap) w = (uint16_t)(w << 8 | w >> 8);
        b[2 * i] = (uint8_t)(w >> 8);
        b[2 * i + 1] = (uint8_t)w;
    }
}

static uint64_t be(const uint8_t *b, int n) {
    uint64_t u = 0;
    for (int i = 0; i < n; i++) u = u << 8 | b[i];
    return u;
}

cJSON *mb_decode(const mb_addr *a, const uint16_t *regs) {
    if (a->has_bit) return cJSON_CreateBool(regs[0] >> a->bit & 1);
    if (a->type == MB_BOOL) return cJSON_CreateBool(regs[0] != 0);
    int n = mb_count(a);
    uint8_t b[256] = {0};
    regs_to_bytes(a, regs, n, b);
    uint64_t u = be(b, 2 * n);
    switch (a->type) {
    case MB_I16: return cJSON_CreateNumber((int16_t)u);
    case MB_U16: return cJSON_CreateNumber((uint16_t)u);
    case MB_I32: return cJSON_CreateNumber((int32_t)u);
    case MB_U32: return cJSON_CreateNumber((uint32_t)u);
    case MB_I64: return cJSON_CreateNumber((double)(int64_t)u);
    case MB_U64: return cJSON_CreateNumber((double)u);
    case MB_F32: {
        uint32_t w = (uint32_t)u;
        float f;
        memcpy(&f, &w, sizeof f);
        return gw_json_float(f);
    }
    case MB_F64: {
        double f;
        memcpy(&f, &u, sizeof f);
        return gw_json_float(f);
    }
    case MB_STRING: {
        char s[256];
        size_t len = strnlen((const char *)b, (size_t)a->strlen);
        memcpy(s, b, len);
        s[len] = 0;
        return cJSON_CreateString(s);
    }
    default: return cJSON_CreateNull();
    }
}

static bool bad_value(gw_err *err, const mb_addr *a, const char *why) {
    return gw_fail(err, "invalid_request", 422, "cannot write to %d/%s/%d: %s", a->unit, mb_table_name(a->table),
                   a->offset, why);
}

bool mb_encode(const mb_addr *a, const cJSON *value, uint16_t *regs, gw_err *err) {
    int n = mb_count(a);
    memset(regs, 0, (size_t)n * sizeof *regs);
    if (a->type == MB_STRING) {
        if (!cJSON_IsString(value)) return bad_value(err, a, "expected a string");
        size_t len = strlen(value->valuestring);
        if (len > (size_t)a->strlen) return bad_value(err, a, "the string is longer than the field");
        uint8_t b[256] = {0};
        memcpy(b, value->valuestring, len);
        bytes_to_regs(a, b, n, regs);
        return true;
    }
    double d;
    if (cJSON_IsBool(value)) d = cJSON_IsTrue(value) ? 1 : 0;
    else if (cJSON_IsNumber(value)) d = value->valuedouble;
    else return bad_value(err, a, "expected a number or a boolean");
    if (!isfinite(d) && a->type != MB_F32 && a->type != MB_F64) return bad_value(err, a, "not a finite number");
    if (a->type == MB_BOOL) {
        regs[0] = d != 0;
        return true;
    }
    uint64_t u = 0;
    bool integral = d == floor(d);
    switch (a->type) {
    case MB_I16:
    case MB_U16:
    case MB_I32:
    case MB_U32:
    case MB_I64:
    case MB_U64: {
        static const double LO[] = {[MB_I16] = -32768.0, [MB_U16] = 0, [MB_I32] = -2147483648.0, [MB_U32] = 0,
                                    [MB_I64] = -9223372036854775808.0, [MB_U64] = 0};
        static const double HI[] = {[MB_I16] = 32767.0, [MB_U16] = 65535.0, [MB_I32] = 2147483647.0,
                                    [MB_U32] = 4294967295.0, [MB_I64] = 9223372036854775807.0,
                                    [MB_U64] = 18446744073709551615.0};
        if (!integral) return bad_value(err, a, "expected an integer");
        if (d < LO[a->type] || d > HI[a->type] || (a->type == MB_I64 && d >= 9223372036854775808.0) ||
            (a->type == MB_U64 && d >= 18446744073709551616.0))
            return bad_value(err, a, "out of range for the register type");
        u = d < 0 ? (uint64_t)(int64_t)d : (uint64_t)d;
        break;
    }
    case MB_F32: {
        float f = (float)d;
        uint32_t w;
        memcpy(&w, &f, sizeof w);
        u = w;
        break;
    }
    case MB_F64: memcpy(&u, &d, sizeof u); break;
    default: break;
    }
    uint8_t b[8];
    for (int i = 0; i < 2 * n; i++) b[i] = (uint8_t)(u >> (8 * (2 * n - 1 - i)));
    bytes_to_regs(a, b, n, regs);
    return true;
}
