/* PCCC data file addresses and values (gw_pccc.h): the address parser, value decoding and
 * encoding, processor modes. The frames are in gw_pccc_frame.c. */
#define _GNU_SOURCE
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_pccc.h"
#include "gw_util.h"

#define SYNTAX                                                                                                       \
    "expected <file>:<element>[.<member>][/<bit>], e.g. N7:0, N7:0/3, B3/28, F8:2, L9:0, ST10:1, S:1, O:0/2, "       \
    "T4:0.ACC, T4:0/DN, C5:0.PRE, R6:0.POS"

typedef struct {
    const char *letter;
    uint8_t ftype;
    int def_file; /* the file number when none is written, -1 required */
    uint8_t esize;
    pc_vtype vtype;
} file_kind;

static const file_kind FILES[] = {
    {"ST", PC_FT_STRING, -1, PC_STRING_SIZE, PC_STRING},
    {"O", PC_FT_OUTPUT, 0, 2, PC_INT16},
    {"I", PC_FT_INPUT, 1, 2, PC_INT16},
    {"S", PC_FT_STATUS, 2, 2, PC_INT16},
    {"B", PC_FT_BIT, -1, 2, PC_INT16},
    {"T", PC_FT_TIMER, -1, 6, PC_INT16},
    {"C", PC_FT_COUNTER, -1, 6, PC_INT16},
    {"R", PC_FT_CONTROL, -1, 6, PC_INT16},
    {"N", PC_FT_INTEGER, -1, 2, PC_INT16},
    {"F", PC_FT_FLOAT, -1, 4, PC_FLOAT},
    {"L", PC_FT_LONG, -1, 4, PC_INT32},
    {"A", PC_FT_ASCII, -1, 2, PC_ASCII},
};

typedef struct {
    const char *name;
    int sub, bit; /* a word of the element, or a bit of its control word */
} member;

static const member TIMER[] = {{"PRE", 1, -1}, {"ACC", 2, -1}, {"EN", 0, 15}, {"TT", 0, 14}, {"DN", 0, 13}, {0}};
static const member COUNTER[] = {{"PRE", 1, -1}, {"ACC", 2, -1}, {"CU", 0, 15}, {"CD", 0, 14}, {"DN", 0, 13},
                                 {"OV", 0, 12},  {"UN", 0, 11},  {"UA", 0, 10}, {0}};
static const member CONTROL[] = {{"LEN", 1, -1}, {"POS", 2, -1}, {"EN", 0, 15}, {"EU", 0, 14}, {"DN", 0, 13},
                                 {"EM", 0, 12},  {"ER", 0, 11},  {"UL", 0, 10}, {"IN", 0, 9},  {"FD", 0, 8}, {0}};

static const member *members_of(uint8_t ftype) {
    return ftype == PC_FT_TIMER ? TIMER : ftype == PC_FT_COUNTER ? COUNTER : ftype == PC_FT_CONTROL ? CONTROL : NULL;
}

static bool structured(uint8_t ftype) { return members_of(ftype) != NULL; }
static bool io_file(uint8_t ftype) { return ftype == PC_FT_OUTPUT || ftype == PC_FT_INPUT; }

static bool fail(char **why, const char *address, const char *msg) {
    *why = gw_printf("%s: %s", address, msg);
    return false;
}

/* Digits at *p (at most 5), into *out; false when there are none or too many. */
static bool number(const char **p, long *out) {
    if (!isdigit((unsigned char)**p)) return false;
    long v = 0;
    int n = 0;
    while (isdigit((unsigned char)**p)) {
        if (++n > 5) return false;
        v = v * 10 + (**p - '0');
        (*p)++;
    }
    *out = v;
    return true;
}

/* A member name (letters) at *p, upper-cased into buf. */
static size_t word(const char **p, char *buf, size_t cap) {
    size_t n = 0;
    while (isalpha((unsigned char)**p)) {
        if (n + 1 < cap) buf[n++] = (char)toupper((unsigned char)**p);
        else return 0;
        (*p)++;
    }
    buf[n] = 0;
    return n;
}

static const member *find_member(uint8_t ftype, const char *name) {
    for (const member *m = members_of(ftype); m && m->name; m++)
        if (!strcmp(m->name, name)) return m;
    return NULL;
}

