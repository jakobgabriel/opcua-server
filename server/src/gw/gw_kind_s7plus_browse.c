/* The "s7plus" connector kind: structs and arrays read as JSON, browse (paged, from the
 * catalog in memory) and describe. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_conn.h"
#include "gw_s7plus.h"
#include "gw_s7plus_conn.h"
#include "gw_kind_s7plus_int.h"

/* ------------------------------------------------------- browse, describe */

static char *child_address(const char *parent, const char *name) {
    s7p_path p = {.p = &(s7p_part){.name = (char *)name}, .n = 1};
    char *q = s7p_path_format(&p, 1); /* quoted as a first part always is */
    bool plain = !strpbrk(name, ".[]\" ") && *name;
    char *out = plain ? gw_printf("%s.%s", parent, name) : gw_printf("%s.%s", parent, q);
    free(q);
    return out;
}

/* ------------------------------------------------- structs and arrays as JSON */

/* The parts of a struct or array: a JSON skeleton whose leaves are the numbers of
 * their addresses in `leaves`, built from the catalog in memory. */
typedef struct {
    gw_strv leaves;
    char *why;
} expansion;

static bool sym_of(s7pc *c, const char *address, s7p_sym *s, char **why) {
    s7p_path path;
    if (!s7p_path_parse(address, &path, why)) return false;
    int i = s7pk_find_db(c, path.p[0].name);
    const s7p_type *t = i >= 0 && c->ti[i] ? s7p_type_find(&c->types, c->ti[i]) : NULL;
    bool ok = t && s7p_resolve(&c->types, c->dbs[i].rid, t, &path, s, why);
    if (!t && !*why) *why = gw_printf("the PLC has no data block \"%s\"", path.p[0].name);
    s7p_path_free(&path);
    return ok;
}

static cJSON *expand(s7pc *c, const char *address, int depth, expansion *x);

static cJSON *leaf(const char *address, expansion *x) {
    if (x->leaves.n >= COMPOSITE_MAX) {
        if (!x->why) x->why = gw_printf("more than %d values: read parts of it", COMPOSITE_MAX);
        return NULL;
    }
    gw_strv_push(&x->leaves, address);
    return cJSON_CreateNumber((double)(x->leaves.n - 1));
}

/* Dimension k (declared order: k = ndims-1 first) of an array, as nested JSON arrays. */
static cJSON *expand_dims(s7pc *c, const char *base, const s7p_member *m, int k, int32_t *idx, int depth, expansion *x) {
    cJSON *arr = cJSON_CreateArray();
    for (uint32_t e = 0; e < m->count[k] && !x->why; e++) {
        idx[k] = m->lower[k] + (int32_t)e;
        cJSON *v;
        if (k > 0) {
            v = expand_dims(c, base, m, k - 1, idx, depth, x);
        } else {
            char label[96];
            size_t at = 0;
            label[at++] = '[';
            for (int d = m->ndims - 1; d >= 0; d--)
                at += (size_t)snprintf(label + at, sizeof label - at, d == m->ndims - 1 ? "%d" : ",%d", idx[d]);
            snprintf(label + at, sizeof label - at, "]");
            char *addr = gw_printf("%s%s", base, label);
            v = expand(c, addr, depth + 1, x);
            free(addr);
        }
        if (!v) break;
        cJSON_AddItemToArray(arr, v);
    }
    if (x->why) {
        cJSON_Delete(arr);
        return NULL;
    }
    return arr;
}

static cJSON *expand(s7pc *c, const char *address, int depth, expansion *x) {
    if (depth > 16) {
        if (!x->why) x->why = strdup("types nested too deep");
        return NULL;
    }
    s7p_sym s;
    char *why = NULL;
    if (!sym_of(c, address, &s, &why)) {
        if (!x->why) x->why = why ? why : strdup("unknown symbol");
        else free(why);
        return NULL;
    }
    if (s.kind == S7P_SYM_ARRAY && s.m && s.m->ndims > 0 && s.m->ndims <= 6) {
        int32_t idx[6] = {0};
        return expand_dims(c, address, s.m, s.m->ndims - 1, idx, depth, x);
    }
    bool dtl = s.kind == S7P_SYM_STRUCT && s.m && s.m->sdt == S7P_SDT_DTL; /* one datetime */
    if (s.kind == S7P_SYM_STRUCT && s.type && !dtl) {
        cJSON *o = cJSON_CreateObject();
        for (size_t k = 0; k < s.type->n && !x->why; k++) {
            char *addr = child_address(address, s.type->m[k].name);
            cJSON *v = expand(c, addr, depth + 1, x);
            free(addr);
            if (v) cJSON_AddItemToObject(o, s.type->m[k].name, v);
        }
        if (x->why) {
            cJSON_Delete(o);
            return NULL;
        }
        return o;
    }
    return leaf(address, x);
}

