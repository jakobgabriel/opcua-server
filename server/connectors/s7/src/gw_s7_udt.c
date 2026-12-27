#define _GNU_SOURCE
#include "gw_s7.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"
#include "gw_s7_int.h"

/* ======================================================================
 * UDTs: layouts from TIA Portal / STEP 7 sources and explicit JSON
 * ====================================================================== */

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

s7_struct *s7i_new_struct(s7_udts *u, const char *name, char *where) {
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

bool s7i_name_struct(s7_udts *u, s7_struct *s, char **why) {
    char k[S7_NAME_MAX + 1];
    lower(k, s->name, sizeof k);
    if (s7i_elementary(s->name) >= 0) return s7i_fail(why, gw_printf("%s: \"%s\" is the name of an S7 type", s->where, s->name));
    s7_struct *old = gw_map_get(u->by_name, k);
    if (old) return s7i_fail(why, gw_printf("%s: UDT \"%s\" is also declared at %s", s->where, s->name, old->where));
    gw_map_set(u->by_name, k, s);
    return true;
}

s7_member *s7i_add_member(s7_struct *s, const char *name, char **why) {
    for (int i = 0; i < s->n; i++)
        if (!strcasecmp(s->m[i].name, name))
            return s7i_fail(why, gw_printf("%s: member \"%s\" is declared twice", s->where, name)), NULL;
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
        return (long)s7i_scalar_size(m->type, m->len, m->sub) * 8;
    }
    long bits = m->total * s7i_stride_bits(m->type, m->len, m->sub);
    return (bits + 15) / 16 * 16;
}

static bool lay_out(s7_udts *u, s7_struct *s, int depth, char **why) {
    if (s->state == 2) return true;
    if (s->state == 1 || depth > S7_MAX_DEPTH)
        return s7i_fail(why, gw_printf("%s: %s contains itself", s->where, s7_struct_name(s)));
    s->state = 1;
    for (int i = 0; i < s->n; i++) {
        s7_member *m = &s->m[i];
        if (m->ref) {
            char k[S7_NAME_MAX + 1];
            lower(k, m->ref, sizeof k);
            m->sub = gw_map_get(u->by_name, k);
            if (!m->sub)
                return s7i_fail(why, gw_printf("%s: member \"%s\": unknown type \"%s\"", s->where, m->name, m->ref));
        }
        if (m->sub && !lay_out(u, m->sub, depth + 1, why)) return false;
    }
    bool placed = s->n && s->m[0].placed;
    long cur = 0, end = 0;
    for (int i = 0; i < s->n; i++) {
        s7_member *m = &s->m[i];
        if (m->placed != placed)
            return s7i_fail(why, gw_printf("%s: give every member an offset, or none", s->where));
        long bits = member_bits(m);
        if (!placed) {
            if (m->ndims || m->type != S7_BOOL) {
                cur = (cur + 7) / 8 * 8;
                if (m->ndims || m->type == S7_UDT || s7i_scalar_size(m->type, m->len, m->sub) > 1) cur = (cur + 15) / 16 * 16;
            }
            m->offset = cur;
            cur += bits;
        } else {
            if ((m->ndims || m->type != S7_BOOL) && m->offset % 8)
                return s7i_fail(why, gw_printf("%s: member \"%s\": only a bool takes a bit offset", s->where, m->name));
        }
        if (m->offset + bits > end) end = m->offset + bits;
        if (end > 65536L * 8)
            return s7i_fail(why, gw_printf("%s: %s is larger than 65536 bytes", s->where, s7_struct_name(s)));
    }
    if (!s->n) return s7i_fail(why, gw_printf("%s: %s has no members", s->where, s7_struct_name(s)));
    long size = (end + 15) / 16 * 2;
    if (s->fixed_size) {
        if (s->fixed_size < (end + 7) / 8)
            return s7i_fail(why, gw_printf("%s: size %d is smaller than the members (%ld bytes)", s->where, s->fixed_size, (end + 7) / 8));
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
    long stride = s7i_stride_bits(m->type, m->len, m->sub);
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

cJSON *s7i_decode_composite(const s7_addr *a, const uint8_t *b) {
    if (a->type == S7_UDT && !a->udt) return NULL;
    if (!a->count) return decode_struct(a->udt, b, 0);
    cJSON *arr = cJSON_CreateArray();
    long stride = s7i_stride_bits(a->type, a->len, a->udt);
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
            long stride = s7i_stride_bits(m->type, m->len, m->sub);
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
    long stride = s7i_stride_bits(a->type, a->len, a->udt);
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
        return s7i_fail(why, gw_printf("a UDT name has 1..%d characters", S7_NAME_MAX));
    }
    s7_struct *s = s7i_new_struct(u, name, where);
    if (!s7i_name_struct(u, s, why)) return false;
    const cJSON *members = cJSON_GetObjectItem(def, "members");
    if (!cJSON_IsArray(members) || !cJSON_GetArraySize(members))
        return s7i_fail(why, gw_printf("%s: needs members: [{name, type, offset}, ...]", where));
    const cJSON *size = cJSON_GetObjectItem(def, "size");
    if (size) {
        if (!cJSON_IsNumber(size) || size->valuedouble < 1 || size->valuedouble > 65536 ||
            size->valuedouble != floor(size->valuedouble))
            return s7i_fail(why, gw_printf("%s: size is a number of bytes (1..65536)", where));
        s->fixed_size = (int)size->valuedouble;
    }
    const cJSON *it;
    int i = 0;
    cJSON_ArrayForEach(it, members) {
        const char *mn = gw_json_str(it, "name", ""), *ty = gw_json_str(it, "type", "");
        if (!*mn || strlen(mn) > S7_NAME_MAX)
            return s7i_fail(why, gw_printf("%s: member %d needs a name (1..%d characters)", where, i, S7_NAME_MAX));
        s7_member *m = s7i_add_member(s, mn, why);
        if (!m) return false;
        char ref[S7_NAME_MAX + 1], *e = NULL;
        int count;
        if (!s7i_parse_typestr(ty, &m->type, &m->len, &count, ref, &e)) {
            s7i_fail(why, gw_printf("%s: member \"%s\": %s", where, mn, e));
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
                if (!s7i_digits(&p, 65535, &byte)) byte = -1;
                else if (*p == '.' && (p++, !s7i_digits(&p, 7, &bit))) byte = -1;
                if (*p) byte = -1;
            }
            if (byte < 0 || bit > 7)
                return s7i_fail(why, gw_printf("%s: member \"%s\": offset is <byte> or <byte>.<bit> (bit 0..7)", where, mn));
            if (bit && (m->ndims || m->type != S7_BOOL))
                return s7i_fail(why, gw_printf("%s: member \"%s\": only a bool takes a bit offset", where, mn));
            m->offset = byte * 8 + bit;
            m->placed = true;
        }
        i++;
    }
    return true;
}
