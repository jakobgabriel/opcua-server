/* MELSEC MC protocol addressing and values (see gw_melsec.h); frames are in gw_melsec_frame.c. */
#define _GNU_SOURCE
#include "gw_melsec.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

/* ------------------------------------------------------------------ devices */

static const mc_device DEVICES[] = {
    /* two-letter names first: SM before S, DX before D, ZR before Z */
    {"SM", 0x91, true, 10, false},  {"SB", 0xA1, true, 16, false}, {"DX", 0xA2, true, 16, false},
    {"DY", 0xA3, true, 16, false},  {"TS", 0xC1, true, 10, true},  {"TC", 0xC0, true, 10, true},
    {"SS", 0xC7, true, 10, true},   {"SC", 0xC6, true, 10, true},  {"CS", 0xC4, true, 10, true},
    {"CC", 0xC3, true, 10, true},   {"SD", 0xA9, false, 10, false}, {"SW", 0xB5, false, 16, false},
    {"ZR", 0xB0, false, 16, false}, {"TN", 0xC2, false, 10, false}, {"SN", 0xC8, false, 10, false},
    {"CN", 0xC5, false, 10, false}, {"X", 0x9C, true, 16, false},  {"Y", 0x9D, true, 16, false},
    {"M", 0x90, true, 10, false},   {"L", 0x92, true, 10, false},  {"F", 0x93, true, 10, false},
    {"V", 0x94, true, 10, false},   {"S", 0x98, true, 10, false},  {"B", 0xA0, true, 16, false},
    {"D", 0xA8, false, 10, false},  {"W", 0xB4, false, 16, false}, {"R", 0xAF, false, 10, false},
    {"Z", 0xCC, false, 10, false},
};

/* X and Y of an FX5 are numbered in octal: separate entries with base 8 */
static const mc_device FX5_X = {"X", 0x9C, true, 8, false}, FX5_Y = {"Y", 0x9D, true, 8, false};

bool mc_parse_series(const char *s, mc_series *out) {
    if (!strcmp(s, "ql") || !strcmp(s, "q") || !strcmp(s, "l")) *out = MC_QL;
    else if (!strcmp(s, "iqr")) *out = MC_IQR;
    else if (!strcmp(s, "fx5")) *out = MC_FX5;
    else return false;
    return true;
}

bool mc_writable(const mc_addr *a) { return !a->dev->bit_units && a->bit < 0; }

const char *mc_why_readonly(const mc_addr *a) {
    if (a->dev->bit_units) return "timer and counter contacts and coils are read-only";
    if (a->bit >= 0) return "a bit of a word device is read-only (MC protocol cannot write a single bit of a word); "
                            "write the whole word";
    return NULL;
}

static const struct {
    const char *name;
    mc_type type;
    int words;
} TYPES[] = {
    {"bool", MC_BOOL, 1},       {"int16", MC_I16, 1},   {"uint16", MC_U16, 1}, {"int32", MC_I32, 2},
    {"uint32", MC_U32, 2},      {"int64", MC_I64, 4},   {"uint64", MC_U64, 4}, {"float32", MC_F32, 2},
    {"float64", MC_F64, 4},     {"bcd16", MC_BCD16, 1}, {"bcd32", MC_BCD32, 2},
};

static int words_of(const mc_addr *a) {
    if (a->type == MC_STRING) return (a->strlen + 1) / 2;
    for (size_t i = 0; i < sizeof TYPES / sizeof *TYPES; i++)
        if (TYPES[i].type == a->type) return TYPES[i].words;
    return 1;
}

bool mc_bit_read(const mc_addr *a) { return a->dev->bit_units; }

uint32_t mc_read_start(const mc_addr *a) {
    if (a->dev->bit_units) return a->number;
    return a->dev->bit ? a->number / 16 : a->number;
}

int mc_count(const mc_addr *a) { return a->dev->bit_units || a->type == MC_BOOL ? 1 : words_of(a); }

