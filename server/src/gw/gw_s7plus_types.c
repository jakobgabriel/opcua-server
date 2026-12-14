/* S7CommPlus codec: the program (data blocks and their type info) and the layouts of types. */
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

/* ============================================================= the program */

static char *latin1_utf8(const uint8_t *s, size_t n) {
    gw_sb sb = {0};
    for (size_t i = 0; i < n; i++) {
        if (s[i] < 0x80) gw_sb_addc(&sb, (char)s[i]);
        else {
            gw_sb_addc(&sb, (char)(0xC0 | s[i] >> 6));
            gw_sb_addc(&sb, (char)(0x80 | (s[i] & 0x3F)));
        }
    }
    return gw_sb_take(&sb);
}

/* A name as the PLC sends it in a WString: UTF-16 when it holds a 0 byte, else one byte per character. */
static char *wname(const uint8_t *s, size_t n) {
    while (n >= 2 && memchr(s, 0, n) && !s[n - 1] && !s[n - 2]) n -= 2;
    if (!memchr(s, 0, n)) return latin1_utf8(s, n);
    size_t units = n / 2;
    if (units > S7_MAX_WSTRING) units = S7_MAX_WSTRING;
    uint8_t *b = malloc(4 + 2 * units);
    if (!b) return NULL;
    b[0] = b[2] = (uint8_t)(units >> 8);
    b[1] = b[3] = (uint8_t)units;
    memcpy(b + 4, s, 2 * units);
    s7_addr a = {.area = S7_DB, .db = 1, .type = S7_WSTRING, .len = (int)units};
    cJSON *j = s7_decode(&a, b);
    free(b);
    char *out = j && cJSON_IsString(j) ? strdup(j->valuestring) : NULL;
    cJSON_Delete(j);
    return out;
}

bool s7p_parse_program(const uint8_t *p, size_t n, s7p_db **dbs, size_t *ndbs, const char **why) {
    *dbs = NULL;
    *ndbs = 0;
    s7p_rd r = s7p_rd_init(p, n);
    uint64_t rv = s7p_get_vlq64(&r);
    if (r.err) return *why = "the reply is cut short", false;
    if (rv) return *why = "the PLC refused to list its program", false;
    struct {
        uint32_t rid, cls;
        char *name;
    } stack[S7P_MAX_DEPTH];
    int depth = 0;
    size_t cap = 0;
    bool ok = true;
    while (s7p_left(&r) && ok) {
        uint8_t tag = s7p_get_u8(&r);
        if (tag == 0xA1) {
            uint32_t rid = s7p_get_u32(&r), cls = s7p_get_vlq32(&r);
            s7p_get_vlq32(&r);
            s7p_get_vlq32(&r);
            if (r.err) break;
            if (depth == S7P_MAX_DEPTH) {
                *why = "the object tree nests too deep";
                ok = false;
                break;
            }
            stack[depth].rid = rid, stack[depth].cls = cls, stack[depth].name = NULL;
            depth++;
        } else if (tag == 0xA2) {
            if (!depth) continue;
            depth--;
            uint32_t rid = stack[depth].rid;
            if (stack[depth].cls == S7P_DB_CLASS && rid >> 16 == S7P_DB_AREA >> 16 && (rid & 0xFFFF)) {
                if (*ndbs == cap) {
                    if (cap >= 65536) {
                        free(stack[depth].name);
                        continue;
                    }
                    cap = cap ? cap * 2 : 16;
                    s7p_db *d = realloc(*dbs, cap * sizeof *d);
                    if (!d) {
                        free(stack[depth].name);
                        *why = "out of memory";
                        ok = false;
                        break;
                    }
                    *dbs = d;
                }
                char *name = stack[depth].name ? stack[depth].name : gw_printf("DB%u", rid & 0xFFFF);
                (*dbs)[(*ndbs)++] = (s7p_db){.rid = rid, .name = name};
            } else {
                free(stack[depth].name);
            }
        } else if (tag == 0xA3) {
            uint32_t id = s7p_get_vlq32(&r);
            s7p_buf v = {0};
            uint8_t dt = 0;
            /* the walk stops at the first value it cannot decode: the list is what came before */
            if (!s7p_pvalue_raw(&r, &v, 1u << 16, NULL, &dt)) {
                s7p_buf_free(&v);
                break;
            }
            if (id == 233 && depth && dt == S7P_DT_WSTRING && !stack[depth - 1].name) {
                stack[depth - 1].name = wname(v.p ? v.p : (const uint8_t *)"", v.n);
                if (stack[depth - 1].name && !*stack[depth - 1].name) gw_free_ptr(&stack[depth - 1].name);
            }
            s7p_buf_free(&v);
        }
    }
    while (depth > 0) free(stack[--depth].name);
    if (!ok) {
        s7p_dbs_free(*dbs, *ndbs);
        *dbs = NULL;
        *ndbs = 0;
    }
    return ok;
}

