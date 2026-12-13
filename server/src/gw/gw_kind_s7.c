/* The "s7" connector kind: Siemens S7 PLCs over ISO-on-TCP (S7comm, port 102)
 * with snap7, loaded at run time (gw_snap7.h).
 *
 * S7-300/400, ET 200 CPUs, LOGO! 0BA7+, and S7-1200/1500 with "Permit access
 * with PUT/GET communication" enabled and optimized block access off on the data
 * blocks read (or a non-optimized copy). Newer CPUs with optimized blocks and no
 * PUT/GET use the "s7plus" kind.
 *
 * Addresses are Siemens absolute addresses with an optional type (gw_s7.h).
 * S7comm has no subscriptions: routes and bridges poll (poll_interval_ms). A
 * read of several addresses is batched: addresses in the same area and data
 * block are joined into ranges (up to max_gap unused bytes apart), and up to 20
 * ranges go into one request (ReadMultiVars) as far as the negotiated PDU size
 * allows. A range the PLC refuses is retried address by address, so one bad
 * address does not fail its neighbours.
 *
 * Errors: an address the PLC does not have or refuses makes that value bad. A
 * timeout or a broken connection is a lost connection: snap7 does not match
 * replies to requests, so a late reply could otherwise be taken for the answer
 * to the next request. While the CPU is in STOP the connector is degraded and
 * values are uncertain (the process image is frozen).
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
#include "gw_snap7.h"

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
    const gw_snap7_api *s7;
    s7obj cli;
    char *where;
    int pdu;         /* negotiated PDU size */
    int max_gap;
    int cpu_check_ms;
    int64_t cpu_checked;
    bool cpu_stop;
    s7_udts *udts; /* NULL: none declared */
    uint8_t *scratch; /* what snap7 reads into, see guarded() */
    size_t scratch_cap;
    uint8_t canary[16];
} s7c;

/* snap7 copies as many bytes as the PLC's reply claims for an item (up to 64 KiB), whatever was asked
 * for; ci/snap7-bounds.patch fixes that in the snap7 this project builds, but the library can be any
 * build. So snap7 only ever reads into c->scratch, with S7_SLACK bytes to spare after the last item,
 * and a canary right after each item's requested bytes: a reply longer than asked overwrites it and
 * counts as an invalid answer. */
#define S7_SLACK 65536
#define S7_CANARY 16

static uint8_t *guarded(s7c *c, size_t need) {
    need += S7_SLACK;
    if (need > c->scratch_cap) {
        uint8_t *b = realloc(c->scratch, need);
        if (!b) return NULL;
        c->scratch = b;
        c->scratch_cap = need;
    }
    return c->scratch;
}

static void arm(const s7c *c, uint8_t *at) { memcpy(at, c->canary, S7_CANARY); }
static bool intact(const s7c *c, const uint8_t *at) { return !memcmp(at, c->canary, S7_CANARY); }

static const char *err_text(int code, char *buf, int len) { return gw_snap7_error(code, buf, len); }

/* A failed call: true when the connection is gone (timeout, TCP or ISO error). */
static bool conn_error(int code) {
    return (code & S7E_ISO_MASK) || (code & S7E_TCP_MASK) || (code & S7E_CLI_MASK) == S7E_JOB_TIMEOUT ||
           (code & S7E_CLI_MASK) == S7E_INVALID_PLC_ANSWER;
}

/* Why a value is bad, for an item or request error the PLC reported. */
static const char *item_why(int code, char *buf, int len) {
    switch (code & S7E_CLI_MASK) {
    case S7E_FUNCTION_REFUSED:
        return "the PLC refused access: enable \"Permit access with PUT/GET communication\" and turn off optimized "
               "block access on the data block, or use the s7plus connector";
    case S7E_ADDRESS_OUT_OF_RANGE: return "the address is outside the area or data block";
    case S7E_ITEM_NOT_AVAILABLE: return "the PLC does not have this area or data block";
    case S7E_NEED_PASSWORD:
    case S7E_INVALID_PASSWORD: return "the PLC is protected: set password";
    default: return err_text(code, buf, len);
    }
}

