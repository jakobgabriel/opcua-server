/* S7CommPlus codec: symbol names, from the PLC's type info to the tags the gateway shows. */
#define _GNU_SOURCE
#include "gw_s7plus.h"

#include <ctype.h>
#include <math.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "gw_s7.h"
#include "gw_util.h"
#include "gw_s7plus_int.h"

/* ============================================================ symbol names */

void s7p_path_free(s7p_path *p) {
    for (size_t i = 0; i < p->n; i++) free(p->p[i].name);
    free(p->p);
    *p = (s7p_path){0};
}

static bool path_fail(s7p_path *out, char **why, char *msg) {
    s7p_path_free(out);
    *why = msg;
    return false;
}

bool s7p_path_parse(const char *s, s7p_path *out, char **why) {
    *out = (s7p_path){0};
    const char *p = s;
    size_t cap = 0;
    for (;;) {
        s7p_part part = {0};
        if (*p == '[') {
            if (!out->n) return path_fail(out, why, strdup("a symbol starts with a data block name"));
            p++;
            for (;;) {
                while (*p == ' ') p++;
                char *end;
                long v = strtol(p, &end, 10);
                if (end == p || v < INT32_MIN || v > INT32_MAX) return path_fail(out, why, strdup("expected an integer index"));
                if (part.nidx == 6) return path_fail(out, why, strdup("an array has at most 6 dimensions"));
                part.idx[part.nidx++] = (int32_t)v;
                p = end;
                while (*p == ' ') p++;
                if (*p == ',') {
                    p++;
                    continue;
                }
                if (*p != ']') return path_fail(out, why, strdup("expected ']'"));
                p++;
                break;
            }
        } else {
            gw_sb sb = {0};
            if (*p == '"') {
                for (p++;; p++) {
                    if (!*p) {
                        gw_sb_free(&sb);
                        return path_fail(out, why, strdup("unterminated quote"));
                    }
                    if (*p == '"') {
                        if (p[1] != '"') break;
                        p++;
                    }
                    gw_sb_addc(&sb, *p);
                }
                p++;
            } else {
                while (*p && *p != '.' && *p != '[' && *p != ']' && *p != '"') gw_sb_addc(&sb, *p++);
            }
            part.name = gw_sb_take(&sb);
            if (!*part.name) {
                free(part.name);
                return path_fail(out, why, strdup("empty name"));
            }
        }
        if (out->n == 64) {
            free(part.name);
            return path_fail(out, why, strdup("the symbol nests too deep"));
        }
        if (out->n == cap) {
            cap = cap ? cap * 2 : 8;
            s7p_part *g = realloc(out->p, cap * sizeof *g);
            if (!g) {
                free(part.name);
                return path_fail(out, why, strdup("out of memory"));
            }
            out->p = g;
        }
        out->p[out->n++] = part;
        if (!*p) return true;
        if (*p == '.') {
            p++;
            if (!*p || *p == '.' || *p == '[') return path_fail(out, why, strdup("expected a name after '.'"));
        } else if (*p != '[') {
            return path_fail(out, why, gw_printf("unexpected '%c'", *p));
        }
    }
}

char *s7p_path_format(const s7p_path *p, size_t nparts) {
    gw_sb sb = {0};
    for (size_t i = 0; i < nparts && i < p->n; i++) {
        const s7p_part *q = &p->p[i];
        if (!q->name) {
            gw_sb_addc(&sb, '[');
            for (int k = 0; k < q->nidx; k++) gw_sb_addf(&sb, k ? ",%d" : "%d", q->idx[k]);
            gw_sb_addc(&sb, ']');
            continue;
        }
        if (i) gw_sb_addc(&sb, '.');
        bool quote = !i || strpbrk(q->name, ".[]\" ");
        if (quote) gw_sb_addc(&sb, '"');
        for (const char *c = q->name; *c; c++) {
            if (*c == '"') gw_sb_addc(&sb, '"');
            gw_sb_addc(&sb, *c);
        }
        if (quote) gw_sb_addc(&sb, '"');
    }
    return gw_sb_take(&sb);
}

