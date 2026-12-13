#define _GNU_SOURCE
#include "gw_s7.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

/* ---- names ---- */

static const char *AREAS[] = {"DB", "I", "Q", "M", "T", "C"};
const char *s7_area_name(s7_area a) { return (unsigned)a < 6 ? AREAS[a] : "?"; }

static const struct {
    const char *name;
    s7_type type;
    int size;           /* bytes; 0: depends on the length */
    const char *dt;     /* tag datatype */
} TYPES[] = {
    {"bool", S7_BOOL, 1, "bool"},       {"byte", S7_BYTE, 1, "uint8"},     {"sint", S7_SINT, 1, "int8"},
    {"usint", S7_USINT, 1, "uint8"},    {"char", S7_CHAR, 1, "string"},    {"word", S7_WORD, 2, "uint16"},
    {"int", S7_INT, 2, "int16"},        {"uint", S7_UINT, 2, "uint16"},    {"date", S7_DATE, 2, "datetime"},
    {"s5time", S7_S5TIME, 2, "uint32"}, {"dword", S7_DWORD, 4, "uint32"},  {"dint", S7_DINT, 4, "int32"},
    {"udint", S7_UDINT, 4, "uint32"},   {"real", S7_REAL, 4, "float"},     {"time", S7_TIME, 4, "int32"},
    {"tod", S7_TOD, 4, "uint32"},       {"lword", S7_LWORD, 8, "uint64"},  {"lint", S7_LINT, 8, "int64"},
    {"ulint", S7_ULINT, 8, "uint64"},   {"lreal", S7_LREAL, 8, "double"},  {"dt", S7_DT, 8, "datetime"},
    {"dtl", S7_DTL, 12, "datetime"},    {"string", S7_STRING, 0, "string"}, {"wstring", S7_WSTRING, 0, "string"},
    {"counter", S7_COUNTER, 2, "uint16"}, {"struct", S7_UDT, 0, "json"},
};
#define NTYPES (sizeof TYPES / sizeof TYPES[0])

static int type_index(s7_type t) {
    for (size_t i = 0; i < NTYPES; i++)
        if (TYPES[i].type == t) return (int)i;
    return 0;
}

const char *s7_type_name(s7_type t) { return TYPES[type_index(t)].name; }
bool s7_is_composite(const s7_addr *a) { return a->count > 0 || a->type == S7_UDT; }
const char *s7_datatype(const s7_addr *a) { return s7_is_composite(a) ? "json" : TYPES[type_index(a->type)].dt; }

/* One element's bytes (a bool: 1). */
static int scalar_size(s7_type t, int len, const s7_struct *udt) {
    if (t == S7_STRING) return len + 2;
    if (t == S7_WSTRING) return 2 * len + 4;
    if (t == S7_UDT) return udt ? s7_struct_size(udt) : 0;
    return TYPES[type_index(t)].size;
}

/* Distance between array elements in bits: bools pack, anything larger than a byte
 * starts at an even byte. */
static long stride_bits(s7_type t, int len, const s7_struct *udt) {
    if (t == S7_BOOL) return 1;
    int n = scalar_size(t, len, udt);
    return (long)(n > 1 && n % 2 ? n + 1 : n) * 8;
}

int s7_size(const s7_addr *a) {
    if (a->count > 0) {
        if (a->type == S7_BOOL) return (a->bit + a->count + 7) / 8;
        return (int)((a->count - 1) * stride_bits(a->type, a->len, a->udt) / 8) + scalar_size(a->type, a->len, a->udt);
    }
    return scalar_size(a->type, a->len, a->udt);
}

bool s7_is_numeric(const s7_addr *a) {
    if (s7_is_composite(a)) return false;
    switch (a->type) {
    case S7_BOOL:
    case S7_CHAR:
    case S7_DATE:
    case S7_DT:
    case S7_DTL:
    case S7_STRING:
    case S7_WSTRING: return false;
    default: return true;
    }
}

bool s7_is_integral(const s7_addr *a) { return s7_is_numeric(a) && a->type != S7_REAL && a->type != S7_LREAL; }

const char *s7_not_writable(const s7_addr *a) {
    if (a->area == S7_I) return "inputs are written by the process image, not by clients";
    if (s7_is_composite(a)) return "a whole array or UDT is read only: write its members one by one";
    return NULL;
}

/* ---- parsing ---- */

static bool fail(char **why, char *msg) {
    *why = msg;
    return false;
}

/* Digits at *p into *out (bounded by hi); advances *p. */
static bool digits(const char **p, long hi, long *out) {
    if (!isdigit((unsigned char)**p)) return false;
    long v = 0;
    while (isdigit((unsigned char)**p)) {
        v = v * 10 + (**p - '0');
        if (v > hi) return false;
        (*p)++;
    }
    *out = v;
    return true;
}

/* Elementary type by name (case-insensitive; TIA spellings DATE_AND_TIME and
 * TIME_OF_DAY too); -1 when it is not one. */
static int elementary(const char *name) {
    char n[24];
    size_t i = 0;
    for (; name[i] && i < sizeof n - 1; i++) n[i] = (char)tolower((unsigned char)name[i]);
    if (name[i]) return -1;
    n[i] = 0;
    if (!strcmp(n, "date_and_time")) return S7_DT;
    if (!strcmp(n, "time_of_day")) return S7_TOD;
    for (size_t k = 0; k < NTYPES; k++)
        if (!strcmp(TYPES[k].name, n) && TYPES[k].type != S7_COUNTER && TYPES[k].type != S7_UDT) return (int)TYPES[k].type;
    return -1;
}

#define S7_NAME_MAX 128

/* "<type>[<len>][<count>]" or "<UDT>[<count>]" (a UDT name may be quoted). Sets type, len
 * and count; a name that is no elementary type goes to ref (S7_UDT). */
static bool parse_typestr(const char *s, s7_type *type, int *len, int *count, char ref[S7_NAME_MAX + 1], char **why) {
    char name[S7_NAME_MAX + 1];
    size_t n = 0;
    const char *p = s;
    bool quoted = *p == '"';
    if (quoted) {
        p++;
        while (*p && *p != '"' && n < S7_NAME_MAX) name[n++] = *p++;
        if (*p != '"') return fail(why, gw_printf("unterminated or too long type name in \"%s\"", s));
        p++;
    } else {
        while (*p && *p != '[' && n < S7_NAME_MAX) name[n++] = *p++;
        if (*p && *p != '[') return fail(why, gw_printf("the type name in \"%s\" is too long", s));
    }
    name[n] = 0;
    if (!n) return fail(why, strdup("empty type"));
    int t = quoted ? -1 : elementary(name);
    *len = 0;
    *count = 0;
    ref[0] = 0;
    if (t < 0) {
        *type = S7_UDT;
        memcpy(ref, name, n + 1);
    } else {
        *type = (s7_type)t;
    }
    if (*type == S7_STRING || *type == S7_WSTRING) {
        long max = *type == S7_STRING ? S7_MAX_STRING : S7_MAX_WSTRING, l = max;
        if (*p == '[') {
            p++;
            if (!digits(&p, max, &l) || l < 1 || *p != ']')
                return fail(why, gw_printf("%s[<n>] takes a length of 1..%ld", *type == S7_STRING ? "string" : "wstring", max));
            p++;
        }
        *len = (int)l;
    }
    if (*p == '[') {
        long c;
        p++;
        if (!digits(&p, 65536, &c) || c < 1 || *p != ']')
            return fail(why, gw_printf("[<n>] after a type takes a count of 1..65536 elements"));
        p++;
        *count = (int)c;
    }
    if (*p) return fail(why, gw_printf("unexpected \"%s\" after the type", p));
    return true;
}

