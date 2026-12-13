/* The "s7" connector kind: Siemens S7 PLCs over ISO-on-TCP (S7comm, port 102)
 * with the project's own S7comm client (gw_s7comm.h).
 *
 * S7-300/400, ET 200 CPUs, LOGO! 0BA7+, and S7-1200/1500 with "Permit access
 * with PUT/GET communication" enabled and optimized block access off on the data
 * blocks read (or a non-optimized copy). Newer CPUs with optimized blocks and no
 * PUT/GET use the "s7plus" kind.
 *
 * Addresses are Siemens absolute addresses with an optional type (gw_s7.h).
 * S7comm has no subscriptions: routes and bridges poll (poll_interval_ms). A
 * read of several addresses is batched: addresses in the same area and data
 * block are joined into ranges (up to max_gap unused bytes apart); the client
 * packs the ranges into requests as far as the negotiated PDU size allows (up to
 * 20 per request) and keeps as many requests in flight as the PLC grants
 * parallel jobs. A range the PLC refuses is retried address by address (again in
 * one pipelined batch), so one bad address does not fail its neighbours.
 *
 * Errors: an address the PLC does not have or refuses makes that value bad. A
 * timeout, a broken connection or a malformed reply is a lost connection. While
 * the CPU is in STOP the connector is degraded and values are uncertain (the
 * process image is frozen).
 *
 * UDTs: the config's "udts" names layouts (TIA Portal .udt sources and/or explicit
 * members, gw_s7.h); an address typed with a UDT, or with [n], reads the whole
 * struct or array in one range as a JSON value. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "gw_conn.h"
#include "gw_s7.h"
#include "gw_s7comm.h"

/* ------------------------------------------------------------------ config */

static void add_err(cJSON *errs, const char *pointer, const char *msg) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer);
    cJSON_AddStringToObject(e, "message", msg);
    cJSON_AddItemToArray(errs, e);
}

/* "MM.NN" (hex) -> 0xMMNN; -1 when malformed. */
static int parse_tsap(const char *s) {
    unsigned hi, lo;
    char end;
    if (!s || sscanf(s, "%2x.%2x%c", &hi, &lo, &end) != 2) return -1;
    return (int)(hi << 8 | lo);
}

/* ---- UDT sets for address validation, which has the config but no instance: a few
 * loaded sets, keyed by the udts config and the files' sizes and times. */

#define UDT_CACHE 8
static pthread_mutex_t cache_mu = PTHREAD_MUTEX_INITIALIZER;
static struct {
    char *key;
    s7_udts *u; /* NULL: the config does not load */
} cache[UDT_CACHE];
static int cache_next;

static char *udts_key(const cJSON *udts) {
    char *json = cJSON_PrintUnformatted(udts);
    gw_sb sb = {0};
    gw_sb_add(&sb, json ? json : "");
    free(json);
    const cJSON *f;
    cJSON_ArrayForEach(f, cJSON_GetObjectItem(udts, "files")) {
        struct stat st;
        if (cJSON_IsString(f) && stat(f->valuestring, &st) == 0)
            gw_sb_addf(&sb, "|%lld.%lld", (long long)st.st_size, (long long)st.st_mtime);
        else gw_sb_add(&sb, "|-");
    }
    return gw_sb_take(&sb);
}

