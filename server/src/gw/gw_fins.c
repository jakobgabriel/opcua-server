/* Omron FINS addressing and frame codec (see gw_fins.h). */
#define _GNU_SOURCE
#include "gw_fins.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

/* ------------------------------------------------------------------ areas */

static const struct {
    const char *name;
    fins_area area;
    uint8_t word, bit; /* memory area codes (CS/CJ/CP/NJ); 0: none */
} AREAS[] = {
    /* longest prefixes first */
    {"CIO", FINS_CIO, 0xB0, 0x30}, {"TF", FINS_TF, 0, 0x09},  {"CF", FINS_CF, 0, 0x09},
    {"DM", FINS_DM, 0x82, 0x02},   {"WR", FINS_WR, 0xB1, 0x31}, {"HR", FINS_HR, 0xB2, 0x32},
    {"AR", FINS_AR, 0xB3, 0x33},   {"D", FINS_DM, 0x82, 0x02},  {"W", FINS_WR, 0xB1, 0x31},
    {"H", FINS_HR, 0xB2, 0x32},    {"A", FINS_AR, 0xB3, 0x33},  {"T", FINS_TIM, 0x89, 0},
    {"C", FINS_CNT, 0x89, 0},      {"E", FINS_EM, 0, 0},
};

const char *fins_area_name(fins_area a) {
    static const char *const N[] = {"CIO", "W", "H", "A", "D", "E", "T", "C", "TF", "CF"};
    return N[a];
}

static uint8_t word_code(const fins_addr *a) {
    if (a->area == FINS_EM) return a->bank < 0x10 ? (uint8_t)(0xA0 + a->bank) : (uint8_t)(0x60 + a->bank - 0x10);
    for (size_t i = 0; i < sizeof AREAS / sizeof *AREAS; i++)
        if (AREAS[i].area == a->area) return AREAS[i].word;
    return 0;
}

static uint8_t bit_code(const fins_addr *a) {
    if (a->area == FINS_EM) return a->bank < 0x10 ? (uint8_t)(0x20 + a->bank) : (uint8_t)(0xE0 + a->bank - 0x10);
    for (size_t i = 0; i < sizeof AREAS / sizeof *AREAS; i++)
        if (AREAS[i].area == a->area) return AREAS[i].bit;
    return 0;
}

bool fins_writable(const fins_addr *a) {
    return a->area != FINS_TIM && a->area != FINS_CNT && a->area != FINS_TF && a->area != FINS_CF;
}

static bool is_flag(const fins_addr *a) { return a->area == FINS_TF || a->area == FINS_CF; }

uint8_t fins_read_code(const fins_addr *a) { return is_flag(a) ? 0x09 : word_code(a); }

uint16_t fins_read_word(const fins_addr *a) {
    int w = a->word;
    if (a->area == FINS_CNT || a->area == FINS_CF) w += 0x8000;
    return (uint16_t)w;
}

/* Word codes: DM 0x82, timer/counter PV 0x89, EM 0xA0..0xAF and 0x60..0x68, CIO W H A 0xB0..0xB3. */
int fins_unit_size(uint8_t code) {
    return code == 0x82 || code == 0x89 || (code >= 0xA0 && code <= 0xB3) || (code >= 0x60 && code <= 0x68) ? 2 : 1;
}

static const struct {
    const char *name;
    fins_type type;
    int words;
} TYPES[] = {
    {"bool", FINS_BOOL, 1},       {"int16", FINS_I16, 1},   {"uint16", FINS_U16, 1}, {"int32", FINS_I32, 2},
    {"uint32", FINS_U32, 2},      {"int64", FINS_I64, 4},   {"uint64", FINS_U64, 4}, {"float32", FINS_F32, 2},
    {"float64", FINS_F64, 4},     {"bcd16", FINS_BCD16, 1}, {"bcd32", FINS_BCD32, 2},
};

int fins_count(const fins_addr *a) {
    if (a->type == FINS_STRING) return (a->strlen + 1) / 2;
    for (size_t i = 0; i < sizeof TYPES / sizeof *TYPES; i++)
        if (TYPES[i].type == a->type) return TYPES[i].words;
    return 1;
}

bool fins_parse_order(const char *s, bool *byte_swap, bool *word_swap) {
    static const char *const ORDERS[] = {"abcd", "cdab", "badc", "dcba"};
    for (int i = 0; i < 4; i++)
        if (!strcmp(s, ORDERS[i])) {
            *word_swap = i == 1 || i == 3;
            *byte_swap = i == 2 || i == 3;
            return true;
        }
    return false;
}