static bool parse_type(const char *s, const s7_udts *udts, s7_addr *out, char **why) {
    char ref[S7_NAME_MAX + 1];
    if (!parse_typestr(s, &out->type, &out->len, &out->count, ref, why)) return false;
    if (out->type != S7_UDT) return true;
    if (udts == S7_UDTS_ANY) return true; /* layout unknown to the caller */
    out->udt = udts ? s7_udts_find(udts, ref) : NULL;
    if (!out->udt)
        return fail(why, udts ? gw_printf("unknown type \"%s\": not an S7 type nor a UDT of this connector", ref)
                              : gw_printf("unknown type \"%s\" (declare UDTs in the connector's udts)", ref));
    return true;
}

bool s7_parse_address(const char *address, s7_addr *out, char **why) {
    return s7_parse_address_udt(address, NULL, out, why);
}

bool s7_parse_address_udt(const char *address, const s7_udts *udts, s7_addr *out, char **why) {
    memset(out, 0, sizeof *out);
    *why = NULL;
    if (!address || !*address || strlen(address) > 200) return fail(why, strdup("expected an S7 address such as DB1.DBW4"));
    char loc[208];
    snprintf(loc, sizeof loc, "%s", address);
    char *colon = strchr(loc, ':');
    const char *type = NULL;
    if (colon) {
        *colon = 0;
        type = colon + 1;
    }
    for (char *c = loc; *c; c++) *c = (char)toupper((unsigned char)*c);
    const char *p = loc;
    long v;
    char size = 0; /* X B W D */
    bool timer_counter = false;
    if (p[0] == 'D' && p[1] == 'B') {
        p += 2;
        if (!digits(&p, 65535, &v) || v < 1) return fail(why, strdup("DB<n> takes a data block number of 1..65535"));
        out->area = S7_DB;
        out->db = (int)v;
        if (strncmp(p, ".DB", 3) != 0 || !strchr("XBWD", p[3]) || !p[3])
            return fail(why, gw_printf("expected DB%d.DBX<byte>.<bit>, DB%d.DBB/DBW/DBD<byte>", out->db, out->db));
        size = p[3];
        p += 4;
    } else if (strchr("IEQAM", p[0]) && p[0]) {
        out->area = p[0] == 'I' || p[0] == 'E' ? S7_I : p[0] == 'M' ? S7_M : S7_Q;
        p++;
        if (*p && strchr("XBWD", *p)) size = *p++;
        else size = 'X'; /* I0.1, M10.7 */
    } else if (p[0] == 'T' || p[0] == 'C' || p[0] == 'Z') {
        out->area = p[0] == 'T' ? S7_T : S7_C;
        p++;
        if (!digits(&p, 65535, &v) || *p) return fail(why, gw_printf("expected %c<number>", loc[0]));
        out->start = (int)v;
        out->type = out->area == S7_T ? S7_S5TIME : S7_COUNTER;
        timer_counter = true;
    } else {
        return fail(why, gw_printf("unknown area in \"%s\": use DB<n>.DB.., I, Q, M, T or C", address));
    }
    if (!timer_counter) {
        if (!digits(&p, 65535, &v)) return fail(why, gw_printf("expected a byte offset in \"%s\"", address));
        out->start = (int)v;
        if (size == 'X') {
            long bit;
            if (*p != '.' || (p++, !digits(&p, 7, &bit))) return fail(why, gw_printf("a bit address needs .<0..7> in \"%s\"", address));
            out->bit = (int)bit;
        }
        if (*p) return fail(why, gw_printf("unexpected \"%s\" in \"%s\"", p, address));
    }
    if (type && *type) {
        if (timer_counter) {
            char t[16];
            snprintf(t, sizeof t, "%s", type);
            for (char *c = t; *c; c++) *c = (char)tolower((unsigned char)*c);
            if ((out->area == S7_T && strcmp(t, "s5time") == 0) || (out->area == S7_C && strcmp(t, "counter") == 0))
                return true;
            return fail(why, gw_printf("%s takes no type", out->area == S7_T ? "a timer" : "a counter"));
        }
        if (!parse_type(type, udts, out, why)) return false;
        int sz = s7_size(out);
        if (s7_is_composite(out) && out->type != S7_BOOL && size != 'B')
            return fail(why, strdup("an array or UDT starts at a byte address (DBB/B)"));
        if (size == 'X' && out->type != S7_BOOL) return fail(why, strdup("a bit address holds a bool"));
        if (size != 'X' && out->type == S7_BOOL) return fail(why, strdup("a bool needs a bit address (DBX/X with .<bit>)"));
        if (out->count) {
        } else if (size == 'W' && sz != 2) return fail(why, gw_printf("%s does not fit a word (W): use B", s7_type_name(out->type)));
        if (size == 'D' && sz != 4) return fail(why, gw_printf("%s does not fit a double word (D): use B", s7_type_name(out->type)));
    } else if (!timer_counter) {
        out->type = size == 'X' ? S7_BOOL : size == 'B' ? S7_BYTE : size == 'W' ? S7_WORD : S7_DWORD;
    } else if (type) {
        return fail(why, strdup("empty type"));
    }
    if (out->area != S7_T && out->area != S7_C && (long)out->start + (long)s7_size(out) > 65536)
        return fail(why, strdup("the value runs past byte 65535"));
    return true;
}

/* ---- calendar (proleptic Gregorian, days since 1970-01-01) ---- */

static int64_t days_from_civil(int64_t y, unsigned m, unsigned d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (int64_t)doe - 719468;
}

static void civil_from_days(int64_t z, int *y, int *m, int *d) {
    z += 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t yy = (int64_t)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yy + (*m <= 2));
}

#define DAY_MS 86400000LL
static const int64_t DAYS_1990 = 7305; /* 1990-01-01 */

static int bcd(uint8_t b) { return (b >> 4) * 10 + (b & 15); }
static bool bcd_ok(uint8_t b) { return (b >> 4) < 10 && (b & 15) < 10; }
static uint8_t to_bcd(int v) { return (uint8_t)((v / 10) << 4 | v % 10); }

static cJSON *ts_json(int64_t ms) {
    char buf[32];
    return cJSON_CreateString(gw_ts_format(ms, buf));
}

static bool valid_date(int y, int m, int d) {
    static const int DAYS[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12 || d < 1 || d > DAYS[m - 1]) return false;
    return m != 2 || d < 29 || (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
}

/* ---- strings ---- */

static void put_utf8(gw_sb *sb, uint32_t c) {
    char b[4];
    int n;
    if (c < 0x80) b[0] = (char)c, n = 1;
    else if (c < 0x800) b[0] = (char)(0xC0 | c >> 6), b[1] = (char)(0x80 | (c & 63)), n = 2;
    else if (c < 0x10000)
        b[0] = (char)(0xE0 | c >> 12), b[1] = (char)(0x80 | (c >> 6 & 63)), b[2] = (char)(0x80 | (c & 63)), n = 3;
    else
        b[0] = (char)(0xF0 | c >> 18), b[1] = (char)(0x80 | (c >> 12 & 63)), b[2] = (char)(0x80 | (c >> 6 & 63)),
        b[3] = (char)(0x80 | (c & 63)), n = 4;
    gw_sb_addn(sb, b, (size_t)n);
}

/* The next code point of a UTF-8 string; -1 on invalid input. */
static int32_t next_utf8(const unsigned char **s) {
    const unsigned char *p = *s;
    uint32_t c = *p++;
    int extra = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
    if (extra < 0) return -1;
    if (extra) c &= 0x3F >> extra;
    for (int i = 0; i < extra; i++, p++) {
        if ((*p & 0xC0) != 0x80) return -1;
        c = c << 6 | (*p & 0x3F);
    }
    if ((extra == 1 && c < 0x80) || (extra == 2 && c < 0x800) || (extra == 3 && c < 0x10000) || c > 0x10FFFF ||
        (c >= 0xD800 && c <= 0xDFFF))
        return -1;
    *s = p;
    return (int32_t)c;
}

static cJSON *latin1_json(const uint8_t *b, int n) {
    gw_sb sb = {0};
    for (int i = 0; i < n; i++) put_utf8(&sb, b[i]);
    char *s = gw_sb_take(&sb);
    cJSON *j = cJSON_CreateString(s);
    free(s);
    return j;
}

static cJSON *utf16_json(const uint8_t *b, int n) {
    gw_sb sb = {0};
    for (int i = 0; i < n; i++) {
        uint32_t c = (uint32_t)b[2 * i] << 8 | b[2 * i + 1];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n) {
            uint32_t lo = (uint32_t)b[2 * i + 2] << 8 | b[2 * i + 3];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                i++;
            } else c = 0xFFFD;
        } else if (c >= 0xD800 && c <= 0xDFFF) c = 0xFFFD;
        put_utf8(&sb, c);
    }
    char *s = gw_sb_take(&sb);
    cJSON *j = cJSON_CreateString(s);
    free(s);
    return j;
}

