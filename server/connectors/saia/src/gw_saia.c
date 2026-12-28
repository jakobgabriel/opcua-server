/* Saia PCD addressing and values (see gw_saia.h); telegrams are in gw_saia_frame.c. */
#define _GNU_SOURCE
#include "gw_saia.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

static const sb_medium MEDIA[] = {
    {"DB", 0x96, 0, false, true}, {"R", 0x06, 0x0E, false, false}, {"T", 0x07, 0x0F, false, false}, {"C", 0x00, 0x0A, false, false},
    {"F", 0x02, 0x0B, true, false}, {"O", 0x05, 0x0D, true, false}, {"I", 0x03, 0, true, false},
};

static const struct {
    const char *name;
    sb_type type;
} TYPES[] = {{"bool", SB_BOOL}, {"int32", SB_I32}, {"uint32", SB_U32}, {"float32", SB_F32}, {"ffp", SB_FFP}};

const char *sb_why_readonly(const sb_addr *a) {
    return a->m->write ? NULL : a->m->block ? "elements of data blocks are read-only here; use registers for values to write" : "inputs are read-only";
}

bool sb_same_area(const sb_addr *a, const sb_addr *b) { return a->m == b->m && a->db == b->db; }
int sb_max_items(const sb_addr *a) { return a->m->bit ? 128 : 32; }

/* ------------------------------------------------------------------ addresses */

/* 0..65535, all of s up to end. */
static bool number(const char *s, const char *end, uint16_t *out) {
    if (s == end || end - s > 5) return false;
    unsigned v = 0;
    for (; s < end; s++) {
        if (*s < '0' || *s > '9') return false;
        v = v * 10 + (unsigned)(*s - '0');
    }
    *out = (uint16_t)v;
    return v <= 65535;
}

static char *check_type(const sb_addr *a, const char *loc) {
    if (a->m->bit && a->type != SB_BOOL) return gw_printf("'%s' is a single bit; its type is bool", loc);
    if (!a->m->bit && a->type == SB_BOOL) return gw_printf("'%s' has 32 bits; its type is a number", loc);
    if ((*a->m->name == 'T' || *a->m->name == 'C') && a->type != SB_I32 && a->type != SB_U32)
        return gw_printf("'%s' is an integer: its type is int32 or uint32", loc);
    return NULL;
}

static char *parse_place(const char *loc, sb_addr *a) {
    const char *end = loc + strlen(loc);
    for (size_t i = 0; i < sizeof MEDIA / sizeof *MEDIA && !a->m; i++)
        if (!strncasecmp(loc, MEDIA[i].name, strlen(MEDIA[i].name))) a->m = &MEDIA[i];
    if (!a->m) return gw_printf("'%s': unknown medium (use R, F, I, O, T or C with a number, or DB<block>.<element>)", loc);
    const char *s = loc + strlen(a->m->name), *dot = strchr(s, '.');
    if (a->m->block) {
        if (!dot || !number(s, dot, &a->db) || !number(dot + 1, end, &a->number))
            return gw_printf("'%s': a data block element is DB<block>.<element>, e.g. DB10.5", loc);
    } else if (!number(s, end, &a->number)) {
        return gw_printf("'%s': %s takes a number from 0 to 65535", loc, a->m->name);
    }
    return NULL;
}

bool sb_parse_address(const char *address, sb_addr *out, char **why) {
    memset(out, 0, sizeof *out);
    *why = NULL;
    gw_strv p = gw_split(address, ':', false);
    if (p.n < 1 || p.n > 2 || !*p.v[0]) *why = strdup("expected <medium><number>[:<type>], e.g. R100, R100:ffp, F5 or DB10.5");
    else *why = parse_place(p.v[0], out);
    if (!*why) {
        out->type = out->m->bit ? SB_BOOL : *out->m->name == 'T' || *out->m->name == 'C' ? SB_U32 : SB_I32;
        size_t i = 0, n = sizeof TYPES / sizeof *TYPES;
        if (p.n == 2) {
            while (i < n && strcmp(p.v[1], TYPES[i].name)) i++;
            if (i < n) out->type = TYPES[i].type;
            else *why = gw_printf("unknown type '%s' (use bool, int32, uint32, float32 or ffp)", p.v[1]);
        }
        if (!*why) *why = check_type(out, p.v[0]);
    }
    gw_strv_free(&p);
    return !*why;
}

/* ------------------------------------------------------------------ values */

/* Motorola fast floating point: a mantissa of 24 bits, the sign, an exponent of 7 bits;
 * (-1)^s * m * 2^(e - 88), and 0 is all zero. */
static float ffp_decode(uint32_t raw) {
    float f = ldexpf((float)(raw >> 8), (int)(raw & 0x7F) - 88);
    return raw & 0x80 ? -f : f;
}

static bool ffp_encode(float f, uint32_t *raw) {
    int e;
    float m = frexpf(fabsf(f), &e); /* 0.5 <= m < 1 */
    *raw = 0;
    if (f == 0 || e < -64) return true; /* smaller than ffp can hold: 0 */
    if (e > 63) return false;
    *raw = (uint32_t)ldexpf(m, 24) << 8 | (f < 0 ? 0x80u : 0) | (uint32_t)(e + 64);
    return true;
}

cJSON *sb_decode(const sb_addr *a, uint32_t raw) {
    float f;
    switch (a->type) {
    case SB_BOOL: return cJSON_CreateBool(raw & 1);
    case SB_I32: return cJSON_CreateNumber((int32_t)raw);
    case SB_U32: return cJSON_CreateNumber(raw);
    case SB_F32: memcpy(&f, &raw, sizeof f); return gw_json_float(f);
    case SB_FFP: return gw_json_float(ffp_decode(raw));
    }
    return NULL;
}

static const char *encode(const sb_addr *a, const cJSON *v, uint32_t *raw) {
    bool number = cJSON_IsNumber(v);
    if (!number && !cJSON_IsBool(v)) return a->type == SB_BOOL ? "expected a boolean, 0 or 1" : "expected a number";
    double d = number ? v->valuedouble : cJSON_IsTrue(v);
    if (a->type == SB_BOOL) {
        if (d != 0 && d != 1) return "expected a boolean, 0 or 1";
        *raw = d == 1;
        return NULL;
    }
    if (a->type == SB_F32 || a->type == SB_FFP) {
        float f = (float)d;
        if (!isfinite(f)) return "out of range for the type";
        if (a->type == SB_F32) memcpy(raw, &f, sizeof f);
        else if (!ffp_encode(f, raw)) return "out of range for ffp (up to 9.22e18)";
        return NULL;
    }
    if (!isfinite(d) || d != floor(d)) return "expected an integer";
    if (a->type == SB_I32 ? d < -2147483648.0 || d > 2147483647.0 : d < 0 || d > 4294967295.0) return "out of range for the type";
    *raw = d < 0 ? (uint32_t)(int32_t)d : (uint32_t)d;
    return NULL;
}

bool sb_encode(const sb_addr *a, const cJSON *value, uint32_t *raw, gw_err *err) {
    const char *why = sb_why_readonly(a);
    if (!why) why = encode(a, value, raw);
    return why ? gw_fail(err, "invalid_request", 422, "cannot write to %s%u: %s", a->m->name, a->m->block ? a->db : a->number, why) : true;
}
