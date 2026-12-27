/* The "s7plus" connector kind: reads (batched GetMultiVariables) and writes. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_conn.h"
#include "gw_s7plus.h"
#include "gw_s7plus_conn.h"
#include "gw_kind_s7plus_int.h"

/* ------------------------------------------------------------------ reads */

typedef struct {
    size_t addr; /* index of the address */
    int member;  /* DTL member, or -1 */
    s7p_item item;
    uint32_t lids[66];
} witem;

bool s7pk_read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    s7pc *c = p;
    for (size_t i = 0; i < n; i++) {
        s7p_path path;
        char *why = NULL;
        if (!s7p_path_parse(addresses[i], &path, &why)) {
            gw_invalid_address(err, addresses[i], "%s", why);
            free(why);
            return false;
        }
        s7p_path_free(&path);
    }
    /* copies, not pointers into the cache: resolving a later address may reload the
     * catalog, which empties the cache */
    sym *syms = calloc(n ? n : 1, sizeof *syms);
    bool *have = calloc(n ? n : 1, sizeof *have);
    size_t *composite = calloc(n ? n : 1, sizeof *composite), ncomposite = 0;
    if (!syms || !have || !composite) {
        free(syms);
        free(have);
        free(composite);
        return gw_fail(err, "internal", 500, "out of memory");
    }
    if (gw_map_count(c->cache) + n > CACHE_MAX) s7pk_cache_clear(c);
    size_t nw = 0;
    for (size_t i = 0; i < n; i++) {
        char *why = NULL;
        bool gone = false;
        const sym *y = s7pk_resolve(c, addresses[i], &why, &gone, err);
        if (gone) {
            free(syms);
            free(have);
            free(composite);
            free(why);
            return false;
        }
        if (!y) {
            s7pk_bad(&out[i], why ? why : "unknown symbol");
            out[i].refused = true;
        } else if (y->kind == SYM_STRUCT || y->kind == SYM_ARRAY) {
            composite[ncomposite++] = i; /* read after the others, as JSON */
        } else {
            syms[i] = *y;
            syms[i].canon = NULL;
            have[i] = true;
            nw += y->kind == SYM_DTL ? 8 : 1;
        }
        free(why);
    }
    witem *w = calloc(nw ? nw : 1, sizeof *w);
    s7p_result *res = calloc(nw ? nw : 1, sizeof *res);
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        const sym *y = &syms[i];
        if (!have[i]) continue;
        for (int m = 0; m < (y->kind == SYM_DTL ? 8 : 1); m++, k++) {
            w[k].addr = i;
            w[k].member = y->kind == SYM_DTL ? m : -1;
            memcpy(w[k].lids, y->lids, y->nlids * sizeof *y->lids);
            size_t nl = y->nlids;
            if (y->kind == SYM_DTL) w[k].lids[nl++] = y->dtl[m];
            w[k].item = (s7p_item){.area = y->area, .lids = w[k].lids, .nlids = nl};
        }
    }
    /* batches: up to 50 items and 900 bytes of request */
    bool ok = true;
    for (size_t i = 0; i < nw && ok;) {
        size_t j = i, bytes = 60;
        s7p_item it[S7P_MAX_ITEMS];
        while (j < nw && j - i < S7P_MAX_ITEMS) {
            size_t sz = s7p_item_size(&w[j].item);
            if (j > i && bytes + sz > S7P_MAX_REQUEST) break;
            it[j - i] = w[j].item;
            bytes += sz;
            j++;
        }
        ok = s7pk_get_multi(c, it, &res[i], j - i, err) == 0;
        i = j;
    }
    char wb[160];
    for (size_t i = 0; i < nw && ok;) {
        size_t a = w[i].addr;
        const sym *y = &syms[a];
        size_t cnt = y->kind == SYM_DTL ? 8 : 1;
        const s7p_result *r = NULL;
        for (size_t m = 0; m < cnt && !r; m++)
            if (!res[i + m].ok) r = &res[i + m];
        const char *why = NULL;
        cJSON *j = NULL;
        if (r) {
            s7pk_item_why(r->error, wb, sizeof wb);
            why = wb;
        } else if (y->kind == SYM_DTL) {
            s7p_buf raw[8];
            for (int m = 0; m < 8; m++) raw[m] = res[i + (size_t)m].raw;
            j = s7p_dtl_decode(raw, &why);
        } else {
            j = s7p_decode_value(y->sdt, res[i].raw.p, res[i].raw.n, &why);
        }
        if (j) {
            gw_value_clear(&out[a]);
            gw_value_init(&out[a], j, GW_Q_GOOD);
        } else {
            s7pk_bad(&out[a], why ? why : "no value");
            out[a].refused = r != NULL;
        }
        i += cnt;
    }
    for (size_t i = 0; i < nw; i++) s7p_buf_free(&res[i].raw);
    free(res);
    free(w);
    free(syms);
    free(have);
    /* structs and arrays: their values, read in the same batched way */
    for (size_t i = 0; i < ncomposite && ok; i++) ok = s7pk_read_composite(c, addresses[composite[i]], &out[composite[i]], err);
    free(composite);
    return ok;
}

