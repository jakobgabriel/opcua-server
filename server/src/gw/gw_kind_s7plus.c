/* The "s7plus" connector kind: Siemens S7-1200 and S7-1500 CPUs over S7CommPlus
 * (ISO-on-TCP, port 102) with symbolic access, so optimized data blocks need neither
 * PUT/GET nor fixed byte offsets. The codec is gw_s7plus.c, the transport and
 * session gw_s7plus_conn.c.
 *
 * Supported: S7-1500 (firmware V2.9 and later with TLS, any firmware the PLC lets
 * talk without TLS), S7-1200 (V4.5 and later with TLS; V4.0 to V4.4 without),
 * ET 200SP/ET 200pro CPUs and PLCSIM Advanced as they behave like an S7-1500. TLS
 * ("tls": auto, true, false) is OpenSSL inside the COTP frames, as TIA Portal does;
 * "auto" tries TLS first and goes on in clear when the PLC drops the handshake (never
 * when a password is set). The PLC certificate is not verified: TIA projects sign it
 * themselves and there is nothing to check it against. A password (access level
 * protection) is sent as the PLC's firmware wants it (the SHA-1 exchange of S7-1500
 * V2.9-V3.0/S7-1200 V4.3-V4.6, the AES exchange of later ones); it needs TLS.
 *
 * Not supported: the legacy session-key authentication (V3 frames) that PLCs without
 * TLS use when access protection or "secure PG/HMI communication" is set up without
 * TLS; the connector fails permanently and says so. Nor alarms, subscriptions (routes
 * poll), block upload, I/Q/M symbols, or system types (HW_*, OB_*, ...), which read
 * as bad values.
 *
 * Addresses are symbol names as TIA Portal writes them: "Data".temperature,
 * Data.temperature, "Motor_DB".speed[2], DB.recipe[1].steps[2,3].time; an element of
 * a DTL reads as one datetime. They are resolved through the PLC's type information,
 * loaded when the connection starts (data blocks, their types, the members' ids) and
 * cached; a name the catalog does not know reloads it (at most every 30 s), so a
 * download from TIA Portal is picked up without a reconnect. Reads of several
 * symbols are batched (50 items or 900 bytes per request).
 *
 * Errors and quality: a symbol the PLC does not have, or refuses, makes only that
 * value bad (status_detail says why); a request the PLC refuses as a whole is retried
 * item by item. A timeout, a broken connection or a malformed reply is a lost
 * connection: the connector reconnects with backoff and values are uncertain
 * meanwhile. A refused password, a PLC that needs the legacy authentication or a
 * firmware without legitimation fails permanently (no retry). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_conn.h"
#include "gw_s7plus.h"
#include "gw_s7plus_conn.h"

/* An unknown symbol reloads the catalog (the program may have been downloaded), at
 * most every CATALOG_REFRESH_MS. On a big PLC a reload takes a while and holds up the
 * polling, so while reloads find nothing new the wait doubles up to CATALOG_REFRESH_MAX_MS. */
#define CATALOG_REFRESH_MS 30000
#define CATALOG_REFRESH_MAX_MS 600000
#define CACHE_MAX 20000
#define BROWSE_MAX 10000 /* elements listed of an array; the API pages them */
#define COMPOSITE_MAX 2000 /* values in one struct or array read as JSON */

/* ------------------------------------------------------------------ config */

static void add_err(cJSON *errs, const char *pointer, const char *msg) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer);
    cJSON_AddStringToObject(e, "message", msg);
    cJSON_AddItemToArray(errs, e);
}

