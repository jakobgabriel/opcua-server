/* The "keyence" connector kind: Keyence KV PLCs (KV-NANO, KV-3000/5000/5500, KV-7000/8000,
 * KV-X500) over Host Link, the ASCII protocol of their "upper link" port, TCP or UDP (own
 * implementation).
 *
 * Addresses are "<device><number>[.<bit>][:<type>[:<order>]]" (gw_keyence.h). Host Link has no
 * subscriptions: routes and the keyence-to-opcua bridge poll. A read of several addresses is
 * batched: they are grouped by device and neighbours (up to max_gap apart) are read with one RDS
 * of at most max_words points. Relays are read in words of 16. When the PLC refuses a batch, its
 * addresses are read one by one, so one bad address does not fail the rest.
 *
 * An error reply makes the values concerned bad; timeouts degrade the connector and, after
 * reconnect_after_timeouts in a row, end the connection; a closed socket or a reply that is no
 * line of text ends it at once, and the runtime reconnects with backoff. The operating mode (?M)
 * and the error number (?E) are read every status_interval_ms: in PROGRAM the connector is
 * degraded and values are uncertain; with an error it is degraded and values stay good. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gw_kind_keyence.h"
#include "gw_util.h"

#define DEFAULT_PORT 8501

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

static bool parse(const char *address, const char *order, kv_addr *a, gw_err *err) {
    char *why = NULL;
    if (kv_parse_address(address, order, a, &why)) return true;
    gw_invalid_address(err, address, "%s", why);
    free(why);
    return false;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    kv_addr a;
    if (!parse(address, gw_json_str(config, "byte_order", "cdab"), &a, err)) return false;
    const char *why = role == GW_ADDR_TARGET ? kv_why_readonly(&a) : NULL;
    return why ? gw_invalid_address(err, address, "%s", why) : true;
}

/* --------------------------------------------------------------- instance */

static void stop(void *p) {
    kvc *f = p;
    if (f->fd >= 0) close(f->fd);
    cJSON_Delete(f->config);
    free(f->where);
    free(f->host);
    free(f->degraded_for);
    free(f);
}

/* A one-number query (?M, ?E); -1 when it has another answer. */
static int64_t query(kvc *f, const char *cmd, int *e) {
    kv_reply r;
    uint32_t v;
    *e = kvc_request(f, cmd, strlen(cmd), &r);
    return !*e && r.error < 0 && kv_numbers(r.line, r.len, UINT32_MAX, &v, 1) ? (int64_t)v : -1;
}

/* false: no answer. A PLC that does not know the queries counts as answered, its mode unknown. */
static bool read_status(kvc *f, bool now) {
    if (!now && (f->status_interval_ms <= 0 || (f->status_at && gw_mono_ms() - f->status_at < f->status_interval_ms))) return true;
    f->status_at = gw_mono_ms();
    int e;
    int64_t mode = query(f, "?M\r", &e);
    if (e) return false;
    if (mode > 1) mode = -1;
    if (mode != f->mode) {
        gw_conn_log(f->x, GW_LOG_INFO, "the PLC is in %s", mode < 0 ? "an unknown mode; taken as running" : mode ? "RUN" : "PROGRAM");
        gw_conn_addresses_changed(f->x);
        f->mode = (int)mode;
    }
    int64_t error = query(f, "?E\r", &e);
    if (e) return false;
    if (error < 0) error = 0;
    if ((uint32_t)error != f->error) {
        if (error) gw_conn_log(f->x, GW_LOG_WARN, "the PLC reports error %lld", (long long)error);
        else gw_conn_log(f->x, GW_LOG_INFO, "the PLC's error is cleared");
        f->error = (uint32_t)error;
    }
    kvc_update_state(f);
    return true;
}

/* ?E does not tell a light error (a low battery) from a heavy one, so it is no GW_PLC_FAULT; a
 * heavy one stops the CPU, which shows in the mode. */
