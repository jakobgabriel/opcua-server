/* The "modbus" connector kind: Modbus TCP and RTU masters (libmodbus).
 *
 * Addresses are "[<unit>/]<table>/<offset>[:<type>[:<order>]]" (gw_modbus.h).
 * Modbus has no subscriptions: routes from a modbus source poll it
 * (poll_interval_ms per route). A read of several addresses is batched: the
 * addresses are grouped by unit and table and adjacent ones (up to max_gap
 * apart) are read with one request of at most max_registers / max_bits. When a
 * batched request draws a Modbus exception the addresses are read one by one,
 * so one bad address does not fail its neighbours.
 *
 * Errors: a Modbus exception, a CRC error or a timeout makes the affected values
 * bad; anything else (connection reset, refused, closed) is a lost connection,
 * which the runtime retries with backoff. */
#define _GNU_SOURCE
#include <errno.h>
#include <modbus.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gw_conn.h"
#include "gw_modbus.h"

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
    return errs;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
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

typedef struct {
    gw_conn_ctx *x;
    modbus_t *mb;
    mb_defaults d;
    cJSON *config;
    int max_regs, max_bits, max_gap;
    bool single_write, rtu;
    int request_delay_us;
    int timeouts, reconnect_after; /* consecutive timeouts; reconnect after that many (0: never) */
    bool degraded;
} mbc;

/* Per-value failures (exception, CRC, timeout) versus a lost connection. */
static bool per_value_error(int e) { return e > MODBUS_ENOBASE || e == ETIMEDOUT || e == EINVAL; }

static void stop(void *p) {
    mbc *m = p;
    if (m->mb) {
        modbus_close(m->mb);
        modbus_free(m->mb);
    }
    cJSON_Delete(m->config);
    free(m);
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    mbc *m = calloc(1, sizeof *m);
    m->x = x;
    m->config = cJSON_Duplicate(config, true);
    defaults_of(m->config, &m->d);
    m->max_regs = (int)gw_json_num(config, "max_registers", 125);
    m->max_bits = (int)gw_json_num(config, "max_bits", 2000);
    m->max_gap = (int)gw_json_num(config, "max_gap", 0);
    m->single_write = gw_json_bool(config, "single_write", true);
    const char *mode = gw_json_str(config, "mode", "tcp");
    m->rtu = !strcmp(mode, "rtu");
    m->request_delay_us = (int)gw_json_num(config, "request_delay_ms", 0) * 1000;
    m->reconnect_after = (int)gw_json_num(config, "reconnect_after_timeouts", m->rtu ? 0 : 3);
    char *where;
    if (!strcmp(mode, "rtu")) {
        const char *parity = gw_json_str(config, "parity", "none");
        char par = !strcmp(parity, "even") ? 'E' : !strcmp(parity, "odd") ? 'O' : 'N';
        const char *dev = gw_json_str(config, "device", "");
        m->mb = modbus_new_rtu(dev, (int)gw_json_num(config, "baud", 19200), par,
                               (int)gw_json_num(config, "data_bits", 8), (int)gw_json_num(config, "stop_bits", 1));
        where = strdup(dev);
    } else {
        const char *host = gw_json_str(config, "host", "");
        int port = (int)gw_json_num(config, "port", 502);
        char ps[16];
        snprintf(ps, sizeof ps, "%d", port);
        m->mb = modbus_new_tcp_pi(host, ps);
        where = gw_printf("%s:%d", host, port);
    }
    if (!m->mb) {
        gw_fail(err, GW_E_PERMANENT, 0, "invalid Modbus settings for %s: %s", where, modbus_strerror(errno));
        free(where);
        stop(m);
        return NULL;
    }
    int t = (int)gw_json_num(config, "timeout_ms", 1000);
    modbus_set_response_timeout(m->mb, (uint32_t)(t / 1000), (uint32_t)(t % 1000) * 1000);
    const cJSON *bt = cJSON_GetObjectItem(config, "byte_timeout_ms");
    if (cJSON_IsNumber(bt)) {
        int b = bt->valueint;
        modbus_set_byte_timeout(m->mb, (uint32_t)(b / 1000), (uint32_t)(b % 1000) * 1000);
    }
    if (modbus_connect(m->mb) != 0) {
        gw_fail(err, GW_E_IO, 0, "cannot connect to %s: %s", where, modbus_strerror(errno));
        free(where);
        stop(m);
        return NULL;
    }
    if (m->rtu && gw_json_bool(config, "rs485", false) && modbus_rtu_set_serial_mode(m->mb, MODBUS_RTU_RS485) != 0) {
        gw_fail(err, GW_E_PERMANENT, 0, "%s does not support RS-485 mode: %s", where, modbus_strerror(errno));
        free(where);
        stop(m);
        return NULL;
    }
    gw_conn_log(x, GW_LOG_INFO, "connected to %s", where);
    free(where);
    return m;
}