/* Replace the leaf numbers of a skeleton with the values read. */
static const char *fill(cJSON *node, gw_value *vals, const char *const *addrs) {
    cJSON *it = node->child;
    for (; it; it = it->next) {
        if (cJSON_IsNumber(it)) {
            size_t i = (size_t)it->valuedouble;
            if (vals[i].quality != GW_Q_GOOD || !vals[i].value) return addrs[i];
            cJSON *v = vals[i].value;
            vals[i].value = NULL;
            if (it->string) v->string = strdup(it->string); /* the member's name; freed with v */
            cJSON_ReplaceItemViaPointer(node, it, v);
            it = v;
        } else {
            const char *b = fill(it, vals, addrs);
            if (b) return b;
        }
    }
    return NULL;
}

/* A struct or array as one JSON value: all its members/elements in batched requests.
 * Bad as a whole when one part is (the part and its reason in the detail). */
bool s7pk_read_composite(s7pc *c, const char *address, gw_value *out, gw_err *err) {
    expansion x = {0};
    cJSON *skel = expand(c, address, 0, &x);
    if (!skel) {
        s7pk_bad(out, x.why ? x.why : "cannot read it");
        out->refused = true;
        free(x.why);
        gw_strv_free(&x.leaves);
        return true;
    }
    gw_value *vals = calloc(x.leaves.n ? x.leaves.n : 1, sizeof *vals);
    if (!vals) {
        cJSON_Delete(skel);
        gw_strv_free(&x.leaves);
        return gw_fail(err, "internal", 500, "out of memory");
    }
    bool ok = s7pk_read_values(c, (const char *const *)x.leaves.v, x.leaves.n, vals, err);
    if (ok) {
        const char *badleaf = fill(skel, vals, (const char *const *)x.leaves.v);
        if (badleaf) {
            size_t i = 0;
            while (strcmp(x.leaves.v[i], badleaf)) i++;
            char *why = gw_printf("%s: %s", badleaf, vals[i].status_detail ? vals[i].status_detail : "bad");
            s7pk_bad(out, why);
            out->refused = vals[i].refused;
            free(why);
        } else {
            gw_value_clear(out);
            gw_value_init(out, skel, GW_Q_GOOD);
            skel = NULL;
        }
    }
    for (size_t i = 0; i < x.leaves.n; i++) gw_value_clear(&vals[i]);
    free(vals);
    cJSON_Delete(skel);
    gw_strv_free(&x.leaves);
    return ok;
}

/* One page of a browse: an item is built only when it matches and falls in the page, so
 * a data block with 50,000 members costs little more than a small one. */
typedef struct {
    const char *filter;
    size_t offset, limit, seen, kept;
} pager;

static bool want(pager *pg, const char *name, const char *display) {
    if (pg->filter && *pg->filter && !(name && strcasestr(name, pg->filter)) &&
        !(display && strcasestr(display, pg->filter)))
        return false;
    bool in = pg->seen >= pg->offset && pg->kept < pg->limit;
    pg->seen++;
    if (in) pg->kept++;
    return in;
}

static void add_member(cJSON *items, const char *parent, const s7p_member *m, pager *pg) {
    if (!want(pg, m->name, NULL)) return;
    char *addr = child_address(parent, m->name);
    bool dtl = m->sdt == S7P_SDT_DTL && !m->ndims;
    bool children = (m->ndims || m->has_rel) && !dtl;
    const char *cls = m->ndims ? "Array" : children ? "Struct" : "Variable";
    cJSON *it = gw_browse_item(addr, m->name, NULL, cls, children ? NULL : s7p_sdt_datatype(m->sdt), children);
    const char *tn = m->ndims ? "Array" : s7p_sdt_name(m->sdt);
    if (tn) cJSON_AddStringToObject(it, "type", tn);
    cJSON_AddItemToArray(items, it);
    free(addr);
}

/* The elements of an array (at most BROWSE_MAX), labelled as TIA Portal does. */
static void add_elements(cJSON *items, const char *parent, const s7p_member *m, pager *pg) {
    uint32_t idx[6] = {0};
    uint64_t total = 1;
    for (int k = 0; k < m->ndims; k++) total *= m->count[k];
    if (total > m->total) total = m->total;
    bool dtl = m->sdt == S7P_SDT_DTL;
    for (uint64_t e = 0; e < total && e < BROWSE_MAX; e++) {
        char label[96];
        size_t at = 0;
        label[at++] = '[';
        for (int k = m->ndims - 1; k >= 0; k--)
            at += (size_t)snprintf(label + at, sizeof label - at, k == m->ndims - 1 ? "%lld" : ",%lld",
                                   (long long)m->lower[k] + idx[k]);
        snprintf(label + at, sizeof label - at, "]");
        for (int k = 0; k < m->ndims; k++) { /* odometer, [0] fastest */
            if (++idx[k] < m->count[k]) break;
            idx[k] = 0;
        }
        if (!want(pg, label, NULL)) continue;
        char *addr = gw_printf("%s%s", parent, label);
        bool children = m->has_rel && !dtl;
        cJSON *it = gw_browse_item(addr, label, NULL, children ? "Struct" : "Variable",
                                   children ? NULL : s7p_sdt_datatype(m->sdt), children);
        const char *tn = children ? "Struct" : s7p_sdt_name(m->sdt);
        if (tn) cJSON_AddStringToObject(it, "type", tn);
        cJSON_AddItemToArray(items, it);
        free(addr);
    }
}

