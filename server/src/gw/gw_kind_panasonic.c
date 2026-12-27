/* The "panasonic" connector kind: Panasonic FP PLCs (FP7, FP0H, FP-XH, FP0R, FP-X, FP-Sigma, FP2) over
 * MEWTOCOL-COM, the ASCII protocol of their computer link, on Ethernet, TCP or UDP (own
 * implementation). PLCs with serial ports only are reached through a serial device server.
 *
 * Addresses are "<device><number>[.<bit>][:<type>[:<order>]]" (gw_panasonic.h). MEWTOCOL-COM has no
 * subscriptions: routes and the panasonic-to-opcua bridge poll. A read of several addresses is
 * batched: they are grouped by device and neighbours (up to max_gap apart) are read with one
 * command of at most max_words words, relays as words of 16; timer and counter contacts eight at a
 * time. When the PLC refuses a batch, its addresses are read one by one, so one bad address does
 * not fail the rest. With frame "auto" the start tries the long expansion frames.
 *
 * An error reply makes the values concerned bad; timeouts degrade the connector and, after
 * reconnect_after_timeouts in a row, end the connection; a closed socket ends it at once, and the
 * runtime reconnects with backoff. The operating mode and the self-diagnostic error (RT) are read
 * every status_interval_ms: in PROG the connector is degraded and values are uncertain; with an
 * error it is degraded and values stay good. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gw_kind_panasonic.h"
#include "gw_util.h"

#define DEFAULT_PORT 9094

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

static bool parse(const char *address, const char *order, mw_addr *a, gw_err *err) {
    char *why = NULL;
    if (mw_parse_address(address, order, a, &why)) return true;
    gw_invalid_address(err, address, "%s", why);
    free(why);
    return false;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    mw_addr a;
    if (!parse(address, gw_json_str(config, "byte_order", "cdab"), &a, err)) return false;
    const char *why = role == GW_ADDR_TARGET ? mw_why_readonly(&a) : NULL;
    return why ? gw_invalid_address(err, address, "%s", why) : true;
}

/* --------------------------------------------------------------- instance */

static void stop(void *p) {
    mwc *f = p;
    if (f->fd >= 0) close(f->fd);
    cJSON_Delete(f->config);
    free(f->where);
    free(f->host);
    free(f->degraded_for);
    free(f);
}

/* false: no answer. A PLC that does not know RT counts as answered, its mode unknown. */
static bool read_status(mwc *f, bool now) {
    if (!now && (f->status_interval_ms <= 0 || (f->status_at && gw_mono_ms() - f->status_at < f->status_interval_ms))) return true;
    f->status_at = gw_mono_ms();
    mw_result res;
    mw_reply r;
    if (mwc_request(f, "RT", &res, &r)) return false;
    bool run;
    uint32_t error = 0;
    int mode = res == MW_OK && mw_status(r.data, r.len, &run, &error) ? run : -1;
    if (mode != f->mode) {
        gw_conn_log(f->x, GW_LOG_INFO, "the PLC is in %s", mode < 0 ? "an unknown mode; taken as running" : mode ? "RUN" : "PROG");
        gw_conn_addresses_changed(f->x);
        f->mode = mode;
    }
    if (error != f->error) {
        if (error) gw_conn_log(f->x, GW_LOG_WARN, "the PLC reports self-diagnostic error %u", error);
        else gw_conn_log(f->x, GW_LOG_INFO, "the PLC's error is cleared");
        f->error = error;
    }
    mwc_update_state(f);
    return true;
}

/* The self-diagnostic error does not tell whether it stops the PLC, so it is no GW_PLC_FAULT; one
 * that does shows in the mode. */
static int plc_state(void *p) {
    mwc *f = p;
    return !read_status(f, true) ? -1 : f->mode < 0 ? GW_PLC_UNKNOWN : f->mode ? 0 : GW_PLC_PROGRAM;
}

static int clamp(const cJSON *config, const char *key, int def, int lo, int hi) {
    double v = gw_json_num(config, key, def);
    return v < lo ? lo : v > hi ? hi : (int)v;
}

/* The first command, RT. No answer means that nothing speaks MEWTOCOL-COM there. With frame "auto"
 * it goes out as a standard frame, which every FP takes, and again as an expansion frame. */
