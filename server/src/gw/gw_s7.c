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
    {"counter", S7_COUNTER, 2, "uint16"},
};
#define NTYPES (sizeof TYPES / sizeof TYPES[0])

static int type_index(s7_type t) {
    for (size_t i = 0; i < NTYPES; i++)
        if (TYPES[i].type == t) return (int)i;
    return 0;
}

const char *s7_type_name(s7_type t) { return TYPES[type_index(t)].name; }
const char *s7_datatype(const s7_addr *a) { return TYPES[type_index(a->type)].dt; }

int s7_size(const s7_addr *a) {
    if (a->type == S7_STRING) return a->len + 2;
    if (a->type == S7_WSTRING) return 2 * a->len + 4;
    return TYPES[type_index(a->type)].size;
}

bool s7_is_numeric(const s7_addr *a) {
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

static bool parse_type(const char *s, s7_addr *out, char **why) {
    char name[16];
    size_t n = 0;
    while (s[n] && s[n] != '[' && n < sizeof name - 1) {
        name[n] = (char)tolower((unsigned char)s[n]);
        n++;
    }
    name[n] = 0;
    const char *rest = s + n;
    for (size_t i = 0; i < NTYPES; i++) {
        if (strcmp(TYPES[i].name, name) != 0 || TYPES[i].type == S7_COUNTER) continue;
        out->type = TYPES[i].type;
        if (out->type == S7_STRING || out->type == S7_WSTRING) {
            long max = out->type == S7_STRING ? S7_MAX_STRING : S7_MAX_WSTRING, len = max;
            if (*rest == '[') {
                rest++;
                if (!digits(&rest, max, &len) || len < 1 || *rest != ']')
                    return fail(why, gw_printf("%s[<n>] takes a length of 1..%ld", name, max));
                rest++;
            }
            out->len = (int)len;
        }
        if (*rest) return fail(why, gw_printf("unexpected \"%s\" after the type", rest));
        return true;
    }
    return fail(why, gw_printf("unknown type \"%s\"", s));
}

bool s7_parse_address(const char *address, s7_addr *out, char **why) {
    memset(out, 0, sizeof *out);
    *why = NULL;
    if (!address || !*address || strlen(address) > 64) return fail(why, strdup("expected an S7 address such as DB1.DBW4"));
    char loc[72];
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
        if (!parse_type(type, out, why)) return false;
        int sz = s7_size(out);
        if (size == 'X' && out->type != S7_BOOL) return fail(why, strdup("a bit address holds a bool"));
        if (size != 'X' && out->type == S7_BOOL) return fail(why, strdup("a bool needs a bit address (DBX/X with .<bit>)"));
        if (size == 'W' && sz != 2) return fail(why, gw_printf("%s does not fit a word (W): use B", s7_type_name(out->type)));
        if (size == 'D' && sz != 4) return fail(why, gw_printf("%s does not fit a double word (D): use B", s7_type_name(out->type)));
    } else if (!timer_counter) {
        out->type = size == 'X' ? S7_BOOL : size == 'B' ? S7_BYTE : size == 'W' ? S7_WORD : S7_DWORD;
    } else if (type) {
        return fail(why, strdup("empty type"));
    }
    if (out->area != S7_T && out->area != S7_C && (long)out->start + s7_size(out) > 65536)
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

cJSON *s7_decode(const s7_addr *a, const uint8_t *b) {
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
    }
    return NULL;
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
