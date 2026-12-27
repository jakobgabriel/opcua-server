/* Keyence KV Host Link addressing, values and commands (see gw_keyence.h); replies are in
 * gw_keyence_reply.c. */
#define _GNU_SOURCE
#include "gw_keyence.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

/* ------------------------------------------------------------------ devices */

static const kv_device DEVICES[] = {
    /* longer names first: MR before M, DM before D */
    {"MR", KV_CHANNEL, true, KV_WORD, 1000, false}, {"LR", KV_CHANNEL, true, KV_WORD, 1000, false},
    {"CR", KV_CHANNEL, true, KV_WORD, 1000, false}, {"VB", KV_HEX, true, KV_WORD, 1000, false},
    {"DM", KV_DEC, false, KV_WORD, 1000, false},    {"EM", KV_DEC, false, KV_WORD, 1000, false},
    {"FM", KV_DEC, false, KV_WORD, 1000, false},    {"ZF", KV_DEC, false, KV_WORD, 1000, false},
    {"TM", KV_DEC, false, KV_WORD, 512, false},     {"CM", KV_DEC, false, KV_WORD, 1000, false},
    {"VM", KV_DEC, false, KV_WORD, 1000, false},    {"TC", KV_DEC, false, KV_DWORD, 120, false},
    {"CC", KV_DEC, false, KV_DWORD, 120, false},    {"TS", KV_DEC, false, KV_DWORD, 120, false},
    {"CS", KV_DEC, false, KV_DWORD, 120, false},    {"AT", KV_DEC, false, KV_DWORD, 8, true},
    {"R", KV_CHANNEL, true, KV_WORD, 1000, false},  {"B", KV_HEX, true, KV_WORD, 1000, false},
    {"X", KV_CHANNEL_HEX, true, KV_WORD, 1000, false}, {"Y", KV_CHANNEL_HEX, true, KV_WORD, 1000, false},
    {"M", KV_DEC, true, KV_WORD, 1000, false},      {"L", KV_DEC, true, KV_WORD, 1000, false},
    {"D", KV_DEC, false, KV_WORD, 1000, false},     {"E", KV_DEC, false, KV_WORD, 1000, false},
    {"F", KV_DEC, false, KV_WORD, 1000, false},     {"W", KV_HEX, false, KV_WORD, 1000, false},
    {"T", KV_DEC, false, KV_TIMER, 120, true},      {"C", KV_DEC, false, KV_TIMER, 120, true},
    {"Z", KV_DEC, false, KV_DWORD, 12, false},
};

#define MAX_NUMBER 0xFFFFFF

static const struct {
    const char *name;
    kv_type type;
    int words;
} TYPES[] = {
    {"bool", KV_BOOL, 1},  {"int16", KV_I16, 1},  {"uint16", KV_U16, 1},  {"int32", KV_I32, 2},   {"uint32", KV_U32, 2},  {"int64", KV_I64, 4},
    {"uint64", KV_U64, 4}, {"float32", KV_F32, 2}, {"float64", KV_F64, 4}, {"bcd16", KV_BCD16, 1}, {"bcd32", KV_BCD32, 2},
};

static int words_of(const kv_addr *a) {
    if (a->type == KV_STRING) return (a->strlen + 1) / 2;
    for (size_t i = 0; i < sizeof TYPES / sizeof *TYPES; i++)
        if (TYPES[i].type == a->type) return TYPES[i].words;
    return 1;
}

uint32_t kv_start(const kv_addr *a) { return a->dev->bit ? a->number / 16 : a->number; }
int kv_count(const kv_addr *a) { return a->dev->unit != KV_WORD || a->type == KV_BOOL ? 1 : words_of(a); }
int kv_values(const kv_addr *a) { return a->dev->unit == KV_TIMER ? 3 : 1; }

const char *kv_why_readonly(const kv_addr *a) {
    if (a->dev->unit == KV_TIMER) return "the contacts of timers and counters are read-only";
    if (a->dev->readonly) return "the trimmers are read-only";
    if (a->bit >= 0) return "a bit of a word is read-only (Host Link cannot write a single bit of a word); write the whole word";
    return NULL;
}

/* ------------------------------------------------------------------ addresses */

