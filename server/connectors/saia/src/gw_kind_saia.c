/* The "saia" connector kind: Saia PCD controllers (PCD1, PCD2, PCD3, PCD7) over Ether-S-Bus, their
 * native protocol on UDP (own implementation). A PCD that is an S-Bus gateway also reaches the
 * stations behind it, by their station number.
 *
 * Addresses are "<medium><number>[:<type>]" (gw_saia.h). S-Bus has no subscriptions: routes and the
 * saia-to-opcua bridge poll. A read of several addresses is batched: they are grouped by medium, and
 * neighbours (up to max_gap apart) are read with one request of at most 32 elements, or 128 bits.
 * When the PLC refuses a batch, its addresses are read one by one.
 *
 * Reads are repeated when no answer comes (retries), writes are not: a write that comes late could
 * undo what the PLC program did since. Timeouts degrade the connector and, after
 * reconnect_after_timeouts in a row, end the connection; the runtime reconnects with backoff. The
 * CPU's status is read every status_interval_ms: in STOP and HALT the connector is degraded and
 * values are uncertain. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gw_kind_saia.h"
#include "gw_util.h"

#define DEFAULT_PORT 5050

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

static bool parse(const char *address, sb_addr *a, gw_err *err) {
    char *why = NULL;
    if (sb_parse_address(address, a, &why)) return true;
    gw_invalid_address(err, address, "%s", why);
    free(why);
    return false;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    (void)config;
    sb_addr a;
    if (!parse(address, &a, err)) return false;
    const char *why = role == GW_ADDR_TARGET ? sb_why_readonly(&a) : NULL;
    return why ? gw_invalid_address(err, address, "%s", why) : true;
}

/* --------------------------------------------------------------- instance */

static void stop(void *p) {
    sbc *f = p;
    if (f->fd >= 0) close(f->fd);
    free(f->where);
    free(f->host);
    free(f->degraded_for);
    free(f);
}

static const char *status_text(int s) {
    switch (s) {
    case 'R': return "RUN";
    case 'C': return "conditional RUN";
    case 'S': return "STOP";
    case 'H': return "HALT";
    }
    return "an unknown state; taken as running";
}

/* false: no answer. A PLC that refuses the request counts as answered, its state unknown. */
static bool read_status(sbc *f, bool now) {
    if (!now && (f->status_interval_ms <= 0 || (f->status_at && gw_mono_ms() - f->status_at < f->status_interval_ms))) return true;
    f->status_at = gw_mono_ms();
    sb_result res;
    sb_reply r;
    if (sbc_exchange(f, sb_request(f->tx, sbc_next(f), f->station, SB_CMD_STATUS), f->retries, &res, &r, NULL)) return false;
    int s = res == SB_DATA && r.len == 1 && r.data[0] && strchr("RCSH", r.data[0]) ? r.data[0] : 0;
    if (s != f->status) {
        gw_conn_log(f->x, GW_LOG_INFO, "the PLC's CPU is in %s", status_text(s));
        gw_conn_addresses_changed(f->x);
        f->status = s;
    }
    sbc_update_state(f);
    return true;
}

static int plc_state(void *p) {
    sbc *f = p;
    if (!read_status(f, true)) return -1;
    return f->status == 'S' ? GW_PLC_PROGRAM : f->status == 'H' ? GW_PLC_FAULT : f->status ? 0 : GW_PLC_UNKNOWN;
}

static int clamp(const cJSON *config, const char *key, int def, int lo, int hi) {
    double v = gw_json_num(config, key, def);
    return v < lo ? lo : v > hi ? hi : (int)v;
}

/* The first request: the station number. Without one configured it goes to station 255, which the
 * PLC at the address answers with its own. */