static int plc_state(void *p) {
    kvc *f = p;
    return !read_status(f, true) ? -1 : f->mode < 0 ? GW_PLC_UNKNOWN : f->mode ? 0 : GW_PLC_PROGRAM;
}

static int clamp(const cJSON *config, const char *key, int def, int lo, int hi) {
    double v = gw_json_num(config, key, def);
    return v < lo ? lo : v > hi ? hi : (int)v;
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    kvc *f = calloc(1, sizeof *f);
    f->x = x;
    f->fd = -1;
    f->starting = true;
    f->mode = -1;
    f->config = cJSON_Duplicate(config, true);
    f->order = gw_json_str(f->config, "byte_order", "cdab");
    f->udp = !strcmp(gw_json_str(config, "transport", "tcp"), "udp");
    f->timeout_ms = clamp(config, "timeout_ms", 1000, 1, 600000);
    f->max_words = clamp(config, "max_words", KV_MAX_POINTS, 1, KV_MAX_POINTS);
    f->max_gap = clamp(config, "max_gap", 0, 0, KV_MAX_POINTS);
    f->reconnect_after = clamp(config, "reconnect_after_timeouts", 3, 0, 1000000);
    f->status_interval_ms = clamp(config, "status_interval_ms", 5000, 0, 86400000);
    f->host = strdup(gw_json_str(config, "host", ""));
    f->port = clamp(config, "port", DEFAULT_PORT, 1, 65535);
    f->where = gw_printf("%s:%d", f->host, f->port);
    if (!kvc_open(f, err)) {
        stop(f);
        return NULL;
    }
    /* the first command: the model. No answer means nothing speaks Host Link there. */
    kv_reply r;
    char *why = NULL;
    int e = kvc_exchange(f, "?K\r", 3, &r, &why);
    uint32_t code;
    if (!e && r.error < 0 && !kv_numbers(r.line, r.len, UINT32_MAX, &code, 1)) {
        why = strdup("the answer is not Host Link");
        e = EPROTO;
    }
    if (e) {
        if (e == ETIMEDOUT)
            gw_fail(err, GW_E_IO, 0, "no Host Link answer from %s over %s; check that the port is the unit's upper link (host link) port", f->where,
                    f->udp ? "UDP" : "TCP");
        else gw_fail(err, GW_E_IO, 0, "%s: %s", f->where, why ? why : strerror(e));
        free(why);
        stop(f);
        return NULL;
    }
    const char *model = r.error < 0 ? kv_model(code) : NULL;
    gw_conn_log(x, GW_LOG_INFO, "connected to %s (Host Link over %s)%s%s", f->where, f->udp ? "UDP" : "TCP", model ? ", " : "", model ? model : "");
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
    kv_addr a;
    uint32_t start;
    int count;
} item;

static int cmp_item(const void *pa, const void *pb) {
    const item *a = pa, *b = pb;
    if (a->a.dev != b->a.dev) return a->a.dev < b->a.dev ? -1 : 1;
    return a->start < b->start ? -1 : a->start > b->start;
}

#define WRONG_ANSWER 10

/* One RDS of count points from start into f->values: 0, ETIMEDOUT, ECONNABORTED, or EBADMSG with
 * the PLC's error in *error (WRONG_ANSWER: it sent something else than the values). */
static int read_run(kvc *f, const kv_addr *a, uint32_t start, int count, int *error) {
    char cmd[64];
    size_t n = kv_read_command(cmd, sizeof cmd, a, start, count);
    kv_reply r;
    int e = kvc_request(f, cmd, n, &r);
    if (e) return e;
    *error = r.error;
    if (r.error >= 0) return EBADMSG;
    if (kv_numbers(r.line, r.len, a->dev->unit == KV_WORD ? 0xFFFF : UINT32_MAX, f->values, (size_t)(count * kv_values(a)))) return 0;
    f->stale = true; /* perhaps the answer to something else */
    *error = WRONG_ANSWER;
    return EBADMSG;
}