/* The set for a config; call with cache_mu held, and use it only while holding it. */
static const s7_udts *cached_udts(const cJSON *config) {
    const cJSON *udts = cJSON_GetObjectItem(config, "udts");
    if (!udts) return NULL;
    char *key = udts_key(udts);
    for (int i = 0; i < UDT_CACHE; i++)
        if (cache[i].key && !strcmp(cache[i].key, key)) {
            free(key);
            return cache[i].u;
        }
    char *why = NULL, *where = NULL;
    s7_udts *u = s7_udts_load(udts, &why, &where);
    free(why);
    free(where);
    int i = cache_next++ % UDT_CACHE;
    free(cache[i].key);
    s7_udts_free(cache[i].u);
    cache[i].key = key;
    cache[i].u = u;
    return u;
}

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    const cJSON *udts = cJSON_GetObjectItem(config, "udts");
    if (udts) {
        char *why = NULL, *where = NULL;
        s7_udts *u = s7_udts_load(udts, &why, &where);
        if (!u) add_err(errs, where, why);
        s7_udts_free(u);
        free(why);
        free(where);
    }
    if (!*gw_json_str(config, "host", "")) add_err(errs, "/host", "host is required");
    const char *l = gw_json_str(config, "local_tsap", NULL), *r = gw_json_str(config, "remote_tsap", NULL);
    if ((l != NULL) != (r != NULL)) add_err(errs, l ? "/remote_tsap" : "/local_tsap", "local_tsap and remote_tsap go together");
    if (l && parse_tsap(l) < 0) add_err(errs, "/local_tsap", "expected a TSAP such as 01.00");
    if (r && parse_tsap(r) < 0) add_err(errs, "/remote_tsap", "expected a TSAP such as 03.01");
    return errs;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    s7_addr a;
    char *why = NULL;
    pthread_mutex_lock(&cache_mu);
    bool ok = s7_parse_address_udt(address, cached_udts(config), &a, &why);
    const char *nw = ok && role == GW_ADDR_TARGET ? s7_not_writable(&a) : NULL;
    pthread_mutex_unlock(&cache_mu);
    if (!ok) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    if (nw) return gw_invalid_address(err, address, "%s", nw);
    return true;
}

/* --------------------------------------------------------------- instance */

typedef struct {
    gw_conn_ctx *x;
    s7cli *cli;
    char *where;
    int pdu; /* negotiated PDU size */
    int max_gap;
    int cpu_check_ms;
    int64_t cpu_checked;
    bool cpu_stop;
    s7_udts *udts; /* NULL: none declared */
} s7c;

static const char *err_text(int code, char *buf, int len) { return s7c_strerror(code, buf, (size_t)len); }

/* A failed call: true when the connection is gone (timeout, I/O, a malformed reply). */
static bool conn_error(int code) { return code < 0; }

/* Why a value is bad, for an item or request error the PLC reported. */
static const char *item_why(int code, char *buf, int len) {
    switch (code) {
    case S7C_R_ACCESS:
        return "the PLC refused access: enable \"Permit access with PUT/GET communication\" and turn off optimized "
               "block access on the data block, or use the s7plus connector";
    case S7C_R_RANGE: return "the address is outside the area or data block";
    case S7C_R_MISSING: return "the PLC does not have this area or data block";
    default: return err_text(code, buf, len);
    }
}

static void stop(void *p) {
    s7c *c = p;
    s7c_close(c->cli);
    free(c->where);
    s7_udts_free(c->udts);
    free(c);
}