static void stop(void *p) {
    s7c *c = p;
    if (c->cli) {
        c->s7->Cli_Disconnect(c->cli);
        c->s7->Cli_Destroy(&c->cli);
    }
    free(c->where);
    free(c->scratch);
    s7_udts_free(c->udts);
    free(c);
}

static void check_cpu(s7c *c, bool force) {
    if (!c->cpu_check_ms) return;
    int64_t now = gw_mono_ms();
    if (!force && now - c->cpu_checked < c->cpu_check_ms) return;
    c->cpu_checked = now;
    int st = S7_CPU_UNKNOWN;
    if (c->s7->Cli_GetPlcStatus(c->cli, &st) != 0) return; /* not every CPU answers; the reads tell */
    bool stopped = st == S7_CPU_STOP;
    if (stopped == c->cpu_stop) return;
    c->cpu_stop = stopped;
    gw_conn_degraded(c->x, stopped ? "the CPU is in STOP" : NULL);
    gw_conn_log(c->x, stopped ? GW_LOG_WARN : GW_LOG_INFO, "the CPU is %s", stopped ? "in STOP" : "running");
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    const char *why = NULL;
    const gw_snap7_api *s7 = gw_snap7(&why);
    if (!s7) {
        gw_fail(err, GW_E_PERMANENT, 0, "%s", why);
        return NULL;
    }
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
    c->s7 = s7;
    c->udts = u;
    if (u) gw_conn_log(x, GW_LOG_INFO, "%zu UDT layouts loaded", s7_udts_count(u));
    c->max_gap = (int)gw_json_num(config, "max_gap", 16);
    c->cpu_check_ms = (int)gw_json_num(config, "cpu_state_check_ms", 5000);
    const char *host = gw_json_str(config, "host", "");
    int port = (int)gw_json_num(config, "port", 102);
    c->where = gw_printf("%s:%d", host, port);
    c->cli = s7->Cli_Create();
    uint16_t port16 = (uint16_t)port;
    int t = (int)gw_json_num(config, "timeout_ms", 2000);
    int pdu = (int)gw_json_num(config, "pdu_size", 960);
    s7->Cli_SetParam(c->cli, S7P_REMOTE_PORT, &port16);
    s7->Cli_SetParam(c->cli, S7P_PING_TIMEOUT, &t);
    s7->Cli_SetParam(c->cli, S7P_SEND_TIMEOUT, &t);
    s7->Cli_SetParam(c->cli, S7P_RECV_TIMEOUT, &t);
    s7->Cli_SetParam(c->cli, S7P_PDU_REQUEST, &pdu);
    const char *type = gw_json_str(config, "connection_type", "pg");
    s7->Cli_SetConnectionType(c->cli, !strcmp(type, "op") ? S7_CONN_OP : !strcmp(type, "basic") ? S7_CONN_BASIC : S7_CONN_PG);
    const char *lt = gw_json_str(config, "local_tsap", NULL), *rt = gw_json_str(config, "remote_tsap", NULL);
    int rc;
    char eb[256];
    if (lt && rt) {
        s7->Cli_SetConnectionParams(c->cli, host, (uint16_t)parse_tsap(lt), (uint16_t)parse_tsap(rt));
        rc = s7->Cli_Connect(c->cli);
    } else {
        rc = s7->Cli_ConnectTo(c->cli, host, (int)gw_json_num(config, "rack", 0), (int)gw_json_num(config, "slot", 1));
    }
    if (rc != 0) {
        gw_fail(err, GW_E_IO, 0, "cannot connect to %s: %s", c->where, err_text(rc, eb, sizeof eb));
        stop(c);
        return NULL;
    }
    int req = 0;
    s7->Cli_GetPduLength(c->cli, &req, &c->pdu);
    if (c->pdu < 240) { /* below the protocol's minimum; some snap7 builds would loop on reads */
        gw_fail(err, GW_E_IO, 0, "%s negotiated a PDU of %d bytes (the protocol needs at least 240)", c->where, c->pdu);
        stop(c);
        return NULL;
    }
    if (c->pdu > pdu) c->pdu = pdu < 240 ? 240 : pdu;
    char hex[2 * sizeof c->canary + 1];
    gw_random_hex(hex, sizeof c->canary);
    for (size_t i = 0; i < sizeof c->canary; i++) c->canary[i] = (uint8_t)strtoul((char[3]){hex[2 * i], hex[2 * i + 1], 0}, NULL, 16);
    const char *pw = gw_json_str(config, "password", NULL);
    if (pw && *pw) {
        char p8[9] = {0};
        snprintf(p8, sizeof p8, "%s", pw);
        if ((rc = s7->Cli_SetSessionPassword(c->cli, p8)) != 0) {
            gw_fail(err, GW_E_PERMANENT, 0, "%s refused the password: %s", c->where, err_text(rc, eb, sizeof eb));
            stop(c);
            return NULL;
        }
    }
    gw_conn_log(x, GW_LOG_INFO, "connected to %s (PDU %d bytes)", c->where, c->pdu);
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
    const char *why = (code & S7E_TCP_MASK) == ETIMEDOUT || (code & S7E_CLI_MASK) == S7E_JOB_TIMEOUT
                          ? "the PLC did not answer in time"
                          : err_text(code, eb, sizeof eb);
    gw_conn_lost(c->x, "%s", why);
    gw_fail(err, GW_E_IO, 0, "%s", why);
    return false;
}

