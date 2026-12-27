/* The "modbus" connector kind: Modbus TCP and RTU masters, on the project's own Modbus
 * client (gw_mbclient.h).
 *
 * Addresses are "[<unit>/]<table>/<offset>[:<type>[:<order>]]" (gw_modbus.h).
 * Modbus has no subscriptions: routes from a modbus source poll it
 * (poll_interval_ms per route). A read of several addresses is batched: the
 * addresses are grouped by unit and table and adjacent ones (up to max_gap
 * apart) are read with one request of at most max_registers / max_bits. All the
 * requests of a read go out as one run: on TCP up to max_in_flight at once. When a
 * batched request draws a Modbus exception its addresses are read one by one (again
 * in one run), so one bad address does not fail its neighbours.
 *
 * max_in_flight "auto" starts at one request in flight and goes up while the device answers
 * well (gw_mbclient.h); the ceiling it learns is kept in the connector's store, so a restart
 * does not learn it again the hard way.
 *
 * A bit of a register (hr/N.b) is written with mask write register (22); a device without it
 * (exception 1) gets read, change, write instead (not atomic: mask_write false says so at once).
 * The device's other services are methods (gw_kind_modbus_call.c).
 *
 * Errors: a Modbus exception, a CRC error or a timeout makes the affected values
 * bad; anything else (connection reset, refused, closed) is a lost connection,
 * which the runtime retries with backoff. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gw_kind_modbus_int.h"

/* ------------------------------------------------------------------ config */

static void defaults_of(const cJSON *config, mb_defaults *d) {
    d->unit = (int)gw_json_num(config, "unit_id", 1);
    d->base = (int)gw_json_num(config, "address_base", 0);
    d->order = gw_json_str(config, "byte_order", "abcd");
}