static void set_value(kvc *f, gw_value *v, const kv_addr *a, uint32_t run_start) {
    char *why = NULL;
    cJSON *j = kv_decode(a, f->values, run_start, &why);
    if (!j) {
        bad(v, "%s", why);
        free(why);
        return;
    }
    gw_value_clear(v);
    gw_value_init(v, j, f->mode ? GW_Q_GOOD : GW_Q_UNCERTAIN);
    if (!f->mode) v->status_detail = strdup("the PLC is in PROGRAM");
}

static void read_failed(gw_value *v, int e, int error) {
    if (e == ETIMEDOUT) return bad(v, "the PLC did not answer in time");
    if (error == WRONG_ANSWER) return bad(v, "the PLC answered with something else than the values asked for");
    bad(v, "the PLC refused the read: %s (E%d)", kv_error_text(error), error);
    v->refused = error == 0 || error == 1;
}

/* The items [i, returned) go into one read; *end is the point after its last. */
static size_t run_of(const kvc *f, const item *items, size_t i, size_t n, uint32_t *end) {
    uint32_t start = items[i].start, max = (uint32_t)items[i].a.dev->max_points;
    if (items[i].a.dev->unit == KV_WORD && max > (uint32_t)f->max_words) max = (uint32_t)f->max_words;
    *end = start + (uint32_t)items[i].count;
    size_t j = i + 1;
    for (; j < n && items[j].a.dev == items[i].a.dev && items[j].start <= *end + (uint32_t)f->max_gap; j++) {
        uint32_t e = items[j].start + (uint32_t)items[j].count;
        if (e < *end) e = *end;
        if (e - start > max) break;
        *end = e;
    }
    return j;
}

static bool read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    kvc *f = p;
    item *items = calloc(n ? n : 1, sizeof *items);
    for (size_t i = 0; i < n; i++) {
        items[i].index = i;
        if (!parse(addresses[i], f->order, &items[i].a, err)) {
            free(items);
            return false;
        }
        items[i].start = kv_start(&items[i].a);
        items[i].count = kv_count(&items[i].a);
    }
    read_status(f, false);
    qsort(items, n, sizeof *items, cmp_item);
    for (size_t i = 0; i < n && !f->lost;) {
        uint32_t end;
        int error = 0;
        size_t j = run_of(f, items, i, n, &end);
        int e = read_run(f, &items[i].a, items[i].start, (int)(end - items[i].start), &error);
        bool alone = e == EBADMSG && j - i > 1; /* refused: read the addresses one by one */
        uint32_t start = items[i].start;
        for (; i < j && !f->lost; i++) {
            if (alone) e = read_run(f, &items[i].a, start = items[i].start, items[i].count, &error);
            if (e) read_failed(&out[items[i].index], e, error);
            else set_value(f, &out[items[i].index], &items[i].a, start);
        }
    }
    free(items);
    return f->lost ? gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost") : true;
}

static bool write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    (void)options;
    kvc *f = p;
    kv_addr a;
    if (!parse(address, f->order, &a, err)) return false;
    const char *ro = kv_why_readonly(&a);
    if (ro) return gw_invalid_address(err, address, "%s", ro);
    char cmd[KV_MAX_COMMAND];
    size_t n = kv_write_command(cmd, sizeof cmd, &a, v->value, err);
    if (!n) return false;
    kv_reply r;
    int e = kvc_request(f, cmd, n, &r);
    if (e == ECONNABORTED) return gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost");
    if (e) return gw_fail(err, GW_E_IO, 0, "the PLC did not answer the write in time");
    if (r.error >= 0) return gw_fail(err, GW_E_IO, 0, "the PLC refused the write to %s: %s (E%d)", address, kv_error_text(r.error), r.error);
    if (r.len == 2 && !memcmp(r.line, "OK", 2)) return true;
    f->stale = true;
    return gw_fail(err, GW_E_IO, 0, "the PLC did not confirm the write to %s", address);
}

const gw_conn_kind gw_kind_keyence = {
    .kind = "keyence",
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
