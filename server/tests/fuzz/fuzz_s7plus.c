/* S7CommPlus replies as a PLC (or anything answering on port 102) may send them, symbol
 * names from configuration and the API, and values encoded for writes. The first byte
 * picks what the rest of the input is:
 *   0 a received byte stream (frames, fragments, SystemEvents)
 *   1 a PValue
 *   2 a GetMulti / SetMulti reply (the next byte: the number of items asked for)
 *   3 a CreateObject reply (session, ServerSessionVersion, device string)
 *   4 a program explore reply (the data blocks)
 *   5 "<symbol>\0<type-info explore reply>": the types, then the symbol resolved in each
 *   6 a GetVarSubStreamed reply (protection level, challenge)
 *   7 "<softdatatype><declared length><n>", n bytes of a raw value, then a JSON value:
 *     the raw value decoded, the JSON one encoded, and what encodes must decode again */
#include "fuzz_common.h"
#include "gw_err.h"
#include "gw_s7plus.h"

static void stream(const uint8_t *p, size_t n) {
    s7p_buf out = {0};
    for (int i = 0; i < 64 && n; i++) {
        size_t used = 0;
        int ver = 0;
        const char *why = NULL;
        s7p_unframe_rc rc = s7p_unframe(p, n, &used, &ver, &out, &why);
        if (rc == S7P_BAD && !why) abort();
        if (rc != S7P_PDU && rc != S7P_EVENT) break;
        if (used == 0 || used > n) abort();
        if (rc == S7P_EVENT) {
            int64_t rv;
            (void)s7p_system_event(out.p, out.n, &rv);
        } else {
            s7p_resp h;
            (void)s7p_resp_header(out.p, out.n, &h);
        }
        p += used;
        n -= used;
    }
    s7p_buf_free(&out);
}

static void multi(const uint8_t *p, size_t n) {
    if (!n) return;
    size_t nitems = (size_t)(p[0] % S7P_MAX_ITEMS) + 1;
    s7p_result res[S7P_MAX_ITEMS] = {{0}};
    uint64_t rv, errs[S7P_MAX_ITEMS];
    const char *why = NULL;
    int rc = s7p_parse_get_multi(p + 1, n - 1, res, nitems, &rv, &why);
    if (rc == -2 && !why) abort();
    if (rc == 0)
        for (size_t i = 0; i < nitems; i++)
            if (res[i].ok == !!res[i].error) abort(); /* every item: a value or an error */
    for (size_t i = 0; i < nitems; i++) s7p_buf_free(&res[i].raw);
    why = NULL;
    rc = s7p_parse_set_multi(p + 1, n - 1, errs, nitems, &rv, &why);
    if (rc == -2 && !why) abort();
}

static void created(const uint8_t *p, size_t n) {
    s7p_created c = {0};
    const char *why = NULL;
    if (s7p_parse_create_object(p, n, &c, &why)) {
        char paom[256];
        if (c.ssv && s7p_paom(c.ssv, c.nssv, paom, sizeof paom)) {
            if (strlen(paom) >= sizeof paom) abort();
            (void)s7p_legit_mode_of(paom);
        }
    } else if (!why) {
        abort();
    }
    s7p_created_free(&c);
}

static void program(const uint8_t *p, size_t n) {
    s7p_db *dbs = NULL;
    size_t ndbs = 0;
    const char *why = NULL;
    if (!s7p_parse_program(p, n, &dbs, &ndbs, &why)) {
        if (!why) abort();
        return;
    }
    for (size_t i = 0; i < ndbs; i++)
        if (!dbs[i].name || (dbs[i].rid >> 16) != 0x8A0E) abort();
    s7p_dbs_free(dbs, ndbs);
}