uint32_t mc_read_number(const mc_addr *a, uint32_t start) {
    return a->dev->bit && !a->dev->bit_units ? start * 16 : start;
}

bool mc_parse_order(const char *s, bool *byte_swap, bool *word_swap) {
    static const char *const ORDERS[] = {"abcd", "cdab", "badc", "dcba"};
    for (int i = 0; i < 4; i++)
        if (!strcmp(s, ORDERS[i])) {
            *word_swap = i == 1 || i == 3;
            *byte_swap = i == 2 || i == 3;
            return true;
        }
    return false;
}

static int digit(char c, int base) {
    int d = isdigit((unsigned char)c) ? c - '0' : isxdigit((unsigned char)c) ? toupper((unsigned char)c) - 'A' + 10 : 99;
    return d < base ? d : -1;
}

/* A number in base, at most max. */
static bool parse_num(const char *s, size_t n, int base, uint64_t max, uint64_t *out) {
    if (!n || n > 12) return false;
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) {
        int d = digit(s[i], base);
        if (d < 0) return false;
        v = v * (uint64_t)base + (uint64_t)d;
    }
    if (v > max) return false;
    *out = v;
    return true;
}

static bool fail(char **why, char *msg) {
    *why = msg;
    return false;
}

#define SYNTAX "expected <device><number>[.<bit>][:<type>[:<order>]], e.g. D100, D100:float32, M10 or X1F"

/* The device a location starts with: the longest name after which a number in the device's base
 * follows (so "B" + "A0" is B, hex, and "DX10" is DX). */
static const mc_device *find_device(const char *loc, size_t numlen_of_loc, mc_series series, size_t *namelen) {
    for (size_t i = 0; i < sizeof DEVICES / sizeof *DEVICES; i++) {
        size_t nl = strlen(DEVICES[i].name);
        if (numlen_of_loc <= nl || strncasecmp(loc, DEVICES[i].name, nl)) continue;
        const mc_device *d = &DEVICES[i];
        if (series == MC_FX5 && d->code == 0x9C) d = &FX5_X;
        if (series == MC_FX5 && d->code == 0x9D) d = &FX5_Y;
        bool ok = true;
        for (size_t k = nl; k < numlen_of_loc && ok; k++) ok = digit(loc[k], d->base) >= 0;
        if (ok) {
            *namelen = nl;
            return d;
        }
    }
    return NULL;
}