/* Root: the data blocks with symbols. A struct (or block) lists its members, an
 * array its elements. All from the catalog in memory: no request to the PLC. */
cJSON *s7pk_browse_page(void *p, const char *node, const char *filter, size_t offset, size_t limit, size_t *total,
                        gw_err *err) {
    s7pc *c = p;
    pager pg = {.filter = filter, .offset = offset, .limit = limit};
    cJSON *items = cJSON_CreateArray();
    if (!node || !*node) {
        for (size_t i = 0; i < c->ndbs; i++) {
            if (!c->ti[i] || !s7p_type_find(&c->types, c->ti[i])) continue;
            char dn[160];
            snprintf(dn, sizeof dn, "%s (DB%u)", c->dbs[i].name, c->dbs[i].rid & 0xFFFF);
            if (!want(&pg, c->dbs[i].name, dn)) continue;
            s7p_path q = {.p = &(s7p_part){.name = c->dbs[i].name}, .n = 1};
            char *addr = s7p_path_format(&q, 1);
            cJSON *it = gw_browse_item(addr, c->dbs[i].name, dn, "DataBlock", NULL, true);
            cJSON_AddNumberToObject(it, "db_number", c->dbs[i].rid & 0xFFFF);
            cJSON_AddItemToArray(items, it);
            free(addr);
        }
        *total = pg.seen;
        return items;
    }
    s7p_path path;
    char *why = NULL;
    if (!s7p_path_parse(node, &path, &why)) {
        cJSON_Delete(items);
        gw_invalid_address(err, node, "%s", why);
        free(why);
        return NULL;
    }
    int i = s7pk_find_db(c, path.p[0].name);
    const s7p_type *t = i >= 0 && c->ti[i] ? s7p_type_find(&c->types, c->ti[i]) : NULL;
    s7p_sym s;
    if (!t || !s7p_resolve(&c->types, c->dbs[i].rid, t, &path, &s, &why)) {
        gw_invalid_address(err, node, "%s", why ? why : "the PLC has no such data block");
        free(why);
        s7p_path_free(&path);
        cJSON_Delete(items);
        return NULL;
    }
    char *base = s7p_path_format(&path, path.n);
    if (s.kind == S7P_SYM_STRUCT && s.type && !(s.m && s.m->sdt == S7P_SDT_DTL && !s.element))
        for (size_t k = 0; k < s.type->n; k++) add_member(items, base, &s.type->m[k], &pg);
    else if (s.kind == S7P_SYM_ARRAY && s.m)
        add_elements(items, base, s.m, &pg);
    free(base);
    s7p_path_free(&path);
    *total = pg.seen;
    return items;
}

cJSON *s7pk_browse(void *p, const char *node, gw_err *err) {
    size_t total = 0;
    return s7pk_browse_page(p, node, NULL, 0, SIZE_MAX, &total, err);
}

cJSON *s7pk_describe(void *p, const char *address, gw_err *err) {
    s7pc *c = p;
    char *why = NULL;
    bool gone = false;
    if (gw_map_count(c->cache) >= CACHE_MAX) s7pk_cache_clear(c);
    sym *y = s7pk_resolve(c, address, &why, &gone, err);
    if (gone) {
        free(why);
        return NULL;
    }
    if (!y) {
        gw_invalid_address(err, address, "%s", why ? why : "unknown symbol");
        free(why);
        return NULL;
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "address", address);
    cJSON_AddStringToObject(o, "symbol", y->canon);
    cJSON_AddNumberToObject(o, "db_number", y->area & 0xFFFF);
    const char *tn = y->kind == SYM_ARRAY ? "Array" : y->kind == SYM_STRUCT ? "Struct" : s7p_sdt_name(y->sdt);
    cJSON_AddStringToObject(o, "type", tn ? tn : "unknown");
    const char *dt = y->kind == SYM_LEAF || y->kind == SYM_DTL ? s7p_sdt_datatype(y->sdt) : NULL;
    if (dt) cJSON_AddStringToObject(o, "datatype", dt);
    if (y->slen && (y->sdt == S7P_SDT_STRING || y->sdt == S7P_SDT_WSTRING)) cJSON_AddNumberToObject(o, "string_length", y->slen);
    gw_sb sb = {0};
    gw_sb_addf(&sb, "%X", y->area);
    for (size_t k = 0; k < y->nlids; k++) gw_sb_addf(&sb, ".%X", y->lids[k]);
    char *acc = gw_sb_take(&sb);
    cJSON_AddStringToObject(o, "access", acc);
    free(acc);
    cJSON_AddBoolToObject(o, "readable", dt != NULL);
    cJSON_AddBoolToObject(o, "writable", dt != NULL);
    cJSON *plc = cJSON_AddObjectToObject(o, "plc");
    const char *dev = s7p_conn_device(c->c);
    if (*dev) cJSON_AddStringToObject(plc, "device", dev);
    cJSON_AddNumberToObject(plc, "protocol_version", s7p_conn_version(c->c));
    cJSON_AddBoolToObject(plc, "tls", s7p_conn_tls(c->c));
    return o;
}