bool pc_parse_address(const char *address, pc_addr *out, char **why) {
    *why = NULL;
    memset(out, 0, sizeof *out);
    out->sub = out->bit = -1;
    if (!address || !*address) return fail(why, "(empty)", SYNTAX);
    const char *p = address;
    const file_kind *k = NULL;
    for (size_t i = 0; i < sizeof FILES / sizeof FILES[0] && !k; i++) {
        size_t l = strlen(FILES[i].letter);
        if (!strncasecmp(p, FILES[i].letter, l) && !isalpha((unsigned char)p[l])) k = &FILES[i];
    }
    if (!k) return fail(why, address, "unknown file type; " SYNTAX);
    p += strlen(k->letter);
    snprintf(out->letter, sizeof out->letter, "%s", k->letter);
    out->ftype = k->ftype;
    out->esize = k->esize;
    out->vtype = k->vtype;
    long file = k->def_file, element = 0, bitno = -1;
    if (isdigit((unsigned char)*p) && !number(&p, &file)) return fail(why, address, "the file number is too long");
    if (file < 0) return fail(why, address, "a file number is needed, e.g. N7:0");
    if (file > PC_MAX_FILE) return fail(why, address, "the file number is above 999");
    out->file = (uint16_t)file;
    if (*p == '/' && k->ftype == PC_FT_BIT) { /* B3/28: a bit number across the file */
        p++;
        if (!number(&p, &bitno) || *p) return fail(why, address, SYNTAX);
        if (bitno / 16 > PC_MAX_ELEMENT) return fail(why, address, "the bit number is too large");
        out->element = (uint16_t)(bitno / 16);
        out->bit = (int)(bitno % 16);
        out->vtype = PC_BOOL;
        return true;
    }
    if (*p != ':') return fail(why, address, SYNTAX);
    p++;
    if (!number(&p, &element)) return fail(why, address, SYNTAX);
    if (element > PC_MAX_ELEMENT) return fail(why, address, "the element number is above 999");
    out->element = (uint16_t)element;
    if (*p == '.') {
        p++;
        if (structured(k->ftype)) {
            char name[8];
            const member *m = word(&p, name, sizeof name) ? find_member(k->ftype, name) : NULL;
            if (!m) return fail(why, address, k->ftype == PC_FT_CONTROL ? "the member is LEN, POS, EN, EU, DN, EM, ER, UL, IN or FD"
                                              : k->ftype == PC_FT_TIMER ? "the member is PRE, ACC, EN, TT or DN"
                                                                        : "the member is PRE, ACC, CU, CD, DN, OV, UN or UA");
            out->sub = m->sub;
            out->bit = m->bit;
        } else if (io_file(k->ftype)) {
            long sub;
            if (!number(&p, &sub) || sub > 254) return fail(why, address, "the word of the slot is 0 to 254, e.g. I:1.0");
            out->sub = (int)sub;
        } else {
            return fail(why, address, "only timers, counters, controls and I/O have members");
        }
    }
    if (*p == '/') {
        p++;
        if (out->bit >= 0) return fail(why, address, SYNTAX);
        if (structured(k->ftype) && isalpha((unsigned char)*p)) { /* T4:0/DN */
            char name[8];
            const member *m = word(&p, name, sizeof name) ? find_member(k->ftype, name) : NULL;
            if (!m || m->bit < 0) return fail(why, address, "not a status bit of this element");
            if (out->sub > 0) return fail(why, address, SYNTAX);
            out->sub = 0;
            out->bit = m->bit;
        } else {
            if (!number(&p, &bitno)) return fail(why, address, SYNTAX);
            int bits = k->ftype == PC_FT_LONG ? 32 : 16;
            if (k->vtype == PC_FLOAT || k->vtype == PC_STRING || k->vtype == PC_ASCII)
                return fail(why, address, "floats and strings have no bits");
            if (bitno >= bits) return fail(why, address, bits == 32 ? "the bit is 0 to 31" : "the bit is 0 to 15");
            out->bit = (int)bitno;
            if (structured(k->ftype) && out->sub < 0) out->sub = 0;
        }
    }
    if (*p) return fail(why, address, SYNTAX);
    if (structured(k->ftype) && out->sub < 0)
        return fail(why, address, "name a member, e.g. .ACC, .PRE or /DN");
    if (out->bit >= 0) out->vtype = PC_BOOL;
    return true;
}

