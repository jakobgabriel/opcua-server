/* The "unitronics" connector kind: Unitronics Vision and Samba controllers over PCOM/TCP, their open
 * protocol (own implementation).
 *
 * Addresses are "<operand><number>[.preset][:<type>]" (gw_unitronics.h). PCOM has no subscriptions:
 * routes and the unitronics-to-opcua bridge poll. A read of several addresses is batched: they are
 * grouped by operand, and neighbours (up to max_gap apart) are read with one request of at most
 * max_registers 16-bit units, or 255 bits. When the PLC refuses a batch or leaves it unanswered,
 * its addresses are read one by one.
 *
 * Timeouts degrade the connector and, after reconnect_after_timeouts in a row, end the connection;
 * the runtime reconnects with backoff. Whether the PLC runs is not known: none of the sources this
 * was written from tells how to ask. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gw_kind_unitronics.h"
#include "gw_util.h"

#define DEFAULT_PORT 20256
#define MAX_SILENT 5 /* addresses found unanswered in one read; each takes a timeout to find */

/* ------------------------------------------------------------------ config */

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    if (!*gw_json_str(config, "host", "")) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "pointer", "/host");
        cJSON_AddStringToObject(e, "message", "host is required");
        cJSON_AddItemToArray(errs, e);
    }
    return errs;
}

static bool parse(const char *address, un_addr *a, gw_err *err) {
    char *why = NULL;
    if (un_parse_address(address, a, &why)) return true;
    gw_invalid_address(err, address, "%s", why);
    free(why);
    return false;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    (void)config;
    un_addr a;
    if (!parse(address, &a, err)) return false;
    const char *why = role == GW_ADDR_TARGET ? un_why_readonly(&a) : NULL;
    return why ? gw_invalid_address(err, address, "%s", why) : true;
}

/* --------------------------------------------------------------- instance */

static void stop(void *p) {
    unc *f = p;
    if (f->fd >= 0) close(f->fd);
    free(f->where);
    free(f->host);
    free(f);
}

static int clamp(const cJSON *config, const char *key, int def, int lo, int hi) {
    double v = gw_json_num(config, key, def);
    return v < lo ? lo : v > hi ? hi : (int)v;
}

/* The first request: the PLC's identification, which goes to the log. */
static bool greet(unc *f, gw_err *err) {
    un_reply r;
    bool ok = false;
    int e = unc_exchange(f, un_id_request(f->tx, unc_next(f), f->unit), &ok, &r);
    if (e == ETIMEDOUT) return gw_fail(err, GW_E_IO, 0, "%s does not answer PCOM; check the port, the unit id, and that the socket is set to PCOM in VisiLogic", f->where);
    if (e == EPROTO || (!e && !ok)) return gw_fail(err, GW_E_IO, 0, "%s answers with something that is not PCOM; check the port", f->where);
    if (e) return gw_fail(err, GW_E_IO, 0, "%s: %s", f->where, strerror(e));
    char id[33];
    size_t n = r.len < sizeof id - 1 ? r.len : sizeof id - 1;
    for (size_t i = 0; i < n; i++) id[i] = r.data[i] >= ' ' && r.data[i] <= '~' ? (char)r.data[i] : '?';
    id[n] = 0;
    gw_conn_log(f->x, GW_LOG_INFO, "connected to %s, unit %d, identification '%s'", f->where, f->unit, id);
    return true;
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    unc *f = calloc(1, sizeof *f);
    f->x = x;
    f->fd = -1;
    f->timeout_ms = clamp(config, "timeout_ms", 1000, 1, 600000);
    f->max_registers = clamp(config, "max_registers", UN_MAX_UNITS, 2, UN_MAX_UNITS);
    f->max_gap = clamp(config, "max_gap", 8, 0, UN_MAX_BITS - 1);
    f->reconnect_after = clamp(config, "reconnect_after_timeouts", 3, 0, 1000000);
    f->unit = (uint8_t)clamp(config, "unit_id", 0, 0, 127);
    f->host = strdup(gw_json_str(config, "host", ""));
    f->port = clamp(config, "port", DEFAULT_PORT, 1, 65535);
    f->where = gw_printf("%s:%d", f->host, f->port);
    if (unc_open(f, err) && greet(f, err)) return f;
    stop(f);
    return NULL;
}

/* ------------------------------------------------------------------ reads */