static bool greet(sbc *f, bool ask_station, gw_err *err) {
    sb_result res;
    sb_reply r;
    char *why = NULL;
    int e = sbc_exchange(f, sb_request(f->tx, sbc_next(f), f->station, SB_CMD_STATION), f->retries, &res, &r, &why);
    if (e == ETIMEDOUT)
        gw_fail(err, GW_E_IO, 0, "no Ether-S-Bus answer from %s; check the address%s", f->where,
                ask_station ? ", or set station: not every PCD tells its number" : " and the station number");
    else if (e) gw_fail(err, GW_E_IO, 0, "%s: %s", f->where, why ? why : strerror(e));
    free(why);
    if (e) return false;
    if (!ask_station) return true; /* any answer will do */
    if (res != SB_DATA || r.len != 1 || r.data[0] == SB_ANY_STATION)
        return gw_fail(err, GW_E_IO, 0, "%s does not tell its station number; set station", f->where);
    f->station = r.data[0];
    return true;
}

/* The CPU type and firmware version, for the log. */
static void log_identity(sbc *f) {
    sb_result res;
    sb_reply r;
    char id[9] = "";
    int e = sbc_exchange(f, sb_request(f->tx, sbc_next(f), f->station, SB_CMD_FIRMWARE), f->retries, &res, &r, NULL);
    if (!e && res == SB_DATA && r.len >= 8) memcpy(id, r.data, 8);
    for (char *c = id; *c; c++)
        if (*c < ' ' || *c > '~') *c = '?';
    gw_conn_log(f->x, GW_LOG_INFO, "connected to %s, station %d%s%.5s%s%s", f->where, f->station, *id ? ", CPU " : "", id, *id ? ", firmware " : "",
                *id ? id + 5 : "");
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    sbc *f = calloc(1, sizeof *f);
    f->x = x;
    f->fd = -1;
    f->starting = true;
    f->timeout_ms = clamp(config, "timeout_ms", 1000, 1, 600000);
    f->retries = clamp(config, "retries", 1, 0, 10);
    f->max_registers = clamp(config, "max_registers", 32, 1, 32);
    f->max_gap = clamp(config, "max_gap", 8, 0, 127);
    f->reconnect_after = clamp(config, "reconnect_after_timeouts", 3, 0, 1000000);
    f->status_interval_ms = clamp(config, "status_interval_ms", 5000, 0, 86400000);
    bool ask_station = !cJSON_GetObjectItem(config, "station");
    f->station = (uint8_t)clamp(config, "station", SB_ANY_STATION, 0, SB_ANY_STATION);
    f->host = strdup(gw_json_str(config, "host", ""));
    f->port = clamp(config, "port", DEFAULT_PORT, 1, 65535);
    f->where = gw_printf("%s:%d", f->host, f->port);
    bool ok = sbc_open(f, err) && greet(f, ask_station, err);
    if (ok) {
        log_identity(f);
        read_status(f, false);
        if (f->lost) ok = gw_fail(err, GW_E_IO, 0, "%s: the PLC stopped answering", f->where);
    }
    if (!ok) {
        stop(f);
        return NULL;
    }
    f->starting = false;
    return f;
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
    sb_addr a;
} item;

static int cmp_item(const void *pa, const void *pb) {
    const sb_addr *a = &((const item *)pa)->a, *b = &((const item *)pb)->a;
    if (a->m != b->m) return a->m < b->m ? -1 : 1;
    if (a->db != b->db) return a->db < b->db ? -1 : 1;
    return a->number < b->number ? -1 : a->number > b->number;
}

#define WRONG_ANSWER (-1) /* beside the PLC's codes */

