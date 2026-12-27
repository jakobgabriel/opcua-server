/* The "pccc" connector kind: Allen-Bradley SLC 500 and MicroLogix controllers over PCCC
 * (Execute PCCC on EtherNet/IP, own implementation).
 *
 * Addresses are data file addresses (gw_pccc.h). PCCC has no subscriptions: routes and the
 * pccc-to-opcua bridge poll. A read of several addresses is batched: they are grouped by file
 * and neighbouring elements (up to max_gap apart) are read with one protected typed logical
 * read of at most max_bytes bytes. When the processor refuses a batch, its addresses are read
 * one by one, so one bad address does not fail the rest. Writes are typed logical writes;
 * bits use the masked write, so the other bits of the word are left alone.
 *
 * The processor's status word S:1 is read every status_interval_ms: outside run mode, or with
 * a major fault, the connector is degraded and values are uncertain. Timeouts degrade the
 * connector and, after reconnect_after_timeouts in a row, end the connection; a closed socket
 * or a malformed reply end it at once, and the runtime reconnects with backoff. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gw_kind_pccc.h"
#include "gw_util.h"

/* ------------------------------------------------------------------ config */

static void add_err(cJSON *errs, const char *pointer, const char *msg) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer);
    cJSON_AddStringToObject(e, "message", msg);
    cJSON_AddItemToArray(errs, e);
}

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    if (!*gw_json_str(config, "host", "")) add_err(errs, "/host", "host is required: the controller's IP address");
    int mb = (int)gw_json_num(config, "max_bytes", PC_MAX_BYTES);
    if (mb < 2 || mb > PC_MAX_BYTES) add_err(errs, "/max_bytes", "max_bytes is 2 to 236");
    return errs;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    (void)config;
    pc_addr a;
    char *why = NULL;
    if (!pc_parse_address(address, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    if (role == GW_ADDR_TARGET && !pc_writable(&a)) return gw_invalid_address(err, address, "%s", pc_why_readonly(&a));
    return true;
}

/* --------------------------------------------------------------- instance */

static void stop(void *p) {
    pcc *f = p;
    pcc_close(f);
    cJSON_Delete(f->config);
    free(f->where);
    free(f->host);
    free(f->degraded_for);
    free(f);
}

static bool single(const pc_addr *a) {
    return (a->ftype == PC_FT_INPUT || a->ftype == PC_FT_OUTPUT) && a->sub >= 0;
}

/* A typed read of size bytes from element (sub-element sub) of a file. */
static int typed_read(pcc *f, uint8_t ftype, uint16_t file, uint16_t element, uint8_t sub, int size, pc_reply *r) {
    uint8_t p[16];
    size_t n = pc_address_fields(p, sizeof p, (uint8_t)size, ftype, file, element, sub);
    return pcc_pccc(f, PC_FNC_READ, p, n, r);
}

/* The status word S:1: mode and major fault. */
/* false: no answer; a controller that does not report it counts as answered. */
static bool read_status(pcc *f, bool now) {
    if (f->status_unsupported) return true;
    if (!now && (f->status_interval_ms <= 0 || (f->status_at && gw_mono_ms() - f->status_at < f->status_interval_ms))) return true;
    f->status_at = gw_mono_ms();
    pc_reply r;
    if (typed_read(f, PC_FT_STATUS, 2, 1, 0, 2, &r)) return false;
    char buf[120], m[32];
    if (r.cip_status || r.sts || r.len != 2) {
        gw_conn_log(f->x, GW_LOG_INFO, "the processor does not report its status (S:1: %s); taken as running",
                    r.cip_status ? pc_cip_status_text(r.cip_status, r.cip_ext, buf, sizeof buf)
                    : r.sts      ? pc_sts_text(r.sts, r.ext_sts, buf, sizeof buf)
                                 : "wrong length");
        f->status_unsupported = true;
        f->s1 = -1;
    } else {
        int s1 = r.data[0] | r.data[1] << 8;
        if (f->s1 < 0 || (s1 & 0x201F) != (f->s1 & 0x201F))
            gw_conn_log(f->x, GW_LOG_INFO, "the processor is in %s%s", pc_mode_name((uint16_t)s1, m, sizeof m),
                        pc_major_fault((uint16_t)s1) ? ", faulted (major error halted)" : "");
        if ((s1 ^ f->s1) & 0x201F) gw_conn_addresses_changed(f->x);
        f->s1 = s1;
    }
    pcc_update_state(f);
    return true;
}

static int plc_state(void *p) {
    pcc *f = p;
    return !read_status(f, true) ? -1 : f->s1 < 0 ? GW_PLC_UNKNOWN : pc_major_fault((uint16_t)f->s1) ? GW_PLC_FAULT : pc_mode_running((uint16_t)f->s1) ? 0 : GW_PLC_PROGRAM;
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    pcc *f = calloc(1, sizeof *f);
    f->x = x;
    f->fd = -1;
    f->starting = true;
    f->s1 = -1;
    f->config = cJSON_Duplicate(config, true);
    f->host = strdup(gw_json_str(config, "host", ""));
    f->port = (int)gw_json_num(config, "port", PC_PORT);
    f->where = gw_printf("%s:%d", f->host, f->port);
    f->connected = gw_json_bool(config, "connected", true);
    f->timeout_ms = (int)gw_json_num(config, "timeout_ms", 2000);
    if (f->timeout_ms < 1) f->timeout_ms = 1;
    f->rpi_ms = 2000;
    f->max_bytes = (int)gw_json_num(config, "max_bytes", PC_MAX_BYTES);
    if (f->max_bytes < 2) f->max_bytes = 2;
    if (f->max_bytes > PC_MAX_BYTES) f->max_bytes = PC_MAX_BYTES;
    f->max_gap = (int)gw_json_num(config, "max_gap", 0);
    if (f->max_gap < 0) f->max_gap = 0;
    f->reconnect_after = (int)gw_json_num(config, "reconnect_after_timeouts", 3);
    f->status_interval_ms = (int)gw_json_num(config, "status_interval_ms", 5000);
    f->requestor = (uint32_t)(gw_mono_ms() * 2654435761u);
    f->tns = (uint16_t)f->requestor;
    if (!pcc_open(f, err)) {
        stop(f);
        return NULL;
    }
    /* the controller's name, unconnected; an answer that does not come is no reason to fail */
    uint8_t req[8];
    const uint8_t *rsp;
    size_t rlen, n = pc_identity_request(req, sizeof req);
    char *why = NULL, name[64] = "";
    int major = 0, minor = 0;
    int e = pcc_exchange(f, false, req, n, &rsp, &rlen, &why);
    free(why);
    if (e && e != ETIMEDOUT) {
        gw_fail(err, GW_E_IO, 0, "%s: the connection broke after it was opened", f->where);
        stop(f);
        return NULL;
    }
    if (!e && pc_identity_parse(rsp, rlen, name, sizeof name, &major, &minor) && *name)
        gw_conn_log(x, GW_LOG_INFO, "connected to %s (%s, revision %d.%02d; PCCC %s)", f->where, name, major, minor,
                    f->connected ? "over a CIP connection" : "unconnected");
    else
        gw_conn_log(x, GW_LOG_INFO, "connected to %s (PCCC %s)", f->where,
                    f->connected ? "over a CIP connection" : "unconnected");
    read_status(f, false);
    if (f->lost) {
        gw_fail(err, GW_E_IO, 0, "%s: the processor stopped answering", f->where);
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

static void set_value(pcc *f, gw_value *v, const pc_addr *a, const pc_reply *r, uint16_t first) {
    char *why = NULL, buf[80];
    cJSON *j = pc_decode(a, r->data, r->len, first, &why);
    if (!j) {
        bad(v, "%s", why);
        free(why);
        return;
    }
    gw_value_clear(v);
    const char *doubt = pcc_doubt(f, buf, sizeof buf);
    gw_value_init(v, j, doubt ? GW_Q_UNCERTAIN : GW_Q_GOOD);
    if (doubt) v->status_detail = strdup(doubt);
}

typedef struct {
    size_t index;
    pc_addr a;
} item;

static int cmp_item(const void *pa, const void *pb) {
    const pc_addr *a = &((const item *)pa)->a, *b = &((const item *)pb)->a;
    if (single(a) != single(b)) return (int)single(a) - (int)single(b);
    if (a->ftype != b->ftype) return (int)a->ftype - (int)b->ftype;
    if (a->file != b->file) return (int)a->file - (int)b->file;
    return (int)a->element - (int)b->element;
}

/* The reply to a read of size bytes: 0 when good, else why into buf. */
static const char *read_error(const pc_reply *r, int e, int size, char *buf, size_t n) {
    char t[120];
    if (e == ETIMEDOUT) return "the processor did not answer in time";
    if (r->cip_status) snprintf(buf, n, "the controller refused the read: %s", pc_cip_status_text(r->cip_status, r->cip_ext, t, sizeof t));
    else if (r->sts) snprintf(buf, n, "the processor refused the read: %s", pc_sts_text(r->sts, r->ext_sts, t, sizeof t));
    else if (r->len != (size_t)size) snprintf(buf, n, "the processor sent %zu bytes for %d requested", r->len, size);
    else return NULL;
    return buf;
}

/* One read for the items [i, j) from element start, size bytes. Returns false when the
 * connection is gone. *refused: the processor refused it (worth reading one by one). */
static bool read_run(pcc *f, item *it, size_t i, size_t j, uint16_t start, int size, gw_value *out, bool *refused) {
    pc_reply r;
    const pc_addr *a = &it[i].a;
    int e = typed_read(f, a->ftype, a->file, start, single(a) ? (uint8_t)a->sub : 0, size, &r);
    if (e == ECONNABORTED) return false;
    char buf[200];
    const char *why = read_error(&r, e, size, buf, sizeof buf);
    *refused = why && e != ETIMEDOUT && (r.cip_status || r.sts);
    if (why && *refused && j - i > 1) return true;
    for (size_t k = i; k < j; k++) {
        if (why) {
            bad(&out[it[k].index], "%s", why);
            out[it[k].index].refused = *refused && pc_no_such_address(r.sts, r.ext_sts);
        }
        else set_value(f, &out[it[k].index], &it[k].a, &r, start);
    }
    *refused = false;
    return true;
}

static bool read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    pcc *f = p;
    item *items = calloc(n ? n : 1, sizeof *items);
    for (size_t i = 0; i < n; i++) {
        char *why = NULL;
        items[i].index = i;
        if (!pc_parse_address(addresses[i], &items[i].a, &why)) {
            gw_invalid_address(err, addresses[i], "%s", why);
            free(why);
            free(items);
            return false;
        }
    }
    read_status(f, false);
    if (f->lost) {
        free(items);
        return gw_fail(err, GW_E_IO, 0, "the connection to the controller was lost");
    }
    qsort(items, n, sizeof *items, cmp_item);
    bool ok = true;
    for (size_t i = 0; i < n && ok;) {
        const pc_addr *a = &items[i].a;
        int per = f->max_bytes / a->esize;
        if (per < 1) per = 1; /* an ST element (84 bytes) is read alone even below max_bytes */
        uint16_t start = a->element, end = (uint16_t)(a->element + 1); /* exclusive */
        size_t j = i + 1;
        if (!single(a))
            for (; j < n; j++) {
                const pc_addr *b = &items[j].a;
                if (single(b) || b->ftype != a->ftype || b->file != a->file || b->element > end + f->max_gap) break;
                uint16_t e = (uint16_t)(b->element + 1);
                if ((e > end ? e : end) - start > per) break;
                if (e > end) end = e;
            }
        int size = (end - start) * a->esize;
        if (size > 255) size = a->esize; /* one element larger than a request: cannot happen below 236 */
        bool refused = false;
        ok = read_run(f, items, i, j, start, size, out, &refused);
        if (ok && refused) /* the processor refused the batch: read the addresses one by one */
            for (size_t k = i; k < j && ok; k++) {
                bool r2;
                ok = read_run(f, items, k, k + 1, items[k].a.element, items[k].a.esize, out, &r2);
            }
        if (!ok) gw_fail(err, GW_E_IO, 0, "the connection to the controller was lost");
        i = j;
    }
    free(items);
    return ok;
}

/* ------------------------------------------------------------------ writes */

static bool write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    (void)options;
    pcc *f = p;
    pc_addr a;
    char *why = NULL;
    if (!pc_parse_address(address, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    if (!pc_writable(&a)) return gw_invalid_address(err, address, "%s", pc_why_readonly(&a));
    pc_write w;
    if (!pc_encode(&a, v->value, &w, err)) return false;
    uint8_t data[16 + sizeof w.data];
    uint8_t sub = a.sub > 0 ? (uint8_t)a.sub : 0;
    size_t n = pc_address_fields(data, sizeof data, w.size, a.ftype, a.file, a.element, sub);
    memcpy(data + n, w.data, w.len);
    pc_reply r;
    int e = pcc_pccc(f, w.fnc, data, n + w.len, &r);
    if (e == ECONNABORTED) return gw_fail(err, GW_E_IO, 0, "the connection to the controller was lost");
    if (e == ETIMEDOUT) return gw_fail(err, GW_E_IO, 0, "the processor did not answer the write in time");
    char t[120];
    if (r.cip_status)
        return gw_fail(err, GW_E_IO, 0, "the controller refused the write to %s: %s", address,
                       pc_cip_status_text(r.cip_status, r.cip_ext, t, sizeof t));
    if (r.sts)
        return gw_fail(err, GW_E_IO, 0, "the processor refused the write to %s: %s", address,
                       pc_sts_text(r.sts, r.ext_sts, t, sizeof t));
    return true;
}

const gw_conn_kind gw_kind_pccc = {
    .kind = "pccc",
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