static s7p_tls_mode tls_mode(const cJSON *config) {
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(config, "tls");
    if (cJSON_IsTrue(t)) return S7P_TLS_ON;
    if (cJSON_IsFalse(t)) return S7P_TLS_OFF;
    return S7P_TLS_AUTO;
}

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    if (!*gw_json_str(config, "host", "")) add_err(errs, "/host", "host is required");
    const char *pw = gw_json_str(config, "password", "");
    if (*pw && tls_mode(config) == S7P_TLS_OFF)
        add_err(errs, "/password", "a password is only sent over TLS: set tls to true or auto");
    return errs;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    (void)config;
    (void)role;
    s7p_path p;
    char *why = NULL;
    if (!s7p_path_parse(address, &p, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    size_t n = p.n;
    s7p_path_free(&p);
    if (n < 2) return gw_invalid_address(err, address, "name a member of the data block, e.g. \"%s\".value", address);
    return true;
}

/* --------------------------------------------------------------- instance */

/* A resolved symbol, cached by address. */
typedef enum { SYM_LEAF, SYM_DTL, SYM_STRUCT, SYM_ARRAY } sym_kind;
typedef struct {
    sym_kind kind;
    uint8_t sdt;
    uint16_t slen;
    uint32_t offset;
    uint32_t area;
    uint32_t lids[66];
    size_t nlids;
    uint32_t dtl[8]; /* SYM_DTL: the members' ids, appended to lids */
    char *canon;     /* "DB".a.b[1] */
} sym;

typedef struct {
    gw_conn_ctx *x;
    s7p_conn *c;
    char *where;
    int timeout_ms;
    bool broken;
    /* catalog */
    s7p_db *dbs;
    size_t ndbs;
    uint32_t *ti; /* type-info id per data block, 0 when it has none */
    s7p_types types;
    int64_t catalog_at;
    int64_t refresh_ms;    /* the wait before the next reload */
    uint64_t fingerprint; /* of the catalog, to tell whether a reload changed it */
    gw_map *cache;
} s7pc;

static void cache_clear(s7pc *c) {
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(c->cache, &i, &k, &v);) {
        free(((sym *)v)->canon);
        free(v);
    }
    gw_map_free(c->cache);
    c->cache = gw_map_new();
}

static void catalog_free(s7pc *c) {
    s7p_dbs_free(c->dbs, c->ndbs);
    c->dbs = NULL;
    c->ndbs = 0;
    free(c->ti);
    c->ti = NULL;
    s7p_types_free(&c->types);
}

static void stop(void *p) {
    s7pc *c = p;
    if (c->cache) {
        cache_clear(c);
        gw_map_free(c->cache);
    }
    catalog_free(c);
    s7p_close(c->c);
    free(c->where);
    free(c);
}

static void bad(gw_value *v, const char *why) {
    gw_value_clear(v);
    gw_value_init(v, NULL, GW_Q_BAD);
    v->status_detail = strdup(why);
}

/* The connection is gone: report it, fail the operation. */
static bool lost(s7pc *c, gw_err *err) {
    const char *why = err->message ? err->message : "the connection broke";
    if (!c->broken) gw_conn_lost(c->x, "%s", why);
    c->broken = true;
    if (strcmp(err->code ? err->code : "", GW_E_IO)) gw_fail(err, GW_E_IO, 0, "%s", why);
    return false;
}

/* A request; false when the connection is gone (already reported). */
static bool call(s7pc *c, uint16_t fn, const s7p_buf *payload, s7p_buf *reply, uint16_t *rfn, int timeout_ms,
                 gw_err *err) {
    if (c->broken) return gw_fail(err, GW_E_IO, 0, "the connection is lost");
    if (!s7p_call(c->c, fn, payload, reply, rfn, timeout_ms, err)) return lost(c, err);
    return true;
}

static void item_why(uint64_t e, char *b, size_t n) {
    char t[96];
    snprintf(b, n, "the PLC refused the symbol: %s", s7p_rv_text(s7p_return_value(e), t, sizeof t));
}

/* GetMulti of items whose results go to res; a request refused as a whole is retried
 * item by item. 0 ok, -1 connection gone. */