bool mc_parse_address(const char *address, mc_series series, const char *order, mc_addr *out, char **why) {
    memset(out, 0, sizeof *out);
    out->bit = -1;
    *why = NULL;
    gw_strv parts = gw_split(address, ':', false);
    bool ok = false;
    if (parts.n < 1 || parts.n > 3 || !*parts.v[0]) {
        fail(why, strdup(SYNTAX));
        goto done;
    }
    const char *loc = parts.v[0];
    const char *dot = strchr(loc, '.');
    size_t ll = dot ? (size_t)(dot - loc) : strlen(loc), nl = 0;
    const mc_device *dev = find_device(loc, ll, series, &nl);
    if (!dev) {
        fail(why, gw_printf("'%s': unknown device or a number that does not fit it (use X Y M L F V S SM B SB DX DY "
                            "TS TC SS SC CS CC D SD W SW R ZR Z TN SN CN, then the number: hexadecimal for X Y B SB "
                            "DX DY W SW ZR%s)",
                            loc, series == MC_FX5 ? ", octal for X and Y on an FX5" : ""));
        goto done;
    }
    out->dev = dev;
    uint64_t v, max = series == MC_IQR ? 0x7FFFFFFF : 0xFFFFFF;
    if (!parse_num(loc + nl, ll - nl, dev->base, max, &v)) {
        fail(why, gw_printf("'%s': the device number is out of range", loc));
        goto done;
    }
    out->number = (uint32_t)v;
    if (dot) {
        if (dev->bit) {
            fail(why, gw_printf("'%s': %s is a bit device; a bit applies to word devices", loc, dev->name));
            goto done;
        }
        if (strlen(dot + 1) != 1 || digit(dot[1], 16) < 0) {
            fail(why, gw_printf("'%s': the bit is one hexadecimal digit, .0 to .F", loc));
            goto done;
        }
        out->bit = digit(dot[1], 16);
    }
    bool bits = out->bit >= 0 || dev->bit;
    out->type = bits ? MC_BOOL : MC_I16;
    if (parts.n >= 2 && *parts.v[1]) {
        const char *ty = parts.v[1];
        bool known = false;
        for (size_t i = 0; i < sizeof TYPES / sizeof *TYPES; i++)
            if (!strcmp(ty, TYPES[i].name)) {
                out->type = TYPES[i].type;
                known = true;
            }
        if (!known && !strncmp(ty, "string", 6)) {
            uint64_t n;
            if (!parse_num(ty + 6, strlen(ty + 6), 10, 250, &n) || !n) {
                fail(why, gw_printf("'%s': a string needs its length in bytes, 1 to 250 (e.g. string16)", ty));
                goto done;
            }
            out->type = MC_STRING;
            out->strlen = (int)n;
            known = true;
        }
        if (!known) {
            fail(why, gw_printf("unknown type '%s' (use bool, int16, uint16, int32, uint32, int64, uint64, float32, "
                                "float64, bcd16, bcd32 or string<n>)",
                                ty));
            goto done;
        }
    }
    if (out->bit >= 0 && out->type != MC_BOOL) {
        fail(why, gw_printf("'%s' is a single bit; its type is bool", loc));
        goto done;
    }
    if (!bits && out->type == MC_BOOL) {
        fail(why, gw_printf("'%s' is a word; give a bit (e.g. %s.0) or a numeric or string type", loc, loc));
        goto done;
    }
    if (dev->bit_units && out->type != MC_BOOL) {
        fail(why, gw_printf("'%s': a timer or counter contact or coil is a bool; read its current value from %cN", loc,
                            dev->name[0] == 'T' ? 'T' : dev->name[0] == 'S' ? 'S' : 'C'));
        goto done;
    }
    if (dev->bit && out->type != MC_BOOL && out->number % 16) {
        fail(why, gw_printf("'%s': words of a bit device start at a multiple of 16 (e.g. %s%s)", loc, dev->name,
                            dev->base == 16 ? "10" : dev->base == 8 ? "20" : "16"));
        goto done;
    }
    if (parts.n == 3 && out->type == MC_BOOL) {
        fail(why, strdup("a word order applies to words only"));
        goto done;
    }
    const char *ord = parts.n == 3 ? parts.v[2] : order && *order ? order : "cdab";
    if (!mc_parse_order(ord, &out->byte_swap, &out->word_swap)) {
        fail(why, gw_printf("unknown word order '%s' (use abcd, cdab, badc or dcba)", ord));
        goto done;
    }
    uint64_t last = (uint64_t)out->number + (dev->bit && out->type != MC_BOOL ? 16u * (uint64_t)words_of(out) : (uint64_t)words_of(out)) - 1;
    if (out->type != MC_BOOL && last > max) {
        fail(why, strdup("the value runs past the last device number"));
        goto done;
    }
    ok = true;
done:
    gw_strv_free(&parts);
    return ok;
}

/* ------------------------------------------------------------------ values */

/* Wire bytes <-> canonical big-endian bytes. On the wire every word is little-endian; the order
 * says how the value's bytes abcd (a most significant) lie in the words, taking each word as a
 * number (as FINS and Modbus do): cdab, the low word first, is the MELSEC way. */