/* ---- decode ---- */

static uint64_t be(const uint8_t *b, int n) {
    uint64_t u = 0;
    for (int i = 0; i < n; i++) u = u << 8 | b[i];
    return u;
}

static cJSON *s5time_json(const uint8_t *b) {
    static const int BASE[] = {10, 100, 1000, 10000};
    if (!bcd_ok(b[0] & 0x0F) || !bcd_ok(b[1])) return NULL;
    int count = (b[0] & 0x0F) * 100 + bcd(b[1]);
    return cJSON_CreateNumber((double)count * BASE[b[0] >> 4 & 3]);
}

static cJSON *decode_composite(const s7_addr *a, const uint8_t *b);

cJSON *s7_decode(const s7_addr *a, const uint8_t *b) {
    if (s7_is_composite(a)) return decode_composite(a, b);
    switch (a->type) {
    case S7_BOOL: return cJSON_CreateBool(b[0] != 0);
    case S7_BYTE:
    case S7_USINT: return cJSON_CreateNumber(b[0]);
    case S7_SINT: return cJSON_CreateNumber((int8_t)b[0]);
    case S7_CHAR: return latin1_json(b, b[0] ? 1 : 0);
    case S7_WORD:
    case S7_UINT: return cJSON_CreateNumber((uint16_t)be(b, 2));
    case S7_INT: return cJSON_CreateNumber((int16_t)be(b, 2));
    case S7_DATE: return ts_json((DAYS_1990 + (int64_t)be(b, 2)) * DAY_MS);
    case S7_S5TIME: return s5time_json(b);
    case S7_COUNTER: {
        if (!bcd_ok(b[0] & 0x0F) || !bcd_ok(b[1])) return NULL;
        return cJSON_CreateNumber((b[0] & 0x0F) * 100 + bcd(b[1]));
    }
    case S7_DWORD:
    case S7_UDINT: return cJSON_CreateNumber((uint32_t)be(b, 4));
    case S7_DINT:
    case S7_TIME: return cJSON_CreateNumber((int32_t)be(b, 4));
    case S7_TOD: {
        uint32_t ms = (uint32_t)be(b, 4);
        return ms < DAY_MS ? cJSON_CreateNumber(ms) : NULL;
    }
    case S7_REAL: {
        uint32_t w = (uint32_t)be(b, 4);
        float f;
        memcpy(&f, &w, sizeof f);
        return gw_json_float(f);
    }
    case S7_LWORD:
    case S7_ULINT: return cJSON_CreateNumber((double)be(b, 8));
    case S7_LINT: return cJSON_CreateNumber((double)(int64_t)be(b, 8));
    case S7_LREAL: {
        uint64_t u = be(b, 8);
        double f;
        memcpy(&f, &u, sizeof f);
        return gw_json_float(f);
    }
    case S7_DT: {
        for (int i = 0; i < 7; i++)
            if (!bcd_ok(b[i])) return NULL;
        if ((b[7] >> 4) > 9) return NULL;
        int yy = bcd(b[0]), y = yy >= 90 ? 1900 + yy : 2000 + yy, m = bcd(b[1]), d = bcd(b[2]), h = bcd(b[3]),
            mi = bcd(b[4]), s = bcd(b[5]), ms = bcd(b[6]) * 10 + (b[7] >> 4);
        if (!valid_date(y, m, d) || h > 23 || mi > 59 || s > 59) return NULL;
        return ts_json(days_from_civil(y, (unsigned)m, (unsigned)d) * DAY_MS + ((h * 60 + mi) * 60 + s) * 1000LL + ms);
    }
    case S7_DTL: {
        int y = (int)be(b, 2), m = b[2], d = b[3], h = b[5], mi = b[6], s = b[7];
        uint32_t ns = (uint32_t)be(b + 8, 4);
        if (y < 1970 || y > 2554 || !valid_date(y, m, d) || h > 23 || mi > 59 || s > 59 || ns > 999999999) return NULL;
        return ts_json(days_from_civil(y, (unsigned)m, (unsigned)d) * DAY_MS + ((h * 60 + mi) * 60 + s) * 1000LL +
                       ns / 1000000);
    }
    case S7_STRING: {
        int n = b[1];
        if (n > b[0]) n = b[0];
        if (n > a->len) n = a->len;
        return latin1_json(b + 2, n);
    }
    case S7_WSTRING: {
        int max = (int)be(b, 2), n = (int)be(b + 2, 2);
        if (n > max) n = max;
        if (n > a->len) n = a->len;
        return utf16_json(b + 4, n);
    }
    default: return NULL;
    }
}

/* ---- encode ---- */

static bool bad_value(gw_err *err, const s7_addr *a, const char *why) {
    if (a->area == S7_DB)
        return gw_fail(err, "invalid_request", 422, "cannot write %s to DB%d at byte %d: %s", s7_type_name(a->type),
                       a->db, a->start, why);
    return gw_fail(err, "invalid_request", 422, "cannot write %s to %s at %d: %s", s7_type_name(a->type),
                   s7_area_name(a->area), a->start, why);
}

static void put_be(uint8_t *b, uint64_t u, int n) {
    for (int i = 0; i < n; i++) b[i] = (uint8_t)(u >> (8 * (n - 1 - i)));
}

static bool encode_time(const s7_addr *a, const cJSON *value, uint8_t *b, gw_err *err) {
    int64_t ms;
    if (!gw_ts_parse(value, &ms)) return bad_value(err, a, "expected an RFC 3339 timestamp");
    /* every S7 date type starts in 1970 or later and ends before 2555 */
    if (ms < 0 || ms >= 18640915200000LL) return bad_value(err, a, "the time is outside what the type holds");
    int64_t days = ms / DAY_MS;
    int64_t rest = ms - days * DAY_MS;
    int y, m, d;
    civil_from_days(days, &y, &m, &d);
    int h = (int)(rest / 3600000), mi = (int)(rest / 60000 % 60), s = (int)(rest / 1000 % 60), msec = (int)(rest % 1000);
    switch (a->type) {
    case S7_DATE:
        if (days < DAYS_1990 || days - DAYS_1990 > 65535 || rest) return bad_value(err, a, "expected a date (midnight UTC) from 1990-01-01 to 2169-06-06");
        put_be(b, (uint64_t)(days - DAYS_1990), 2);
        return true;
    case S7_DT: {
        if (y < 1990 || y > 2089) return bad_value(err, a, "DATE_AND_TIME covers 1990 to 2089");
        int wd = (int)((days + 4) % 7) + 1; /* 1 = Sunday; 1970-01-01 was a Thursday */
        uint8_t v[8] = {to_bcd(y % 100), to_bcd(m), to_bcd(d), to_bcd(h), to_bcd(mi), to_bcd(s), to_bcd(msec / 10),
                        (uint8_t)((msec % 10) << 4 | wd)};
        memcpy(b, v, 8);
        return true;
    }
    case S7_DTL: {
        if (y < 1970 || y > 2554) return bad_value(err, a, "DTL covers 1970 to 2554");
        put_be(b, (uint64_t)y, 2);
        b[2] = (uint8_t)m, b[3] = (uint8_t)d, b[4] = (uint8_t)((days + 4) % 7 + 1), b[5] = (uint8_t)h,
        b[6] = (uint8_t)mi, b[7] = (uint8_t)s;
        put_be(b + 8, (uint64_t)msec * 1000000u, 4);
        return true;
    }
    default: return false;
    }
}