int64_t s7p_element_id(const s7p_member *m, const int32_t *idx, int nidx, const char **why) {
    if (!m->ndims) return *why = "not an array", -1;
    if (nidx != m->ndims) return *why = "wrong number of indices for the array", -1;
    if (!m->mdim) {
        int64_t e = (int64_t)idx[0] - m->lower[0];
        if (e < 0 || e >= (int64_t)m->count[0]) return *why = "index out of the array bounds", -1;
        return e;
    }
    /* Stored dimensions run the other way round: [0] is the last declared one and
     * varies fastest. A Bool array pads each row of that dimension to whole bytes. */
    int64_t lin = 0, stride = 1;
    for (int k = 0; k < m->ndims; k++) {
        int64_t x = (int64_t)idx[m->ndims - 1 - k] - m->lower[k];
        if (x < 0 || x >= (int64_t)m->count[k]) return *why = "index out of the array bounds", -1;
        lin += x * stride;
        stride *= m->count[k];
        if (stride > 0xFFFFFFFFll) return *why = "the array is too large", -1;
    }
    if (lin >= (int64_t)m->total) return *why = "index out of the array bounds", -1;
    bool bits = !m->has_rel && (m->sdt == S7P_SDT_BOOL || m->sdt == S7P_SDT_BBOOL);
    if (bits && m->count[0] % 8) {
        int64_t row = ((int64_t)m->count[0] + 7) / 8 * 8;
        int64_t x0 = lin % m->count[0];
        lin = x0 + row * (lin / m->count[0]);
        if (lin > 0xFFFFFFFFll) return *why = "the array is too large", -1;
    }
    return lin;
}

static const s7p_member *find_member(const s7p_type *t, const char *name) {
    for (size_t i = 0; i < t->n; i++)
        if (!strcmp(t->m[i].name, name)) return &t->m[i];
    /* TIA Portal names are not case-sensitive */
    for (size_t i = 0; i < t->n; i++)
        if (!strcasecmp(t->m[i].name, name)) return &t->m[i];
    return NULL;
}

bool s7p_resolve(const s7p_types *types, uint32_t db_rid, const s7p_type *db_type, const s7p_path *path, s7p_sym *out,
                 char **why) {
    *out = (s7p_sym){.kind = S7P_SYM_STRUCT, .area = db_rid, .type = db_type};
    enum { AT_STRUCT, AT_ARRAY, AT_LEAF } at = AT_STRUCT;
    const s7p_type *cur = db_type;
    const s7p_member *m = NULL;
    for (size_t i = 1; i < path->n; i++) {
        const s7p_part *q = &path->p[i];
        char *here = s7p_path_format(path, i);
        if (out->nlids + 2 > sizeof out->lids / sizeof out->lids[0]) {
            free(here);
            return *why = strdup("the symbol nests too deep"), false;
        }
        if (q->name) {
            if (at != AT_STRUCT) {
                *why = gw_printf("%s has no members", here);
                free(here);
                return false;
            }
            if (!cur) {
                *why = gw_printf("the PLC did not describe the type of %s", here);
                free(here);
                return false;
            }
            m = find_member(cur, q->name);
            if (!m) {
                *why = gw_printf("%s has no member \"%s\"", here, q->name);
                free(here);
                return false;
            }
            out->lids[out->nlids++] = m->lid;
            out->crc = m->crc;
            out->element = false;
            if (m->ndims) at = AT_ARRAY;
            else if (m->has_rel) at = AT_STRUCT, cur = s7p_type_find(types, m->relation);
            else at = AT_LEAF;
        } else {
            if (at != AT_ARRAY) {
                *why = gw_printf("%s is not an array", here);
                free(here);
                return false;
            }
            const char *w = NULL;
            int64_t id = s7p_element_id(m, q->idx, q->nidx, &w);
            if (id < 0) {
                *why = gw_printf("%s: %s", here, w);
                free(here);
                return false;
            }
            out->lids[out->nlids++] = (uint32_t)id;
            out->element = true;
            if (m->has_rel) {
                out->lids[out->nlids++] = 1; /* a struct element: its members follow */
                at = AT_STRUCT;
                cur = s7p_type_find(types, m->relation);
            } else {
                at = AT_LEAF;
            }
        }
        free(here);
    }
    out->m = m;
    out->type = at == AT_STRUCT ? cur : NULL;
    out->kind = at == AT_LEAF ? S7P_SYM_LEAF : at == AT_ARRAY ? S7P_SYM_ARRAY : S7P_SYM_STRUCT;
    return true;
}