static void check_cpu(s7c *c, bool force) {
    if (!c->cpu_check_ms) return;
    int64_t now = gw_mono_ms();
    if (!force && now - c->cpu_checked < c->cpu_check_ms) return;
    c->cpu_checked = now;
    int st;
    if (s7c_cpu_state(c->cli, &st) != 0 || st == S7C_CPU_UNKNOWN) return; /* not every CPU answers; the reads tell */
    bool stopped = st == S7C_CPU_STOP;
    if (stopped == c->cpu_stop) return;
    c->cpu_stop = stopped;
    gw_conn_degraded(c->x, stopped ? "the CPU is in STOP" : NULL);
    gw_conn_log(c->x, stopped ? GW_LOG_WARN : GW_LOG_INFO, "the CPU is %s", stopped ? "in STOP" : "running");
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    const cJSON *udts = cJSON_GetObjectItem(config, "udts");
    s7_udts *u = NULL;
    if (udts) {
        char *uwhy = NULL, *where = NULL;
        u = s7_udts_load(udts, &uwhy, &where);
        if (!u) {
            gw_fail(err, GW_E_PERMANENT, 0, "udts: %s", uwhy);
            free(uwhy);
            free(where);
            return NULL;
        }
    }
    s7c *c = calloc(1, sizeof *c);
    c->x = x;
    c->udts = u;
    if (u) gw_conn_log(x, GW_LOG_INFO, "%zu UDT layouts loaded", s7_udts_count(u));
    c->max_gap = (int)gw_json_num(config, "max_gap", 16);
    c->cpu_check_ms = (int)gw_json_num(config, "cpu_state_check_ms", 5000);
    const char *host = gw_json_str(config, "host", "");
    int port = (int)gw_json_num(config, "port", 102);
    c->where = gw_printf("%s:%d", host, port);
    int t = (int)gw_json_num(config, "timeout_ms", 2000);
    int pdu = (int)gw_json_num(config, "pdu_size", 960);
    const char *type = gw_json_str(config, "connection_type", "pg");
    int ctype = !strcmp(type, "op") ? S7C_CONN_OP : !strcmp(type, "basic") ? S7C_CONN_BASIC : S7C_CONN_PG;
    const char *lt = gw_json_str(config, "local_tsap", NULL), *rt = gw_json_str(config, "remote_tsap", NULL);
    uint16_t ltsap = 0x0100, rtsap = s7c_tsap(ctype, (int)gw_json_num(config, "rack", 0), (int)gw_json_num(config, "slot", 1));
    if (lt && rt) ltsap = (uint16_t)parse_tsap(lt), rtsap = (uint16_t)parse_tsap(rt);
    int rc;
    char why[256], eb[256];
    c->cli = s7c_connect(host, port, ltsap, rtsap, pdu, t, &rc, why, sizeof why);
    if (!c->cli) {
        gw_fail(err, GW_E_IO, 0, "cannot connect to %s: %s", c->where, why);
        stop(c);
        return NULL;
    }
    c->pdu = s7c_pdu(c->cli);
    if (c->pdu < 240) { /* below the protocol's minimum */
        gw_fail(err, GW_E_IO, 0, "%s negotiated a PDU of %d bytes (the protocol needs at least 240)", c->where, c->pdu);
        stop(c);
        return NULL;
    }
    const char *pw = gw_json_str(config, "password", NULL);
    if (pw && *pw && (rc = s7c_password(c->cli, pw)) != 0) {
        gw_fail(err, conn_error(rc) ? GW_E_IO : GW_E_PERMANENT, 0, "%s refused the password: %s", c->where,
                err_text(rc, eb, sizeof eb));
        stop(c);
        return NULL;
    }
    gw_conn_log(x, GW_LOG_INFO, "connected to %s (PDU %d bytes, %d parallel job%s)", c->where, c->pdu,
                s7c_jobs(c->cli), s7c_jobs(c->cli) == 1 ? "" : "s");
    check_cpu(c, true);
    return c;
}

static void bad(gw_value *v, const char *why) {
    gw_value_clear(v);
    gw_value_init(v, NULL, GW_Q_BAD);
    v->status_detail = strdup(why);
}

/* A lost connection: report it, fail the operation. */
static bool lost(s7c *c, int code, gw_err *err) {
    char eb[256];
    const char *why = err_text(code, eb, sizeof eb);
    gw_conn_lost(c->x, "%s", why);
    gw_fail(err, GW_E_IO, 0, "%s", why);
    return false;
}

/* ---- addresses as the client sees them */

static uint8_t area_code(s7_area a) {
    switch (a) {
    case S7_DB: return S7C_AREA_DB;
    case S7_I: return S7C_AREA_I;
    case S7_Q: return S7C_AREA_Q;
    case S7_M: return S7C_AREA_M;
    case S7_T: return S7C_AREA_T;
    case S7_C: return S7C_AREA_C;
    }
    return S7C_AREA_DB;
}

static bool tc(s7_area a) { return a == S7_T || a == S7_C; }
static uint8_t word_len(s7_area a) { return a == S7_T ? S7C_WL_TIMER : a == S7_C ? S7C_WL_COUNTER : S7C_WL_BYTE; }
/* Position and extent in the area's units (bytes; timers/counters for T and C). */
static int units(const s7_addr *a) { return tc(a->area) ? 1 : s7_size(a); }
static int unit_bytes(s7_area a) { return tc(a) ? 2 : 1; }

typedef struct {
    size_t index;
    s7_addr a;
} item;

static int cmp_item(const void *pa, const void *pb) {
    const item *a = pa, *b = pb;
    if (a->a.area != b->a.area) return (int)a->a.area - (int)b->a.area;
    if (a->a.db != b->a.db) return a->a.db - b->a.db;
    return a->a.start - b->a.start;
}