static int get_multi(s7pc *c, const s7p_item *it, s7p_result *res, size_t n, gw_err *err) {
    s7p_buf p = {0}, r = {0};
    s7p_build_get_multi(&p, it, n, s7p_conn_version(c->c) == S7P_V1);
    uint16_t fn = 0;
    bool ok = call(c, S7P_FN_GET_MULTI, &p, &r, &fn, 0, err);
    s7p_buf_free(&p);
    if (!ok) {
        s7p_buf_free(&r);
        return -1;
    }
    uint64_t rv = 0;
    const char *why = NULL;
    int rc = fn == S7P_FN_ERROR ? -1 : s7p_parse_get_multi(r.p, r.n, res, n, &rv, &why);
    s7p_buf_free(&r);
    if (rc == -2) {
        gw_fail(err, GW_E_IO, 0, "malformed reply to a read: %s", why);
        lost(c, err);
        return -1;
    }
    if (rc == -1) {
        if (n > 1) {
            for (size_t i = 0; i < n; i++)
                if (get_multi(c, &it[i], &res[i], 1, err) < 0) return -1;
            return 0;
        }
        res[0].ok = false;
        res[0].error = rv ? rv : 1;
    }
    return 0;
}

/* Data blocks, their type-info ids and the types. False when the connection broke;
 * a PLC that refuses to describe itself leaves the catalog empty. */