static bool encode_string(const s7_addr *a, const char *s, uint8_t *b, gw_err *err) {
    const unsigned char *p = (const unsigned char *)s;
    int n = 0;
    if (a->type == S7_CHAR || a->type == S7_STRING) {
        int max = a->type == S7_CHAR ? 1 : a->len;
        uint8_t *out = a->type == S7_CHAR ? b : b + 2;
        while (*p) {
            int32_t c = next_utf8(&p);
            if (c < 0) return bad_value(err, a, "not valid UTF-8");
            if (c > 0xFF) return bad_value(err, a, "a character outside Latin-1 (use WSTRING)");
            if (n == max) return bad_value(err, a, "the string is longer than the field");
            out[n++] = (uint8_t)c;
        }
        if (a->type == S7_STRING) b[0] = (uint8_t)a->len, b[1] = (uint8_t)n;
        return true;
    }
    while (*p) {
        int32_t c = next_utf8(&p);
        if (c < 0) return bad_value(err, a, "not valid UTF-8");
        int units = c > 0xFFFF ? 2 : 1;
        if (n + units > a->len) return bad_value(err, a, "the string is longer than the field");
        if (units == 2) {
            uint32_t v = (uint32_t)c - 0x10000;
            put_be(b + 4 + 2 * n++, 0xD800 + (v >> 10), 2);
            put_be(b + 4 + 2 * n++, 0xDC00 + (v & 0x3FF), 2);
        } else put_be(b + 4 + 2 * n++, (uint64_t)c, 2);
    }
    put_be(b, (uint64_t)a->len, 2);
    put_be(b + 2, (uint64_t)n, 2);
    return true;
}

bool s7_encode(const s7_addr *a, const cJSON *value, uint8_t *b, gw_err *err) {
    if (s7_is_composite(a)) return bad_value(err, a, s7_not_writable(a));
    memset(b, 0, (size_t)s7_size(a));
    if (a->area == S7_T || a->area == S7_C) {
        if (a->area == S7_C) {
            if (!cJSON_IsNumber(value) || value->valuedouble != floor(value->valuedouble) || value->valuedouble < 0 ||
                value->valuedouble > 999)
                return bad_value(err, a, "a counter holds 0..999");
            int v = (int)value->valuedouble;
            b[0] = (uint8_t)(v / 100), b[1] = to_bcd(v % 100);
            return true;
        }
    }
    switch (a->type) {
    case S7_CHAR:
    case S7_STRING:
    case S7_WSTRING:
        if (!cJSON_IsString(value)) return bad_value(err, a, "expected a string");
        return encode_string(a, value->valuestring, b, err);
    case S7_DATE:
    case S7_DT:
    case S7_DTL: return encode_time(a, value, b, err);
    default: break;
    }
    double d;
    if (cJSON_IsBool(value)) d = cJSON_IsTrue(value) ? 1 : 0;
    else if (cJSON_IsNumber(value)) d = value->valuedouble;
    else return bad_value(err, a, "expected a number or a boolean");
    if (a->type == S7_REAL || a->type == S7_LREAL) {
        if (a->type == S7_REAL) {
            float f = (float)d;
            uint32_t w;
            memcpy(&w, &f, sizeof w);
            put_be(b, w, 4);
        } else {
            uint64_t u;
            memcpy(&u, &d, sizeof u);
            put_be(b, u, 8);
        }
        return true;
    }
    if (!isfinite(d)) return bad_value(err, a, "not a finite number");
    if (a->type == S7_BOOL) {
        b[0] = d != 0;
        return true;
    }
    if (d != floor(d)) return bad_value(err, a, "expected an integer");
    if (a->type == S7_S5TIME) {
        /* The finest time base that holds the value exactly, else the coarsest that holds it. */
        static const int BASE[] = {10, 100, 1000, 10000};
        if (d < 0 || d > 9990000) return bad_value(err, a, "S5TIME holds 0 to 9990 s");
        long ms = (long)d;
        int base = -1;
        for (int i = 0; i < 4 && base < 0; i++)
            if (ms % BASE[i] == 0 && ms / BASE[i] <= 999) base = i;
        for (int i = 0; i < 4 && base < 0; i++)
            if (ms / BASE[i] <= 999) base = i;
        long count = ms / BASE[base];
        b[0] = (uint8_t)(base << 4 | count / 100), b[1] = to_bcd((int)(count % 100));
        return true;
    }
    double lo, hi;
    int n = s7_size(a);
    switch (a->type) {
    case S7_SINT: lo = -128, hi = 127; break;
    case S7_INT: lo = -32768, hi = 32767; break;
    case S7_DINT:
    case S7_TIME: lo = -2147483648.0, hi = 2147483647.0; break;
    case S7_TOD: lo = 0, hi = DAY_MS - 1; break;
    case S7_LINT: lo = -9223372036854775808.0, hi = 9223372036854774784.0; break;
    case S7_LWORD:
    case S7_ULINT: lo = 0, hi = 18446744073709549568.0; break;
    default: lo = 0, hi = n == 1 ? 255 : n == 2 ? 65535 : 4294967295.0; break;
    }
    if (d < lo || d > hi) return bad_value(err, a, "out of range for the type");
    uint64_t u = d < 0 ? (uint64_t)(int64_t)d : (uint64_t)d;
    put_be(b, u, n);
    return true;
}

/* ======================================================================
 * UDTs: layouts from TIA Portal / STEP 7 sources and explicit JSON
 * ====================================================================== */

#define S7_MAX_DIMS 6
#define S7_MAX_DEPTH 32

typedef struct {
    char *name;
    s7_type type; /* S7_UDT: sub */
    int len;
    char *ref;           /* UDT name until resolved */
    s7_struct *sub;
    int ndims;           /* 0: not an array */
    int lo[S7_MAX_DIMS], n[S7_MAX_DIMS];
    long total;          /* elements (1 when not an array) */
    long offset;         /* bits from the start of the struct */
    bool placed;         /* explicit offset */
} s7_member;

struct s7_struct {
    char *name;  /* NULL: an inline STRUCT */
    char *where; /* "file:line" or "types/<name>", for messages */
    s7_member *m;
    int n, cap;
    int size;       /* bytes, even */
    int fixed_size; /* explicit "size"; 0: computed */
    int state;      /* 0 new, 1 being laid out, 2 done */
};

struct s7_udts {
    gw_map *by_name; /* lower-case name -> s7_struct */
    s7_struct **all;
    size_t n, cap;
};

static void lower(char *d, const char *s, size_t cap) {
    size_t i = 0;
    for (; s[i] && i < cap - 1; i++) d[i] = (char)tolower((unsigned char)s[i]);
    d[i] = 0;
}

s7_udts *s7_udts_new(void) {
    s7_udts *u = calloc(1, sizeof *u);
    u->by_name = gw_map_new();
    return u;
}

void s7_udts_free(s7_udts *u) {
    if (!u || u == S7_UDTS_ANY) return;
    for (size_t i = 0; i < u->n; i++) {
        s7_struct *s = u->all[i];
        for (int k = 0; k < s->n; k++) {
            free(s->m[k].name);
            free(s->m[k].ref);
        }
        free(s->m);
        free(s->name);
        free(s->where);
        free(s);
    }
    free(u->all);
    gw_map_free(u->by_name);
    free(u);
}

size_t s7_udts_count(const s7_udts *u) { return u && u != S7_UDTS_ANY ? gw_map_count(u->by_name) : 0; }

const s7_struct *s7_udts_find(const s7_udts *u, const char *name) {
    if (!u || u == S7_UDTS_ANY || !name) return NULL;
    char k[S7_NAME_MAX + 1];
    lower(k, name, sizeof k);
    const s7_struct *s = gw_map_get(u->by_name, k);
    return s && s->state == 2 ? s : NULL;
}