typedef struct {
    size_t i, j;  /* items [i, j) */
    int start, n; /* units */
} range;

static void decode_into(s7c *c, const s7_addr *a, const uint8_t *at, gw_value *v) {
    uint8_t bit;
    const uint8_t *src = at;
    if (a->type == S7_BOOL && !a->count) {
        bit = (uint8_t)(at[0] >> a->bit & 1);
        src = &bit;
    }
    cJSON *j = s7_decode(a, src);
    if (!j) {
        bad(v, "the PLC holds a value the type cannot represent");
        return;
    }
    gw_value_clear(v);
    gw_value_init(v, j, c->cpu_stop ? GW_Q_UNCERTAIN : GW_Q_GOOD);
    if (c->cpu_stop) v->status_detail = strdup("UncertainLastUsableValue");
}

/* The client item that reads n units at start into a new buffer. */
static s7c_item read_item(const s7_addr *f, int start, int n) {
    size_t bytes = (size_t)n * (size_t)unit_bytes(f->area);
    return (s7c_item){.area = area_code(f->area), .wordlen = word_len(f->area), .db = (uint16_t)f->db,
                        .start = start, .amount = n, .data = calloc(1, bytes ? bytes : 1)};
}

static bool read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    s7c *c = p;
    item *items = calloc(n ? n : 1, sizeof *items);
    for (size_t i = 0; i < n; i++) {
        char *why = NULL;
        items[i].index = i;
        if (!s7_parse_address_udt(addresses[i], c->udts, &items[i].a, &why)) {
            gw_invalid_address(err, addresses[i], "%s", why);
            free(why);
            free(items);
            return false;
        }
    }
    check_cpu(c, false);
    qsort(items, n, sizeof *items, cmp_item);
    /* ranges: one per run of nearby addresses, at most what one item of a reply carries
     * (a single address larger than that is a range of its own; the client splits it) */
    int item_max = c->pdu - 18;
    range *ranges = calloc(n ? n : 1, sizeof *ranges);
    s7c_item *ri = calloc(n ? n : 1, sizeof *ri);
    size_t nr = 0;
    for (size_t i = 0; i < n;) {
        const s7_addr *f = &items[i].a;
        int start = f->start, end = f->start + units(f);
        size_t j = i + 1;
        for (; j < n; j++) {
            const s7_addr *a = &items[j].a;
            int e = a->start + units(a);
            int gap = c->max_gap / unit_bytes(f->area);
            if (a->area != f->area || a->db != f->db || a->start > end + gap ||
                ((e > end ? e : end) - start) * unit_bytes(f->area) > item_max)
                break;
            if (e > end) end = e;
        }
        ranges[nr] = (range){.i = i, .j = j, .start = start, .n = end - start};
        ri[nr++] = read_item(f, start, end - start);
        i = j;
    }
    bool ok = true;
    char eb[256];
    int rc = s7c_read(c->cli, ri, nr);
    if (rc) ok = lost(c, rc, err);
    /* decode; addresses of refused ranges of several addresses are read again one by one */
    size_t nretry = 0;
    s7c_item *retry = ok ? calloc(n ? n : 1, sizeof *retry) : NULL;
    size_t *retry_of = ok ? calloc(n ? n : 1, sizeof *retry_of) : NULL;
    for (size_t k = 0; k < nr && ok; k++) {
        range *r = &ranges[k];
        for (size_t m = r->i; m < r->j; m++) {
            const s7_addr *a = &items[m].a;
            gw_value *v = &out[items[m].index];
            if (!ri[k].result) {
                decode_into(c, a, ri[k].data + (size_t)(a->start - r->start) * (size_t)unit_bytes(a->area), v);
            } else if (r->j - r->i == 1) {
                bad(v, item_why(ri[k].result, eb, sizeof eb));
            } else {
                retry_of[nretry] = m;
                retry[nretry++] = read_item(a, a->start, units(a));
            }
        }
    }
    if (ok && nretry) {
        rc = s7c_read(c->cli, retry, nretry);
        if (rc) ok = lost(c, rc, err);
        for (size_t k = 0; k < nretry && ok; k++) {
            const s7_addr *a = &items[retry_of[k]].a;
            gw_value *v = &out[items[retry_of[k]].index];
            if (!retry[k].result) decode_into(c, a, retry[k].data, v);
            else bad(v, item_why(retry[k].result, eb, sizeof eb));
        }
    }
    for (size_t k = 0; k < nretry; k++) free(retry[k].data);
    for (size_t k = 0; k < nr; k++) free(ri[k].data);
    free(retry);
    free(retry_of);
    free(ri);
    free(ranges);
    free(items);
    return ok;
}