void pc_format_address(const pc_addr *a, char *buf, size_t n) {
    int w = snprintf(buf, n, "%s%u:%u", a->letter, a->file, a->element);
    if (w < 0 || (size_t)w >= n) return;
    const member *ms = members_of(a->ftype);
    if (ms && a->bit < 0) {
        for (const member *m = ms; m->name; m++)
            if (m->sub == a->sub && m->bit < 0) snprintf(buf + w, n - (size_t)w, ".%s", m->name);
        return;
    }
    if (ms && a->sub == 0)
        for (const member *m = ms; m->name; m++)
            if (m->bit == a->bit) {
                snprintf(buf + w, n - (size_t)w, "/%s", m->name);
                return;
            }
    if (io_file(a->ftype) && a->sub >= 0) w += snprintf(buf + w, n - (size_t)w, ".%d", a->sub);
    if (a->bit >= 0 && (size_t)w < n) snprintf(buf + w, n - (size_t)w, "/%d", a->bit);
}

const char *pc_datatype(const pc_addr *a) {
    switch (a->vtype) {
    case PC_BOOL: return "bool";
    case PC_INT32: return "int32";
    case PC_FLOAT: return "float";
    case PC_STRING:
    case PC_ASCII: return "string";
    default: return "int16";
    }
}

const char *pc_why_readonly(const pc_addr *a) {
    if (a->ftype == PC_FT_INPUT) return "inputs are read-only: the processor writes them every scan";
    if (a->ftype == PC_FT_STATUS) return "the status file is read-only";
    if (structured(a->ftype) && a->bit >= 0)
        return "status bits of timers, counters and controls are read-only: the instruction sets them";
    if (a->ftype == PC_FT_LONG && a->bit >= 0) return "bits of a long are read-only; write the whole long";
    return NULL;
}

bool pc_writable(const pc_addr *a) { return pc_why_readonly(a) == NULL; }

/* ------------------------------------------------------------------ values */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) | (uint32_t)rd16(p + 2) << 16; }

/* Characters stored two to a word, each word's bytes swapped ("AB" is 42 41). */
static cJSON *swapped_string(const uint8_t *p, size_t len) {
    char *s = malloc(len + 2);
    size_t o = 0;
    for (size_t i = 0; i < len; i++) {
        uint8_t c = p[i ^ 1];
        s[o++] = c >= 0x20 && c < 0x7F ? (char)c : c ? '?' : 0;
        if (!c) break;
    }
    s[o] = 0;
    cJSON *j = cJSON_CreateString(s);
    free(s);
    return j;
}

cJSON *pc_decode(const pc_addr *a, const uint8_t *data, size_t n, uint16_t first, char **why) {
    *why = NULL;
    if (a->element < first) {
        *why = strdup("the read did not cover the element");
        return NULL;
    }
    size_t off = (size_t)(a->element - first) * a->esize;
    if (structured(a->ftype) && a->sub > 0) off += (size_t)a->sub * 2;
    size_t need = a->vtype == PC_STRING ? PC_STRING_SIZE : a->vtype == PC_INT32 || a->vtype == PC_FLOAT ? 4 : 2;
    if (a->vtype == PC_BOOL && a->ftype == PC_FT_LONG) need = 4;
    if (off > n || n - off < need) {
        *why = strdup("the processor sent fewer bytes than requested");
        return NULL;
    }
    const uint8_t *p = data + off;
    switch (a->vtype) {
    case PC_BOOL: {
        uint32_t w = a->ftype == PC_FT_LONG ? rd32(p) : rd16(p);
        return cJSON_CreateBool((w >> a->bit) & 1);
    }
    case PC_INT32: return cJSON_CreateNumber((int32_t)rd32(p));
    case PC_FLOAT: {
        uint32_t u = rd32(p);
        float f;
        memcpy(&f, &u, 4);
        if (!isfinite(f)) {
            *why = strdup("the float is not a number (NaN or infinite)");
            return NULL;
        }
        return gw_json_float(f);
    }
    case PC_STRING: {
        uint16_t len = rd16(p);
        if (len > PC_STRING_SIZE - 2) {
            *why = gw_printf("the string's length word says %u characters, more than 82", len);
            return NULL;
        }
        return swapped_string(p + 2, len);
    }
    case PC_ASCII: return swapped_string(p, 2);
    default: return cJSON_CreateNumber((int16_t)rd16(p));
    }
}

