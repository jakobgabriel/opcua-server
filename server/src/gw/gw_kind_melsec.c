/* The "melsec" connector kind: Mitsubishi MELSEC PLCs (iQ-R, iQ-F/FX5, Q, L) over the MC
 * protocol, binary 3E or 4E frames, TCP or UDP (own implementation).
 *
 * Addresses are "<device><number>[.<bit>][:<type>[:<order>]]" (gw_melsec.h). MC has no
 * subscriptions: routes and the melsec-to-opcua bridge poll. A read of several addresses is
 * batched: they are grouped by device (and by bit or word units) and neighbours (up to max_gap
 * apart) are read with one Batch Read of at most max_words words (max_points points for timer
 * and counter contacts and coils). Bits of bit devices are read in words of 16 points. When
 * the PLC refuses a batch, its addresses are read one by one, so one bad address does not fail
 * the rest.
 *
 * An end code makes the values concerned bad; timeouts degrade the connector and, after
 * reconnect_after_timeouts in a row, end the connection; a closed socket or a malformed frame
 * end it at once, and the runtime reconnects with backoff. The CPU's operating status (SD203)
 * is read every status_interval_ms: in STOP or PAUSE the connector is degraded and values are
 * uncertain. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gw_kind_melsec.h"
#include "gw_util.h"

/* ------------------------------------------------------------------ config */

static void add_err(cJSON *errs, const char *pointer, const char *msg) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer);
    cJSON_AddStringToObject(e, "message", msg);
    cJSON_AddItemToArray(errs, e);
}