static void types(const uint8_t *data, size_t size) {
    char *sym, *rest;
    fz_split(data, size, &sym, &rest);
    const uint8_t *z = memchr(data, 0, size);
    const uint8_t *tp = z ? z + 1 : data + size;
    size_t tn = z ? size - (size_t)(tp - data) : 0;
    s7p_types t = {0};
    const char *why = NULL;
    s7p_path path;
    char *pwhy = NULL;
    bool have_path = s7p_path_parse(sym, &path, &pwhy);
    if (!have_path && !pwhy) abort();
    free(pwhy);
    if (s7p_parse_types(tp, tn, &t, &why)) {
        for (size_t i = 0; i < t.n; i++) {
            if (s7p_type_find(&t, t.t[i].rid) == NULL) abort();
            for (size_t k = 0; k < t.t[i].n; k++) {
                const s7p_member *m = &t.t[i].m[k];
                if (!m->name || m->ndims < 0 || m->ndims > 6) abort();
                (void)s7p_sdt_name(m->sdt);
            }
            if (have_path && i < 8) {
                s7p_sym s;
                char *rwhy = NULL;
                if (s7p_resolve(&t, S7P_DB_AREA | 1, &t.t[i], &path, &s, &rwhy)) {
                    if (s.nlids > sizeof s.lids / sizeof s.lids[0]) abort();
                } else if (!rwhy) {
                    abort();
                }
                free(rwhy);
            }
        }
        s7p_types_free(&t);
    } else if (!why) {
        abort();
    }
    if (have_path) {
        char *f = s7p_path_format(&path, path.n);
        s7p_path again;
        char *w2 = NULL;
        if (!s7p_path_parse(f, &again, &w2)) abort(); /* the canonical form parses */
        char *f2 = s7p_path_format(&again, again.n);
        if (strcmp(f, f2)) abort();                  /* ... to itself */
        free(f2);
        s7p_path_free(&again);
        free(f);
        s7p_path_free(&path);
    }
    free(sym);
    free(rest);
}

static void gvs(const uint8_t *p, size_t n) {
    uint32_t level;
    (void)s7p_parse_protection_level(p, n, &level);
    s7p_buf b = {0};
    (void)s7p_parse_gvs_bytes(p, n, &b);
    s7p_buf_free(&b);
}

static void value(const uint8_t *data, size_t size) {
    if (size < 3) return;
    int sdt = data[0] % 70, slen = data[1];
    size_t nraw = data[2] < size - 3 ? data[2] : size - 3;
    const uint8_t *raw = data + 3;
    const char *why = NULL;
    cJSON *v = s7p_decode_value(sdt, raw, nraw, &why);
    if (!v && !why) abort();
    cJSON_Delete(v);
    char *json = fz_str(raw + nraw, size - 3 - nraw);
    cJSON *j = cJSON_Parse(json);
    if (j) {
        s7p_buf pv = {0}, back = {0};
        gw_err err = {0};
        if (s7p_encode_value(sdt, slen, j, &pv, &err)) {
            s7p_rd r = s7p_rd_init(pv.p, pv.n);
            if (!s7p_pvalue_raw(&r, &back, 1u << 16, NULL, NULL) || s7p_left(&r)) abort();
            cJSON *d = s7p_decode_value(sdt, back.p, back.n, &why);
            if (!d) abort(); /* what we encode must decode */
            cJSON_Delete(d);
        } else if (!err.message) {
            abort();
        }
        gw_err_clear(&err);
        s7p_buf_free(&pv);
        s7p_buf_free(&back);
        cJSON_Delete(j);
    }
    free(json);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!size) return 0;
    const uint8_t *p = data + 1;
    size_t n = size - 1;
    switch (data[0] % 8) {
    case 0: stream(p, n); break;
    case 1: {
        s7p_rd r = s7p_rd_init(p, n);
        s7p_buf out = {0};
        uint8_t flags, dt;
        (void)s7p_pvalue_raw(&r, &out, 1u << 16, &flags, &dt);
        if (out.n > 1u << 16) abort();
        s7p_buf_free(&out);
        break;
    }
    case 2: multi(p, n); break;
    case 3: created(p, n); break;
    case 4: program(p, n); break;
    case 5: types(p, n); break;
    case 6: gvs(p, n); break;
    default: value(p, n); break;
    }
    return 0;
}