/* The items [it, it + n) with one request into out: 0, ETIMEDOUT, ECONNABORTED, or EBADMSG with *error. */
static int read_group(sbc *f, const item *it, size_t n, gw_value *out, int *error) {
    int count = it[n - 1].a.number - it->a.number + 1;
    sb_result res;
    sb_reply r;
    int e = sbc_exchange(f, sb_read_request(f->tx, sbc_next(f), f->station, &it->a, it->a.number, count), f->retries, &res, &r, NULL);
    if (e) return e;
    if (res == SB_ACK && r.code) {
        *error = r.code;
        return EBADMSG;
    }
    if (res != SB_DATA || !sb_elements(&it->a, r.data, r.len, f->values, count)) {
        *error = WRONG_ANSWER;
        return EBADMSG;
    }
    bool stopped = sbc_stopped(f);
    for (size_t i = 0; i < n; i++) {
        gw_value *v = &out[it[i].index];
        gw_value_clear(v);
        gw_value_init(v, sb_decode(&it[i].a, f->values[it[i].a.number - it->a.number]), stopped ? GW_Q_UNCERTAIN : GW_Q_GOOD);
        if (stopped) v->status_detail = gw_printf("the PLC's CPU is in %s", status_text(f->status));
    }
    return 0;
}

static void read_failed(gw_value *v, int e, int error) {
    if (e == ETIMEDOUT) return bad(v, "the PLC did not answer in time");
    if (error == WRONG_ANSWER) return bad(v, "the PLC answered with something else than the values asked for");
    bad(v, "the PLC refused the read: %s (code %d)", sb_error_text(error), error);
    v->refused = error == 1;
}

/* How many of the items from it on go into one read. */
static size_t group_of(const sbc *f, const item *it, size_t n) {
    int max = it->a.m->bit ? sb_max_items(&it->a) : f->max_registers;
    size_t j = 1;
    while (j < n && sb_same_area(&it->a, &it[j].a) && it[j].a.number <= it[j - 1].a.number + 1 + f->max_gap && it[j].a.number - it->a.number < max) j++;
    return j;
}

static bool read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    sbc *f = p;
    item *items = calloc(n ? n : 1, sizeof *items);
    for (size_t i = 0; i < n; i++) {
        items[i].index = i;
        if (!parse(addresses[i], &items[i].a, err)) {
            free(items);
            return false;
        }
    }
    read_status(f, false);
    qsort(items, n, sizeof *items, cmp_item);
    for (size_t i = 0; i < n && !f->lost;) {
        size_t m = group_of(f, items + i, n - i);
        int error = 0, e = read_group(f, items + i, m, out, &error);
        bool alone = e == EBADMSG && error == 1 && m > 1; /* refused: read the addresses one by one */
        for (; m && !f->lost; m--, i++) {
            if (alone) e = read_group(f, items + i, 1, out, &error);
            if (e) read_failed(&out[items[i].index], e, error);
        }
    }
    free(items);
    return f->lost ? gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost") : true;
}

static bool write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    (void)options;
    sbc *f = p;
    sb_addr a;
    uint32_t raw;
    if (!parse(address, &a, err)) return false;
    const char *ro = sb_why_readonly(&a);
    if (ro) return gw_invalid_address(err, address, "%s", ro);
    if (!sb_encode(&a, v->value, &raw, err)) return false;
    sb_result res;
    sb_reply r;
    int e = sbc_exchange(f, sb_write_request(f->tx, sbc_next(f), f->station, &a, raw), 0, &res, &r, NULL);
    if (e == ETIMEDOUT) return gw_fail(err, GW_E_IO, 0, "the PLC did not confirm the write in time; it may have done it");
    if (e) return gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost");
    if (res != SB_ACK) return gw_fail(err, GW_E_IO, 0, "the PLC did not confirm the write to %s", address);
    if (r.code) return gw_fail(err, GW_E_IO, 0, "the PLC refused the write to %s: %s (code %d)", address, sb_error_text(r.code), r.code);
    return true;
}

const gw_conn_kind gw_kind_saia = {
    .kind = "saia",
    .device = true, .plc_state = plc_state,
    .offline_queue_key = "max_queue",
    .offline_queue_default = 0,
    .check_config = check_config,
    .validate_address = validate_address,
    .start = start,
    .stop = stop,
    .read = read_values,
    .write = write_value,
};