static void bad(gw_value *v, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void bad(gw_value *v, const char *fmt, ...) {
    gw_value_clear(v);
    gw_value_init(v, NULL, GW_Q_BAD);
    va_list ap;
    va_start(ap, fmt);
    if (vasprintf(&v->status_detail, fmt, ap) < 0) v->status_detail = NULL;
    va_end(ap);
}

typedef struct {
    size_t index;
    un_addr a;
} item;

static int cmp_item(const void *pa, const void *pb) {
    const un_addr *a = &((const item *)pa)->a, *b = &((const item *)pb)->a;
    if (a->op != b->op) return a->op < b->op ? -1 : 1;
    if (a->preset != b->preset) return a->preset ? 1 : -1;
    return a->number < b->number ? -1 : a->number > b->number;
}

/* The items [it, it + n) with one request into out: 0, ETIMEDOUT, ECONNABORTED, ENOMSG (no answer to
 * this one) or EBADMSG (an answer without the values asked for). */
static int read_group(unc *f, const item *it, size_t n, gw_value *out) {
    int count = it[n - 1].a.number - it->a.number + 1;
    un_reply r;
    bool ok = false;
    int e = unc_request(f, un_read_request(f->tx, unc_next(f), f->unit, &it->a, it->a.number, count), true, &ok, &r);
    if (e) return e;
    if (!ok || !un_elements(&it->a, &r, f->values, count)) return EBADMSG;
    for (size_t i = 0; i < n; i++) {
        gw_value *v = &out[it[i].index];
        gw_value_clear(v);
        gw_value_init(v, un_decode(&it[i].a, f->values[it[i].a.number - it->a.number]), GW_Q_GOOD);
    }
    return 0;
}

static void read_failed(gw_value *v, int e) {
    if (e == ETIMEDOUT) return bad(v, "the PLC did not answer in time");
    if (e == ECANCELED) return bad(v, "not asked for this time: the PLC left too many addresses unanswered");
    bad(v, e == ENOMSG ? "the PLC does not answer for this address; it may not have this operand"
                       : "the PLC answered without a value; it may not have this operand");
    v->refused = true;
}

/* How many of the items from it on go into one read. */
static size_t group_of(const unc *f, const item *it, size_t n) {
    int units = un_units(&it->a), max = units ? f->max_registers / units : UN_MAX_BITS;
    size_t j = 1;
    while (j < n && un_same_area(&it->a, &it[j].a) && it[j].a.number <= it[j - 1].a.number + 1 + f->max_gap && it[j].a.number - it->a.number < max) j++;
    return j;
}

static bool read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    unc *f = p;
    item *items = calloc(n ? n : 1, sizeof *items);
    for (size_t i = 0; i < n; i++) {
        items[i].index = i;
        if (!parse(addresses[i], &items[i].a, err)) {
            free(items);
            return false;
        }
    }
    qsort(items, n, sizeof *items, cmp_item);
    int silent = 0;
    for (size_t i = 0; i < n && !f->lost;) {
        size_t m = group_of(f, items + i, n - i);
        int e = silent < MAX_SILENT ? read_group(f, items + i, m, out) : ECANCELED;
        bool alone = (e == EBADMSG || e == ENOMSG) && m > 1; /* read the addresses one by one */
        silent += e == ENOMSG && m == 1;
        for (; m && !f->lost; m--, i++) {
            if (alone) {
                e = silent < MAX_SILENT ? read_group(f, items + i, 1, out) : ECANCELED;
                silent += e == ENOMSG;
            }
            if (e) read_failed(&out[items[i].index], e);
        }
    }
    free(items);
    return f->lost ? gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost") : true;
}

/* A write goes out once: the PLC may have done the first one before the connection broke. */
static bool write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    (void)options;
    unc *f = p;
    un_addr a;
    uint32_t raw;
    if (!parse(address, &a, err)) return false;
    const char *ro = un_why_readonly(&a);
    if (ro) return gw_invalid_address(err, address, "%s", ro);
    if (!un_encode(&a, v->value, &raw, err)) return false;
    un_reply r;
    bool ok = false;
    int e = unc_request(f, un_write_request(f->tx, unc_next(f), f->unit, &a, raw), false, &ok, &r);
    if (e == ETIMEDOUT) return gw_fail(err, GW_E_IO, 0, "the PLC did not confirm the write in time; it may have done it");
    if (e == ENOMSG) return gw_fail(err, GW_E_IO, 0, "the PLC does not answer a write to %s; it may not have this operand", address);
    if (e) return gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost");
    if (!ok || r.len) return gw_fail(err, GW_E_IO, 0, "the PLC did not confirm the write to %s", address);
    return true;
}

const gw_conn_kind gw_kind_unitronics = {
    .kind = "unitronics",
    .device = true,
    .offline_queue_key = "max_queue",
    .offline_queue_default = 0,
    .check_config = check_config,
    .validate_address = validate_address,
    .start = start,
    .stop = stop,
    .read = read_values,
    .write = write_value,
};
