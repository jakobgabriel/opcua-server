/* Unitronics addressing and values (see gw_unitronics.h); messages are in gw_unitronics_frame.c. */
#define _GNU_SOURCE
#include "gw_unitronics.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

static const un_operand OPERANDS[] = {
    {"MB", UN_BOOL, "RB", "SB", 0, 0},   {"SB", UN_BOOL, "GS", "SS", 0, 0},     {"I", UN_BOOL, "RE", NULL, 0, 0},      {"O", UN_BOOL, "RA", "SA", 0, 0},
    {"MI", UN_I16, "RW", "SW", 0, 0},    {"SI", UN_I16, "GF", "SF", 0, 0},      {"ML", UN_I32, "RNL", "SNL", 0, 0},    {"SL", UN_I32, "RNH", "SNH", 0, 0},
    {"DW", UN_U32, "RND", "SND", 0, 0},  {"SDW", UN_U32, "RNJ", "SNJ", 0, 0},   {"MF", UN_F32, NULL, "SNF", 0x07, 0},  {"SF", UN_F32, NULL, NULL, 0x08, 0},
    {"T", UN_U32, NULL, NULL, 0x14, 0x15}, {"C", UN_U16, NULL, NULL, 0x12, 0x13},
};

static const char *const TYPES[] = {[UN_BOOL] = "bool", [UN_I16] = "int16", [UN_U16] = "uint16", [UN_I32] = "int32", [UN_U32] = "uint32", [UN_F32] = "float32"};

static int width(un_type t) { return t == UN_BOOL ? 1 : t == UN_I16 || t == UN_U16 ? 16 : 32; }

const char *un_why_readonly(const un_addr *a) {
    if (a->op->write) return NULL;
    return *a->op->name == 'I' ? "inputs are read-only" : *a->op->name == 'S' ? "system floats are read-only" : "timers and counters are read-only";
}

bool un_same_area(const un_addr *a, const un_addr *b) { return a->op == b->op && a->preset == b->preset; }
int un_units(const un_addr *a) { return width(a->op->type) / 16; }

/* ------------------------------------------------------------------ addresses */

static char *parse_place(const char *loc, un_addr *a) {
    size_t letters = 0, n;
    while (isalpha((unsigned char)loc[letters])) letters++;
    for (size_t i = 0; i < sizeof OPERANDS / sizeof *OPERANDS && !a->op; i++)
        if (strlen(OPERANDS[i].name) == letters && !strncasecmp(loc, OPERANDS[i].name, letters)) a->op = &OPERANDS[i];
    if (!a->op) return gw_printf("'%s': unknown operand (use MB, SB, I, O, MI, SI, ML, SL, DW, SDW, MF, SF, T or C with a number)", loc);
    const char *s = loc + letters;
    unsigned v = 0;
    for (n = 0; n < 6 && s[n] >= '0' && s[n] <= '9'; n++) v = v * 10 + (unsigned)(s[n] - '0');
    if (!n || n > 5 || v > 65535) return gw_printf("'%s': %s takes a number from 0 to 65535", loc, a->op->name);
    a->number = (uint16_t)v;
    if (!s[n]) return NULL;
    a->preset = a->op->preset && !strcasecmp(s + n, ".preset");
    return a->preset ? NULL : gw_printf("'%s': '%s' after the number makes no sense%s", loc, s + n, a->op->preset ? "; only .preset does" : "");
}

bool un_parse_address(const char *address, un_addr *out, char **why) {
    memset(out, 0, sizeof *out);
    *why = NULL;
    gw_strv p = gw_split(address, ':', false);
    if (p.n < 1 || p.n > 2 || !*p.v[0]) *why = strdup("expected <operand><number>[:<type>], e.g. MI10, MF3, MB5 or T2");
    else *why = parse_place(p.v[0], out);
    if (!*why) out->type = out->op->type;
    if (!*why && p.n == 2) {
        size_t i = 0, n = sizeof TYPES / sizeof *TYPES;
        while (i < n && strcmp(p.v[1], TYPES[i])) i++;
        bool floating = i == UN_F32 || out->op->type == UN_F32;
        if (i == n) *why = gw_printf("unknown type '%s' (use bool, int16, uint16, int32, uint32 or float32)", p.v[1]);
        else if (width((un_type)i) != width(out->op->type) || (floating && i != out->op->type))
            *why = gw_printf("'%s' cannot be %s", p.v[0], TYPES[i]);
        else out->type = (un_type)i;
    }
    gw_strv_free(&p);
    return !*why;
}

/* ------------------------------------------------------------------ values */

cJSON *un_decode(const un_addr *a, uint32_t raw) {
    float f;
    switch (a->type) {
    case UN_BOOL: return cJSON_CreateBool(raw & 1);
    case UN_I16: return cJSON_CreateNumber((int16_t)raw);
    case UN_U16: return cJSON_CreateNumber((uint16_t)raw);
    case UN_I32: return cJSON_CreateNumber((int32_t)raw);
    case UN_U32: return cJSON_CreateNumber(raw);
    case UN_F32: memcpy(&f, &raw, sizeof f); return gw_json_float(f);
    }
    return NULL;
}

static const char *encode(un_type t, const cJSON *v, uint32_t *raw) {
    bool number = cJSON_IsNumber(v);
    if (!number && !cJSON_IsBool(v)) return t == UN_BOOL ? "expected a boolean, 0 or 1" : "expected a number";
    double d = number ? v->valuedouble : cJSON_IsTrue(v);
    if (t == UN_BOOL) {
        if (d != 0 && d != 1) return "expected a boolean, 0 or 1";
        *raw = d == 1;
        return NULL;
    }
    if (t == UN_F32) {
        float f = (float)d;
        if (!isfinite(f)) return "out of range for the type";
        memcpy(raw, &f, sizeof f);
        return NULL;
    }
    if (!isfinite(d) || d != floor(d)) return "expected an integer";
    bool sign = t == UN_I16 || t == UN_I32;
    double span = ldexp(1, width(t)), lo = sign ? -span / 2 : 0, hi = (sign ? span / 2 : span) - 1;
    if (d < lo || d > hi) return "out of range for the type";
    *raw = (uint32_t)(d < 0 ? d + span : d); /* two's complement in the element's width */
    return NULL;
}

bool un_encode(const un_addr *a, const cJSON *value, uint32_t *raw, gw_err *err) {
    const char *why = un_why_readonly(a);
    if (!why) why = encode(a->type, value, raw);
    return why ? gw_fail(err, "invalid_request", 422, "cannot write to %s%u: %s", a->op->name, a->number, why) : true;
}