static bool greet(mwc *f, gw_err *err) {
    const char *frame = gw_json_str(f->config, "frame", "auto");
    mw_result res;
    mw_reply r;
    char *why = NULL;
    f->ext = !strcmp(frame, "expansion");
    int e = mwc_exchange(f, "RT", &res, &r, &why);
    if (e == ETIMEDOUT)
        gw_fail(err, GW_E_IO, 0, "no MEWTOCOL-COM answer from %s over %s; check the station number and that the PLC's connection is set to MEWTOCOL-COM",
                f->where, f->udp ? "UDP" : "TCP");
    else if (e) gw_fail(err, GW_E_IO, 0, "%s: %s", f->where, why ? why : strerror(e));
    else if (res == MW_INVALID) gw_fail(err, GW_E_IO, 0, "%s: the answer is not MEWTOCOL-COM, or from another station", f->where);
    free(why);
    if (e || res == MW_INVALID) return false;
    if (strcmp(frame, "auto")) return true;
    f->ext = true;
    e = mwc_exchange(f, "RT", &res, &r, &why);
    free(why);
    f->ext = !e && res == MW_OK;
    return !e || mwc_open(f, err); /* a PLC that does not know them may also close the connection */
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    mwc *f = calloc(1, sizeof *f);
    f->x = x;
    f->fd = -1;
    f->starting = true;
    f->mode = -1;
    f->config = cJSON_Duplicate(config, true);
    f->order = gw_json_str(f->config, "byte_order", "cdab");
    f->udp = !strcmp(gw_json_str(config, "transport", "tcp"), "udp");
    f->timeout_ms = clamp(config, "timeout_ms", 1000, 1, 600000);
    f->station = clamp(config, "station", 1, 0, 99);
    f->max_words = clamp(config, "max_words", MW_EXT_WORDS, 1, MW_EXT_WORDS);
    f->max_gap = clamp(config, "max_gap", 0, 0, MW_EXT_WORDS);
    f->reconnect_after = clamp(config, "reconnect_after_timeouts", 3, 0, 1000000);
    f->status_interval_ms = clamp(config, "status_interval_ms", 5000, 0, 86400000);
    f->host = strdup(gw_json_str(config, "host", ""));
    f->port = clamp(config, "port", DEFAULT_PORT, 1, 65535);
    f->where = gw_printf("%s:%d", f->host, f->port);
    if (!mwc_open(f, err)) {
        stop(f);
        return NULL;
    }
    if (!greet(f, err)) {
        stop(f);
        return NULL;
    }
    gw_conn_log(x, GW_LOG_INFO, "connected to %s (MEWTOCOL-COM over %s, %s frames)", f->where, f->udp ? "UDP" : "TCP", f->ext ? "expansion" : "standard");
    read_status(f, false);
    if (f->lost) {
        gw_fail(err, GW_E_IO, 0, "%s: the PLC stopped answering", f->where);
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
    mw_addr a;
    uint32_t start;
    int count;
} item;

static int cmp_item(const void *pa, const void *pb) {
    const item *a = pa, *b = pb;
    if (a->a.dev->group != b->a.dev->group) return a->a.dev->group < b->a.dev->group ? -1 : 1;
    if (a->a.dev->area != b->a.dev->area) return a->a.dev->area < b->a.dev->area ? -1 : 1;
    return a->start < b->start ? -1 : a->start > b->start;
}

/* EBADMSG: the PLC's error is in *error, or one of these */
#define WRONG_ANSWER 100
#define TOO_LONG 101

/* f->cmd, sent: 0 with *r, ETIMEDOUT, ECONNABORTED, or EBADMSG. */
static int ask(mwc *f, mw_reply *r, int *error) {
    mw_result res;
    int e = mwc_request(f, f->cmd, &res, r);
    if (e || res == MW_OK) return e;
    *error = res == MW_ERROR ? r->error : WRONG_ANSWER;
    return EBADMSG;
}

static int wrong(mwc *f, int *error) {
    f->stale = true;
    *error = WRONG_ANSWER;
    return EBADMSG;
}

static void set_value(mwc *f, gw_value *v, cJSON *j) {
    gw_value_clear(v);
    gw_value_init(v, j, f->mode ? GW_Q_GOOD : GW_Q_UNCERTAIN);
    if (!f->mode) v->status_detail = strdup("the PLC is in PROG");
}

static int read_contacts(mwc *f, const item *it, size_t n, gw_value *out, int *error) {
    const mw_addr *a[MW_MAX_CONTACTS];
    bool on[MW_MAX_CONTACTS];
    for (size_t i = 0; i < n; i++) a[i] = &it[i].a;
    mw_contacts_command(f->cmd, sizeof f->cmd, a, n);
    mw_reply r;
    int e = ask(f, &r, error);
    if (e) return e;
    if (!mw_bits(r.data, r.len, on, n)) return wrong(f, error);
    for (size_t i = 0; i < n; i++) set_value(f, &out[it[i].index], cJSON_CreateBool(on[i]));
    return 0;
}

static uint32_t end_of(const item *it, size_t n) {
    uint32_t end = 0;
    for (size_t i = 0; i < n; i++)
        if (it[i].start + (uint32_t)it[i].count > end) end = it[i].start + (uint32_t)it[i].count;
    return end;
}

/* The items [it, it + n) with one command into out: 0, ETIMEDOUT, ECONNABORTED or EBADMSG. */
static int read_group(mwc *f, const item *it, size_t n, gw_value *out, int *error) {
    if (it->a.dev->group == MW_CONTACT) return read_contacts(f, it, n, out, error);
    size_t words = end_of(it, n) - it->start;
    if (words > (f->ext ? MW_EXT_WORDS : MW_STD_WORDS)) {
        *error = TOO_LONG;
        return EBADMSG;
    }
    mw_read_command(f->cmd, sizeof f->cmd, &it->a, it->start, (int)words);
    mw_reply r;
    int e = ask(f, &r, error);
    if (e) return e;
    if (!mw_words(r.data, r.len, f->values, words)) return wrong(f, error);
    for (size_t i = 0; i < n; i++) {
        char *why = NULL;
        cJSON *j = mw_decode(&it[i].a, f->values, it->start, &why);
        if (j) set_value(f, &out[it[i].index], j);
        else bad(&out[it[i].index], "%s", why);
        free(why);
    }
    return 0;
}

static void read_failed(gw_value *v, int e, int error) {
    if (e == ETIMEDOUT) return bad(v, "the PLC did not answer in time");
    if (error == WRONG_ANSWER) return bad(v, "the PLC answered with something else than the values asked for");
    if (error == TOO_LONG) return bad(v, "the value does not fit into a standard frame (%d words)", MW_STD_WORDS);
    bad(v, "the PLC refused the read: %s (error %d)", mw_error_text(error), error);
    v->refused = error == 42 || error == 60 || error == 61 || error == 66 || error == 67;
}

/* How many of the items from it on go into one read. */
static size_t group_of(const mwc *f, const item *it, size_t n) {
    size_t j = 1;
    if (it->a.dev->group == MW_CONTACT) {
        while (j < n && j < MW_MAX_CONTACTS && it[j].a.dev->group == MW_CONTACT) j++;
        return j;
    }
    int max = f->ext ? MW_EXT_WORDS : MW_STD_WORDS;
    if (max > f->max_words) max = f->max_words;
    uint32_t end = it->start + (uint32_t)it->count;
    for (; j < n && mw_same_words(&it->a, &it[j].a) && it[j].start <= end + (uint32_t)f->max_gap; j++) {
        uint32_t e = it[j].start + (uint32_t)it[j].count;
        if (e < end) e = end;
        if (e - it->start > (uint32_t)max) break;
        end = e;
    }
    return j;
}

static bool read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    mwc *f = p;
    item *items = calloc(n ? n : 1, sizeof *items);
    for (size_t i = 0; i < n; i++) {
        items[i].index = i;
        if (!parse(addresses[i], f->order, &items[i].a, err)) {
            free(items);
            return false;
        }
        items[i].start = mw_start(&items[i].a);
        items[i].count = mw_count(&items[i].a);
    }
    read_status(f, false);
    qsort(items, n, sizeof *items, cmp_item);
    for (size_t i = 0; i < n && !f->lost;) {
        size_t m = group_of(f, items + i, n - i);
        int error = 0, e = read_group(f, items + i, m, out, &error);
        bool alone = e == EBADMSG && m > 1; /* refused: read the addresses one by one */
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
    mwc *f = p;
    mw_addr a;
    if (!parse(address, f->order, &a, err)) return false;
    const char *ro = mw_why_readonly(&a);
    if (ro) return gw_invalid_address(err, address, "%s", ro);
    if (!mw_write_command(f->cmd, (f->ext ? MW_EXT_COMMAND : MW_STD_COMMAND) + 1, &a, v->value, err)) return false;
    mw_reply r;
    int error = 0, e = ask(f, &r, &error);
    if (e == ECONNABORTED) return gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost");
    if (e == ETIMEDOUT) return gw_fail(err, GW_E_IO, 0, "the PLC did not answer the write in time");
    if (e && error == WRONG_ANSWER) return gw_fail(err, GW_E_IO, 0, "the PLC did not confirm the write to %s", address);
    if (e) return gw_fail(err, GW_E_IO, 0, "the PLC refused the write to %s: %s (error %d)", address, mw_error_text(error), error);
    return true;
}

const gw_conn_kind gw_kind_panasonic = {
    .kind = "panasonic",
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