const char *s7_struct_name(const s7_struct *s) { return s && s->name ? s->name : "struct"; }
const char *s7_struct_where(const s7_struct *s) { return s && s->where ? s->where : ""; }

bool s7_udts_declares(const s7_udts *u, const char *name) {
    if (!u || u == S7_UDTS_ANY || !name) return false;
    char k[S7_NAME_MAX + 1];
    lower(k, name, sizeof k);
    return gw_map_has(u->by_name, k);
}

gw_strv s7_udts_names(const s7_udts *u) {
    gw_strv out = {0};
    if (!u || u == S7_UDTS_ANY) return out;
    gw_strv keys = gw_map_keys_sorted(u->by_name);
    for (size_t i = 0; i < keys.n; i++) {
        const s7_struct *s = gw_map_get(u->by_name, keys.v[i]);
        gw_strv_push(&out, s->name);
    }
    gw_strv_free(&keys);
    return out;
}
int s7_struct_size(const s7_struct *s) { return s ? s->size : 0; }

static s7_struct *new_struct(s7_udts *u, const char *name, char *where) {
    s7_struct *s = calloc(1, sizeof *s);
    s->name = name ? strdup(name) : NULL;
    s->where = where;
    if (u->n == u->cap) {
        u->cap = u->cap ? 2 * u->cap : 16;
        u->all = realloc(u->all, u->cap * sizeof *u->all);
    }
    u->all[u->n++] = s;
    return s;
}

static bool name_struct(s7_udts *u, s7_struct *s, char **why) {
    char k[S7_NAME_MAX + 1];
    lower(k, s->name, sizeof k);
    if (elementary(s->name) >= 0) return fail(why, gw_printf("%s: \"%s\" is the name of an S7 type", s->where, s->name));
    s7_struct *old = gw_map_get(u->by_name, k);
    if (old) return fail(why, gw_printf("%s: UDT \"%s\" is also declared at %s", s->where, s->name, old->where));
    gw_map_set(u->by_name, k, s);
    return true;
}

static s7_member *add_member(s7_struct *s, const char *name, char **why) {
    for (int i = 0; i < s->n; i++)
        if (!strcasecmp(s->m[i].name, name))
            return fail(why, gw_printf("%s: member \"%s\" is declared twice", s->where, name)), NULL;
    if (s->n == s->cap) {
        s->cap = s->cap ? 2 * s->cap : 8;
        s->m = realloc(s->m, (size_t)s->cap * sizeof *s->m);
    }
    s7_member *m = &s->m[s->n++];
    memset(m, 0, sizeof *m);
    m->name = strdup(name);
    m->total = 1;
    return m;
}

/* ---- layout ---- */

/* Bits a member takes, padding included (arrays, structs, UDTs: an even number of bytes). */
static long member_bits(const s7_member *m) {
    if (!m->ndims) {
        if (m->type == S7_BOOL) return 1;
        return (long)scalar_size(m->type, m->len, m->sub) * 8;
    }
    long bits = m->total * stride_bits(m->type, m->len, m->sub);
    return (bits + 15) / 16 * 16;
}

static bool lay_out(s7_udts *u, s7_struct *s, int depth, char **why) {
    if (s->state == 2) return true;
    if (s->state == 1 || depth > S7_MAX_DEPTH)
        return fail(why, gw_printf("%s: %s contains itself", s->where, s7_struct_name(s)));
    s->state = 1;
    for (int i = 0; i < s->n; i++) {
        s7_member *m = &s->m[i];
        if (m->ref) {
            char k[S7_NAME_MAX + 1];
            lower(k, m->ref, sizeof k);
            m->sub = gw_map_get(u->by_name, k);
            if (!m->sub)
                return fail(why, gw_printf("%s: member \"%s\": unknown type \"%s\"", s->where, m->name, m->ref));
        }
        if (m->sub && !lay_out(u, m->sub, depth + 1, why)) return false;
    }
    bool placed = s->n && s->m[0].placed;
    long cur = 0, end = 0;
    for (int i = 0; i < s->n; i++) {
        s7_member *m = &s->m[i];
        if (m->placed != placed)
            return fail(why, gw_printf("%s: give every member an offset, or none", s->where));
        long bits = member_bits(m);
        if (!placed) {
            if (m->ndims || m->type != S7_BOOL) {
                cur = (cur + 7) / 8 * 8;
                if (m->ndims || m->type == S7_UDT || scalar_size(m->type, m->len, m->sub) > 1) cur = (cur + 15) / 16 * 16;
            }
            m->offset = cur;
            cur += bits;
        } else {
            if ((m->ndims || m->type != S7_BOOL) && m->offset % 8)
                return fail(why, gw_printf("%s: member \"%s\": only a bool takes a bit offset", s->where, m->name));
        }
        if (m->offset + bits > end) end = m->offset + bits;
        if (end > 65536L * 8)
            return fail(why, gw_printf("%s: %s is larger than 65536 bytes", s->where, s7_struct_name(s)));
    }
    if (!s->n) return fail(why, gw_printf("%s: %s has no members", s->where, s7_struct_name(s)));
    long size = (end + 15) / 16 * 2;
    if (s->fixed_size) {
        if (s->fixed_size < (end + 7) / 8)
            return fail(why, gw_printf("%s: size %d is smaller than the members (%ld bytes)", s->where, s->fixed_size, (end + 7) / 8));
        size = s->fixed_size;
    }
    s->size = (int)size;
    s->state = 2;
    return true;
}

bool s7_udts_finish(s7_udts *u, char **why) {
    *why = NULL;
    for (size_t i = 0; i < u->n; i++)
        if (!lay_out(u, u->all[i], 0, why)) return false;
    return true;
}

/* ---- decode ---- */

static cJSON *decode_at(s7_type t, int len, const s7_struct *sub, const uint8_t *b, long bit, int depth);

static cJSON *decode_struct(const s7_struct *s, const uint8_t *b, int depth);

/* Elements of a member, nested by dimension (the last index runs fastest). */
static cJSON *decode_dims(const s7_member *m, const uint8_t *b, long base, int d, long *k, int depth) {
    cJSON *arr = cJSON_CreateArray();
    long stride = stride_bits(m->type, m->len, m->sub);
    for (int i = 0; i < m->n[d]; i++) {
        cJSON *v = d + 1 < m->ndims ? decode_dims(m, b, base, d + 1, k, depth)
                                    : decode_at(m->type, m->len, m->sub, b, base + (*k)++ * stride, depth);
        cJSON_AddItemToArray(arr, v);
    }
    return arr;
}

/* One value at a bit position; JSON null for a value the type cannot hold (an unset DT). */
static cJSON *decode_at(s7_type t, int len, const s7_struct *sub, const uint8_t *b, long bit, int depth) {
    if (t == S7_BOOL) return cJSON_CreateBool(b[bit / 8] >> (bit % 8) & 1);
    if (t == S7_UDT) return decode_struct(sub, b + bit / 8, depth + 1);
    s7_addr e = {.area = S7_DB, .type = t, .len = len};
    cJSON *j = s7_decode(&e, b + bit / 8);
    return j ? j : cJSON_CreateNull();
}

static cJSON *decode_struct(const s7_struct *s, const uint8_t *b, int depth) {
    if (!s || depth > S7_MAX_DEPTH) return cJSON_CreateNull();
    cJSON *o = cJSON_CreateObject();
    for (int i = 0; i < s->n; i++) {
        const s7_member *m = &s->m[i];
        long k = 0;
        cJSON_AddItemToObject(o, m->name,
                              m->ndims ? decode_dims(m, b, m->offset, 0, &k, depth)
                                       : decode_at(m->type, m->len, m->sub, b, m->offset, depth));
    }
    return o;
}

static cJSON *decode_composite(const s7_addr *a, const uint8_t *b) {
    if (a->type == S7_UDT && !a->udt) return NULL;
    if (!a->count) return decode_struct(a->udt, b, 0);
    cJSON *arr = cJSON_CreateArray();
    long stride = stride_bits(a->type, a->len, a->udt);
    long base = a->type == S7_BOOL ? a->bit : 0;
    for (long i = 0; i < a->count; i++)
        cJSON_AddItemToArray(arr, decode_at(a->type, a->len, a->udt, b, base + i * stride, 0));
    return arr;
}