void s7p_dbs_free(s7p_db *dbs, size_t n) {
    for (size_t i = 0; i < n; i++) free(dbs[i].name);
    free(dbs);
}

/* ============================================================= type info */

typedef struct {
    s7p_types *types;
    bool found; /* the container was seen: only its children are types */
} tctx;

/* Offset info: the layout selected by bits 12..15 of the attribute flags (little endian). */
static bool offset_info(s7p_rd *r, int type, s7p_member *m) {
    static const uint8_t SIZE[16] = {104, 4, 12, 20, 68, 32, 48, 96, 4, 12, 20, 68, 32, 48, 96, 40};
    const uint8_t *d = s7p_get_bytes(r, SIZE[type]);
    if (!d) return false;
    switch (type) {
    case 1:
    case 8:
        m->offset = s7pi_le16(type == 8 ? d : d + 2); /* the legacy form has the two swapped */
        return true;
    case 2:
    case 9:
        m->slen = type == 2 ? s7pi_le16(d + 2) : s7pi_le16(d); /* in a struct the u16 fields come swapped */
        m->offset = s7pi_le32(d + 4);
        return true;
    case 3:
    case 10:
    case 4:
    case 11:
    case 6:
    case 13:
    case 7:
    case 14:
        m->slen = s7pi_le16(d);
        m->offset = s7pi_le32(d + 4);
        m->lower[0] = (int32_t)s7pi_le32(d + 12);
        m->count[0] = s7pi_le32(d + 16);
        m->total = m->count[0];
        m->ndims = 1;
        if (type == 4 || type == 11 || type == 7 || type == 14) {
            m->mdim = true;
            m->ndims = 0;
            for (int i = 0; i < 6; i++) {
                m->lower[i] = (int32_t)s7pi_le32(d + 20 + 4 * i);
                m->count[i] = s7pi_le32(d + 44 + 4 * i);
                if (m->count[i]) m->ndims = i + 1;
            }
            if (!m->ndims) m->ndims = 1, m->count[0] = 0; /* an empty array */
        }
        if (type == 6 || type == 13) m->has_rel = true, m->relation = s7pi_le32(d + 28);
        if (type == 7 || type == 14) m->has_rel = true, m->relation = s7pi_le32(d + 76);
        return true;
    case 5:
    case 12:
    case 15:
        m->offset = s7pi_le32(d + 4);
        m->has_rel = true;
        m->relation = s7pi_le32(d + 12);
        return true;
    case 0: /* an FB array: taken as a struct, as the reference does */
        m->offset = s7pi_le32(d + 4);
        m->has_rel = true;
        m->relation = s7pi_le32(d + 12);
        return true;
    }
    return false;
}

static bool vartypes(s7p_rd *r, s7p_member **ms, size_t *n, size_t *cap) {
    bool first = true;
    for (;;) {
        uint16_t blen = s7p_get_u16(r);
        if (r->err) return false;
        if (!blen) return true;
        if (blen > s7p_left(r)) return false;
        size_t end = r->off + blen;
        if (first) {
            s7p_get_bytes(r, 4); /* FirstId */
            first = false;
        }
        do {
            const uint8_t *h = s7p_get_bytes(r, 12);
            if (!h) return false;
            s7p_member m = {.lid = s7pi_le32(h), .crc = s7pi_le32(h + 4), .sdt = h[8]};
            uint16_t af = (uint16_t)(h[9] << 8 | h[10]);
            m.bit = (uint8_t)(m.sdt == S7P_SDT_BBOOL ? h[11] & 7 : af & 7);
            if (!offset_info(r, af >> 12 & 0xF, &m)) return false;
            if (ms) {
                if (*n == *cap) {
                    size_t nc = *cap ? *cap * 2 : 16;
                    s7p_member *g = realloc(*ms, nc * sizeof *g);
                    if (!g) return false;
                    *ms = g;
                    *cap = nc;
                }
                (*ms)[(*n)++] = m;
            }
        } while (r->off < end);
    }
}

/* Copy of a name with invalid UTF-8 replaced, so it can go into JSON. */
static char *clean_utf8(const uint8_t *s, size_t n) {
    char *o = malloc(n + 1);
    if (!o) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < n;) {
        uint8_t c = s[i];
        int len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 && c >= 0xC2 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 && c <= 0xF4 ? 4 : 0;
        bool ok = len && i + (size_t)len <= n && c;
        for (int j = 1; ok && j < len; j++) ok = (s[i + (size_t)j] & 0xC0) == 0x80;
        if (ok) {
            memcpy(o + k, s + i, (size_t)len);
            k += (size_t)len;
            i += (size_t)len;
        } else {
            o[k++] = '?';
            i++;
        }
    }
    o[k] = 0;
    return o;
}