static bool load_catalog(s7pc *c, gw_err *err) {
    catalog_free(c);
    cache_clear(c);
    c->catalog_at = gw_mono_ms();
    int slow = c->timeout_ms * 5; /* the type information can take a while on a big program */
    s7p_buf p = {0}, r = {0};
    uint16_t fn = 0;
    static const uint32_t ATTRS[] = {233, 2521};
    s7p_build_explore(&p, S7P_PROGRAM_RID, ATTRS, 2);
    bool ok = call(c, S7P_FN_EXPLORE, &p, &r, &fn, slow, err);
    s7p_buf_free(&p);
    const char *why = NULL;
    if (ok && (fn == S7P_FN_ERROR || !s7p_parse_program(r.p, r.n, &c->dbs, &c->ndbs, &why)))
        gw_conn_log(c->x, GW_LOG_WARN, "the PLC did not list its data blocks: %s", why ? why : "error reply");
    s7p_buf_free(&r);
    if (!ok) return false;
    c->ti = calloc(c->ndbs ? c->ndbs : 1, sizeof *c->ti);
    if (!c->ti) {
        s7p_dbs_free(c->dbs, c->ndbs);
        c->dbs = NULL;
        c->ndbs = 0;
        return gw_fail(err, GW_E_IO, 0, "out of memory");
    }
    /* a symbolic read of LID 1 of each block gives its type-info id */
    static const uint32_t ONE = 1;
    for (size_t i = 0; i < c->ndbs; i += S7P_MAX_ITEMS) {
        size_t k = c->ndbs - i < S7P_MAX_ITEMS ? c->ndbs - i : S7P_MAX_ITEMS;
        s7p_item it[S7P_MAX_ITEMS];
        s7p_result res[S7P_MAX_ITEMS];
        memset(res, 0, sizeof res);
        for (size_t j = 0; j < k; j++) it[j] = (s7p_item){.area = c->dbs[i + j].rid, .lids = &ONE, .nlids = 1};
        int rc = get_multi(c, it, res, k, err);
        for (size_t j = 0; j < k; j++) {
            if (!rc && res[j].ok && res[j].raw.n >= 4)
                c->ti[i + j] = (uint32_t)res[j].raw.p[0] << 24 | (uint32_t)res[j].raw.p[1] << 16 |
                               (uint32_t)res[j].raw.p[2] << 8 | res[j].raw.p[3];
            s7p_buf_free(&res[j].raw);
        }
        if (rc < 0) return false;
    }
    s7p_build_explore(&p, S7P_TYPE_INFO_RID, NULL, 0);
    ok = call(c, S7P_FN_EXPLORE, &p, &r, &fn, slow, err);
    s7p_buf_free(&p);
    why = NULL;
    if (ok && (fn == S7P_FN_ERROR || !s7p_parse_types(r.p, r.n, &c->types, &why)))
        gw_conn_log(c->x, GW_LOG_WARN, "the PLC did not describe its types: %s", why ? why : "error reply");
    s7p_buf_free(&r);
    if (!ok) return false;
    size_t typed = 0, members = 0;
    uint64_t f = 1469598103934665603ULL; /* FNV-1a over the blocks, their types and the members */
#define FP(v) (f = (f ^ (uint64_t)(v)) * 1099511628211ULL)
    for (size_t i = 0; i < c->ndbs; i++) {
        typed += c->ti[i] && s7p_type_find(&c->types, c->ti[i]);
        FP(c->dbs[i].rid);
        FP(c->ti[i]);
        for (const char *q = c->dbs[i].name; q && *q; q++) FP((unsigned char)*q);
    }
    for (size_t i = 0; i < c->types.n; i++) {
        FP(c->types.t[i].rid);
        members += c->types.t[i].n;
        for (size_t k = 0; k < c->types.t[i].n; k++) {
            FP(c->types.t[i].m[k].lid);
            FP(c->types.t[i].m[k].sdt);
            for (const char *q = c->types.t[i].m[k].name; q && *q; q++) FP((unsigned char)*q);
        }
    }
#undef FP
    bool changed = f != c->fingerprint;
    c->refresh_ms = !c->fingerprint || changed ? CATALOG_REFRESH_MS
                    : c->refresh_ms * 2 > CATALOG_REFRESH_MAX_MS ? CATALOG_REFRESH_MAX_MS
                                                                 : c->refresh_ms * 2;
    c->fingerprint = f;
    gw_conn_log(c->x, GW_LOG_INFO, "%zu data blocks, %zu with symbols, %zu types, %zu members, loaded in %lld ms%s",
                c->ndbs, typed, c->types.n, members, (long long)(gw_mono_ms() - c->catalog_at),
                changed ? "" : " (unchanged)");
    return true;
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    s7pc *c = calloc(1, sizeof *c);
    if (!c) return gw_fail(err, "internal", 500, "out of memory"), NULL;
    c->x = x;
    c->cache = gw_map_new();
    c->timeout_ms = (int)gw_json_num(config, "timeout_ms", 2000);
    const char *host = gw_json_str(config, "host", "");
    int port = (int)gw_json_num(config, "port", 102);
    c->where = gw_printf("%s:%d", host, port);
    s7p_conn_opts o = {.host = host,
                       .port = port,
                       .timeout_ms = c->timeout_ms,
                       .tls = tls_mode(config),
                       .password = gw_json_str(config, "password", NULL),
                       .x = x};
    c->c = s7p_connect(&o, err);
    if (!c->c || !load_catalog(c, err)) {
        stop(c);
        return NULL;
    }
    const char *dev = s7p_conn_device(c->c);
    gw_conn_log(x, GW_LOG_INFO, "connected to %s (%s, V%d%s)", c->where, *dev ? dev : "unknown device",
                s7p_conn_version(c->c), s7p_conn_tls(c->c) ? ", TLS" : "");
    return c;
}

/* ------------------------------------------------------------ resolution */

static int find_db(const s7pc *c, const char *name) {
    for (size_t i = 0; i < c->ndbs; i++)
        if (!strcmp(c->dbs[i].name, name)) return (int)i;
    for (size_t i = 0; i < c->ndbs; i++)
        if (!strcasecmp(c->dbs[i].name, name)) return (int)i;
    return -1;
}