/* ---- members of an address, for describe ---- */

static void type_text(char *out, size_t cap, s7_type t, int len, const s7_struct *sub) {
    if (t == S7_STRING || t == S7_WSTRING) snprintf(out, cap, "%s[%d]", s7_type_name(t), len);
    else if (t == S7_UDT) snprintf(out, cap, "%s", s7_struct_name(sub));
    else snprintf(out, cap, "%s", s7_type_name(t));
}

static void leaf(cJSON *arr, const s7_addr *a, const char *path, s7_type t, int len, long bit) {
    char ty[S7_NAME_MAX + 16], addr[S7_NAME_MAX + 64];
    type_text(ty, sizeof ty, t, len, NULL);
    long byte = a->start + bit / 8;
    const char *ar = s7_area_name(a->area);
    if (a->area == S7_DB) {
        if (t == S7_BOOL) snprintf(addr, sizeof addr, "DB%d.DBX%ld.%ld", a->db, byte, bit % 8);
        else snprintf(addr, sizeof addr, "DB%d.DBB%ld:%s", a->db, byte, ty);
    } else {
        if (t == S7_BOOL) snprintf(addr, sizeof addr, "%sX%ld.%ld", ar, byte, bit % 8);
        else snprintf(addr, sizeof addr, "%sB%ld:%s", ar, byte, ty);
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "name", path);
    cJSON_AddStringToObject(o, "address", addr);
    cJSON_AddStringToObject(o, "type", ty);
    cJSON_AddNumberToObject(o, "offset", (double)(bit / 8));
    if (t == S7_BOOL) cJSON_AddNumberToObject(o, "bit", (double)(bit % 8));
    cJSON_AddItemToArray(arr, o);
}

static void walk(cJSON *arr, const s7_addr *a, const s7_struct *s, const char *prefix, long base, int depth, int max);

static void walk_elem(cJSON *arr, const s7_addr *a, const s7_member *m, const char *path, long bit, int depth, int max) {
    if (cJSON_GetArraySize(arr) >= max) return;
    if (m->type == S7_UDT) walk(arr, a, m->sub, path, bit, depth + 1, max);
    else leaf(arr, a, path, m->type, m->len, bit);
}

static void walk(cJSON *arr, const s7_addr *a, const s7_struct *s, const char *prefix, long base, int depth, int max) {
    if (!s || depth > S7_MAX_DEPTH) return;
    for (int i = 0; i < s->n && cJSON_GetArraySize(arr) < max; i++) {
        const s7_member *m = &s->m[i];
        char *path = *prefix ? gw_printf("%s.%s", prefix, m->name) : strdup(m->name);
        if (!m->ndims) {
            walk_elem(arr, a, m, path, base + m->offset, depth, max);
        } else {
            long stride = stride_bits(m->type, m->len, m->sub);
            for (long k = 0; k < m->total && cJSON_GetArraySize(arr) < max; k++) {
                gw_sb sb = {0};
                gw_sb_addf(&sb, "%s[", path);
                long rest = k;
                int idx[S7_MAX_DIMS];
                for (int d = m->ndims - 1; d >= 0; d--) {
                    idx[d] = m->lo[d] + (int)(rest % m->n[d]);
                    rest /= m->n[d];
                }
                for (int d = 0; d < m->ndims; d++) gw_sb_addf(&sb, d ? ",%d" : "%d", idx[d]);
                gw_sb_addc(&sb, ']');
                char *p = gw_sb_take(&sb);
                walk_elem(arr, a, m, p, base + m->offset + k * stride, depth, max);
                free(p);
            }
        }
        free(path);
    }
}

cJSON *s7_struct_members(const s7_addr *a, int max) {
    cJSON *arr = cJSON_CreateArray();
    if (a->type == S7_UDT && !a->udt) return arr;
    if (!a->count) {
        if (a->type == S7_UDT) walk(arr, a, a->udt, "", 0, 0, max);
        return arr;
    }
    /* an array: each element, "[i]" ("[i].member" for UDTs) */
    long stride = stride_bits(a->type, a->len, a->udt);
    for (long i = 0; i < a->count && cJSON_GetArraySize(arr) < max; i++) {
        char path[32];
        snprintf(path, sizeof path, "[%ld]", i);
        long bit = a->type == S7_BOOL ? a->bit + i : i * stride;
        if (a->type == S7_UDT) walk(arr, a, a->udt, path, bit, 0, max);
        else leaf(arr, a, path, a->type, a->len, bit);
    }
    return arr;
}

/* ---- explicit layouts (JSON) ---- */

bool s7_udts_add_json(s7_udts *u, const char *name, const cJSON *def, char **why) {
    *why = NULL;
    char *where = gw_printf("types/%s", name);
    if (!*name || strlen(name) > S7_NAME_MAX) {
        free(where);
        return fail(why, gw_printf("a UDT name has 1..%d characters", S7_NAME_MAX));
    }
    s7_struct *s = new_struct(u, name, where);
    if (!name_struct(u, s, why)) return false;
    const cJSON *members = cJSON_GetObjectItem(def, "members");
    if (!cJSON_IsArray(members) || !cJSON_GetArraySize(members))
        return fail(why, gw_printf("%s: needs members: [{name, type, offset}, ...]", where));
    const cJSON *size = cJSON_GetObjectItem(def, "size");
    if (size) {
        if (!cJSON_IsNumber(size) || size->valuedouble < 1 || size->valuedouble > 65536 ||
            size->valuedouble != floor(size->valuedouble))
            return fail(why, gw_printf("%s: size is a number of bytes (1..65536)", where));
        s->fixed_size = (int)size->valuedouble;
    }
    const cJSON *it;
    int i = 0;
    cJSON_ArrayForEach(it, members) {
        const char *mn = gw_json_str(it, "name", ""), *ty = gw_json_str(it, "type", "");
        if (!*mn || strlen(mn) > S7_NAME_MAX)
            return fail(why, gw_printf("%s: member %d needs a name (1..%d characters)", where, i, S7_NAME_MAX));
        s7_member *m = add_member(s, mn, why);
        if (!m) return false;
        char ref[S7_NAME_MAX + 1], *e = NULL;
        int count;
        if (!parse_typestr(ty, &m->type, &m->len, &count, ref, &e)) {
            fail(why, gw_printf("%s: member \"%s\": %s", where, mn, e));
            free(e);
            return false;
        }
        if (*ref) m->ref = strdup(ref);
        if (count) {
            m->ndims = 1;
            m->n[0] = count;
            m->total = count;
        }
        const cJSON *off = cJSON_GetObjectItem(it, "offset");
        if (off) {
            long byte = -1, bit = 0;
            if (cJSON_IsNumber(off) && off->valuedouble >= 0 && off->valuedouble < 65536) {
                byte = (long)floor(off->valuedouble);
                double frac = (off->valuedouble - (double)byte) * 10;
                bit = lround(frac);
                if (fabs(frac - (double)bit) > 1e-6) byte = -1;
            } else if (cJSON_IsString(off)) {
                const char *p = off->valuestring;
                if (!digits(&p, 65535, &byte)) byte = -1;
                else if (*p == '.' && (p++, !digits(&p, 7, &bit))) byte = -1;
                if (*p) byte = -1;
            }
            if (byte < 0 || bit > 7)
                return fail(why, gw_printf("%s: member \"%s\": offset is <byte> or <byte>.<bit> (bit 0..7)", where, mn));
            if (bit && (m->ndims || m->type != S7_BOOL))
                return fail(why, gw_printf("%s: member \"%s\": only a bool takes a bit offset", where, mn));
            m->offset = byte * 8 + bit;
            m->placed = true;
        }
        i++;
    }
    return true;
}

