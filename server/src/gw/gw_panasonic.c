/* Panasonic FP addressing, values and MEWTOCOL-COM commands (see gw_panasonic.h); frames and
 * replies are in gw_panasonic_frame.c. */
#define _GNU_SOURCE
#include "gw_panasonic.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

/* ------------------------------------------------------------------ devices */

static const mw_device DEVICES[] = {
    /* longer names first: LD before L */
    {"DT", MW_DATA, 'D', false, false, 99999},   {"LD", MW_DATA, 'L', false, false, 99999},   {"FL", MW_DATA, 'F', false, false, 99999},
    {"WX", MW_RELAYS, 'X', false, true, 9999},   {"WY", MW_RELAYS, 'Y', false, false, 9999},  {"WR", MW_RELAYS, 'R', false, false, 9999},
    {"WL", MW_RELAYS, 'L', false, false, 9999},  {"SV", MW_PRESET, 'S', false, false, 9999},  {"EV", MW_ELAPSED, 'K', false, false, 9999},
    {"X", MW_RELAYS, 'X', true, true, 15999},    {"Y", MW_RELAYS, 'Y', true, false, 15999},   {"R", MW_RELAYS, 'R', true, false, 15999},
    {"L", MW_RELAYS, 'L', true, false, 15999},   {"T", MW_CONTACT, 'T', true, true, 9999},    {"C", MW_CONTACT, 'C', true, true, 9999},
};

static const struct {
    const char *name;
    mw_type type;
    int words;
} TYPES[] = {
    {"bool", MW_BOOL, 1},  {"int16", MW_I16, 1},  {"uint16", MW_U16, 1},  {"int32", MW_I32, 2},   {"uint32", MW_U32, 2},  {"int64", MW_I64, 4},
    {"uint64", MW_U64, 4}, {"float32", MW_F32, 2}, {"float64", MW_F64, 4}, {"bcd16", MW_BCD16, 1}, {"bcd32", MW_BCD32, 2},
};

static int words_of(const mw_addr *a) {
    if (a->type == MW_STRING) return (a->strlen + 1) / 2;
    for (size_t i = 0; i < sizeof TYPES / sizeof *TYPES; i++)
        if (TYPES[i].type == a->type) return TYPES[i].words;
    return 1;
}

static bool relay(const mw_addr *a) { return a->dev->bit && a->dev->group == MW_RELAYS; }

uint32_t mw_start(const mw_addr *a) { return relay(a) ? a->number / 16 : a->number; }
int mw_count(const mw_addr *a) { return a->type == MW_BOOL ? 1 : words_of(a); }
bool mw_same_words(const mw_addr *a, const mw_addr *b) { return a->dev->group == b->dev->group && a->dev->area == b->dev->area; }

const char *mw_why_readonly(const mw_addr *a) {
    if (a->dev->group == MW_CONTACT) return "the contacts of timers and counters are read-only";
    if (a->dev->readonly) return "external inputs are read-only";
    if (a->bit >= 0) return "a bit of a register is read-only (MEWTOCOL-COM cannot write a single one); write the whole word";
    return NULL;
}

/* ------------------------------------------------------------------ addresses */

static int hexdigit(char c) {
    return isdigit((unsigned char)c) ? c - '0' : isxdigit((unsigned char)c) ? toupper((unsigned char)c) - 'A' + 10 : -1;
}

/* The n digits at s as the device's number, false when they are none. */
static bool parse_number(const mw_device *d, const char *s, size_t n, uint32_t *out) {
    if (!n || n > 6) return false;
    uint32_t v = 0;
    bool hex_end = d->bit && d->group == MW_RELAYS;
    for (size_t i = 0; i < n; i++) {
        int x = hexdigit(s[i]);
        bool hex = hex_end && i == n - 1;
        if (x < 0 || (!hex && x > 9)) return false;
        v = v * (hex ? 16 : 10) + (uint32_t)x;
    }
    *out = v;
    return v <= d->max_number;
}

static const mw_device *find_device(const char *loc, size_t n, uint32_t *number) {
    for (size_t i = 0; i < sizeof DEVICES / sizeof *DEVICES; i++) {
        size_t nl = strlen(DEVICES[i].name);
        if (n > nl && !strncasecmp(loc, DEVICES[i].name, nl) && parse_number(&DEVICES[i], loc + nl, n - nl, number)) return &DEVICES[i];
    }
    return NULL;
}