static bool bad_value(gw_err *err, const char *fmt, const char *what) {
    return gw_fail(err, "invalid_request", 422, fmt, what);
}

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static bool put_string(const pc_addr *a, const cJSON *v, pc_write *w, gw_err *err) {
    if (!cJSON_IsString(v)) return bad_value(err, "%s needs a string", a->letter);
    const char *s = v->valuestring;
    size_t len = strlen(s), max = a->vtype == PC_ASCII ? 2 : PC_STRING_SIZE - 2;
    for (size_t i = 0; i < len; i++)
        if ((unsigned char)s[i] < 0x20 || (unsigned char)s[i] > 0x7E)
            return bad_value(err, "%s holds printable ASCII characters only", a->letter);
    if (len > max) return bad_value(err, "%s", a->vtype == PC_ASCII ? "an A element holds 2 characters" : "an ST string holds 82 characters");
    uint8_t *p = w->data;
    size_t o = 0;
    if (a->vtype == PC_STRING) {
        wr16(p, (uint16_t)len);
        o = 2;
        memset(p + 2, 0, PC_STRING_SIZE - 2);
    } else {
        p[0] = p[1] = ' ';
    }
    for (size_t i = 0; i < len; i++) p[o + (i ^ 1)] = (uint8_t)s[i];
    w->len = w->size = a->vtype == PC_STRING ? PC_STRING_SIZE : 2;
    return true;
}

bool pc_encode(const pc_addr *a, const cJSON *v, pc_write *w, gw_err *err) {
    memset(w, 0, sizeof *w);
    if (!pc_writable(a)) return gw_fail(err, "invalid_request", 422, "%s", pc_why_readonly(a));
    w->fnc = PC_FNC_WRITE;
    if (a->vtype == PC_STRING || a->vtype == PC_ASCII) return put_string(a, v, w, err);
    if (a->vtype == PC_BOOL) {
        bool b;
        if (cJSON_IsBool(v)) b = cJSON_IsTrue(v);
        else if (cJSON_IsNumber(v) && (v->valuedouble == 0 || v->valuedouble == 1)) b = v->valuedouble == 1;
        else return bad_value(err, "%s", "a bit takes true or false (or 0, 1)");
        uint16_t mask = (uint16_t)(1u << a->bit);
        w->fnc = PC_FNC_WRITE_MASK;
        w->size = 2;
        wr16(w->data, mask);
        wr16(w->data + 2, b ? mask : 0);
        w->len = 4;
        return true;
    }
    if (!cJSON_IsNumber(v)) return bad_value(err, "%s", "a number is needed");
    double d = v->valuedouble;
    if (a->vtype == PC_FLOAT) {
        if (!isfinite(d) || fabs(d) > 3.4028234663852886e38) return bad_value(err, "%s", "the value does not fit a float");
        float f = (float)d;
        uint32_t u;
        memcpy(&u, &f, 4);
        wr16(w->data, (uint16_t)u);
        wr16(w->data + 2, (uint16_t)(u >> 16));
        w->len = w->size = 4;
        return true;
    }
    if (d != floor(d)) return bad_value(err, "%s", "an integer is needed");
    if (a->vtype == PC_INT32) {
        if (d < -2147483648.0 || d > 2147483647.0) return bad_value(err, "%s", "the value does not fit a long (32 bits)");
        uint32_t u = (uint32_t)(int32_t)d;
        wr16(w->data, (uint16_t)u);
        wr16(w->data + 2, (uint16_t)(u >> 16));
        w->len = w->size = 4;
        return true;
    }
    if (d < -32768 || d > 32767) return bad_value(err, "%s", "the value does not fit a word (-32768 to 32767)");
    wr16(w->data, (uint16_t)(int16_t)d);
    w->len = w->size = 2;
    return true;
}

/* ------------------------------------------------------------------ modes */

bool pc_mode_running(uint16_t s1) {
    int m = s1 & 0x1F;
    return m == 0x06 || m == 0x1E;
}

bool pc_major_fault(uint16_t s1) { return (s1 >> 13) & 1; }

const char *pc_mode_name(uint16_t s1, char *buf, size_t n) {
    switch (s1 & 0x1F) {
    case 0x00: return "remote download in progress";
    case 0x01: return "remote program mode";
    case 0x03: return "remote suspend (idle)";
    case 0x06: return "remote run mode";
    case 0x07: return "remote test (continuous scan)";
    case 0x08: return "remote test (single scan)";
    case 0x09: return "remote test (single step)";
    case 0x10: return "download in progress";
    case 0x11: return "program mode";
    case 0x1B: return "suspend (idle)";
    case 0x1E: return "run mode";
    default: snprintf(buf, n, "mode %02X", s1 & 0x1F); return buf;
    }
}