static void bad(gw_value *v, const char *why) {
    gw_value_clear(v);
    gw_value_init(v, NULL, GW_Q_BAD);
    v->status_detail = strdup(why);
}

/* One request: count coils/inputs or registers from (unit, table, offset).
 * Returns 0, or the errno. Bits are returned one per uint16. */
static int select_unit(mbc *m, int unit) {
    if (m->request_delay_us) usleep((useconds_t)m->request_delay_us);
    return modbus_set_slave(m->mb, unit) == 0 ? 0 : EINVAL;
}

/* Track consecutive timeouts: degraded while they last; on TCP, reconnect after
 * reconnect_after of them (a half-open connection never recovers by itself).
 * Returns false when the connection was given up. */
static bool account(mbc *m, int e) {
    if (e != ETIMEDOUT) {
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
        char *why = gw_printf("requests time out");
        gw_conn_degraded(m->x, why);
        free(why);
        m->degraded = true;
    }
    return true;
}

static int request(mbc *m, int unit, mb_table t, int offset, int count, uint16_t *out) {
    if (select_unit(m, unit)) return EINVAL;
    int rc;
    if (mb_is_bit_table(t)) {
        uint8_t bits[2000];
        rc = t == MB_COIL ? modbus_read_bits(m->mb, offset, count, bits)
                          : modbus_read_input_bits(m->mb, offset, count, bits);
        if (rc >= 0)
            for (int i = 0; i < count; i++) out[i] = bits[i];
    } else {
        rc = t == MB_HR ? modbus_read_registers(m->mb, offset, count, out)
                        : modbus_read_input_registers(m->mb, offset, count, out);
    }
    int e = rc >= 0 ? 0 : errno ? errno : EIO;
    if (e == ETIMEDOUT || e == EMBBADCRC || e == EMBBADDATA) modbus_flush(m->mb); /* drop a late reply */
    if (!e || per_value_error(e)) {
        if (!account(m, e)) return ECONNABORTED;
    }
    return e;
}