static bool parse_order(const char *s, mw_addr *a) {
    static const char *const ORDERS[] = {"abcd", "cdab", "badc", "dcba"};
    for (int i = 0; i < 4; i++)
        if (!strcmp(s, ORDERS[i])) {
            a->word_swap = i == 1 || i == 3;
            a->byte_swap = i >= 2;
            return true;
        }
    return false;
}

static bool parse_type(const char *ty, mw_addr *a) {
    for (size_t i = 0; i < sizeof TYPES / sizeof *TYPES; i++)
        if (!strcmp(ty, TYPES[i].name)) {
            a->type = TYPES[i].type;
            return true;
        }
    if (strncmp(ty, "string", 6) || !ty[6] || strlen(ty) > 9 || strspn(ty + 6, "0123456789") != strlen(ty + 6)) return false;
    a->type = MW_STRING;
    a->strlen = atoi(ty + 6);
    return a->strlen >= 1 && a->strlen <= 250;
}

/* What is wrong with the type, bit and number, malloc'd, or NULL. */
static char *check(const mw_addr *a, const char *loc, bool with_order) {
    const mw_device *d = a->dev;
    if (a->bit >= 0 && a->type != MW_BOOL) return gw_printf("'%s' is a single bit; its type is bool", loc);
    if (d->group == MW_CONTACT && a->type != MW_BOOL) return gw_printf("'%s' is a contact, a bool; the elapsed value is EV, the preset SV", loc);
    if (d->bit && a->type != MW_BOOL) return gw_printf("'%s' is a relay, a bool; 16 relays as a word are W%c", loc, d->area);
    if (!d->bit && a->bit < 0 && a->type == MW_BOOL)
        return d->group == MW_RELAYS ? gw_printf("'%s' is a word; its relays are %c<word><0 to F>", loc, d->area)
                                     : gw_printf("'%s' is a word; give a numeric or string type%s", loc, d->group == MW_DATA ? " or a bit (.0 to .F)" : "");
    if ((d->group == MW_PRESET || d->group == MW_ELAPSED) && a->type != MW_I16 && a->type != MW_U16)
        return gw_printf("'%s' has 16 bits: its type is int16 or uint16", loc);
    if (with_order && a->type == MW_BOOL) return strdup("a word order applies to words only");
    if (!d->bit && a->number + (uint32_t)mw_count(a) - 1 > d->max_number) return strdup("the value runs past the last device number");
    return NULL;
}

bool mw_parse_address(const char *address, const char *order, mw_addr *out, char **why) {
    memset(out, 0, sizeof *out);
    out->bit = -1;
    *why = NULL;
    gw_strv p = gw_split(address, ':', false);
    if (p.n < 1 || p.n > 3 || !*p.v[0]) {
        *why = strdup("expected <device><number>[.<bit>][:<type>[:<order>]], e.g. DT100, DT100:float32, R10A or WR10");
        goto done;
    }
    const char *loc = p.v[0], *dot = strchr(loc, '.');
    out->dev = find_device(loc, dot ? (size_t)(dot - loc) : strlen(loc), &out->number);
    if (!out->dev) {
        *why = gw_printf("'%s': unknown device or a number that does not fit it (use X Y R L with the word and one hexadecimal digit, e.g. R10A, "
                         "and WX WY WR WL DT LD FL T C SV EV with a decimal number)",
                         loc);
        goto done;
    }
    if (dot) {
        if (out->dev->group != MW_DATA) {
            *why = gw_printf("'%s': a bit applies to DT, LD and FL", loc);
            goto done;
        }
        if (strlen(dot + 1) != 1 || (out->bit = hexdigit(dot[1])) < 0) {
            *why = gw_printf("'%s': the bit is one hexadecimal digit, .0 to .F", loc);
            goto done;
        }
    }
    out->type = out->bit >= 0 || out->dev->bit ? MW_BOOL : MW_U16;
    if (p.n >= 2 && *p.v[1] && !parse_type(p.v[1], out)) {
        *why = gw_printf("unknown type '%s' (use bool, int16, uint16, int32, uint32, int64, uint64, float32, float64, bcd16, bcd32 or "
                         "string<n> with 1 to 250 bytes)",
                         p.v[1]);
        goto done;
    }
    const char *ord = p.n == 3 ? p.v[2] : order && *order ? order : "cdab";
    if (!parse_order(ord, out)) {
        *why = gw_printf("unknown word order '%s' (use abcd, cdab, badc or dcba)", ord);
        goto done;
    }
    *why = check(out, loc, p.n == 3);
done:
    gw_strv_free(&p);
    return !*why;
}