static void add_err(cJSON *errs, const char *pointer, const char *msg) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer);
    cJSON_AddStringToObject(e, "message", msg);
    cJSON_AddItemToArray(errs, e);
}

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    const char *mode = gw_json_str(config, "mode", "tcp");
    if (!strcmp(mode, "tcp") && !*gw_json_str(config, "host", ""))
        add_err(errs, "/host", "host is required in mode tcp");
    if (!strcmp(mode, "rtu") && !*gw_json_str(config, "device", ""))
        add_err(errs, "/device", "device is required in mode rtu");
    if (!strcmp(mode, "rtu") && !mbcl_baud_supported((int)gw_json_num(config, "baud", 19200)))
        add_err(errs, "/baud", "the serial port cannot be set to this baud rate");
    const cJSON *mif = cJSON_GetObjectItem(config, "max_in_flight");
    if (cJSON_IsString(mif) && strcmp(mif->valuestring, "auto"))
        add_err(errs, "/max_in_flight", "a number from 1 to 16, or \"auto\"");
    return errs;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    if (role == GW_ADDR_METHOD) return mbk_valid_method(address, err);
    mb_defaults d;
    defaults_of(config, &d);
    mb_addr a;
    char *why = NULL;
    if (!mb_parse_address(address, &d, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    if (role == GW_ADDR_TARGET && (a.table == MB_DI || a.table == MB_IR))
        return gw_invalid_address(err, address, "%s is read-only; write to coil or hr", mb_table_name(a.table));
    bool rtu = !strcmp(gw_json_str(config, "mode", "tcp"), "rtu");
    if (rtu && a.unit > 247) return gw_invalid_address(err, address, "an RTU unit id is 0 to 247");
    if (rtu && a.unit == 0 && role == GW_ADDR_SOURCE)
        return gw_invalid_address(err, address, "unit 0 is the RTU broadcast address; it can be written, not read");
    if (!rtu && a.unit > 247 && a.unit != 255) return gw_invalid_address(err, address, "a TCP unit id is 0 to 247 or 255");
    return true;
}

/* --------------------------------------------------------------- instance */

/* Frames at debug level, as hex */
static void trace(void *ctx, bool sent, const uint8_t *f, size_t n) {
    char hex[3 * 260 + 1];
    size_t k = 0;
    for (size_t i = 0; i < n && i < 260; i++) k += (size_t)snprintf(hex + k, sizeof hex - k, i ? " %02X" : "%02X", f[i]);
    hex[k] = 0;
    gw_conn_log(ctx, GW_LOG_DEBUG, "%s %s", sent ? ">>" : "<<", hex);
}

static void stop(void *p) {
    mbc *m = p;
    mbcl_close(m->cli);
    mbh_free(&m->holes);
    free(m);
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    mbc *m = calloc(1, sizeof *m);
    m->x = x;
    defaults_of(config, &m->d);
    m->max_regs = (int)gw_json_num(config, "max_registers", 125);
    m->max_bits = (int)gw_json_num(config, "max_bits", 2000);
    m->max_gap = (int)gw_json_num(config, "max_gap", 0);
    m->single_write = gw_json_bool(config, "single_write", true);
    m->mask_write = gw_json_bool(config, "mask_write", true);
    m->allow_raw = gw_json_bool(config, "allow_raw_requests", false);
    const cJSON *mif = cJSON_GetObjectItem(config, "max_in_flight");
    /* auto only where requests can be in flight: TCP without a delay before each request */
    m->auto_in_flight = cJSON_IsString(mif) && !strcmp(mif->valuestring, "auto") &&
                        strcmp(gw_json_str(config, "mode", "tcp"), "rtu") && gw_json_num(config, "request_delay_ms", 0) <= 0;
    m->ceiling = (int)gw_json_num(gw_conn_store(x), "in_flight_ceiling", 0);
    const char *mode = gw_json_str(config, "mode", "tcp");
    const char *parity = gw_json_str(config, "parity", "none");
    const char *rts = gw_json_str(config, "rts", "none");
    mbcl_opts o = {
        .rtu = !strcmp(mode, "rtu"),
        .host = gw_json_str(config, "host", ""),
        .port = (int)gw_json_num(config, "port", 502),
        .max_in_flight = m->auto_in_flight ? MBCL_MAX_IN_FLIGHT : (int)gw_json_num(config, "max_in_flight", 1),
        .auto_in_flight = m->auto_in_flight,
        .auto_ceiling = m->ceiling,
        .device = gw_json_str(config, "device", ""),
        .baud = (int)gw_json_num(config, "baud", 19200),
        .parity = !strcmp(parity, "even") ? 'E' : !strcmp(parity, "odd") ? 'O' : 'N',
        .data_bits = (int)gw_json_num(config, "data_bits", 8),
        .stop_bits = (int)gw_json_num(config, "stop_bits", 1),
        .rs485 = gw_json_bool(config, "rs485", false),
        .rts = !strcmp(rts, "high") ? 1 : !strcmp(rts, "low") ? -1 : 0,
        .rts_delay_us = (int)gw_json_num(config, "rts_delay_us", 0),
        .trace = gw_json_bool(config, "trace", false) ? trace : NULL,
        .trace_ctx = x,
        .broadcast_delay_ms = (int)gw_json_num(config, "broadcast_delay_ms", 100),
        .timeout_ms = (int)gw_json_num(config, "timeout_ms", 1000),
        .byte_timeout_ms = (int)gw_json_num(config, "byte_timeout_ms", 500),
        .request_delay_ms = (int)gw_json_num(config, "request_delay_ms", 0),
    };
    m->rtu = o.rtu;
    m->reconnect_after = (int)gw_json_num(config, "reconnect_after_timeouts", o.rtu ? 0 : 3);
    char *where = o.rtu ? strdup(o.device) : gw_printf("%s:%d", o.host, o.port);
    char why[256];
    m->cli = mbcl_connect(&o, why, sizeof why);
    if (!m->cli) {
        gw_fail(err, GW_E_IO, 0, "cannot connect to %s: %s", where, why);
        free(where);
        stop(m);
        return NULL;
    }
    if (m->auto_in_flight) mbcl_in_flight(m->cli, NULL, &m->ceiling); /* what it starts from: nothing learned yet */
    if (o.rtu) gw_conn_log(x, GW_LOG_INFO, "opened %s (%d baud)", where, o.baud);
    else if (m->auto_in_flight && o.request_delay_ms <= 0)
        gw_conn_log(x, GW_LOG_INFO, "connected to %s (requests in flight: auto, up to %d)", where,
                    m->ceiling > 0 ? m->ceiling : MBCL_MAX_IN_FLIGHT);
    else gw_conn_log(x, GW_LOG_INFO, "connected to %s (%d requests in flight)", where,
                     o.request_delay_ms > 0 ? 1 : o.max_in_flight < 1 ? 1 : o.max_in_flight);
    free(where);
    return m;
}

static int space_of(const mb_addr *a) { return a->unit * 16 + (int)a->table; }

static void bad(gw_value *v, const char *why) {
    gw_value_clear(v);
    gw_value_init(v, NULL, GW_Q_BAD);
    v->status_detail = strdup(why);
}

/* A read of one address that failed; the exceptions 1 to 3 mean the device does not have it. */
static void refused(mbc *m, gw_value *v, const mb_addr *a, int result) {
    char eb[128];
    bad(v, mbcl_strerror(result, eb, sizeof eb));
    v->refused = result >= MBCL_E_EXCEPTION(1) && result <= MBCL_E_EXCEPTION(3);
    if (v->refused) mbh_add(&m->holes, space_of(a), a->offset, a->offset + mb_count(a));
}

/* Track consecutive timeouts: degraded while they last; on TCP, reconnect after
 * reconnect_after of them (a half-open connection never recovers by itself).
 * Returns false when the connection was given up. */
static bool account(mbc *m, int rc) {
    if (rc != MBCL_E_TIMEOUT) {
        if (m->timeouts || m->degraded) {
            m->timeouts = 0;
            if (m->degraded) gw_conn_degraded(m->x, NULL);
            m->degraded = false;
        }
        return true;
    }
    m->timeouts++;
    if (m->reconnect_after && m->timeouts >= m->reconnect_after) {
        gw_conn_lost(m->x, "%d requests in a row timed out", m->timeouts);
        return false;
    }
    if (!m->degraded) {
        gw_conn_degraded(m->x, "requests time out");
        m->degraded = true;
    }
    return true;
}

/* Auto in flight: keep the ceiling the client learned in the store, so it survives restarts */
static void keep_ceiling(mbc *m) {
    int level, ceiling;
    mbcl_in_flight(m->cli, &level, &ceiling);
    if (ceiling == m->ceiling) return;
    gw_conn_log(m->x, GW_LOG_INFO, "requests in flight: the device copes with %d at most", ceiling);
    m->ceiling = ceiling;
    cJSON *st = gw_conn_store(m->x);
    cJSON_DeleteItemFromObject(st, "in_flight_ceiling");
    cJSON_AddNumberToObject(st, "in_flight_ceiling", ceiling);
    gw_conn_store_changed(m->x);
}

int mbk_run(mbc *m, mbcl_req *r, size_t n) {
    int rc = mbcl_run(m->cli, r, n);
    if (m->auto_in_flight) keep_ceiling(m);
    if (rc < 0) {
        char b[128];
        gw_conn_lost(m->x, "%s", mbcl_strerror(rc, b, sizeof b));
        return rc;
    }
    for (size_t i = 0; i < n; i++)
        if (!account(m, r[i].result)) return -ECONNABORTED;
    return 0;
}

bool mbk_conn_failed(mbc *m, int rc, gw_err *err) {
    (void)m;
    char b[128];
    const char *why = rc == -ECONNABORTED ? "requests keep timing out" : mbcl_strerror(rc, b, sizeof b);
    return gw_fail(err, GW_E_IO, 0, "%s", why);
}

static uint8_t read_fc(mb_table t) {
    return t == MB_COIL ? MBCL_FC_READ_COILS : t == MB_DI ? MBCL_FC_READ_DI : t == MB_HR ? MBCL_FC_READ_HR : MBCL_FC_READ_IR;
}

typedef struct {
    size_t index;
    mb_addr a;
} item;

static int cmp_item(const void *pa, const void *pb) {
    const item *a = pa, *b = pb;
    if (a->a.unit != b->a.unit) return a->a.unit - b->a.unit;
    if (a->a.table != b->a.table) return (int)a->a.table - (int)b->a.table;
    return a->a.offset - b->a.offset;
}

typedef struct {
    size_t i, j; /* items [i, j) */
    int start;
} batch;

static void decode_into(gw_value *v, const mb_addr *a, const uint16_t *regs) {
    gw_value_clear(v);
    gw_value_init(v, mb_decode(a, regs), GW_Q_GOOD);
}

/* The device refused a batch, but every address of it alone was answered: it does not have the
 * registers in between, so they are not read again. */
static void learn_gaps(mbc *m, const item *it, size_t n, const gw_value *out) {
    for (size_t i = 0; i < n; i++)
        if (out[it[i].index].quality == GW_Q_BAD) return;
    int end = it[0].a.offset + mb_count(&it[0].a);
    for (size_t i = 1; i < n; i++) {
        mbh_add(&m->holes, space_of(&it[i].a), end, it[i].a.offset);
        int e = it[i].a.offset + mb_count(&it[i].a);
        if (e > end) end = e;
    }
}

static bool read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    mbc *m = p;
    item *items = calloc(n ? n : 1, sizeof *items);
    for (size_t i = 0; i < n; i++) {
        char *why = NULL;
        items[i].index = i;
        if (!mb_parse_address(addresses[i], &m->d, &items[i].a, &why)) {
            gw_invalid_address(err, addresses[i], "%s", why);
            free(why);
            free(items);
            return false;
        }
    }
    qsort(items, n, sizeof *items, cmp_item);
    /* the batches: adjacent addresses of one unit and table, up to max_gap apart */
    batch *bs = calloc(n ? n : 1, sizeof *bs);
    mbcl_req *rq = calloc(n ? n : 1, sizeof *rq);
    size_t nb = 0, total = 0;
    for (size_t i = 0; i < n;) {
        const mb_addr *first = &items[i].a;
        int limit = mb_is_bit_table(first->table) ? m->max_bits : m->max_regs;
        int start = first->offset, end = first->offset + mb_count(first); /* exclusive */
        size_t j = i + 1;
        for (; j < n; j++) {
            const mb_addr *a = &items[j].a;
            int e = a->offset + mb_count(a);
            if (a->unit != first->unit || a->table != first->table || a->offset > end + m->max_gap ||
                (e > end ? e : end) - start > limit || mbh_hit(&m->holes, space_of(a), end, a->offset))
                break;
            if (e > end) end = e;
        }
        if (end - start > limit) { /* one value larger than a request may carry */
            for (size_t k = i; k < j; k++) bad(&out[items[k].index], "the value is larger than max_registers");
        } else {
            bs[nb] = (batch){i, j, start};
            rq[nb] = (mbcl_req){.unit = (uint8_t)first->unit, .fc = read_fc(first->table), .addr = (uint16_t)start,
                                .count = (uint16_t)(end - start)};
            total += (size_t)(end - start);
            nb++;
        }
        i = j;
    }
    uint16_t *regs = malloc((total ? total : 1) * sizeof *regs), *at = regs;
    for (size_t b = 0; b < nb; at += rq[b].count, b++) rq[b].regs = at;
    int rc = mbk_run(m, rq, nb);
    bool ok = rc >= 0 || mbk_conn_failed(m, rc, err);
    /* addresses of batches that drew an exception, read one by one */
    size_t nr = 0;
    mbcl_req *one = NULL;
    size_t *who = NULL;
    uint16_t *oregs = NULL;
    for (size_t b = 0; b < nb && ok; b++) {
        int r = rq[b].result;
        if (!r) {
            for (size_t k = bs[b].i; k < bs[b].j; k++)
                decode_into(&out[items[k].index], &items[k].a, rq[b].regs + (items[k].a.offset - bs[b].start));
        } else if (MBCL_IS_EXCEPTION(r) && bs[b].j - bs[b].i > 1) {
            if (!one) {
                one = calloc(n, sizeof *one);
                who = calloc(n, sizeof *who);
                oregs = malloc(n * 128 * sizeof *oregs);
            }
            for (size_t k = bs[b].i; k < bs[b].j; k++) {
                const mb_addr *a = &items[k].a;
                one[nr] = (mbcl_req){.unit = (uint8_t)a->unit, .fc = read_fc(a->table), .addr = (uint16_t)a->offset,
                                     .count = (uint16_t)mb_count(a), .regs = oregs + nr * 128};
                who[nr++] = k;
            }
        } else {
            for (size_t k = bs[b].i; k < bs[b].j; k++) refused(m, &out[items[k].index], &items[k].a, r);
        }
    }
    if (ok && nr) {
        rc = mbk_run(m, one, nr);
        if (rc < 0) ok = mbk_conn_failed(m, rc, err);
        for (size_t q = 0; q < nr && ok; q++) {
            const item *it = &items[who[q]];
            if (!one[q].result) decode_into(&out[it->index], &it->a, one[q].regs);
            else refused(m, &out[it->index], &it->a, one[q].result);
        }
        for (size_t b = 0; b < nb && ok; b++)
            if (rq[b].result >= MBCL_E_EXCEPTION(1) && rq[b].result <= MBCL_E_EXCEPTION(4)) learn_gaps(m, items + bs[b].i, bs[b].j - bs[b].i, out);
    }
    free(one);
    free(who);
    free(oregs);
    free(regs);
    free(rq);
    free(bs);
    free(items);
    return ok;
}