static mc_series series_of(const cJSON *config) {
    mc_series s = MC_QL;
    mc_parse_series(gw_json_str(config, "series", "ql"), &s);
    return s;
}

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    if (!*gw_json_str(config, "host", "")) add_err(errs, "/host", "host is required");
    if (!cJSON_IsNumber(cJSON_GetObjectItem(config, "port")))
        add_err(errs, "/port", "port is required: the port set for the MC protocol in the PLC's Ethernet settings");
    mc_series s;
    if (!mc_parse_series(gw_json_str(config, "series", "ql"), &s))
        add_err(errs, "/series", "series is ql (Q and L), iqr (iQ-R) or fx5 (iQ-F)");
    return errs;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    mc_addr a;
    char *why = NULL;
    if (!mc_parse_address(address, series_of(config), gw_json_str(config, "byte_order", "cdab"), &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    if (role == GW_ADDR_TARGET && !mc_writable(&a)) return gw_invalid_address(err, address, "%s", mc_why_readonly(&a));
    return true;
}

/* --------------------------------------------------------------- instance */

static void stop(void *p) {
    mcc *f = p;
    if (f->fd >= 0) close(f->fd);
    cJSON_Delete(f->config);
    free(f->where);
    free(f->host);
    free(f->degraded_for);
    free(f);
}

/* The operating status from SD203 (one word, low 4 bits). */
/* false: no answer; a controller that does not report it counts as answered. */
static bool read_status(mcc *f, bool now) {
    if (f->status_unsupported) return true;
    if (!now && (f->status_interval_ms <= 0 || (f->status_at && gw_mono_ms() - f->status_at < f->status_interval_ms))) return true;
    f->status_at = gw_mono_ms();
    uint8_t p[8];
    size_t n = mc_device_spec(p, f->series, 0xA9, MC_SD203, 1);
    mc_response rsp;
    if (mcc_request(f, MC_BATCH_READ, mc_subcommand(f->series, false), p, n, &rsp)) return false;
    if (rsp.end || rsp.len != 2) {
        gw_conn_log(f->x, GW_LOG_INFO, "the PLC does not report its operating status (SD203: %s); taken as running",
                    rsp.end ? mc_end_text(rsp.end) : "wrong length");
        f->status_unsupported = true;
        f->mode = -1;
    } else {
        int mode = rsp.data[0] & 0x0F;
        if (mode != f->mode) gw_conn_log(f->x, GW_LOG_INFO, "the PLC is in %s", mc_mode_name(mode));
        f->mode = mode;
    }
    mcc_update_state(f);
    return true;
}

static int plc_state(void *p) {
    mcc *f = p;
    return !read_status(f, true) ? -1 : f->mode < 0 ? GW_PLC_UNKNOWN : f->mode == 2 || f->mode == 3 ? GW_PLC_PROGRAM : 0;
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    mcc *f = calloc(1, sizeof *f);
    f->x = x;
    f->fd = -1;
    f->starting = true;
    f->mode = -1;
    f->config = cJSON_Duplicate(config, true);
    f->order = gw_json_str(f->config, "byte_order", "cdab");
    f->series = series_of(config);
    f->udp = !strcmp(gw_json_str(config, "transport", "tcp"), "udp");
    f->r.frame4e = !strcmp(gw_json_str(config, "frame", "3e"), "4e");
    f->r.network = (uint8_t)gw_json_num(config, "network", 0);
    f->r.pc = (uint8_t)gw_json_num(config, "pc", 255);
    f->r.module_io = (uint16_t)gw_json_num(config, "module_io", 0x3FF);
    f->r.module_station = (uint8_t)gw_json_num(config, "module_station", 0);
    f->timeout_ms = (int)gw_json_num(config, "timeout_ms", 1000);
    if (f->timeout_ms < 1) f->timeout_ms = 1;
    int t = f->timeout_ms / 2 / 250; /* the PLC gives up before we do */
    f->timer = (uint16_t)(t < 1 ? 1 : t > 0xFFFF ? 0xFFFF : t);
    f->max_words = (int)gw_json_num(config, "max_words", MC_MAX_WORDS);
    if (f->max_words < 1) f->max_words = 1;
    if (f->max_words > MC_MAX_WORDS) f->max_words = MC_MAX_WORDS;
    f->max_points = MC_MAX_POINTS;
    f->max_gap = (int)gw_json_num(config, "max_gap", 0);
    if (f->max_gap < 0) f->max_gap = 0;
    f->reconnect_after = (int)gw_json_num(config, "reconnect_after_timeouts", 3);
    f->status_interval_ms = (int)gw_json_num(config, "status_interval_ms", 5000);
    f->serial = (uint16_t)(gw_mono_ms() & 0xFFFF);
    f->host = strdup(gw_json_str(config, "host", ""));
    f->port = (int)gw_json_num(config, "port", 0);
    f->where = gw_printf("%s:%d", f->host, f->port);
    if (!mcc_open(f, err)) {
        stop(f);
        return NULL;
    }
    /* the first request: the CPU model. No answer means nothing speaks MC protocol there. */
    mc_response rsp;
    char *why = NULL;
    int e = mcc_exchange(f, MC_CPU_MODEL, 0, NULL, 0, &rsp, &why);
    if (e) {
        if (e == ETIMEDOUT)
            gw_fail(err, GW_E_IO, 0, "no MC protocol answer from %s (%s frame over %s)%s", f->where,
                    f->r.frame4e ? "4E" : "3E", f->udp ? "UDP" : "TCP",
                    "; check that the port is open for the MC protocol in binary code and matches transport");
        else gw_fail(err, GW_E_IO, 0, "%s: %s", f->where, why ? why : strerror(e));
        free(why);
        stop(f);
        return NULL;
    }
    char model[17] = "";
    if (!rsp.end) mc_cpu_model(&rsp, model);
    gw_conn_log(x, GW_LOG_INFO, "connected to %s (MC protocol %s over %s)%s%s", f->where, f->r.frame4e ? "4E" : "3E",
                f->udp ? "UDP" : "TCP", *model ? ", CPU " : "", model);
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

static void set_value(mcc *f, gw_value *v, const mc_addr *a, const uint8_t *run, uint32_t run_start) {
    char *why = NULL;
    cJSON *j = mc_decode(a, run, run_start, &why);
    if (!j) {
        bad(v, "%s", why);
        free(why);
        return;
    }
    gw_value_clear(v);
    bool doubt = f->mode == 2 || f->mode == 3;
    gw_value_init(v, j, doubt ? GW_Q_UNCERTAIN : GW_Q_GOOD);
    if (doubt) v->status_detail = gw_printf("the PLC is in %s", mc_mode_name(f->mode));
}

typedef struct {
    size_t index;
    mc_addr a;
    uint8_t code;
    bool bits;      /* read in bit units */
    uint32_t start; /* in the units of the read */
    int count;
} item;

static int cmp_item(const void *pa, const void *pb) {
    const item *a = pa, *b = pb;
    if (a->code != b->code) return (int)a->code - (int)b->code;
    if (a->bits != b->bits) return (int)a->bits - (int)b->bits;
    return a->start < b->start ? -1 : a->start > b->start;
}

/* One Batch Read of count units from start. 0 with the data in *rsp, ETIMEDOUT, ECONNABORTED,
 * or EBADMSG when the PLC answered with an end code (in rsp->end) or the wrong length. */
static int read_run(mcc *f, const item *it, uint32_t start, int count, mc_response *rsp) {
    uint8_t p[8];
    size_t n = mc_device_spec(p, f->series, it->code, mc_read_number(&it->a, start), (uint16_t)count);
    int e = mcc_request(f, MC_BATCH_READ, mc_subcommand(f->series, it->bits), p, n, rsp);
    if (e) return e;
    if (rsp->end) return EBADMSG;
    if (rsp->len != (it->bits ? (size_t)(count + 1) / 2 : 2 * (size_t)count)) {
        rsp->end = 0xFFFF;
        return EBADMSG;
    }
    return 0;
}

static const char *run_error(const mc_response *rsp, int e, char *buf, size_t n) {
    if (e == ETIMEDOUT) return "the PLC did not answer in time";
    if (rsp->end == 0xFFFF) return "the PLC answered with the wrong number of bytes";
    snprintf(buf, n, "the PLC refused the read: %s (end code %04X)", mc_end_text(rsp->end), rsp->end);
    return buf;
}

static bool read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    mcc *f = p;
    item *items = calloc(n ? n : 1, sizeof *items);
    for (size_t i = 0; i < n; i++) {
        char *why = NULL;
        items[i].index = i;
        if (!mc_parse_address(addresses[i], f->series, f->order, &items[i].a, &why)) {
            gw_invalid_address(err, addresses[i], "%s", why);
            free(why);
            free(items);
            return false;
        }
        items[i].code = items[i].a.dev->code;
        items[i].bits = mc_bit_read(&items[i].a);
        items[i].start = mc_read_start(&items[i].a);
        items[i].count = mc_count(&items[i].a);
    }
    read_status(f, false);
    if (f->lost) {
        free(items);
        return gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost");
    }
    qsort(items, n, sizeof *items, cmp_item);
    bool ok = true;
    char msg[160];
    for (size_t i = 0; i < n && ok;) {
        /* the run [i, j) */
        int64_t max = items[i].bits ? f->max_points : f->max_words;
        int64_t start = items[i].start, end = start + items[i].count; /* exclusive */
        size_t j = i + 1;
        for (; j < n; j++) {
            int64_t s = items[j].start, e = s + items[j].count;
            if (items[j].code != items[i].code || items[j].bits != items[i].bits || s > end + f->max_gap ||
                (e > end ? e : end) - start > max)
                break;
            if (e > end) end = e;
        }
        if (end - start > max) { /* one value larger than a request may carry */
            for (size_t k = i; k < j; k++) bad(&out[items[k].index], "the value is larger than max_words");
            i = j;
            continue;
        }
        mc_response rsp;
        int e = read_run(f, &items[i], (uint32_t)start, (int)(end - start), &rsp);
        if (!e) {
            for (size_t k = i; k < j; k++) set_value(f, &out[items[k].index], &items[k].a, rsp.data, (uint32_t)start);
        } else if (e == ECONNABORTED) {
            ok = gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost");
        } else if (e == EBADMSG && j - i > 1) {
            /* the PLC refused the run: read the addresses one by one */
            for (size_t k = i; k < j && ok; k++) {
                gw_value *v = &out[items[k].index];
                int e1 = read_run(f, &items[k], items[k].start, items[k].count, &rsp);
                if (!e1) set_value(f, v, &items[k].a, rsp.data, items[k].start);
                else if (e1 == ECONNABORTED) ok = gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost");
                else bad(v, "%s", run_error(&rsp, e1, msg, sizeof msg));
            }
        } else {
            const char *why = run_error(&rsp, e, msg, sizeof msg);
            for (size_t k = i; k < j; k++) bad(&out[items[k].index], "%s", why);
        }
        i = j;
    }
    free(items);
    return ok;
}

static bool write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    (void)options;
    mcc *f = p;
    mc_addr a;
    char *why = NULL;
    if (!mc_parse_address(address, f->series, f->order, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    if (!mc_writable(&a)) return gw_invalid_address(err, address, "%s", mc_why_readonly(&a));
    mc_write w;
    if (!mc_encode(&a, v->value, &w, err)) return false;
    uint8_t data[8 + sizeof w.data];
    size_t dlen = mc_write_data(data, sizeof data, f->series, &w);
    mc_response rsp;
    int e = mcc_request(f, MC_BATCH_WRITE, mc_subcommand(f->series, w.bits), data, dlen, &rsp);
    if (e == ECONNABORTED) return gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost");
    if (e == ETIMEDOUT) return gw_fail(err, GW_E_IO, 0, "the PLC did not answer the write in time");
    if (rsp.end)
        return gw_fail(err, GW_E_IO, 0, "the PLC refused the write to %s: %s (end code %04X)", address,
                       mc_end_text(rsp.end), rsp.end);
    return true;
}

const gw_conn_kind gw_kind_melsec = {
    .kind = "melsec",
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