/* ---- sources (SCL: TYPE "name" ... STRUCT ... END_STRUCT; END_TYPE) ---- */

enum { T_EOF, T_ID, T_QID, T_NUM, T_PUNCT };

typedef struct {
    const char *p, *file;
    int line;
    s7_udts *u;
    char *err;
} scl;

typedef struct {
    int kind;
    char text[S7_NAME_MAX + 1];
    long num;
    int line;
} tok;

static bool scl_fail(scl *x, int line, char *msg) {
    if (!x->err) x->err = gw_printf("%s:%d: %s", x->file, line, msg);
    free(msg);
    return false;
}

/* Whitespace, comments (// (* *) / * * /) and attributes { ... }. */
static bool skip_ws(scl *x) {
    for (;;) {
        const char *p = x->p;
        if (*p == '\n') x->line++, x->p++;
        else if (isspace((unsigned char)*p)) x->p++;
        else if (p[0] == '/' && p[1] == '/') {
            while (*x->p && *x->p != '\n') x->p++;
        } else if ((p[0] == '(' && p[1] == '*') || (p[0] == '/' && p[1] == '*')) {
            char close = p[0] == '(' ? ')' : '/';
            int line = x->line;
            x->p += 2;
            while (*x->p && !(x->p[0] == '*' && x->p[1] == close)) {
                if (*x->p == '\n') x->line++;
                x->p++;
            }
            if (!*x->p) return scl_fail(x, line, strdup("unterminated comment"));
            x->p += 2;
        } else if (*p == '{') {
            int line = x->line;
            char q = 0;
            x->p++;
            while (*x->p && (q || *x->p != '}')) {
                if (*x->p == '\n') x->line++;
                if (q && *x->p == q) q = 0;
                else if (!q && (*x->p == '\'' || *x->p == '"')) q = *x->p;
                x->p++;
            }
            if (!*x->p) return scl_fail(x, line, strdup("unterminated attribute { ... }"));
            x->p++;
        } else return true;
    }
}

static bool next(scl *x, tok *t) {
    memset(t, 0, sizeof *t);
    if (!skip_ws(x)) return false;
    t->line = x->line;
    const char *p = x->p;
    if (!*p) {
        t->kind = T_EOF;
        return true;
    }
    if (isalpha((unsigned char)*p) || *p == '_') {
        size_t n = 0;
        while (isalnum((unsigned char)*p) || *p == '_') {
            if (n == S7_NAME_MAX) return scl_fail(x, t->line, strdup("name too long"));
            t->text[n++] = *p++;
        }
        t->kind = T_ID;
    } else if (*p == '"') {
        size_t n = 0;
        p++;
        while (*p && *p != '"' && *p != '\n') {
            if (n == S7_NAME_MAX) return scl_fail(x, t->line, strdup("name too long"));
            t->text[n++] = *p++;
        }
        if (*p != '"') return scl_fail(x, t->line, strdup("unterminated \"name\""));
        p++;
        t->kind = T_QID;
    } else if (isdigit((unsigned char)*p) || (*p == '-' && isdigit((unsigned char)p[1]))) {
        bool neg = *p == '-';
        if (neg) p++;
        long v = 0;
        while (isdigit((unsigned char)*p)) {
            if (v > 1000000) return scl_fail(x, t->line, strdup("number too large"));
            v = v * 10 + (*p++ - '0');
        }
        while (*p == '.' && isdigit((unsigned char)p[1])) /* 0.1 (a version); not 0..3 */
            for (p++; isdigit((unsigned char)*p); p++) {}
        t->num = neg ? -v : v;
        t->kind = T_NUM;
    } else if ((p[0] == ':' && p[1] == '=') || (p[0] == '.' && p[1] == '.')) {
        t->text[0] = p[0], t->text[1] = p[1];
        p += 2;
        t->kind = T_PUNCT;
    } else if (strchr(":;[],=#.", *p)) {
        t->text[0] = *p++;
        t->kind = T_PUNCT;
    } else {
        return scl_fail(x, t->line, gw_printf("unexpected character '%c'", isprint((unsigned char)*p) ? *p : '?'));
    }
    x->p = p;
    return true;
}

static bool is_kw(const tok *t, const char *k) { return t->kind == T_ID && !strcasecmp(t->text, k); }
static bool is_p(const tok *t, const char *s) { return t->kind == T_PUNCT && !strcmp(t->text, s); }

static bool expect_p(scl *x, const char *s, const char *what) {
    tok t;
    if (!next(x, &t)) return false;
    if (is_p(&t, s)) return true;
    return scl_fail(x, t.line, gw_printf("expected %s", what));
}

/* An initial value after ":=", up to the ';' that ends the declaration. */
static bool skip_init(scl *x) {
    int depth = 0, line = x->line;
    char q = 0;
    for (; *x->p; x->p++) {
        char c = *x->p;
        if (c == '\n') x->line++;
        if (q) {
            if (c == q) q = 0;
        } else if (c == '\'' || c == '"') q = c;
        else if (c == '[' || c == '(') depth++;
        else if ((c == ']' || c == ')') && depth) depth--;
        else if (c == ';' && !depth) return true;
    }
    return scl_fail(x, line, strdup("initial value without ';'"));
}

static bool parse_members(scl *x, s7_struct *s, int depth);

/* The type after "name :". */
static bool parse_typespec(scl *x, s7_struct *s, s7_member *m, int depth) {
    tok t;
    if (!next(x, &t)) return false;
    if (depth > S7_MAX_DEPTH) return scl_fail(x, t.line, strdup("structs nested too deep"));
    if (is_kw(&t, "STRUCT")) {
        s7_struct *sub = new_struct(x->u, NULL, gw_printf("%s:%d", x->file, t.line));
        m->type = S7_UDT;
        m->sub = sub;
        return parse_members(x, sub, depth + 1);
    }
    if (is_kw(&t, "ARRAY")) {
        if (m->ndims) return scl_fail(x, t.line, strdup("an array of arrays: use Array[a..b, c..d]"));
        if (!expect_p(x, "[", "[ after Array")) return false;
        for (;;) {
            tok lo, hi, sep;
            if (!next(x, &lo)) return false;
            if (lo.kind != T_NUM)
                return scl_fail(x, lo.line, strdup("array bounds are numbers (a constant name is not supported)"));
            if (!expect_p(x, "..", "..")) return false;
            if (!next(x, &hi)) return false;
            if (hi.kind != T_NUM)
                return scl_fail(x, hi.line, strdup("array bounds are numbers (a constant name is not supported)"));
            if (hi.num < lo.num || hi.num - lo.num >= 65536)
                return scl_fail(x, hi.line, strdup("array bounds are numbers lo..hi with hi >= lo"));
            if (m->ndims == S7_MAX_DIMS) return scl_fail(x, hi.line, strdup("more than 6 array dimensions"));
            m->lo[m->ndims] = (int)lo.num;
            m->n[m->ndims] = (int)(hi.num - lo.num + 1);
            m->total *= m->n[m->ndims++];
            if (m->total > 65536 * 8) return scl_fail(x, hi.line, strdup("the array is too large"));
            if (!next(x, &sep)) return false;
            if (is_p(&sep, "]")) break;
            if (!is_p(&sep, ",")) return scl_fail(x, sep.line, strdup("expected , or ] in the array bounds"));
        }
        tok of;
        if (!next(x, &of)) return false;
        if (!is_kw(&of, "OF")) return scl_fail(x, of.line, strdup("expected OF after the array bounds"));
        return parse_typespec(x, s, m, depth);
    }
    if (t.kind == T_QID) {
        m->type = S7_UDT;
        m->ref = strdup(t.text);
        return true;
    }
    if (t.kind != T_ID) return scl_fail(x, t.line, strdup("expected a type"));
    int e = elementary(t.text);
    if (e == S7_STRING || e == S7_WSTRING) {
        m->type = (s7_type)e;
        long max = e == S7_STRING ? S7_MAX_STRING : S7_MAX_WSTRING;
        m->len = (int)max;
        const char *save = x->p;
        int sl = x->line;
        tok b;
        if (!next(x, &b)) return false;
        if (is_p(&b, "[")) {
            tok n;
            if (!next(x, &n)) return false;
            if (n.kind != T_NUM || n.num < 1 || n.num > max)
                return scl_fail(x, n.line, gw_printf("%s length is 1..%ld", t.text, max));
            m->len = (int)n.num;
            if (!expect_p(x, "]", "]")) return false;
        } else {
            x->p = save;
            x->line = sl;
        }
        return true;
    }
    if (e >= 0) {
        m->type = (s7_type)e;
        return true;
    }
    static const char *const UNSUPPORTED[] = {"ltime", "ltod", "ldt", "wchar", "timer", "any", "pointer", "variant",
                                              "block_db", "block_fb", "block_fc", "time_of_day_l", NULL};
    for (int i = 0; UNSUPPORTED[i]; i++)
        if (!strcasecmp(UNSUPPORTED[i], t.text))
            return scl_fail(x, t.line, gw_printf("type %s is not supported", t.text));
    m->type = S7_UDT;
    /* STEP 7 classic: UDT 17 */
    if (!strcasecmp(t.text, "UDT")) {
        const char *save = x->p;
        int sl = x->line;
        tok n;
        if (!next(x, &n)) return false;
        if (n.kind == T_NUM) {
            m->ref = gw_printf("UDT%ld", n.num);
            return true;
        }
        x->p = save;
        x->line = sl;
    }
    m->ref = strdup(t.text);
    return true;
}