/* A decimal integer in [lo, hi]. */
static bool parse_dec(const char *s, size_t n, long lo, long hi, long *out) {
    if (!n || n > 6) return false;
    long v = 0;
    for (size_t i = 0; i < n; i++) {
        if (!isdigit((unsigned char)s[i])) return false;
        v = v * 10 + (s[i] - '0');
    }
    if (v < lo || v > hi) return false;
    *out = v;
    return true;
}

static bool fail(char **why, char *msg) {
    *why = msg;
    return false;
}

#define SYNTAX "expected <area><word>[.<bit>][:<type>[:<order>]], e.g. D100, D100:float32 or CIO0.05"

bool fins_parse_address(const char *address, const char *order, fins_addr *out, char **why) {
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
    char up[16];
    size_t pl = 0;
    while (pl < sizeof up - 1 && isalpha((unsigned char)loc[pl])) {
        up[pl] = (char)toupper((unsigned char)loc[pl]);
        pl++;
    }
    up[pl] = 0;
    int ai = -1;
    for (size_t i = 0; i < sizeof AREAS / sizeof *AREAS && ai < 0; i++)
        if (!strcmp(up, AREAS[i].name)) ai = (int)i;
    /* "E" followed by a hex bank: the letters A-F of the bank are part of it (EA_10) */
    if (ai < 0 && up[0] == 'E') {
        pl = 1;
        ai = (int)(sizeof AREAS / sizeof *AREAS) - 1;
    }
    if (ai < 0) {
        fail(why, gw_printf("unknown area in '%s' (use CIO, W, H, A, D, E<bank>_, T, C, TF or CF)", loc));
        goto done;
    }
    out->area = AREAS[ai].area;
    const char *p = loc + pl;
    if (out->area == FINS_EM) {
        const char *us = strchr(p, '_');
        long bank = us && us > p && us - p <= 2 ? 0 : -1;
        for (const char *q = p; bank >= 0 && q < us; q++)
            bank = isxdigit((unsigned char)*q) ? bank * 16 + (isdigit((unsigned char)*q) ? *q - '0' : (toupper((unsigned char)*q) - 'A' + 10)) : -1;
        if (bank < 0 || bank > 0x18) {
            fail(why, gw_printf("'%s': an EM address is E<bank>_<word>, the bank 0 to 18 in hex (e.g. E0_100)", loc));
            goto done;
        }
        out->bank = (int)bank;
        p = us + 1;
    }
    const char *dot = strchr(p, '.');
    size_t wl = dot ? (size_t)(dot - p) : strlen(p);
    bool timers = out->area == FINS_TIM || out->area == FINS_CNT || is_flag(out);
    long v;
    if (!parse_dec(p, wl, 0, timers ? 4095 : 65535, &v)) {
        fail(why, timers ? gw_printf("'%s': a timer or counter number is 0 to 4095", loc)
                         : gw_printf("'%s': the word is a number from 0 to 65535", loc));
        goto done;
    }
    out->word = (int)v;
    if (dot) {
        if (timers) {
            fail(why, gw_printf("'%s': %s has no bits", loc, fins_area_name(out->area)));
            goto done;
        }
        if (!parse_dec(dot + 1, strlen(dot + 1), 0, 15, &v)) {
            fail(why, gw_printf("'%s': the bit is 0 to 15", loc));
            goto done;
        }
        out->bit = (int)v;
    }
    bool bits = out->bit >= 0 || is_flag(out);
    out->type = bits ? FINS_BOOL : FINS_U16;
    if (parts.n >= 2 && *parts.v[1]) {
        const char *ty = parts.v[1];
        bool known = false;
        for (size_t i = 0; i < sizeof TYPES / sizeof *TYPES; i++)
            if (!strcmp(ty, TYPES[i].name)) {
                out->type = TYPES[i].type;
                known = true;
            }
        if (!known && !strncmp(ty, "string", 6)) {
            if (!parse_dec(ty + 6, strlen(ty + 6), 1, 250, &v)) {
                fail(why, gw_printf("'%s': a string needs its length in bytes, 1 to 250 (e.g. string16)", ty));
                goto done;
            }
            out->type = FINS_STRING;
            out->strlen = (int)v;
            known = true;
        }
        if (!known) {
            fail(why, gw_printf("unknown type '%s' (use bool, int16, uint16, int32, uint32, int64, uint64, float32, "
                                "float64, bcd16, bcd32 or string<n>)",
                                ty));
            goto done;
        }
    }
    if (bits && out->type != FINS_BOOL) {
        fail(why, gw_printf("'%s' is a single bit; its type is bool", loc));
        goto done;
    }
    if (!bits && out->type == FINS_BOOL) {
        fail(why, gw_printf("'%s' is a word; give a bit (e.g. %s.0) or a numeric or string type", loc, loc));
        goto done;
    }
    if ((out->area == FINS_TIM || out->area == FINS_CNT) && out->type != FINS_U16 && out->type != FINS_I16 &&
        out->type != FINS_BCD16) {
        fail(why, strdup("a timer or counter present value is one word: uint16, int16 or bcd16"));
        goto done;
    }
    if (parts.n == 3 && bits) {
        fail(why, strdup("a word order applies to words only"));
        goto done;
    }
    const char *ord = parts.n == 3 ? parts.v[2] : order && *order ? order : "cdab";
    if (!fins_parse_order(ord, &out->byte_swap, &out->word_swap)) {
        fail(why, gw_printf("unknown word order '%s' (use abcd, cdab, badc or dcba)", ord));
        goto done;
    }
    if (out->word + fins_count(out) - 1 > 65535) {
        fail(why, strdup("the value runs past word 65535"));
        goto done;
    }
    ok = true;
done:
    gw_strv_free(&parts);
    return ok;
}