/* ---- addresses as snap7 sees them */

static int area_code(s7_area a) {
    switch (a) {
    case S7_DB: return S7A_DB;
    case S7_I: return S7A_PE;
    case S7_Q: return S7A_PA;
    case S7_M: return S7A_MK;
    case S7_T: return S7A_TM;
    case S7_C: return S7A_CT;
    }
    return S7A_DB;
}

static bool tc(s7_area a) { return a == S7_T || a == S7_C; }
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
    uint8_t *buf;
    int result;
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

/* Read one range with ReadArea, one reply's worth at a time (each into the guarded scratch).
 * 0 or the snap7 error. */
static int read_area(s7c *c, range *r, const s7_addr *first) {
    int wl = first->area == S7_T ? S7WL_TIMER : first->area == S7_C ? S7WL_COUNTER : S7WL_BYTE;
    int ub = unit_bytes(first->area), per = (c->pdu - 18 - 4) / ub;
    for (int done = 0; done < r->n;) {
        int n = r->n - done < per ? r->n - done : per;
        size_t bytes = (size_t)n * (size_t)ub;
        uint8_t *b = guarded(c, bytes + S7_CANARY);
        if (!b) return S7E_INVALID_PLC_ANSWER;
        arm(c, b + bytes);
        int rc = c->s7->Cli_ReadArea(c->cli, area_code(first->area), first->db, r->start + done, n, wl, b);
        if (!rc && !intact(c, b + bytes)) rc = S7E_INVALID_PLC_ANSWER;
        if (rc) return rc;
        memcpy(r->buf + (size_t)done * (size_t)ub, b, bytes);
        done += n;
    }
    return 0;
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
    /* ranges: one per run of nearby addresses; at most what one item of a reply carries */
    int item_max = c->pdu - 18 - 4;
    range *ranges = calloc(n ? n : 1, sizeof *ranges);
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
        ranges[nr++] = (range){.i = i, .j = j, .start = start, .n = end - start};
        i = j;
    }
    bool ok = true;
    char eb[256];
    for (size_t r0 = 0; r0 < nr && ok;) {
        /* a request: up to 20 ranges whose replies fit the PDU */
        s7_data_item di[S7_MAX_VARS];
        size_t r1 = r0;
        int req = 19, resp = 14;
        for (; r1 < nr && r1 - r0 < S7_MAX_VARS; r1++) {
            int bytes = ranges[r1].n * unit_bytes(items[ranges[r1].i].a.area);
            if (bytes > item_max) break;
            if (r1 > r0 && (req + 12 > c->pdu || resp + 5 + bytes > c->pdu)) break;
            req += 12;
            resp += 5 + bytes;
        }
        if (r1 == r0) { /* one range larger than a reply: read_area splits it */
            range *r = &ranges[r0];
            const s7_addr *f = &items[r->i].a;
            r->buf = calloc(1, (size_t)r->n * (size_t)unit_bytes(f->area));
            r->result = read_area(c, r, f);
            if (r->result && conn_error(r->result)) ok = lost(c, r->result, err);
            r1 = r0 + 1;
        } else {
            size_t at[S7_MAX_VARS], total = 0;
            for (size_t k = r0; k < r1; k++) {
                at[k - r0] = total;
                total += (size_t)ranges[k].n * (size_t)unit_bytes(items[ranges[k].i].a.area) + S7_CANARY;
            }
            uint8_t *g = guarded(c, total);
            for (size_t k = r0; k < r1 && g; k++) {
                range *r = &ranges[k];
                const s7_addr *f = &items[r->i].a;
                size_t bytes = (size_t)r->n * (size_t)unit_bytes(f->area);
                r->buf = calloc(1, bytes ? bytes : 1);
                memset(g + at[k - r0], 0, bytes);
                arm(c, g + at[k - r0] + bytes);
                di[k - r0] = (s7_data_item){.Area = area_code(f->area),
                                            .WordLen = f->area == S7_T ? S7WL_TIMER : f->area == S7_C ? S7WL_COUNTER : S7WL_BYTE,
                                            .DBNumber = f->db,
                                            .Start = r->start,
                                            .Amount = r->n,
                                            .pdata = g + at[k - r0]};
            }
            int rc = g ? c->s7->Cli_ReadMultiVars(c->cli, di, (int)(r1 - r0)) : S7E_INVALID_PLC_ANSWER;
            for (size_t k = r0; k < r1; k++) {
                range *r = &ranges[k];
                size_t bytes = (size_t)r->n * (size_t)unit_bytes(items[r->i].a.area);
                r->result = rc ? rc : di[k - r0].Result;
                if (!rc && !intact(c, g + at[k - r0] + bytes)) rc = S7E_INVALID_PLC_ANSWER; /* longer than asked */
                if (!r->result && r->buf) memcpy(r->buf, g + at[k - r0], bytes);
            }
            if (rc) for (size_t k = r0; k < r1; k++) ranges[k].result = rc;
            if (rc && conn_error(rc)) ok = lost(c, rc, err);
        }
        /* decode; a refused range of several addresses is read address by address */
        for (size_t k = r0; k < r1 && ok; k++) {
            range *r = &ranges[k];
            for (size_t m = r->i; m < r->j && ok; m++) {
                const s7_addr *a = &items[m].a;
                gw_value *v = &out[items[m].index];
                if (!r->result) {
                    decode_into(c, a, r->buf + (size_t)(a->start - r->start) * (size_t)unit_bytes(a->area), v);
                } else if (r->j - r->i == 1) {
                    bad(v, item_why(r->result, eb, sizeof eb));
                } else {
                    range one = {.start = a->start, .n = units(a)};
                    one.buf = calloc(1, (size_t)one.n * (size_t)unit_bytes(a->area));
                    int rc = read_area(c, &one, a);
                    if (!rc) decode_into(c, a, one.buf, v);
                    else if (conn_error(rc)) ok = lost(c, rc, err);
                    else bad(v, item_why(rc, eb, sizeof eb));
                    free(one.buf);
                }
            }
        }
        r0 = r1;
    }
    for (size_t k = 0; k < nr; k++) free(ranges[k].buf);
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
    int rc;
    if (a.type == S7_BOOL)
        rc = c->s7->Cli_WriteArea(c->cli, area_code(a.area), a.db, a.start * 8 + a.bit, 1, S7WL_BIT, b);
    else if (tc(a.area))
        rc = c->s7->Cli_WriteArea(c->cli, area_code(a.area), 0, a.start, 1, a.area == S7_T ? S7WL_TIMER : S7WL_COUNTER, b);
    else
        rc = c->s7->Cli_WriteArea(c->cli, area_code(a.area), a.db, a.start, s7_size(&a), S7WL_BYTE, b);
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
    int count = S7_MAX_BLOCKS;
    int rc = c->s7->Cli_ListBlocksOfType(c->cli, S7_BLOCK_DB, list, &count);
    char eb[256];
    if (rc && conn_error(rc)) {
        free(list);
        cJSON_Delete(items);
        lost(c, rc, err);
        return NULL;
    }
    if (!rc) {
        for (int i = 0; i < count; i++) {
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

static void add_trimmed(cJSON *o, const char *key, const char *s, size_t max) {
    char b[64];
    size_t n = strnlen(s, max < sizeof b ? max : sizeof b - 1);
    memcpy(b, s, n);
    while (n && (b[n - 1] == ' ' || b[n - 1] == 0)) n--;
    b[n] = 0;
    cJSON_AddStringToObject(o, key, b);
}

/* The CPU: order code, firmware, names, RUN/STOP, PDU size. NULL when the connection broke. */
static cJSON *cpu_json(s7c *c, gw_err *err) {
    cJSON *o = cJSON_CreateObject();
    s7_cpu_info ci;
    s7_order_code oc;
    memset(&ci, 0, sizeof ci);
    memset(&oc, 0, sizeof oc);
    int rc = c->s7->Cli_GetCpuInfo(c->cli, &ci);
    if (rc && conn_error(rc)) goto lost_it;
    if (!rc) {
        add_trimmed(o, "module_type", ci.ModuleTypeName, sizeof ci.ModuleTypeName);
        add_trimmed(o, "serial_number", ci.SerialNumber, sizeof ci.SerialNumber);
        add_trimmed(o, "plant_id", ci.ASName, sizeof ci.ASName);
        add_trimmed(o, "module_name", ci.ModuleName, sizeof ci.ModuleName);
    }
    rc = c->s7->Cli_GetOrderCode(c->cli, &oc);
    if (rc && conn_error(rc)) goto lost_it;
    if (!rc) {
        add_trimmed(o, "order_code", oc.Code, sizeof oc.Code);
        char fw[24];
        snprintf(fw, sizeof fw, "V%u.%u.%u", oc.V1, oc.V2, oc.V3);
        cJSON_AddStringToObject(o, "firmware", fw);
    }
    int st = S7_CPU_UNKNOWN;
    rc = c->s7->Cli_GetPlcStatus(c->cli, &st);
    if (rc && conn_error(rc)) goto lost_it;
    cJSON_AddStringToObject(o, "state", rc ? "unknown" : st == S7_CPU_RUN ? "run" : st == S7_CPU_STOP ? "stop" : "unknown");
    cJSON_AddNumberToObject(o, "pdu_size", c->pdu);
    return o;
lost_it:
    cJSON_Delete(o);
    lost(c, rc, err);
    return NULL;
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
        s7_block_info bi;
        memset(&bi, 0, sizeof bi);
        int brc = c->s7->Cli_GetAgBlockInfo(c->cli, S7_BLOCK_DB, (int)a.db, &bi);
        if (brc && conn_error(brc)) {
            cJSON_Delete(o);
            cJSON_Delete(cpu);
            lost(c, brc, err);
            return NULL;
        }
        if (!brc) cJSON_AddNumberToObject(o, "db_size", bi.MC7Size);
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