static bool varnames(s7p_rd *r, char ***names, size_t *n, size_t *cap) {
    for (;;) {
        uint16_t blen = s7p_get_u16(r);
        if (r->err) return false;
        if (!blen) return true;
        if (blen > s7p_left(r)) return false;
        size_t end = r->off + blen;
        while (r->off < end) {
            uint8_t len = s7p_get_u8(r);
            const uint8_t *s = s7p_get_bytes(r, len);
            s7p_get_u8(r);
            if (r->err) return false;
            if (names) {
                if (*n == *cap) {
                    size_t nc = *cap ? *cap * 2 : 16;
                    char **g = realloc(*names, nc * sizeof *g);
                    if (!g) return false;
                    *names = g;
                    *cap = nc;
                }
                if (!((*names)[*n] = clean_utf8(s, len))) return false;
                (*n)++;
            }
        }
    }
}

static void type_free(s7p_type *t) {
    for (size_t i = 0; i < t->n; i++) free(t->m[i].name);
    free(t->m);
    *t = (s7p_type){0};
}

static bool add_type(s7p_types *ts, s7p_type *t) {
    if (ts->n % 64 == 0) {
        s7p_type *g = realloc(ts->t, (ts->n + 64) * sizeof *g);
        if (!g) return false;
        ts->t = g;
    }
    ts->t[ts->n++] = *t;
    return true;
}

static bool parse_obj(s7p_rd *r, int depth, tctx *c, s7p_type *fill) {
    if (depth > S7P_MAX_DEPTH) return false;
    s7p_get_u8(r); /* 0xA1 */
    uint32_t rid = s7p_get_u32(r), cls = s7p_get_vlq32(r);
    s7p_get_vlq32(r);
    s7p_get_vlq32(r);
    if (r->err) return false;
    bool container = cls == 534 && !c->found;
    if (container) c->found = true;
    s7p_member *ms = NULL;
    char **names = NULL;
    size_t nm = 0, cm = 0, nn = 0, cn = 0;
    bool ok = true;
    if (fill) fill->rid = rid;
    while (ok && s7p_left(r)) {
        uint8_t tag = r->p[r->off];
        if (tag == 0xA1) {
            if (container) {
                s7p_type t = {0};
                ok = parse_obj(r, depth + 1, c, &t) && add_type(c->types, &t);
                if (!ok) type_free(&t);
            } else {
                ok = parse_obj(r, depth + 1, c, NULL);
            }
            continue;
        }
        r->off++;
        if (tag == 0xA2) break;
        if (tag == 0xA3) {
            uint32_t id = s7p_get_vlq32(r);
            s7p_buf v = {0};
            ok = s7p_pvalue_raw(r, &v, 1u << 16, NULL, NULL);
            if (ok && fill && id == 1502) { /* TComSize: big endian */
                uint32_t u = 0;
                for (size_t i = 0; i < v.n && i < 4; i++) u = u << 8 | v.p[i];
                fill->tcom_size = u;
            }
            s7p_buf_free(&v);
        } else if (tag == 0xAB) {
            ok = vartypes(r, fill ? &ms : NULL, &nm, &cm);
        } else if (tag == 0xAC) {
            ok = varnames(r, fill ? &names : NULL, &nn, &cn);
        }
        /* any other byte: skipped, as the reference does */
    }
    if (fill && ok) {
        for (size_t i = 0; i < nm; i++) {
            ms[i].name = i < nn ? names[i] : strdup("");
            if (!ms[i].name) ok = false;
        }
        for (size_t i = nm; i < nn; i++) free(names[i]);
        fill->m = ms;
        fill->n = nm;
        if (!ok) type_free(fill);
    } else {
        for (size_t i = 0; i < nn; i++) free(names[i]);
        free(ms);
    }
    free(names);
    return ok && !r->err;
}

static int cmp_type(const void *a, const void *b) {
    uint32_t x = ((const s7p_type *)a)->rid, y = ((const s7p_type *)b)->rid;
    return x < y ? -1 : x > y;
}

bool s7p_parse_types(const uint8_t *p, size_t n, s7p_types *out, const char **why) {
    *out = (s7p_types){0};
    s7p_rd r = s7p_rd_init(p, n);
    uint32_t rv = s7p_get_vlq32(&r);
    if (r.err) return *why = "the reply is cut short", false;
    if (rv) return *why = "the PLC refused to list the types", false;
    while (s7p_left(&r) && r.p[r.off] != 0xA1) r.off++;
    tctx c = {.types = out};
    while (s7p_left(&r) && r.p[r.off] == 0xA1)
        if (!parse_obj(&r, 0, &c, NULL)) {
            s7p_types_free(out);
            return *why = "malformed type information", false;
        }
    if (out->n) qsort(out->t, out->n, sizeof *out->t, cmp_type);
    return true;
}

void s7p_types_free(s7p_types *t) {
    for (size_t i = 0; i < t->n; i++) type_free(&t->t[i]);
    free(t->t);
    *t = (s7p_types){0};
}

const s7p_type *s7p_type_find(const s7p_types *t, uint32_t rid) {
    s7p_type key = {.rid = rid};
    return t->n ? bsearch(&key, t->t, t->n, sizeof *t->t, cmp_type) : NULL;
}