/* Resolve against the current catalog; NULL with *why (malloc'd). */
static sym *resolve_now(s7pc *c, const s7p_path *path, char **why) {
    int i = find_db(c, path->p[0].name);
    if (i < 0) return *why = gw_printf("the PLC has no data block \"%s\"", path->p[0].name), NULL;
    const s7p_type *t = c->ti[i] ? s7p_type_find(&c->types, c->ti[i]) : NULL;
    if (!t) return *why = gw_printf("the PLC did not describe data block \"%s\"", c->dbs[i].name), NULL;
    s7p_sym s;
    if (!s7p_resolve(&c->types, c->dbs[i].rid, t, path, &s, why)) return NULL;
    sym *y = calloc(1, sizeof *y);
    if (!y) return *why = strdup("out of memory"), NULL;
    y->area = s.area;
    memcpy(y->lids, s.lids, s.nlids * sizeof *s.lids);
    y->nlids = s.nlids;
    if (s.m) {
        y->sdt = s.m->sdt;
        y->slen = s.m->slen;
        y->offset = s.m->offset;
    }
    y->kind = s.kind == S7P_SYM_LEAF ? SYM_LEAF : s.kind == S7P_SYM_ARRAY ? SYM_ARRAY : SYM_STRUCT;
    if (y->kind == SYM_STRUCT && s.m && s.m->sdt == S7P_SDT_DTL && s.type) {
        /* a DTL reads and writes as one datetime, through its eight members */
        y->kind = SYM_DTL;
        for (int k = 0; k < 8 && y->kind == SYM_DTL; k++) {
            const s7p_member *mm = NULL;
            for (size_t j = 0; j < s.type->n && !mm; j++)
                if (!strcasecmp(s.type->m[j].name, s7p_dtl_members[k])) mm = &s.type->m[j];
            if (mm) y->dtl[k] = mm->lid;
            else y->kind = SYM_STRUCT;
        }
    }
    if (y->kind == SYM_STRUCT && s.element && s.m) y->sdt = S7P_SDT_STRUCT;
    y->canon = s7p_path_format(path, path->n);
    return y;
}

/* The symbol of an address: from the cache, the catalog, or the catalog reloaded. NULL
 * with *why (malloc'd) when it does not exist; also NULL with *lost_conn when the
 * connection broke while reloading. */
static sym *resolve(s7pc *c, const char *address, char **why, bool *lost_conn, gw_err *err) {
    sym *y = gw_map_get(c->cache, address);
    if (y) return y;
    s7p_path path;
    if (!s7p_path_parse(address, &path, why)) return NULL;
    if (path.n < 2) {
        s7p_path_free(&path);
        return *why = strdup("name a member of the data block"), NULL;
    }
    y = resolve_now(c, &path, why);
    if (!y && gw_mono_ms() - c->catalog_at >= c->refresh_ms) {
        /* maybe a download changed the program since the catalog was loaded */
        gw_conn_log(c->x, GW_LOG_INFO, "reloading the symbols: %s", *why);
        free(*why);
        *why = NULL;
        if (!load_catalog(c, err)) {
            *lost_conn = true;
            s7p_path_free(&path);
            return NULL;
        }
        y = resolve_now(c, &path, why);
    }
    s7p_path_free(&path);
    if (!y) return NULL;
    /* the callers empty a full cache before they resolve (never while they hold symbols) */
    gw_map_set(c->cache, address, y);
    return y;
}

/* ------------------------------------------------------------------ reads */

static bool read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err);
static bool read_composite(s7pc *c, const char *address, gw_value *out, gw_err *err);

typedef struct {
    size_t addr; /* index of the address */
    int member;  /* DTL member, or -1 */
    s7p_item item;
    uint32_t lids[66];
} witem;