/* ------------------------------------------------------------------ commands */

/* The first and last word of a command, with as many digits as its group takes. */
static size_t range(char *buf, size_t cap, bool write, const mw_device *d, uint32_t start, int count) {
    char w = write ? 'W' : 'R';
    unsigned end = start + (unsigned)count - 1;
    int n = d->group == MW_RELAYS ? snprintf(buf, cap, "%cCC%c%04u%04u", w, d->area, start, end)
            : d->group == MW_DATA ? snprintf(buf, cap, "%cD%c%05u%05u", w, d->area, start, end)
                                  : snprintf(buf, cap, "%c%c%04u%04u", w, d->area, start, end);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

size_t mw_read_command(char *buf, size_t cap, const mw_addr *a, uint32_t start, int count) {
    return range(buf, cap, false, a->dev, start, count);
}

size_t mw_contacts_command(char *buf, size_t cap, const mw_addr *const *a, size_t n) {
    if (!n || n > MW_MAX_CONTACTS || cap < 5 + 5 * n) return 0;
    size_t len = n == 1 ? (size_t)snprintf(buf, cap, "RCS") : (size_t)snprintf(buf, cap, "RCP%zu", n);
    for (size_t i = 0; i < n; i++) len += (size_t)snprintf(buf + len, cap - len, "%c%04u", a[i]->dev->area, a[i]->number % 10000);
    return len;
}

/* ------------------------------------------------------------------ values */

/* In a string the first character is in the low byte. */
static bool low_byte_first(const mw_addr *a) { return a->byte_swap != (a->type == MW_STRING); }

/* The words of a value <-> its bytes, the most significant (of a string: the first) first. */
static void words_to_bytes(const mw_addr *a, const uint16_t *w, int n, uint8_t *b) {
    bool swap = a->word_swap && a->type != MW_STRING, low_first = low_byte_first(a);
    for (int i = 0; i < n; i++) {
        uint32_t v = w[swap ? n - 1 - i : i];
        b[2 * i] = (uint8_t)(low_first ? v : v >> 8);
        b[2 * i + 1] = (uint8_t)(low_first ? v >> 8 : v);
    }
}

static void bytes_to_words(const mw_addr *a, const uint8_t *b, int n, uint16_t *w) {
    bool swap = a->word_swap && a->type != MW_STRING, low_first = low_byte_first(a);
    for (int i = 0; i < n; i++)
        w[swap ? n - 1 - i : i] = (uint16_t)(low_first ? b[2 * i + 1] << 8 | b[2 * i] : b[2 * i] << 8 | b[2 * i + 1]);
}

static cJSON *decode_bcd(uint64_t u, int digits, char **why) {
    double v = 0;
    for (int i = digits - 1; i >= 0; i--) {
        unsigned d = (unsigned)(u >> (4 * i)) & 0xF;
        if (d > 9) {
            *why = gw_printf("0x%0*llX is not a BCD number", digits, (unsigned long long)u);
            return NULL;
        }
        v = v * 10 + d;
    }
    return cJSON_CreateNumber(v);
}

cJSON *mw_decode(const mw_addr *a, const uint16_t *run, uint32_t run_start, char **why) {
    *why = NULL;
    const uint16_t *w = run + (mw_start(a) - run_start);
    if (a->type == MW_BOOL) return cJSON_CreateBool((*w >> (a->bit >= 0 ? (uint32_t)a->bit : a->number % 16)) & 1);
    int n = words_of(a);
    uint8_t b[256] = {0};
    words_to_bytes(a, w, n, b);
    if (a->type == MW_STRING) {
        b[a->strlen] = 0;
        return cJSON_CreateString((const char *)b);
    }
    uint64_t u = 0;
    for (int i = 0; i < 2 * n; i++) u = u << 8 | b[i];
    switch (a->type) {
    case MW_I16: return cJSON_CreateNumber((int16_t)u);
    case MW_I32: return cJSON_CreateNumber((int32_t)u);
    case MW_I64: return cJSON_CreateNumber((double)(int64_t)u);
    case MW_F32: {
        uint32_t x = (uint32_t)u;
        float f;
        memcpy(&f, &x, sizeof f);
        return gw_json_float(f);
    }
    case MW_F64: {
        double d;
        memcpy(&d, &u, sizeof d);
        return gw_json_float(d);
    }
    case MW_BCD16: return decode_bcd(u, 4, why);
    case MW_BCD32: return decode_bcd(u, 8, why);
    default: return cJSON_CreateNumber((double)u);
    }
}

/* The bits of d as a's type; NULL, or why it does not fit. */
static const char *encode_number(const mw_addr *a, double d, uint64_t *out) {
    if (a->type == MW_F32) {
        float f = (float)d;
        uint32_t x;
        memcpy(&x, &f, sizeof x);
        *out = x;
        return NULL;
    }
    if (a->type == MW_F64) {
        memcpy(out, &d, sizeof *out);
        return NULL;
    }
    if (!isfinite(d) || d != floor(d)) return "expected an integer";
    double lo = 0, end = 0; /* lo <= d < end */
    switch (a->type) {
    case MW_I16: lo = -32768.0, end = 32768.0; break;
    case MW_U16: end = 65536.0; break;
    case MW_I32: lo = -2147483648.0, end = 2147483648.0; break;
    case MW_U32: end = 4294967296.0; break;
    case MW_I64: lo = -9223372036854775808.0, end = 9223372036854775808.0; break;
    case MW_U64: end = 18446744073709551616.0; break;
    case MW_BCD16: end = 1e4; break;
    case MW_BCD32: end = 1e8; break;
    default: break;
    }
    if (d < lo || d >= end) return "out of range for the type";
    uint64_t u = d < 0 ? (uint64_t)(int64_t)d : (uint64_t)d;
    if (a->type == MW_BCD16 || a->type == MW_BCD32) {
        uint64_t x = u;
        u = 0;
        for (int i = 0; i < 8; i++, x /= 10) u |= (x % 10) << (4 * i);
    }
    *out = u;
    return NULL;
}

/* The bytes of value, n words of them; NULL, or why it cannot be written. */
static const char *encode(const mw_addr *a, const cJSON *value, int n, uint8_t *b) {
    if (a->type == MW_STRING) {
        if (!cJSON_IsString(value)) return "expected a string";
        size_t len = strlen(value->valuestring);
        if (len > (size_t)a->strlen) return "the string is longer than the field";
        memcpy(b, value->valuestring, len); /* the rest stays 0 */
        return NULL;
    }
    if (!cJSON_IsNumber(value) && !cJSON_IsBool(value)) return "expected a number or a boolean";
    uint64_t u;
    const char *why = encode_number(a, cJSON_IsNumber(value) ? value->valuedouble : cJSON_IsTrue(value), &u);
    if (why) return why;
    for (int i = 0; i < 2 * n; i++) b[i] = (uint8_t)(u >> (8 * (2 * n - 1 - i)));
    return NULL;
}

/* The command for the words of a value. */
static size_t write_words(char *buf, size_t cap, const mw_addr *a, const uint16_t *w, int n) {
    size_t len = range(buf, cap, true, a->dev, a->number, n);
    if (!len || len + 4 * (size_t)n >= cap) return 0;
    for (int i = 0; i < n; i++) len += (size_t)snprintf(buf + len, cap - len, "%02X%02X", w[i] & 0xFFu, w[i] >> 8);
    return len;
}

size_t mw_write_command(char *buf, size_t cap, const mw_addr *a, const cJSON *value, gw_err *err) {
    const char *why = mw_why_readonly(a);
    int n = words_of(a);
    uint8_t b[256] = {0};
    size_t len = 0;
    if (!why && a->type == MW_BOOL) {
        bool on = cJSON_IsTrue(value) || (cJSON_IsNumber(value) && value->valuedouble == 1);
        if (!on && !cJSON_IsFalse(value) && !(cJSON_IsNumber(value) && value->valuedouble == 0)) why = "expected a boolean, 0 or 1";
        else len = (size_t)snprintf(buf, cap, "WCS%c%03u%X%d", a->dev->area, a->number / 16, a->number % 16, on);
        if (len >= cap) len = 0;
    } else if (!why && !(why = encode(a, value, n, b))) {
        uint16_t w[128];
        bytes_to_words(a, b, n, w);
        len = write_words(buf, cap, a, w, n);
    }
    if (len) return len;
    gw_fail(err, "invalid_request", 422, "cannot write to %s%u: %s", a->dev->name, relay(a) ? a->number / 16 : a->number,
            why ? why : "the value does not fit into one frame (a standard frame holds 24 words)");
    return 0;
}