/* A communication error that ends the connection (ECONNABORTED: account() already gave it up). */
static bool conn_failed(mbc *m, int e, gw_err *err) {
    const char *why = e == ECONNABORTED ? "requests keep timing out" : modbus_strerror(e);
    if (e != ECONNABORTED) gw_conn_lost(m->x, "%s", why);
    gw_fail(err, GW_E_IO, 0, "%s", why);
    return false;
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
    uint16_t buf[2000];
    bool ok = true;
    for (size_t i = 0; i < n && ok;) {
        /* the batch [i, j) */
        const mb_addr *first = &items[i].a;
        int limit = mb_is_bit_table(first->table) ? m->max_bits : m->max_regs;
        int start = first->offset, end = first->offset + mb_count(first); /* exclusive */
        size_t j = i + 1;
        for (; j < n; j++) {
            const mb_addr *a = &items[j].a;
            int e = a->offset + mb_count(a);
            if (a->unit != first->unit || a->table != first->table || a->offset > end + m->max_gap ||
                (e > end ? e : end) - start > limit)
                break;
            if (e > end) end = e;
        }
        if (end - start > limit) { /* one value larger than a request may carry */
            for (size_t k = i; k < j; k++) bad(&out[items[k].index], "the value is larger than max_registers");
            i = j;
            continue;
        }
        int e = request(m, first->unit, first->table, start, end - start, buf);
        if (!e) {
            for (size_t k = i; k < j; k++) {
                gw_value *v = &out[items[k].index];
                gw_value_clear(v);
                gw_value_init(v, mb_decode(&items[k].a, buf + (items[k].a.offset - start)), GW_Q_GOOD);
            }
        } else if (!per_value_error(e)) {
            ok = conn_failed(m, e, err);
        } else if (j - i > 1 && e > MODBUS_ENOBASE && e != EMBBADCRC && e != EMBBADDATA) {
            /* an exception for the batch: read the addresses one by one */
            for (size_t k = i; k < j && ok; k++) {
                const mb_addr *a = &items[k].a;
                gw_value *v = &out[items[k].index];
                int e1 = request(m, a->unit, a->table, a->offset, mb_count(a), buf);
                if (!e1) {
                    gw_value_clear(v);
                    gw_value_init(v, mb_decode(a, buf), GW_Q_GOOD);
                } else if (per_value_error(e1)) {
                    bad(v, modbus_strerror(e1));
                } else {
                    ok = conn_failed(m, e1, err);
                }
            }
        } else {
            for (size_t k = i; k < j; k++) bad(&out[items[k].index], modbus_strerror(e));
        }
        i = j;
    }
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
    int n = mb_count(&a);
    bool single = gw_json_bool(options, "single_write", m->single_write);
    if (select_unit(m, a.unit))
        return gw_invalid_address(err, address, "unit %d is not valid for this connection", a.unit);
    /* RTU broadcast: every unit acts, none answers. libmodbus still waits for a reply,
     * so wait only broadcast_delay_ms (the turnaround the devices need) and take the
     * timeout as done. */
    bool broadcast = m->rtu && a.unit == 0;
    uint32_t to_s = 0, to_us = 0;
    if (broadcast) {
        modbus_get_response_timeout(m->mb, &to_s, &to_us);
        int bd = (int)gw_json_num(m->config, "broadcast_delay_ms", 100);
        modbus_set_response_timeout(m->mb, (uint32_t)(bd / 1000), (uint32_t)(bd % 1000) * 1000);
    }
    int rc;
    if (a.table == MB_COIL) {
        uint8_t bit = regs[0] ? 1 : 0;
        rc = single ? modbus_write_bit(m->mb, a.offset, bit) : modbus_write_bits(m->mb, a.offset, 1, &bit);
    } else {
        rc = single && n == 1 ? modbus_write_register(m->mb, a.offset, regs[0])
                              : modbus_write_registers(m->mb, a.offset, n, regs);
    }
    int e = rc >= 0 ? 0 : errno ? errno : EIO;
    if (broadcast) {
        modbus_set_response_timeout(m->mb, to_s, to_us);
        if (e == ETIMEDOUT) {
            modbus_flush(m->mb);
            return true;
        }
    }
    if (e == ETIMEDOUT || e == EMBBADCRC || e == EMBBADDATA) modbus_flush(m->mb);
    if (!e || per_value_error(e)) {
        if (!account(m, e)) return conn_failed(m, ECONNABORTED, err);
        if (!e) return true;
        return gw_fail(err, GW_E_IO, 0, "%s", modbus_strerror(e));
    }
    return conn_failed(m, e, err);
}

const gw_conn_kind gw_kind_modbus = {
    .kind = "modbus",
    .offline_queue_key = "max_queue",
    .offline_queue_default = 0,
    .check_config = check_config,
    .validate_address = validate_address,
    .start = start,
    .stop = stop,
    .read = read_values,
    .write = write_value,
};