static bool write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    (void)options;
    s7c *c = p;
    s7_addr a;
    char *why = NULL;
    if (!s7_parse_address_udt(address, c->udts, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    const char *nw = s7_not_writable(&a);
    if (nw) return gw_invalid_address(err, address, "%s", nw);
    uint8_t b[S7_MAX_WSTRING * 2 + 8];
    if (!s7_encode(&a, v->value, b, err)) return false;
    s7c_item it = {.area = area_code(a.area), .db = (uint16_t)a.db, .data = b, .amount = 1};
    if (a.type == S7_BOOL) it.wordlen = S7C_WL_BIT, it.start = a.start * 8 + a.bit;
    else if (tc(a.area)) it.wordlen = word_len(a.area), it.db = 0, it.start = a.start;
    else it.wordlen = S7C_WL_BYTE, it.start = a.start, it.amount = s7_size(&a);
    int rc = s7c_write(c->cli, &it);
    if (!rc) return true;
    if (conn_error(rc)) return lost(c, rc, err);
    char eb[256];
    return gw_fail(err, GW_E_IO, 0, "%s", item_why(rc, eb, sizeof eb));
}

/* ------------------------------------------------------- browse, describe */

/* Root: the data blocks and the memory areas, in one request however many blocks the
 * CPU has (a block's size costs a request of its own, so it is in describe). A data
 * block lists nothing: S7comm carries no symbols. */
#define S7_MAX_BLOCKS 0x10000

static cJSON *browse(void *p, const char *node, gw_err *err) {
    s7c *c = p;
    cJSON *items = cJSON_CreateArray();
    if (node && *node) return items;
    uint16_t *list = malloc(S7_MAX_BLOCKS * sizeof *list);
    if (!list) {
        cJSON_Delete(items);
        return gw_fail(err, "internal", 500, "out of memory"), NULL;
    }
    size_t count = 0;
    int rc = s7c_list_dbs(c->cli, list, S7_MAX_BLOCKS, &count);
    char eb[256];
    if (rc && conn_error(rc)) {
        free(list);
        cJSON_Delete(items);
        lost(c, rc, err);
        return NULL;
    }
    if (!rc) {
        for (size_t i = 0; i < count; i++) {
            char addr[32], name[16];
            snprintf(addr, sizeof addr, "DB%u.DBB0", list[i]);
            snprintf(name, sizeof name, "DB%u", list[i]);
            cJSON *it = gw_browse_item(addr, name, NULL, "DataBlock", NULL, false);
            cJSON_AddNumberToObject(it, "db_number", list[i]);
            cJSON_AddItemToArray(items, it);
        }
    } else {
        gw_conn_log(c->x, GW_LOG_DEBUG, "listing data blocks: %s", item_why(rc, eb, sizeof eb));
    }
    free(list);
    static const struct {
        const char *addr, *name, *dn;
    } AREAS[] = {{"IB0", "I", "Inputs"}, {"QB0", "Q", "Outputs"}, {"MB0", "M", "Bit memory"}};
    for (size_t i = 0; i < 3; i++)
        cJSON_AddItemToArray(items, gw_browse_item(AREAS[i].addr, AREAS[i].name, AREAS[i].dn, "Area", NULL, false));
    return items;
}

static void add_text(cJSON *o, const char *key, const char *s) {
    char b[64];
    size_t n = strnlen(s, sizeof b - 1);
    memcpy(b, s, n);
    while (n && b[n - 1] == ' ') n--;
    b[n] = 0;
    if (n) cJSON_AddStringToObject(o, key, b);
}

/* The CPU: order code, firmware, names, RUN/STOP, PDU size. NULL when the connection broke. */
static cJSON *cpu_json(s7c *c, gw_err *err) {
    s7c_cpu_info ci;
    int rc = s7c_get_cpu_info(c->cli, &ci);
    if (conn_error(rc)) return lost(c, rc, err), NULL;
    cJSON *o = cJSON_CreateObject();
    add_text(o, "module_type", ci.module_type);
    add_text(o, "serial_number", ci.serial_number);
    add_text(o, "plant_id", ci.as_name);
    add_text(o, "module_name", ci.module_name);
    add_text(o, "order_code", ci.order_code);
    if (ci.fw[0] >= 0) {
        char fw[24];
        snprintf(fw, sizeof fw, "V%d.%d.%d", ci.fw[0], ci.fw[1], ci.fw[2]);
        cJSON_AddStringToObject(o, "firmware", fw);
    }
    int st = S7C_CPU_UNKNOWN;
    rc = s7c_cpu_state(c->cli, &st);
    if (conn_error(rc)) {
        cJSON_Delete(o);
        return lost(c, rc, err), NULL;
    }
    cJSON_AddStringToObject(o, "state", st == S7C_CPU_RUN ? "run" : st == S7C_CPU_STOP ? "stop" : "unknown");
    cJSON_AddNumberToObject(o, "pdu_size", c->pdu);
    return o;
}

/* How an address is read (area, offset, type, size, datatype), and the CPU. */
static cJSON *describe(void *p, const char *address, gw_err *err) {
    s7c *c = p;
    s7_addr a;
    char *why = NULL;
    if (!s7_parse_address_udt(address, c->udts, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return NULL;
    }
    cJSON *cpu = cpu_json(c, err);
    if (!cpu) return NULL;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "address", address);
    cJSON_AddStringToObject(o, "area", s7_area_name(a.area));
    if (a.area == S7_DB) {
        cJSON_AddNumberToObject(o, "db", a.db);
        int mc7 = 0;
        int brc = s7c_db_size(c->cli, (int)a.db, &mc7);
        if (brc && conn_error(brc)) {
            cJSON_Delete(o);
            cJSON_Delete(cpu);
            lost(c, brc, err);
            return NULL;
        }
        if (!brc) cJSON_AddNumberToObject(o, "db_size", mc7);
    }
    cJSON_AddNumberToObject(o, tc(a.area) ? "number" : "byte", a.start);
    if (a.type == S7_BOOL) cJSON_AddNumberToObject(o, "bit", a.bit);
    cJSON_AddStringToObject(o, "type", a.type == S7_UDT ? s7_struct_name(a.udt) : s7_type_name(a.type));
    if (a.count) cJSON_AddNumberToObject(o, "count", a.count);
    cJSON_AddNumberToObject(o, "size", s7_size(&a));
    if (a.type == S7_UDT) {
        cJSON_AddNumberToObject(o, "udt_size", s7_struct_size(a.udt));
        /* the members of the first element, each with its own address */
        s7_addr first = a;
        first.count = 0;
        cJSON_AddItemToObject(o, "members", s7_struct_members(&first, 2000));
    }
    cJSON_AddStringToObject(o, "datatype", s7_datatype(&a));
    cJSON_AddBoolToObject(o, "writable", !s7_not_writable(&a));
    cJSON_AddItemToObject(o, "cpu", cpu);
    return o;
}

/* ------------------------------------------------- UDTs over REST, live */

/* A changed udts config: the new layouts take effect for the next read, without a reconnect. */
static void reconfigure(void *p, const cJSON *config) {
    s7c *c = p;
    const cJSON *udts = cJSON_GetObjectItem(config, "udts");
    s7_udts *u = NULL;
    if (udts) {
        char *why = NULL, *where = NULL;
        u = s7_udts_load(udts, &why, &where);
        if (!u) { /* a file changed since the check: keep what runs */
            gw_conn_log(c->x, GW_LOG_WARN, "udts not applied: %s", why);
            free(why);
            free(where);
            return;
        }
    }
    s7_udts_free(c->udts);
    c->udts = u;
    gw_conn_log(c->x, GW_LOG_INFO, "%zu UDT layouts in use", s7_udts_count(u));
}

static const char *const LIVE_KEYS[] = {"udts", NULL};
static const char *const RESOURCES[] = {"udts", NULL};

static cJSON *child_ci(const cJSON *o, const char *name) {
    cJSON *it;
    cJSON_ArrayForEach(it, o) if (it->string && !strcasecmp(it->string, name)) return it;
    return NULL;
}

/* One UDT: name, size, where it is declared; with members (offsets) and its source or layout. */
static cJSON *udt_view(const s7_udts *u, const cJSON *udts, const char *name, bool full) {
    const s7_struct *st = s7_udts_find(u, name);
    if (!st) return NULL;
    cJSON *o = cJSON_CreateObject();
    const char *where = s7_struct_where(st);
    cJSON_AddStringToObject(o, "name", s7_struct_name(st));
    cJSON_AddNumberToObject(o, "size", s7_struct_size(st));
    const char *origin = !strncmp(where, "types/", 6) ? "layout" : !strncmp(where, "sources/", 8) ? "source" : "file";
    cJSON_AddStringToObject(o, "origin", origin);
    cJSON_AddStringToObject(o, "declared_at", where);
    if (!full) return o;
    s7_addr a = {.area = S7_DB, .db = 1, .type = S7_UDT, .udt = st};
    cJSON *members = s7_struct_members(&a, 10000), *m;
    cJSON_ArrayForEach(m, members) cJSON_DeleteItemFromObject(m, "address"); /* offsets: the UDT has no place yet */
    cJSON_AddItemToObject(o, "members", members);
    if (!strcmp(origin, "source")) {
        /* the source the UDT came from: "sources/<key>:<line>" */
        char key[160];
        snprintf(key, sizeof key, "%s", where + 8);
        char *colon = strrchr(key, ':');
        if (colon) *colon = 0;
        const cJSON *src = cJSON_GetObjectItem(cJSON_GetObjectItem(udts, "sources"), key);
        if (cJSON_IsString(src)) cJSON_AddStringToObject(o, "source", src->valuestring);
    } else if (!strcmp(origin, "layout")) {
        const cJSON *l = child_ci(cJSON_GetObjectItem(udts, "types"), s7_struct_name(st));
        if (l) cJSON_AddItemToObject(o, "layout", cJSON_Duplicate(l, true));
    }
    return o;
}

static bool load_err(gw_err *err, int status, const char *what, char *why, char *where) {
    gw_fail(err, status == 409 ? "in_use" : "invalid_config", status, "%s%s", what, why ? why : "invalid");
    free(why);
    free(where);
    return false;
}

/* GET /connectors/{id}/udts[/{name}], PUT (a TIA source as text, {"source": ...} or a
 * layout {"members": [...]}) and DELETE /connectors/{id}/udts/{name}. */
static int resource(const cJSON *config, const char *name, const char *method, const char *item, const cJSON *json,
                    const char *text, cJSON **new_config, cJSON **out, gw_err *err) {
    (void)name;
    const cJSON *udts = cJSON_GetObjectItem(config, "udts");
    char *why = NULL, *where = NULL;
    if (!strcmp(method, "GET")) {
        s7_udts *u = udts ? s7_udts_load(udts, &why, &where) : s7_udts_new();
        if (!u) return load_err(err, 409, "the udts do not load: ", why, where);
        if (!item) {
            cJSON *items = cJSON_CreateArray();
            gw_strv names = s7_udts_names(u);
            for (size_t i = 0; i < names.n; i++) cJSON_AddItemToArray(items, udt_view(u, udts, names.v[i], false));
            gw_strv_free(&names);
            *out = cJSON_CreateObject();
            cJSON_AddItemToObject(*out, "items", items);
        } else {
            *out = udt_view(u, udts, item, true);
            if (!*out) gw_fail(err, "not_found", 404, "no UDT '%s'", item);
        }
        s7_udts_free(u);
        return *out ? 200 : 0;
    }
    if (!item || !*item || strlen(item) > 128 || strpbrk(item, "\"/\\"))
        return gw_fail(err, "invalid_request", 400, "a UDT name has 1..128 characters, without quotes or slashes"), 0;
    cJSON *nc = cJSON_Duplicate(config, true);
    cJSON *nu = cJSON_GetObjectItem(nc, "udts");
    if (!nu) nu = cJSON_AddObjectToObject(nc, "udts");
    bool existed = false;
    static const char *const PARTS[] = {"sources", "types"};
    for (int i = 0; i < 2; i++) {
        cJSON *part = cJSON_GetObjectItem(nu, PARTS[i]), *old = child_ci(part, item);
        if (old) {
            cJSON_Delete(cJSON_DetachItemViaPointer(part, old));
            existed = true;
        }
        if (part && !cJSON_GetArraySize(part)) cJSON_DeleteItemFromObject(nu, PARTS[i]);
    }
    if (!strcmp(method, "PUT")) {
        const char *src = NULL;
        const cJSON *layout = NULL;
        if (cJSON_IsString(json)) src = json->valuestring;
        else if (cJSON_IsString(cJSON_GetObjectItem(json, "source"))) src = cJSON_GetObjectItem(json, "source")->valuestring;
        else if (cJSON_IsObject(json) && cJSON_GetObjectItem(json, "members")) layout = json;
        else if (!json && text && *text) src = text;
        if (!src && !layout) {
            cJSON_Delete(nc);
            return gw_fail(err, "invalid_request", 400,
                           "send the TIA Portal source as text/plain, {\"source\": \"...\"}, or a layout "
                           "{\"members\": [...]}"), 0;
        }
        if (src && strlen(src) > (4u << 20)) {
            cJSON_Delete(nc);
            return gw_fail(err, "invalid_request", 413, "the source is larger than 4 MiB"), 0;
        }
        const char *part = src ? "sources" : "types";
        cJSON *dst = cJSON_GetObjectItem(nu, part);
        if (!dst) dst = cJSON_AddObjectToObject(nu, part);
        cJSON_AddItemToObject(dst, item, src ? cJSON_CreateString(src) : cJSON_Duplicate(layout, true));
    } else if (!existed) { /* DELETE of what is not in sources or types */
        s7_udts *u = udts ? s7_udts_load(udts, &why, &where) : NULL;
        const s7_struct *st = s7_udts_find(u, item);
        if (st) gw_fail(err, "in_use", 409, "UDT '%s' is declared in %s: remove it from udts.files", item, s7_struct_where(st));
        else gw_fail(err, "not_found", 404, "no UDT '%s'", item);
        s7_udts_free(u);
        free(why);
        free(where);
        cJSON_Delete(nc);
        return 0;
    }
    if (!cJSON_GetArraySize(nu)) cJSON_DeleteItemFromObject(nc, "udts");
    nu = cJSON_GetObjectItem(nc, "udts");
    s7_udts *u = nu ? s7_udts_load(nu, &why, &where) : s7_udts_new();
    if (!u) {
        cJSON_Delete(nc);
        return load_err(err, strcmp(method, "PUT") ? 409 : 422, strcmp(method, "PUT") ? "other UDTs need it: " : "", why, where);
    }
    if (!strcmp(method, "PUT")) {
        *out = udt_view(u, nu, item, true);
        if (!*out) { /* a layout named differently cannot happen; a source must declare it (load checks) */
            s7_udts_free(u);
            cJSON_Delete(nc);
            return gw_fail(err, "invalid_request", 422, "the source does not declare TYPE \"%s\"", item), 0;
        }
    }
    s7_udts_free(u);
    *new_config = nc;
    return !strcmp(method, "PUT") ? (existed ? 200 : 201) : 204;
}

const gw_conn_kind gw_kind_s7 = {
    .kind = "s7",
    .offline_queue_key = "max_queue",
    .offline_queue_default = 0,
    .check_config = check_config,
    .validate_address = validate_address,
    .start = start,
    .stop = stop,
    .read = read_values,
    .write = write_value,
    .browse = browse,
    .describe = describe,
    .live_keys = LIVE_KEYS,
    .reconfigure = reconfigure,
    .resources = RESOURCES,
    .resource = resource,
};