static void wire_to_canon(const mc_addr *a, const uint8_t *in, int words, uint8_t *out) {
    for (int i = 0; i < words; i++) {
        const uint8_t *w = in + 2 * (a->word_swap ? words - 1 - i : i);
        /* w[1] is the high byte of the wire word: the big-endian word is w[1] w[0] */
        out[2 * i] = a->byte_swap ? w[0] : w[1];
        out[2 * i + 1] = a->byte_swap ? w[1] : w[0];
    }
}

static void canon_to_wire(const mc_addr *a, const uint8_t *in, int words, uint8_t *out) {
    for (int i = 0; i < words; i++) {
        uint8_t *w = out + 2 * (a->word_swap ? words - 1 - i : i);
        w[1] = a->byte_swap ? in[2 * i + 1] : in[2 * i];
        w[0] = a->byte_swap ? in[2 * i] : in[2 * i + 1];
    }
}

static uint64_t be(const uint8_t *b, int n) {
    uint64_t u = 0;
    for (int i = 0; i < n; i++) u = u << 8 | b[i];
    return u;
}

static bool bcd(uint64_t u, int digits, double *out) {
    double v = 0;
    for (int i = digits - 1; i >= 0; i--) {
        unsigned d = (unsigned)(u >> (4 * i)) & 0xF;
        if (d > 9) return false;
        v = v * 10 + d;
    }
    *out = v;
    return true;
}

cJSON *mc_decode(const mc_addr *a, const uint8_t *run, uint32_t run_start, char **why) {
    *why = NULL;
    uint32_t off = mc_read_start(a) - run_start;
    if (a->dev->bit_units) /* bit units: two points a byte, the first in the high nibble */
        return cJSON_CreateBool((run[off / 2] >> (off % 2 ? 0 : 4)) & 1);
    const uint8_t *d = run + 2 * (size_t)off;
    if (a->type == MC_BOOL) {
        unsigned word = (unsigned)(d[0] | d[1] << 8);
        return cJSON_CreateBool((word >> (a->bit >= 0 ? a->bit : (int)(a->number % 16))) & 1);
    }
    int n = words_of(a);
    if (a->type == MC_STRING) {
        char s[256];
        size_t len = strnlen((const char *)d, (size_t)a->strlen);
        memcpy(s, d, len);
        s[len] = 0;
        return cJSON_CreateString(s);
    }
    uint8_t b[8] = {0};
    wire_to_canon(a, d, n, b);
    uint64_t u = be(b, 2 * n);
    switch (a->type) {
    case MC_I16: return cJSON_CreateNumber((int16_t)u);
    case MC_U16: return cJSON_CreateNumber((uint16_t)u);
    case MC_I32: return cJSON_CreateNumber((int32_t)u);
    case MC_U32: return cJSON_CreateNumber((uint32_t)u);
    case MC_I64: return cJSON_CreateNumber((double)(int64_t)u);
    case MC_U64: return cJSON_CreateNumber((double)u);
    case MC_F32: {
        uint32_t w = (uint32_t)u;
        float f;
        memcpy(&f, &w, sizeof f);
        return gw_json_float(f);
    }
    case MC_F64: {
        double f;
        memcpy(&f, &u, sizeof f);
        return gw_json_float(f);
    }
    case MC_BCD16:
    case MC_BCD32: {
        double v;
        int digits = a->type == MC_BCD16 ? 4 : 8;
        if (!bcd(u, digits, &v)) {
            *why = gw_printf("0x%0*llX is not a BCD number", digits, (unsigned long long)u);
            return NULL;
        }
        return cJSON_CreateNumber(v);
    }
    default: return cJSON_CreateNull();
    }
}

static bool bad_value(gw_err *err, const mc_addr *a, const char *why) {
    return gw_fail(err, "invalid_request", 422, "cannot write to %s%u: %s", a->dev->name, a->number, why);
}

