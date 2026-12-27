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
#include "gw_kind_s7plus_int.h"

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

void s7pk_cache_clear(s7pc *c) {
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
        s7pk_cache_clear(c);
        gw_map_free(c->cache);
    }
    catalog_free(c);
    s7p_close(c->c);
    free(c->where);
    free(c);
}

void s7pk_bad(gw_value *v, const char *why) {
    gw_value_clear(v);
    gw_value_init(v, NULL, GW_Q_BAD);
    v->status_detail = strdup(why);
}

/* The connection is gone: report it, fail the operation. */
bool s7pk_lost(s7pc *c, gw_err *err) {
    const char *why = err->message ? err->message : "the connection broke";
    if (!c->broken) gw_conn_lost(c->x, "%s", why);
    c->broken = true;
    if (strcmp(err->code ? err->code : "", GW_E_IO)) gw_fail(err, GW_E_IO, 0, "%s", why);
    return false;
}

/* A request; false when the connection is gone (already reported). */
bool s7pk_call(s7pc *c, uint16_t fn, const s7p_buf *payload, s7p_buf *reply, uint16_t *rfn, int timeout_ms,
               gw_err *err) {
    if (c->broken) return gw_fail(err, GW_E_IO, 0, "the connection is lost");
    if (!s7p_call(c->c, fn, payload, reply, rfn, timeout_ms, err)) return s7pk_lost(c, err);
    return true;
}

void s7pk_item_why(uint64_t e, char *b, size_t n) {
    char t[96];
    snprintf(b, n, "the PLC refused the symbol: %s", s7p_rv_text(s7p_return_value(e), t, sizeof t));
}

/* GetMulti of items whose results go to res; a request refused as a whole is retried
 * item by item. 0 ok, -1 connection gone. */
int s7pk_get_multi(s7pc *c, const s7p_item *it, s7p_result *res, size_t n, gw_err *err) {
    s7p_buf p = {0}, r = {0};
    s7p_build_get_multi(&p, it, n, s7p_conn_version(c->c) == S7P_V1);
    uint16_t fn = 0;
    bool ok = s7pk_call(c, S7P_FN_GET_MULTI, &p, &r, &fn, 0, err);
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
        s7pk_lost(c, err);
        return -1;
    }
    if (rc == -1) {
        if (n > 1) {
            for (size_t i = 0; i < n; i++)
                if (s7pk_get_multi(c, &it[i], &res[i], 1, err) < 0) return -1;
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
    s7pk_cache_clear(c);
    c->catalog_at = gw_mono_ms();
    int slow = c->timeout_ms * 5; /* the type information can take a while on a big program */
    s7p_buf p = {0}, r = {0};
    uint16_t fn = 0;
    static const uint32_t ATTRS[] = {233, 2521};
    s7p_build_explore(&p, S7P_PROGRAM_RID, ATTRS, 2);
    bool ok = s7pk_call(c, S7P_FN_EXPLORE, &p, &r, &fn, slow, err);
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
        int rc = s7pk_get_multi(c, it, res, k, err);
        for (size_t j = 0; j < k; j++) {
            if (!rc && res[j].ok && res[j].raw.n >= 4)
                c->ti[i + j] = (uint32_t)res[j].raw.p[0] << 24 | (uint32_t)res[j].raw.p[1] << 16 |
                               (uint32_t)res[j].raw.p[2] << 8 | res[j].raw.p[3];
            s7p_buf_free(&res[j].raw);
        }
        if (rc < 0) return false;
    }
    s7p_build_explore(&p, S7P_TYPE_INFO_RID, NULL, 0);
    ok = s7pk_call(c, S7P_FN_EXPLORE, &p, &r, &fn, slow, err);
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
    if (changed) gw_conn_addresses_changed(c->x); /* what it refused may exist now */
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

int s7pk_find_db(const s7pc *c, const char *name) {
    for (size_t i = 0; i < c->ndbs; i++)
        if (!strcmp(c->dbs[i].name, name)) return (int)i;
    for (size_t i = 0; i < c->ndbs; i++)
        if (!strcasecmp(c->dbs[i].name, name)) return (int)i;
    return -1;
}

/* Resolve against the current catalog; NULL with *why (malloc'd). */
static sym *resolve_now(s7pc *c, const s7p_path *path, char **why) {
    int i = s7pk_find_db(c, path->p[0].name);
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
sym *s7pk_resolve(s7pc *c, const char *address, char **why, bool *lost_conn, gw_err *err) {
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

const gw_conn_kind gw_kind_s7plus = {
    .kind = "s7plus",
    .device = true,
    .offline_queue_key = "max_queue",
    .offline_queue_default = 0,
    .check_config = check_config,
    .validate_address = validate_address,
    .start = start,
    .stop = stop,
    .read = s7pk_read_values,
    .write = s7pk_write_value,
    .browse = s7pk_browse,
    .browse_page = s7pk_browse_page,
    .describe = s7pk_describe,
};