static int hexdigit(char c) {
    return isdigit((unsigned char)c) ? c - '0' : isxdigit((unsigned char)c) ? toupper((unsigned char)c) - 'A' + 10 : -1;
}

/* The n digits at s as a device number, false when they are none. */
static bool parse_number(kv_numbering nb, const char *s, size_t n, uint32_t *out) {
    if (!n || n > 9) return false;
    uint32_t v = 0;
    size_t dec = nb == KV_HEX ? 0 : nb == KV_CHANNEL_HEX ? n - 1 : n;
    for (size_t i = 0; i < n; i++) {
        int d = hexdigit(s[i]);
        if (d < 0 || (i < dec && d > 9)) return false;
        v = i < dec ? v * 10 + (uint32_t)d : v * 16 + (uint32_t)d;
        if (v > MAX_NUMBER * 10u) return false;
    }
    if (nb == KV_CHANNEL) {
        if (v % 100 > 15) return false;
        v = v / 100 * 16 + v % 100;
    }
    *out = v;
    return v <= MAX_NUMBER;
}

static const kv_device *find_device(const char *loc, size_t n, uint32_t *number) {
    for (size_t i = 0; i < sizeof DEVICES / sizeof *DEVICES; i++) {
        size_t nl = strlen(DEVICES[i].name);
        if (n > nl && !strncasecmp(loc, DEVICES[i].name, nl) && parse_number(DEVICES[i].numbering, loc + nl, n - nl, number)) return &DEVICES[i];
    }
    return NULL;
}

static bool parse_order(const char *s, kv_addr *a) {
    static const char *const ORDERS[] = {"abcd", "cdab", "badc", "dcba"};
    for (int i = 0; i < 4; i++)
        if (!strcmp(s, ORDERS[i])) {
            a->word_swap = i == 1 || i == 3;
            a->byte_swap = i >= 2;
            return true;
        }
    return false;
}

static bool parse_type(const char *ty, kv_addr *a) {
    for (size_t i = 0; i < sizeof TYPES / sizeof *TYPES; i++)
        if (!strcmp(ty, TYPES[i].name)) {
            a->type = TYPES[i].type;
            return true;
        }
    if (strncmp(ty, "string", 6) || !ty[6] || strlen(ty) > 9 || strspn(ty + 6, "0123456789") != strlen(ty + 6)) return false;
    a->type = KV_STRING;
    a->strlen = atoi(ty + 6);
    return a->strlen >= 1 && a->strlen <= 250;
}

/* What is wrong with the type, bit and number, malloc'd, or NULL. */
static char *check(const kv_addr *a, const char *loc, bool with_order) {
    const kv_device *d = a->dev;
    if (a->bit >= 0 && a->type != KV_BOOL) return gw_printf("'%s' is a single bit; its type is bool", loc);
    if (d->unit == KV_TIMER && a->type != KV_BOOL)
        return gw_printf("'%s' is a contact, a bool; the current value is %cC, the preset %cS", loc, *d->name, *d->name);
    if (d->unit == KV_DWORD && a->type != KV_I32 && a->type != KV_U32) return gw_printf("'%s' has 32 bits: its type is int32 or uint32", loc);
    if (d->unit == KV_WORD && !d->bit && a->bit < 0 && a->type == KV_BOOL)
        return gw_printf("'%s' is a word; give a bit (e.g. %s.0) or a numeric or string type", loc, loc);
    if (d->bit && a->type != KV_BOOL && a->number % 16)
        return gw_printf("'%s': words of relays start at the first relay of a channel, a multiple of 16 (e.g. %s)", loc,
                         d->numbering == KV_CHANNEL ? "MR100" : d->numbering == KV_DEC ? "M16" : "B10");
    if (with_order && (a->type == KV_BOOL || d->unit != KV_WORD)) return strdup("a word order applies to words only");
    if (kv_start(a) + (uint32_t)kv_count(a) - 1 > MAX_NUMBER) return strdup("the value runs past the last device number");
    return NULL;
}