static bool write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    mbc *m = p;
    mb_addr a;
    char *why = NULL;
    if (!mb_parse_address(address, &m->d, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    if (a.table == MB_DI || a.table == MB_IR)
        return gw_invalid_address(err, address, "%s is read-only", mb_table_name(a.table));
    uint16_t regs[128];
    if (!mb_encode(&a, v->value, regs, err)) return false;
    if (a.has_bit) return mbk_write_bit(m, &a, regs[0] != 0, err);
    int n = mb_count(&a);
    if (a.table == MB_HR && n > MBCL_MAX_WRITE_REGS)
        return gw_invalid_address(err, address, "a write carries at most %d registers", MBCL_MAX_WRITE_REGS);
    bool single = gw_json_bool(options, "single_write", m->single_write);
    mbcl_req r = {.unit = (uint8_t)a.unit, .addr = (uint16_t)a.offset, .count = (uint16_t)n, .regs = regs};
    if (a.table == MB_COIL) {
        regs[0] = regs[0] ? 1 : 0;
        r.fc = single ? MBCL_FC_WRITE_COIL : MBCL_FC_WRITE_COILS;
        r.count = 1;
    } else {
        r.fc = single && n == 1 ? MBCL_FC_WRITE_REG : MBCL_FC_WRITE_REGS;
    }
    /* RTU unit 0 is a broadcast: every unit acts, none answers; the client waits
     * broadcast_delay_ms for the devices' turnaround instead of a reply. */
    int rc = mbk_run(m, &r, 1);
    if (rc < 0) return mbk_conn_failed(m, rc, err);
    if (!r.result) return true;
    char eb[128];
    return gw_fail(err, GW_E_IO, 0, "%s", mbcl_strerror(r.result, eb, sizeof eb));
}

const gw_conn_kind gw_kind_modbus = {
    .kind = "modbus",
    .device = true, .call_writes = mbk_call_writes,
    .offline_queue_key = "max_queue",
    .offline_queue_default = 0,
    .check_config = check_config,
    .validate_address = validate_address,
    .start = start,
    .stop = stop,
    .read = read_values,
    .write = write_value,
    .call = mbk_call,
};