static bool read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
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
    if (gw_map_count(c->cache) + n > CACHE_MAX) cache_clear(c);
    size_t nw = 0;
    for (size_t i = 0; i < n; i++) {
        char *why = NULL;
        bool gone = false;
        const sym *y = resolve(c, addresses[i], &why, &gone, err);
        if (gone) {
            free(syms);
            free(have);
            free(composite);
            free(why);
            return false;
        }
        if (!y) {
            bad(&out[i], why ? why : "unknown symbol");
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
        ok = get_multi(c, it, &res[i], j - i, err) == 0;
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
            item_why(r->error, wb, sizeof wb);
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
            bad(&out[a], why ? why : "no value");
        }
        i += cnt;
    }
    for (size_t i = 0; i < nw; i++) s7p_buf_free(&res[i].raw);
    free(res);
    free(w);
    free(syms);
    free(have);
    /* structs and arrays: their values, read in the same batched way */
    for (size_t i = 0; i < ncomposite && ok; i++) ok = read_composite(c, addresses[composite[i]], &out[composite[i]], err);
    free(composite);
    return ok;
}

/* ----------------------------------------------------------------- writes */

static bool write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    (void)options;
    s7pc *c = p;
    char *why = NULL;
    bool gone = false;
    if (gw_map_count(c->cache) >= CACHE_MAX) cache_clear(c);
    sym *y = resolve(c, address, &why, &gone, err);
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
        ok = call(c, S7P_FN_SET_MULTI, &pl, &r, &fn, 0, err);
        s7p_buf_free(&pl);
        if (ok) {
            uint64_t errors[8], rv = 0;
            const char *w = NULL;
            char b[160];
            int rc = fn == S7P_FN_ERROR ? -1 : s7p_parse_set_multi(r.p, r.n, errors, n, &rv, &w);
            if (rc == -2) {
                gw_fail(err, GW_E_IO, 0, "malformed reply to a write: %s", w);
                ok = lost(c, err);
            } else if (rc == -1) {
                ok = gw_fail(err, GW_E_IO, 0, "the PLC refused the write: %s",
                             fn == S7P_FN_ERROR ? "error reply" : s7p_rv_text(s7p_return_value(rv), b, sizeof b));
            } else {
                for (size_t m = 0; m < n && ok; m++)
                    if (errors[m]) {
                        item_why(errors[m], b, sizeof b);
                        ok = gw_fail(err, GW_E_IO, 0, "%s", b);
                    }
            }
        }
        s7p_buf_free(&r);
    }
    for (size_t m = 0; m < 8; m++) s7p_buf_free(&vals[m]);
    return ok;
}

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
    int i = find_db(c, path.p[0].name);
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
static bool read_composite(s7pc *c, const char *address, gw_value *out, gw_err *err) {
    expansion x = {0};
    cJSON *skel = expand(c, address, 0, &x);
    if (!skel) {
        bad(out, x.why ? x.why : "cannot read it");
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
    bool ok = read_values(c, (const char *const *)x.leaves.v, x.leaves.n, vals, err);
    if (ok) {
        const char *badleaf = fill(skel, vals, (const char *const *)x.leaves.v);
        if (badleaf) {
            size_t i = 0;
            while (strcmp(x.leaves.v[i], badleaf)) i++;
            char *why = gw_printf("%s: %s", badleaf, vals[i].status_detail ? vals[i].status_detail : "bad");
            bad(out, why);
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
static cJSON *browse_page(void *p, const char *node, const char *filter, size_t offset, size_t limit, size_t *total,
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
    int i = find_db(c, path.p[0].name);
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

static cJSON *browse(void *p, const char *node, gw_err *err) {
    size_t total = 0;
    return browse_page(p, node, NULL, 0, SIZE_MAX, &total, err);
}

static cJSON *describe(void *p, const char *address, gw_err *err) {
    s7pc *c = p;
    char *why = NULL;
    bool gone = false;
    if (gw_map_count(c->cache) >= CACHE_MAX) cache_clear(c);
    sym *y = resolve(c, address, &why, &gone, err);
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

const gw_conn_kind gw_kind_s7plus = {
    .kind = "s7plus",
    .offline_queue_key = "max_queue",
    .offline_queue_default = 0,
    .check_config = check_config,
    .validate_address = validate_address,
    .start = start,
    .stop = stop,
    .read = read_values,
    .write = write_value,
    .browse = browse,
    .browse_page = browse_page,
    .describe = describe,
};