bool kv_parse_address(const char *address, const char *order, kv_addr *out, char **why) {
    memset(out, 0, sizeof *out);
    out->bit = -1;
    *why = NULL;
    gw_strv p = gw_split(address, ':', false);
    if (p.n < 1 || p.n > 3 || !*p.v[0]) {
        *why = strdup("expected <device><number>[.<bit>][:<type>[:<order>]], e.g. DM100, DM100:float32, MR1015 or W1F");
        goto done;
    }
    const char *loc = p.v[0], *dot = strchr(loc, '.');
    out->dev = find_device(loc, dot ? (size_t)(dot - loc) : strlen(loc), &out->number);
    if (!out->dev) {
        *why = gw_printf("'%s': unknown device or a number that does not fit it (use R MR LR CR with the channel and two digits 00 to 15, "
                         "B VB W hexadecimal, X Y with the channel and one hexadecimal digit, M L DM EM FM ZF TM CM VM D E F T C TC CC TS CS "
                         "Z AT decimal)",
                         loc);
        goto done;
    }
    if (dot) {
        if (out->dev->bit || out->dev->unit != KV_WORD) {
            *why = gw_printf("'%s': a bit applies to words", loc);
            goto done;
        }
        if (strlen(dot + 1) != 1 || (out->bit = hexdigit(dot[1])) < 0) {
            *why = gw_printf("'%s': the bit is one hexadecimal digit, .0 to .F (a format such as .U or .L is given as a type, e.g. :int32)", loc);
            goto done;
        }
    }
    out->type = out->bit >= 0 || out->dev->bit || out->dev->unit == KV_TIMER ? KV_BOOL : out->dev->unit == KV_DWORD ? KV_U32 : KV_U16;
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

/* The device and number of a point as the PLC writes it. */
static void point_name(char out[24], const kv_device *d, uint32_t number) {
    switch (d->numbering) {
    case KV_DEC: snprintf(out, 24, "%s%u", d->name, number); break;
    case KV_HEX: snprintf(out, 24, "%s%X", d->name, number); break;
    case KV_CHANNEL: snprintf(out, 24, "%s%u%02u", d->name, number / 16, number % 16); break;
    case KV_CHANNEL_HEX: snprintf(out, 24, "%s%u%X", d->name, number / 16, number % 16); break;
    }
}

size_t kv_read_command(char *buf, size_t cap, const kv_addr *a, uint32_t start, int count) {
    char name[24];
    point_name(name, a->dev, a->dev->bit ? start * 16 : start);
    int n = snprintf(buf, cap, "RDS %s.%c %d\r", name, a->dev->unit == KV_WORD ? 'U' : 'D', count);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0;
}

/* ------------------------------------------------------------------ values */

/* The words of a value <-> its bytes, the most significant (of a string: the first) first. */
static void words_to_bytes(const kv_addr *a, const uint32_t *w, int n, uint8_t *b) {
    bool swap = a->word_swap && a->type != KV_STRING;
    for (int i = 0; i < n; i++) {
        uint32_t v = w[swap ? n - 1 - i : i];
        b[2 * i] = (uint8_t)(a->byte_swap ? v : v >> 8);
        b[2 * i + 1] = (uint8_t)(a->byte_swap ? v >> 8 : v);
    }
}

static void bytes_to_words(const kv_addr *a, const uint8_t *b, int n, uint32_t *w) {
    bool swap = a->word_swap && a->type != KV_STRING;
    for (int i = 0; i < n; i++)
        w[swap ? n - 1 - i : i] = a->byte_swap ? (uint32_t)(b[2 * i + 1] << 8 | b[2 * i]) : (uint32_t)(b[2 * i] << 8 | b[2 * i + 1]);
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

cJSON *kv_decode(const kv_addr *a, const uint32_t *run, uint32_t run_start, char **why) {
    *why = NULL;
    const uint32_t *w = run + (size_t)kv_values(a) * (kv_start(a) - run_start);
    if (a->dev->unit == KV_TIMER) return cJSON_CreateBool(*w != 0);
    if (a->dev->unit == KV_DWORD) return cJSON_CreateNumber(a->type == KV_I32 ? (double)(int32_t)*w : (double)*w);
    if (a->type == KV_BOOL) return cJSON_CreateBool((*w >> (a->bit >= 0 ? (uint32_t)a->bit : a->number % 16)) & 1);
    int n = words_of(a);
    uint8_t b[256] = {0};
    words_to_bytes(a, w, n, b);
    if (a->type == KV_STRING) {
        b[a->strlen] = 0;
        return cJSON_CreateString((const char *)b);
    }
    uint64_t u = 0;
    for (int i = 0; i < 2 * n; i++) u = u << 8 | b[i];
    switch (a->type) {
    case KV_I16: return cJSON_CreateNumber((int16_t)u);
    case KV_I32: return cJSON_CreateNumber((int32_t)u);
    case KV_I64: return cJSON_CreateNumber((double)(int64_t)u);
    case KV_F32: {
        uint32_t x = (uint32_t)u;
        float f;
        memcpy(&f, &x, sizeof f);
        return gw_json_float(f);
    }
    case KV_F64: {
        double d;
        memcpy(&d, &u, sizeof d);
        return gw_json_float(d);
    }
    case KV_BCD16: return decode_bcd(u, 4, why);
    case KV_BCD32: return decode_bcd(u, 8, why);
    default: return cJSON_CreateNumber((double)u);
    }
}

/* The bits of d as a's type; NULL, or why it does not fit. */
static const char *encode_number(const kv_addr *a, double d, uint64_t *out) {
    if (a->type == KV_F32) {
        float f = (float)d;
        uint32_t x;
        memcpy(&x, &f, sizeof x);
        *out = x;
        return NULL;
    }
    if (a->type == KV_F64) {
        memcpy(out, &d, sizeof *out);
        return NULL;
    }
    if (!isfinite(d) || d != floor(d)) return "expected an integer";
    double lo = 0, end = 0; /* lo <= d < end */
    switch (a->type) {
    case KV_I16: lo = -32768.0, end = 32768.0; break;
    case KV_U16: end = 65536.0; break;
    case KV_I32: lo = -2147483648.0, end = 2147483648.0; break;
    case KV_U32: end = 4294967296.0; break;
    case KV_I64: lo = -9223372036854775808.0, end = 9223372036854775808.0; break;
    case KV_U64: end = 18446744073709551616.0; break;
    case KV_BCD16: end = 1e4; break;
    case KV_BCD32: end = 1e8; break;
    default: break;
    }
    if (d < lo || d >= end) return "out of range for the type";
    uint64_t u = d < 0 ? (uint64_t)(int64_t)d : (uint64_t)d;
    if (a->type == KV_BCD16 || a->type == KV_BCD32) {
        uint64_t x = u;
        u = 0;
        for (int i = 0; i < 8; i++, x /= 10) u |= (x % 10) << (4 * i);
    }
    *out = u;
    return NULL;
}

/* The bytes of value, n words of them; NULL, or why it cannot be written. */
static const char *encode(const kv_addr *a, const cJSON *value, int n, uint8_t *b) {
    if (a->type == KV_STRING) {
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

size_t kv_write_command(char *buf, size_t cap, const kv_addr *a, const cJSON *value, gw_err *err) {
    char name[24];
    point_name(name, a->dev, a->number);
    const char *why = kv_why_readonly(a);
    int n = words_of(a);
    uint8_t b[256] = {0};
    size_t len = 0;
    if (!why && a->type == KV_BOOL) {
        bool on = cJSON_IsTrue(value) || (cJSON_IsNumber(value) && value->valuedouble == 1);
        if (!on && !cJSON_IsFalse(value) && !(cJSON_IsNumber(value) && value->valuedouble == 0)) why = "expected a boolean, 0 or 1";
        else len = (size_t)snprintf(buf, cap, "WR %s %d\r", name, on);
    } else if (!why && !(why = encode(a, value, n, b))) {
        if (a->dev->unit == KV_DWORD) {
            len = (size_t)snprintf(buf, cap, "WR %s.D %u\r", name, (unsigned)b[0] << 24 | (unsigned)b[1] << 16 | (unsigned)b[2] << 8 | b[3]);
        } else {
            uint32_t w[128];
            bytes_to_words(a, b, n, w);
            len = (size_t)snprintf(buf, cap, "WRS %s.U %d", name, n);
            for (int i = 0; i < n && len < cap; i++) len += (size_t)snprintf(buf + len, cap - len, " %u", w[i]);
            if (len < cap) len += (size_t)snprintf(buf + len, cap - len, "\r");
        }
    }
    if (!why && len < cap) return len;
    gw_fail(err, "invalid_request", 422, "cannot write to %s: %s", name, why ? why : "the value is too long");
    return 0;
}