/* ------------------------------------------------------------------ values */

/* Wire words (big-endian each) <-> canonical big-endian bytes, applying the address's order.
 * Strings keep their word order: only byte_swap applies to them. */
static void wire_to_canon(const fins_addr *a, const uint8_t *in, int words, uint8_t *out) {
    bool ws = a->word_swap && a->type != FINS_STRING;
    for (int i = 0; i < words; i++) {
        const uint8_t *w = in + 2 * (ws ? words - 1 - i : i);
        out[2 * i] = a->byte_swap ? w[1] : w[0];
        out[2 * i + 1] = a->byte_swap ? w[0] : w[1];
    }
}

static void canon_to_wire(const fins_addr *a, const uint8_t *in, int words, uint8_t *out) {
    bool ws = a->word_swap && a->type != FINS_STRING;
    for (int i = 0; i < words; i++) {
        uint8_t *w = out + 2 * (ws ? words - 1 - i : i);
        w[0] = a->byte_swap ? in[2 * i + 1] : in[2 * i];
        w[1] = a->byte_swap ? in[2 * i] : in[2 * i + 1];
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

cJSON *fins_decode(const fins_addr *a, const uint8_t *data, char **why) {
    *why = NULL;
    if (is_flag(a)) return cJSON_CreateBool(data[0] & 1);
    if (a->bit >= 0) return cJSON_CreateBool((be(data, 2) >> a->bit) & 1);
    int n = fins_count(a);
    uint8_t b[512] = {0};
    wire_to_canon(a, data, n, b);
    uint64_t u = be(b, 2 * n > 8 ? 8 : 2 * n);
    switch (a->type) {
    case FINS_I16: return cJSON_CreateNumber((int16_t)u);
    case FINS_U16: return cJSON_CreateNumber((uint16_t)u);
    case FINS_I32: return cJSON_CreateNumber((int32_t)u);
    case FINS_U32: return cJSON_CreateNumber((uint32_t)u);
    case FINS_I64: return cJSON_CreateNumber((double)(int64_t)u);
    case FINS_U64: return cJSON_CreateNumber((double)u);
    case FINS_F32: {
        uint32_t w = (uint32_t)u;
        float f;
        memcpy(&f, &w, sizeof f);
        return gw_json_float(f);
    }
    case FINS_F64: {
        double f;
        memcpy(&f, &u, sizeof f);
        return gw_json_float(f);
    }
    case FINS_BCD16:
    case FINS_BCD32: {
        double v;
        int digits = a->type == FINS_BCD16 ? 4 : 8;
        if (!bcd(u, digits, &v)) {
            *why = gw_printf("0x%0*llX is not a BCD number", digits, (unsigned long long)u);
            return NULL;
        }
        return cJSON_CreateNumber(v);
    }
    case FINS_STRING: {
        char s[256];
        size_t len = strnlen((const char *)b, (size_t)a->strlen);
        memcpy(s, b, len);
        s[len] = 0;
        return cJSON_CreateString(s);
    }
    default: return cJSON_CreateNull();
    }
}

static bool bad_value(gw_err *err, const fins_addr *a, const char *why) {
    return gw_fail(err, "invalid_request", 422, "cannot write to %s%d: %s", fins_area_name(a->area), a->word, why);
}

bool fins_encode(const fins_addr *a, const cJSON *value, fins_write *w, gw_err *err) {
    memset(w, 0, sizeof *w);
    if (!fins_writable(a)) return bad_value(err, a, "the area is read-only");
    int n = fins_count(a);
    w->word = fins_read_word(a);
    if (a->bit >= 0) {
        if (!cJSON_IsBool(value) && !cJSON_IsNumber(value)) return bad_value(err, a, "expected a boolean");
        if (cJSON_IsNumber(value) && value->valuedouble != 0 && value->valuedouble != 1)
            return bad_value(err, a, "expected a boolean, 0 or 1");
        w->code = bit_code(a);
        w->bit = (uint8_t)a->bit;
        w->count = 1;
        w->data[0] = cJSON_IsTrue(value) || (cJSON_IsNumber(value) && value->valuedouble == 1);
        w->len = 1;
        return true;
    }
    w->code = word_code(a);
    w->count = (uint16_t)n;
    w->len = (size_t)(2 * n);
    uint8_t b[512] = {0};
    if (a->type == FINS_STRING) {
        if (!cJSON_IsString(value)) return bad_value(err, a, "expected a string");
        size_t len = strlen(value->valuestring);
        if (len > (size_t)a->strlen) return bad_value(err, a, "the string is longer than the field");
        memcpy(b, value->valuestring, len);
        canon_to_wire(a, b, n, w->data);
        return true;
    }
    double d;
    if (cJSON_IsBool(value)) d = cJSON_IsTrue(value) ? 1 : 0;
    else if (cJSON_IsNumber(value)) d = value->valuedouble;
    else return bad_value(err, a, "expected a number or a boolean");
    bool flt = a->type == FINS_F32 || a->type == FINS_F64;
    if (!isfinite(d) && !flt) return bad_value(err, a, "not a finite number");
    uint64_t u = 0;
    switch (a->type) {
    case FINS_I16:
    case FINS_U16:
    case FINS_I32:
    case FINS_U32:
    case FINS_I64:
    case FINS_U64: {
        static const double LO[] = {[FINS_I16] = -32768.0, [FINS_U16] = 0, [FINS_I32] = -2147483648.0,
                                    [FINS_U32] = 0, [FINS_I64] = -9223372036854775808.0, [FINS_U64] = 0};
        static const double HI[] = {[FINS_I16] = 32767.0, [FINS_U16] = 65535.0, [FINS_I32] = 2147483647.0,
                                    [FINS_U32] = 4294967295.0, [FINS_I64] = 9223372036854775807.0,
                                    [FINS_U64] = 18446744073709551615.0};
        if (d != floor(d)) return bad_value(err, a, "expected an integer");
        if (d < LO[a->type] || d > HI[a->type] || (a->type == FINS_I64 && d >= 9223372036854775808.0) ||
            (a->type == FINS_U64 && d >= 18446744073709551616.0))
            return bad_value(err, a, "out of range for the type");
        u = d < 0 ? (uint64_t)(int64_t)d : (uint64_t)d;
        break;
    }
    case FINS_BCD16:
    case FINS_BCD32: {
        int digits = a->type == FINS_BCD16 ? 4 : 8;
        if (d != floor(d) || d < 0 || d > (digits == 4 ? 9999.0 : 99999999.0))
            return bad_value(err, a, digits == 4 ? "a bcd16 value is an integer from 0 to 9999"
                                                 : "a bcd32 value is an integer from 0 to 99999999");
        uint64_t x = (uint64_t)d;
        for (int i = 0; i < digits; i++, x /= 10) u |= (x % 10) << (4 * i);
        break;
    }
    case FINS_F32: {
        float f = (float)d;
        uint32_t x;
        memcpy(&x, &f, sizeof x);
        u = x;
        break;
    }
    case FINS_F64: memcpy(&u, &d, sizeof u); break;
    default: break;
    }
    for (int i = 0; i < 2 * n; i++) b[i] = (uint8_t)(u >> (8 * (2 * n - 1 - i)));
    canon_to_wire(a, b, n, w->data);
    return true;
}

/* ------------------------------------------------------------------ frames */

size_t fins_command(uint8_t *buf, size_t cap, const fins_route *r, uint8_t sid, uint16_t cmd, const uint8_t *params,
                    size_t plen) {
    size_t n = FINS_HDR + 2 + plen;
    if (n > cap || n > FINS_MAX_FRAME) return 0;
    buf[0] = 0x80; /* command, response required */
    buf[1] = 0;
    buf[2] = 2;
    buf[3] = r->dna;
    buf[4] = r->da1;
    buf[5] = r->da2;
    buf[6] = r->sna;
    buf[7] = r->sa1;
    buf[8] = r->sa2;
    buf[9] = sid;
    buf[10] = (uint8_t)(cmd >> 8);
    buf[11] = (uint8_t)cmd;
    if (plen) memcpy(buf + 12, params, plen);
    return n;
}

void fins_read_params(uint8_t p[6], uint8_t code, uint16_t word, uint8_t bit, uint16_t count) {
    p[0] = code;
    p[1] = (uint8_t)(word >> 8);
    p[2] = (uint8_t)word;
    p[3] = bit;
    p[4] = (uint8_t)(count >> 8);
    p[5] = (uint8_t)count;
}

size_t fins_write_params(uint8_t *p, size_t cap, const fins_write *w) {
    if (cap < 6 + w->len) return 0;
    fins_read_params(p, w->code, w->word, w->bit, w->count);
    memcpy(p + 6, w->data, w->len);
    return 6 + w->len;
}

bool fins_parse_response(const uint8_t *buf, size_t n, fins_response *out) {
    memset(out, 0, sizeof *out);
    if (n < FINS_HDR + 4 || n > FINS_MAX_FRAME) return false;
    if (!(buf[0] & 0x40)) return false; /* a command, not a response */
    out->icf = buf[0];
    out->sna = buf[6];
    out->sa1 = buf[7];
    out->sa2 = buf[8];
    out->sid = buf[9];
    out->cmd = (uint16_t)(buf[10] << 8 | buf[11]);
    out->end = (uint16_t)((buf[12] & 0x7F) << 8 | (buf[13] & 0x3F));
    out->data = buf + 14;
    out->len = n - 14;
    return true;
}

const char *fins_end_text(uint16_t end) {
    static const struct {
        uint16_t code;
        const char *text;
    } T[] = {
        {0x0000, "normal completion"},
        {0x0001, "service cancelled"},
        {0x0101, "local node not in network"},
        {0x0102, "token timeout"},
        {0x0103, "retries failed"},
        {0x0104, "too many send frames"},
        {0x0105, "node address range error"},
        {0x0106, "node address duplication"},
        {0x0201, "destination node not in network"},
        {0x0202, "unit missing"},
        {0x0203, "third node missing"},
        {0x0204, "destination node busy"},
        {0x0205, "response timeout"},
        {0x0301, "communications controller error"},
        {0x0302, "CPU unit error"},
        {0x0303, "controller error"},
        {0x0304, "unit number error"},
        {0x0401, "undefined command"},
        {0x0402, "not supported by model or version"},
        {0x0501, "destination address setting error"},
        {0x0502, "no routing tables"},
        {0x0503, "routing table error"},
        {0x0504, "too many relays"},
        {0x1001, "command too long"},
        {0x1002, "command too short"},
        {0x1003, "elements and data do not match"},
        {0x1004, "command format error"},
        {0x1005, "header error"},
        {0x1101, "area classification missing"},
        {0x1102, "access size error"},
        {0x1103, "address range error"},
        {0x1104, "address range exceeded"},
        {0x1106, "program missing"},
        {0x1109, "relational error"},
        {0x110A, "duplicate data access"},
        {0x110B, "response too long"},
        {0x110C, "parameter error"},
        {0x2002, "protected"},
        {0x2003, "table missing"},
        {0x2004, "data missing"},
        {0x2005, "program missing"},
        {0x2006, "file missing"},
        {0x2007, "data mismatch"},
        {0x2101, "read-only"},
        {0x2102, "protected, cannot write data link table"},
        {0x2103, "cannot register"},
        {0x2105, "program missing"},
        {0x2106, "file missing"},
        {0x2107, "file name already exists"},
        {0x2108, "cannot change"},
        {0x2201, "not possible during execution"},
        {0x2202, "not possible while running"},
        {0x2203, "wrong PLC mode (PROGRAM)"},
        {0x2204, "wrong PLC mode (DEBUG)"},
        {0x2205, "wrong PLC mode (MONITOR)"},
        {0x2206, "wrong PLC mode (RUN)"},
        {0x2207, "specified node not polling node"},
        {0x2208, "step cannot be executed"},
        {0x2301, "file device missing"},
        {0x2302, "memory missing"},
        {0x2303, "clock missing"},
        {0x2401, "table missing"},
        {0x2502, "memory error"},
        {0x2503, "I/O setting error"},
        {0x2504, "too many I/O points"},
        {0x2505, "CPU bus error"},
        {0x2506, "I/O duplication"},
        {0x2507, "I/O bus error"},
        {0x2509, "SYSMAC BUS/2 error"},
        {0x250A, "CPU bus unit error"},
        {0x250D, "SYSMAC BUS number duplication"},
        {0x250F, "memory error"},
        {0x2510, "SYSMAC BUS terminator missing"},
        {0x2601, "no protection"},
        {0x2602, "incorrect password"},
        {0x2604, "protected"},
        {0x2605, "service already executing"},
        {0x2606, "service stopped"},
        {0x2607, "no execution right"},
        {0x2608, "settings not complete"},
        {0x2609, "necessary items not set"},
        {0x260A, "number already defined"},
        {0x260B, "error will not clear"},
        {0x3001, "no access right"},
        {0x4001, "service aborted"},
    };
    for (size_t i = 0; i < sizeof T / sizeof *T; i++)
        if (T[i].code == end) return T[i].text;
    return "unknown end code";
}

static void printable(char *dst, const uint8_t *src, size_t n) {
    size_t k = 0;
    for (size_t i = 0; i < n; i++) dst[k++] = src[i] >= 0x20 && src[i] < 0x7F ? (char)src[i] : ' ';
    while (k && dst[k - 1] == ' ') k--;
    dst[k] = 0;
}

bool fins_cpu_data(const fins_response *r, char model[21], char version[21]) {
    model[0] = version[0] = 0;
    if (r->len < 40) return false;
    printable(model, r->data, 20);
    printable(version, r->data + 20, 20);
    return true;
}

int fins_cpu_mode(const fins_response *r) { return r->len < 2 ? -1 : r->data[1]; }

int fins_cpu_fatal(const fins_response *r) { return r->len < 4 ? -1 : (int)(r->data[2] << 8 | r->data[3]); }

const char *fins_mode_name(int mode) {
    switch (mode) {
    case 0: return "PROGRAM";
    case 2: return "MONITOR";
    case 4: return "RUN";
    default: return "unknown";
    }
}

/* ------------------------------------------------------------------ FINS/TCP */

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

size_t fins_tcp_frame(uint8_t *buf, size_t cap, uint32_t command, uint32_t error, const uint8_t *body, size_t blen) {
    if (blen > FINS_MAX_FRAME || cap < FINS_TCP_HDR + blen) return 0;
    memcpy(buf, "FINS", 4);
    put32(buf + 4, (uint32_t)(8 + blen)); /* the bytes after the length field */
    put32(buf + 8, command);
    put32(buf + 12, error);
    if (blen) memcpy(buf + 16, body, blen);
    return FINS_TCP_HDR + blen;
}

const char *fins_tcp_header(const uint8_t h[FINS_TCP_HDR], uint32_t *command, uint32_t *error, size_t *body_len) {
    if (memcmp(h, "FINS", 4)) return "the PLC answered with something that is not FINS/TCP";
    uint32_t len = get32(h + 4);
    if (len < 8 || len > 8 + FINS_MAX_FRAME) return "the PLC sent a FINS/TCP frame with an invalid length";
    *command = get32(h + 8);
    *error = get32(h + 12);
    *body_len = len - 8;
    return NULL;
}

const char *fins_tcp_error_text(uint32_t code) {
    switch (code) {
    case 0x00: return "normal";
    case 0x01: return "the header is not FINS";
    case 0x02: return "the data is too long";
    case 0x03: return "the command is not supported";
    case 0x20: return "all FINS/TCP connections of the PLC are in use";
    case 0x21: return "the node is already connected";
    case 0x22: return "the client IP address is protected";
    case 0x23: return "the client node address is out of range";
    case 0x24: return "the client and the PLC have the same node address";
    case 0x25: return "all node addresses of the PLC are in use";
    default: return "unknown FINS/TCP error";
    }
}