/* ----------------------------------------------------------------- writes */

bool s7pk_write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    (void)options;
    s7pc *c = p;
    char *why = NULL;
    bool gone = false;
    if (gw_map_count(c->cache) >= CACHE_MAX) s7pk_cache_clear(c);
    sym *y = s7pk_resolve(c, address, &why, &gone, err);
    if (gone) {
        free(why);
        return false;
    }
    if (!y) {
        gw_invalid_address(err, address, "%s", why ? why : "unknown symbol");
        free(why);
        return false;
    }
    if (y->kind == SYM_STRUCT || y->kind == SYM_ARRAY)
        return gw_invalid_address(err, address, "%s", y->kind == SYM_ARRAY ? "an array: write its elements one by one" : "a struct: write its members one by one");
    size_t n = y->kind == SYM_DTL ? 8 : 1;
    s7p_buf vals[8] = {{0}};
    s7p_item it[8];
    uint32_t lids[8][66];
    bool ok = y->kind == SYM_DTL ? s7p_dtl_encode(v->value, vals, err) : s7p_encode_value(y->sdt, y->slen, v->value, &vals[0], err);
    for (size_t m = 0; m < n && ok; m++) {
        memcpy(lids[m], y->lids, y->nlids * sizeof *y->lids);
        size_t nl = y->nlids;
        if (y->kind == SYM_DTL) lids[m][nl++] = y->dtl[m];
        it[m] = (s7p_item){.area = y->area, .lids = lids[m], .nlids = nl};
    }
    if (ok) {
        s7p_buf pl = {0}, r = {0};
        s7p_build_set_multi(&pl, it, vals, n, s7p_conn_version(c->c) == S7P_V1);
        uint16_t fn = 0;
        ok = s7pk_call(c, S7P_FN_SET_MULTI, &pl, &r, &fn, 0, err);
        s7p_buf_free(&pl);
        if (ok) {
            uint64_t errors[8], rv = 0;
            const char *w = NULL;
            char b[160];
            int rc = fn == S7P_FN_ERROR ? -1 : s7p_parse_set_multi(r.p, r.n, errors, n, &rv, &w);
            if (rc == -2) {
                gw_fail(err, GW_E_IO, 0, "malformed reply to a write: %s", w);
                ok = s7pk_lost(c, err);
            } else if (rc == -1) {
                ok = gw_fail(err, GW_E_IO, 0, "the PLC refused the write: %s",
                             fn == S7P_FN_ERROR ? "error reply" : s7p_rv_text(s7p_return_value(rv), b, sizeof b));
            } else {
                for (size_t m = 0; m < n && ok; m++)
                    if (errors[m]) {
                        s7pk_item_why(errors[m], b, sizeof b);
                        ok = gw_fail(err, GW_E_IO, 0, "%s", b);
                    }
            }
        }
        s7p_buf_free(&r);
    }
    for (size_t m = 0; m < 8; m++) s7p_buf_free(&vals[m]);
    return ok;
}