/* Members up to END_STRUCT. */
static bool parse_members(scl *x, s7_struct *s, int depth) {
    for (;;) {
        tok t;
        if (!next(x, &t)) return false;
        if (is_kw(&t, "END_STRUCT")) return true;
        if (t.kind == T_EOF) return scl_fail(x, t.line, strdup("END_STRUCT missing"));
        if (t.kind != T_ID && t.kind != T_QID) return scl_fail(x, t.line, strdup("expected a member name"));
        char *e = NULL;
        s7_member *m = add_member(s, t.text, &e);
        if (!m) return scl_fail(x, t.line, e);
        if (!expect_p(x, ":", ": after the member name")) return false;
        if (!parse_typespec(x, s, m, depth)) return false;
        tok end;
        if (!next(x, &end)) return false;
        if (is_p(&end, ":=")) {
            if (!skip_init(x) || !next(x, &end)) return false;
        }
        if (!is_p(&end, ";")) return scl_fail(x, end.line, gw_printf("expected ; after member \"%s\"", m->name));
    }
}

static bool parse_type_decl(scl *x, int line) {
    tok t;
    if (!next(x, &t)) return false;
    char name[S7_NAME_MAX + 1];
    if (t.kind == T_QID) snprintf(name, sizeof name, "%s", t.text);
    else if (is_kw(&t, "UDT")) {
        tok n;
        if (!next(x, &n)) return false;
        if (n.kind != T_NUM) return scl_fail(x, n.line, strdup("expected UDT <number>"));
        snprintf(name, sizeof name, "UDT%ld", n.num);
    } else if (t.kind == T_ID) snprintf(name, sizeof name, "%s", t.text);
    else return scl_fail(x, t.line, strdup("expected the type name after TYPE"));
    /* header: TITLE, VERSION, AUTHOR, FAMILY, NAME, KNOW_HOW_PROTECT, ... up to STRUCT */
    for (;;) {
        if (!next(x, &t)) return false;
        if (is_kw(&t, "STRUCT")) break;
        if (t.kind == T_EOF || is_kw(&t, "END_TYPE"))
            return scl_fail(x, t.line, gw_printf("type \"%s\": expected STRUCT", name));
        if (is_kw(&t, "TITLE"))
            while (*x->p && *x->p != '\n') x->p++;
    }
    char *where = gw_printf("%s:%d", x->file, line);
    s7_struct *s = new_struct(x->u, name, where);
    char *e = NULL;
    if (!name_struct(x->u, s, &e)) {
        if (!x->err) x->err = e;
        else free(e);
        return false;
    }
    if (!parse_members(x, s, 0)) return false;
    for (;;) {
        if (!next(x, &t)) return false;
        if (is_kw(&t, "END_TYPE")) return true;
        if (!is_p(&t, ";")) return scl_fail(x, t.line, gw_printf("type \"%s\": expected END_TYPE", name));
    }
}

bool s7_udts_add_source(s7_udts *u, const char *text, const char *file, char **why) {
    *why = NULL;
    scl x = {.p = text, .file = file ? file : "source", .line = 1, .u = u};
    int types = 0;
    for (;;) {
        tok t;
        if (!next(&x, &t)) break;
        if (t.kind == T_EOF) {
            if (!types) scl_fail(&x, t.line, strdup("no TYPE ... END_TYPE declaration"));
            break;
        }
        if (!is_kw(&t, "TYPE")) {
            scl_fail(&x, t.line, gw_printf("expected TYPE (a UDT source), found \"%s\"", t.text));
            break;
        }
        if (!parse_type_decl(&x, t.line)) break;
        types++;
    }
    if (x.err) {
        *why = x.err;
        return false;
    }
    return true;
}

/* ---- from a connector's config ---- */

#define S7_MAX_SOURCE (4 << 20)

static char *read_text(const char *path, char **why) {
    FILE *f = fopen(path, "rb");
    if (!f) return fail(why, gw_printf("%s: %s", path, strerror(errno))), NULL;
    gw_sb sb = {0};
    char buf[8192];
    size_t n, total = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) {
        total += n;
        if (total > S7_MAX_SOURCE) {
            fclose(f);
            gw_sb_free(&sb);
            return fail(why, gw_printf("%s: larger than 4 MiB", path)), NULL;
        }
        gw_sb_addn(&sb, buf, n);
    }
    fclose(f);
    char *s = gw_sb_take(&sb);
    if (strlen(s) != total) {
        free(s);
        return fail(why, gw_printf("%s: not a text file (or UTF-16: save it as UTF-8)", path)), NULL;
    }
    /* a UTF-8 byte order mark */
    if (!strncmp(s, "\xEF\xBB\xBF", 3)) memmove(s, s + 3, strlen(s + 3) + 1);
    return s;
}

s7_udts *s7_udts_load(const cJSON *config, char **why, char **where) {
    *why = NULL;
    *where = NULL;
    s7_udts *u = s7_udts_new();
    const cJSON *files = cJSON_GetObjectItem(config, "files"), *types = cJSON_GetObjectItem(config, "types");
    const cJSON *it;
    int i = 0;
    cJSON_ArrayForEach(it, files) {
        char *text = cJSON_IsString(it) ? read_text(it->valuestring, why) : (fail(why, strdup("expected a file path")), NULL);
        if (!text || !s7_udts_add_source(u, text, it->valuestring, why)) {
            free(text);
            *where = gw_printf("/udts/files/%d", i);
            s7_udts_free(u);
            return NULL;
        }
        free(text);
        i++;
    }
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(config, "sources")) {
        char *file = gw_printf("sources/%s", it->string);
        bool ok = cJSON_IsString(it) ? s7_udts_add_source(u, it->valuestring, file, why)
                                     : fail(why, strdup("expected the source text"));
        if (ok && !s7_udts_declares(u, it->string))
            ok = fail(why, gw_printf("%s: the source does not declare TYPE \"%s\"", file, it->string));
        free(file);
        if (!ok) {
            *where = gw_printf("/udts/sources/%s", it->string);
            s7_udts_free(u);
            return NULL;
        }
    }
    cJSON_ArrayForEach(it, types) {
        if (!s7_udts_add_json(u, it->string, it, why)) {
            *where = gw_printf("/udts/types/%s", it->string);
            s7_udts_free(u);
            return NULL;
        }
    }
    if (!s7_udts_finish(u, why)) {
        *where = strdup("/udts");
        s7_udts_free(u);
        return NULL;
    }
    return u;
}