bool mc_encode(const mc_addr *a, const cJSON *value, mc_write *w, gw_err *err) {
    memset(w, 0, sizeof *w);
    if (!mc_writable(a)) return bad_value(err, a, mc_why_readonly(a));
    w->code = a->dev->code;
    w->number = a->number;
    if (a->type == MC_BOOL) {
        if (!cJSON_IsBool(value) && !cJSON_IsNumber(value)) return bad_value(err, a, "expected a boolean");
        if (cJSON_IsNumber(value) && value->valuedouble != 0 && value->valuedouble != 1)
            return bad_value(err, a, "expected a boolean, 0 or 1");
        w->bits = true;
        w->count = 1;
        w->data[0] = cJSON_IsTrue(value) || (cJSON_IsNumber(value) && value->valuedouble == 1) ? 0x10 : 0x00;
        w->len = 1;
        return true;
    }
    int n = words_of(a);
    w->count = (uint16_t)n;
    w->len = (size_t)(2 * n);
    if (a->type == MC_STRING) {
        if (!cJSON_IsString(value)) return bad_value(err, a, "expected a string");
        size_t len = strlen(value->valuestring);
        if (len > (size_t)a->strlen) return bad_value(err, a, "the string is longer than the field");
        memcpy(w->data, value->valuestring, len); /* the rest stays 0 */
        return true;
    }
    double d;
    if (cJSON_IsBool(value)) d = cJSON_IsTrue(value) ? 1 : 0;
    else if (cJSON_IsNumber(value)) d = value->valuedouble;
    else return bad_value(err, a, "expected a number or a boolean");
    bool flt = a->type == MC_F32 || a->type == MC_F64;
    if (!isfinite(d) && !flt) return bad_value(err, a, "not a finite number");
    uint64_t u = 0;
    switch (a->type) {
    case MC_I16:
    case MC_U16:
    case MC_I32:
    case MC_U32:
    case MC_I64:
    case MC_U64: {
        static const double LO[] = {[MC_I16] = -32768.0, [MC_U16] = 0, [MC_I32] = -2147483648.0,
                                    [MC_U32] = 0, [MC_I64] = -9223372036854775808.0, [MC_U64] = 0};
        static const double HI[] = {[MC_I16] = 32767.0, [MC_U16] = 65535.0, [MC_I32] = 2147483647.0,
                                    [MC_U32] = 4294967295.0, [MC_I64] = 9223372036854775807.0,
                                    [MC_U64] = 18446744073709551615.0};
        if (d != floor(d)) return bad_value(err, a, "expected an integer");
        if (d < LO[a->type] || d > HI[a->type] || (a->type == MC_I64 && d >= 9223372036854775808.0) ||
            (a->type == MC_U64 && d >= 18446744073709551616.0))
            return bad_value(err, a, "out of range for the type");
        u = d < 0 ? (uint64_t)(int64_t)d : (uint64_t)d;
        break;
    }
    case MC_BCD16:
    case MC_BCD32: {
        int digits = a->type == MC_BCD16 ? 4 : 8;
        if (d != floor(d) || d < 0 || d > (digits == 4 ? 9999.0 : 99999999.0))
            return bad_value(err, a, digits == 4 ? "a bcd16 value is an integer from 0 to 9999"
                                                 : "a bcd32 value is an integer from 0 to 99999999");
        uint64_t x = (uint64_t)d;
        for (int i = 0; i < digits; i++, x /= 10) u |= (x % 10) << (4 * i);
        break;
    }
    case MC_F32: {
        float f = (float)d;
        uint32_t x;
        memcpy(&x, &f, sizeof x);
        u = x;
        break;
    }
    case MC_F64: memcpy(&u, &d, sizeof u); break;
    default: break;
    }
    uint8_t b[8];
    for (int i = 0; i < 2 * n; i++) b[i] = (uint8_t)(u >> (8 * (2 * n - 1 - i)));
    canon_to_wire(a, b, n, w->data);
    return true;
}
