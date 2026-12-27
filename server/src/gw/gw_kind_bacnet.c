/* The "bacnet" connector kind: one BACnet/IP device (or one behind a BACnet router, e.g. on
 * MS/TP) through its object properties (own implementation).
 *
 * Addresses are "<object>:<instance>[.<property>][[<index>]]" (gw_bacnet.h). The kind polls; it
 * does not subscribe to COV. A read of several addresses is sent as ReadPropertyMultiple with
 * up to max_per_request properties. A device that rejects ReadPropertyMultiple is read with
 * ReadProperty from then on; when an answer would be too long for one unsegmented APDU the
 * batch is halved, down to one property. With status_flags, the status-flags of each object
 * whose present-value is read come in the same request: an object in fault or out of service
 * gives uncertain values.
 *
 * Timeouts degrade the connector and, after reconnect_after_timeouts in a row, end the
 * connection; the runtime reconnects with backoff. The device object's system-status is read
 * every status_interval_ms: non-operational, download-required and download-in-progress
 * degrade the connector and make values uncertain. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gw_kind_bacnet.h"
#include "gw_util.h"

/* ------------------------------------------------------------------ config */

static void add_err(cJSON *errs, const char *pointer, const char *msg) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer);
    cJSON_AddStringToObject(e, "message", msg);
    cJSON_AddItemToArray(errs, e);
}

/* "0a1b" -> bytes; at most 8 */
static int parse_mac(const char *s, uint8_t *out) {
    size_t n = strlen(s);
    if (!n || n % 2 || n > 16) return -1;
    for (size_t i = 0; i < n / 2; i++) {
        unsigned v;
        if (sscanf(s + 2 * i, "%2x", &v) != 1) return -1;
        out[i] = (uint8_t)v;
    }
    return (int)(n / 2);
}

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    if (!*gw_json_str(config, "host", "")) add_err(errs, "/host", "host is required: the device's (or its router's) IP address");
    const cJSON *net = cJSON_GetObjectItem(config, "network");
    uint8_t mac[8];
    if (net && parse_mac(gw_json_str(config, "mac", ""), mac) < 0)
        add_err(errs, "/mac", "a device behind a router (network) needs mac: its address on that network, in hex (e.g. \"0a\" for MS/TP MAC 10)");
    if ((int)gw_json_num(config, "write_priority", 16) == 6)
        add_err(errs, "/write_priority", "priority 6 is reserved for minimum on/off time");
    return errs;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    (void)config;
    bn_addr a;
    char *why = NULL;
    if (!bn_parse_address(address, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    if (role == GW_ADDR_TARGET && bn_write_type(&a) == BN_W_NONE) return gw_invalid_address(err, address, "%s", bn_why_readonly(&a));
    return true;
}

/* --------------------------------------------------------------- instance */

static void stop(void *p) {
    bnc *f = p;
    if (f->fd >= 0) close(f->fd);
    cJSON_Delete(f->config);
    cJSON_Delete(f->objects);
    free(f->where);
    free(f->host);
    free(f->degraded_for);
    free(f);
}

/* false: no answer; a device that does not report it counts as answered. */
static bool read_status(bnc *f, bool now) {
    if (f->status_unsupported) return true;
    if (!now && (f->status_interval_ms <= 0 || (f->status_at && gw_mono_ms() - f->status_at < f->status_interval_ms))) return true;
    f->status_at = gw_mono_ms();
    bn_addr a = {BN_OBJ_DEVICE, f->device, BN_PROP_SYSTEM_STATUS, BN_NO_INDEX};
    int e;
    char *why = NULL;
    cJSON *v = bnc_read_one(f, &a, &e, &why);
    if (!v && !e) {
        gw_conn_log(f->x, GW_LOG_INFO, "the device does not report its system-status (%s); taken as operational", why);
        f->status_unsupported = true;
        f->system_status = -1;
    } else if (v && cJSON_IsNumber(v)) {
        int64_t s = (int64_t)v->valuedouble;
        if (s != f->system_status)
            gw_conn_log(f->x, GW_LOG_INFO, "the device is %s", bn_system_status_name((uint32_t)s));
        if (s != f->system_status) gw_conn_addresses_changed(f->x);
        f->system_status = s;
    }
    free(why);
    cJSON_Delete(v);
    bnc_update_state(f);
    return !e;
}

static int plc_state(void *p) { /* download-required and -in-progress: not operating its program */
    bnc *f = p;
    if (!read_status(f, true)) return -1;
    int64_t s = f->system_status;
    return s < 0 ? GW_PLC_UNKNOWN : s == 4 ? GW_PLC_FAULT : s == 2 || s == 3 ? GW_PLC_PROGRAM : 0;
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    bnc *f = calloc(1, sizeof *f);
    f->x = x;
    f->fd = -1;
    f->starting = true;
    f->system_status = -1;
    f->config = cJSON_Duplicate(config, true);
    f->host = strdup(gw_json_str(config, "host", ""));
    f->port = (int)gw_json_num(config, "port", BN_PORT);
    f->local_port = (int)gw_json_num(config, "local_port", 0);
    f->where = gw_printf("%s:%d", f->host, f->port);
    if (cJSON_GetObjectItem(config, "network")) {
        f->r.routed = true;
        f->r.dnet = (uint16_t)gw_json_num(config, "network", 0);
        int n = parse_mac(gw_json_str(config, "mac", ""), f->r.dadr);
        f->r.dlen = (uint8_t)(n < 0 ? 0 : n);
    }
    f->timeout_ms = (int)gw_json_num(config, "timeout_ms", 2000);
    if (f->timeout_ms < 1) f->timeout_ms = 1;
    f->max_cfg = (int)gw_json_num(config, "max_per_request", 16);
    if (f->max_cfg < 1) f->max_cfg = 1;
    f->max_per_request = f->max_cfg;
    f->status_flags = gw_json_bool(config, "status_flags", true);
    f->write_priority = (int)gw_json_num(config, "write_priority", 16);
    f->reconnect_after = (int)gw_json_num(config, "reconnect_after_timeouts", 3);
    f->status_interval_ms = (int)gw_json_num(config, "status_interval_ms", 10000);
    f->invoke = (uint8_t)gw_mono_ms();
    if (!bnc_open(f, err)) {
        stop(f);
        return NULL;
    }
    const cJSON *inst = cJSON_GetObjectItem(config, "device_instance");
    if (cJSON_IsNumber(inst)) f->device = (uint32_t)inst->valuedouble;
    else {
        int64_t d = bnc_who_is(f);
        if (d < 0) {
            gw_fail(err, GW_E_IO, 0, "no I-Am from %s%s; check host and port, or set device_instance", f->where,
                    f->r.routed ? " (through the router)" : "");
            stop(f);
            return NULL;
        }
        f->device = (uint32_t)d;
    }
    /* the first request: the device's name. No answer means no BACnet device there. */
    bn_addr a = {BN_OBJ_DEVICE, f->device, BN_PROP_OBJECT_NAME, BN_NO_INDEX};
    int e;
    char *why = NULL;
    cJSON *name = bnc_read_one(f, &a, &e, &why);
    if (!name) {
        if (e == ETIMEDOUT) gw_fail(err, GW_E_IO, 0, "no BACnet answer from device %u at %s", f->device, f->where);
        else gw_fail(err, GW_E_IO, 0, "device %u at %s: %s", f->device, f->where, why ? why : "no answer");
        free(why);
        stop(f);
        return NULL;
    }
    a.property = BN_PROP_MODEL_NAME;
    free(why);
    cJSON *model = bnc_read_one(f, &a, &e, &why);
    free(why);
    gw_conn_log(x, GW_LOG_INFO, "connected to device %u \"%s\" at %s%s%s", f->device,
                cJSON_IsString(name) ? name->valuestring : "", f->where, cJSON_IsString(model) ? ", model " : "",
                cJSON_IsString(model) ? model->valuestring : "");
    cJSON_Delete(name);
    cJSON_Delete(model);
    read_status(f, false);
    if (f->lost) {
        gw_fail(err, GW_E_IO, 0, "%s: the device stopped answering", f->where);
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

/* doubt: why the value is uncertain, or NULL */
static void set_value(bnc *f, gw_value *v, cJSON *j, const char *doubt) {
    if (!doubt) doubt = bnc_status_doubt(f);
    if (cJSON_IsNull(j)) { /* a relinquished or null value: JSON null */
        cJSON_Delete(j);
        j = NULL;
    }
    gw_value_clear(v);
    gw_value_init(v, j, doubt ? GW_Q_UNCERTAIN : GW_Q_GOOD);
    if (doubt) v->status_detail = strdup(doubt);
}

static bool same(const bn_addr *a, const bn_addr *b) {
    return a->type == b->type && a->instance == b->instance && a->property == b->property && a->index == b->index;
}

/* The status-flags result of an object (in-alarm, fault, overridden, out-of-service): why its
 * values are uncertain, or NULL. */
static const char *flags_doubt(const bn_result *res, size_t n, const bn_addr *a) {
    bn_addr sf = {a->type, a->instance, BN_PROP_STATUS_FLAGS, BN_NO_INDEX};
    for (size_t i = 0; i < n; i++) {
        if (!same(&res[i].a, &sf) || res[i].error) continue;
        char *why = NULL;
        cJSON *j = bn_decode_values(res[i].val, res[i].vlen, &sf, &why);
        free(why);
        const char *d = NULL;
        if (cJSON_IsTrue(cJSON_GetArrayItem(j, 1))) d = "the object reports a fault";
        else if (cJSON_IsTrue(cJSON_GetArrayItem(j, 3))) d = "the object is out of service";
        cJSON_Delete(j);
        return d;
    }
    return NULL;
}

static bool lost_err(gw_err *err) { return gw_fail(err, GW_E_IO, 0, "the connection to the device was lost"); }

/* ReadProperty of each address of the batch */
static bool read_each(bnc *f, const bn_addr *addrs, const size_t *idx, size_t n, gw_value *out, gw_err *err) {
    for (size_t k = 0; k < n; k++) {
        int e;
        char *why = NULL;
        cJSON *j = bnc_read_one(f, &addrs[idx[k]], &e, &why);
        if (e == ECONNABORTED) {
            free(why);
            return lost_err(err);
        }
        if (j) set_value(f, &out[idx[k]], j, NULL);
        else bad(&out[idx[k]], "%s", why ? why : "no value");
        out[idx[k]].refused = !j && f->refused;
        free(why);
    }
    return true;
}

/* One ReadPropertyMultiple for the batch idx[0..n): 1 done, 0 failed (err set), -1 too long
 * for one answer (halve and retry), -2 the device does not do ReadPropertyMultiple. */
static int read_batch(bnc *f, const bn_addr *addrs, const size_t *idx, size_t n, gw_value *out, gw_err *err) {
    const bn_addr **list = calloc(2 * n, sizeof *list);
    bn_addr *flags = calloc(n, sizeof *flags);
    size_t m = 0;
    for (size_t k = 0; k < n; k++) {
        const bn_addr *a = &addrs[idx[k]];
        list[m++] = a;
        bool want = f->status_flags && a->property == BN_PROP_PRESENT_VALUE && a->type != BN_OBJ_DEVICE;
        for (size_t j = 0; j < k && want; j++) /* once per object */
            if (addrs[idx[j]].type == a->type && addrs[idx[j]].instance == a->instance &&
                addrs[idx[j]].property == BN_PROP_PRESENT_VALUE)
                want = false;
        if (want) {
            flags[k] = (bn_addr){a->type, a->instance, BN_PROP_STATUS_FLAGS, BN_NO_INDEX};
            list[m++] = &flags[k];
        }
    }
    uint8_t params[BN_MAX_APDU];
    bn_buf w = {params, sizeof params, 0, false};
    bn_req_rpm(&w, list, m);
    int rc = 1;
    bn_apdu ap;
    int e = w.overflow ? EMSGSIZE : bnc_request(f, BN_SVC_RPM, params, w.len, &ap);
    char buf[96];
    if (e == EMSGSIZE) rc = -1;
    else if (e == ECONNABORTED) rc = lost_err(err);
    else if (e == ETIMEDOUT) {
        for (size_t k = 0; k < n; k++) bad(&out[idx[k]], "the device did not answer in time");
    } else if (ap.type == BN_PDU_REJECT && ap.reason == BN_REJECT_UNRECOGNIZED_SERVICE) rc = -2;
    else if ((ap.type == BN_PDU_ABORT &&
              (ap.reason == BN_ABORT_SEGMENTATION || ap.reason == BN_ABORT_BUFFER_OVERFLOW || ap.reason == BN_ABORT_APDU_TOO_LONG)) ||
             (ap.type == BN_PDU_COMPLEX_ACK && ap.segmented))
        rc = n > 1 ? -1 : (bad(&out[idx[0]], "the value is too long for one unsegmented answer"), 1);
    else if (ap.type != BN_PDU_COMPLEX_ACK) /* the whole request refused: read one by one */
        rc = read_each(f, addrs, idx, n, out, err) ? 1 : 0;
    else {
        bn_result *res = calloc(m, sizeof *res);
        size_t got;
        char *why = NULL;
        if (!bn_rpm_ack(&ap, res, m, &got, &why)) {
            for (size_t k = 0; k < n; k++) bad(&out[idx[k]], "%s", why);
        } else {
            for (size_t k = 0; k < n; k++) {
                const bn_addr *a = &addrs[idx[k]];
                const bn_result *r = NULL;
                for (size_t i = 0; i < got && !r; i++)
                    if (same(&res[i].a, a)) r = &res[i];
                gw_value *v = &out[idx[k]];
                if (!r) bad(v, "the device left the property out of its answer");
                else if (r->error) {
                    bad(v, "the device refused the read: %s", bn_error_text(r->err_class, r->err_code, buf, sizeof buf));
                    v->refused = bn_no_such_property(r->err_code);
                }
                else {
                    char *w2 = NULL;
                    cJSON *j = bn_decode_values(r->val, r->vlen, a, &w2);
                    if (j) set_value(f, v, j, a->property == BN_PROP_PRESENT_VALUE ? flags_doubt(res, got, a) : NULL);
                    else bad(v, "%s", w2);
                    free(w2);
                }
            }
        }
        free(why);
        free(res);
    }
    free(list);
    free(flags);
    return rc;
}

static int cmp_obj(const void *pa, const void *pb, void *ctx) {
    const bn_addr *addrs = ctx, *a = &addrs[*(const size_t *)pa], *b = &addrs[*(const size_t *)pb];
    if (a->type != b->type) return (int)a->type - (int)b->type;
    if (a->instance != b->instance) return a->instance < b->instance ? -1 : 1;
    return *(const size_t *)pa < *(const size_t *)pb ? -1 : 1;
}

bool bnc_read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    bnc *f = p;
    bn_addr *addrs = calloc(n ? n : 1, sizeof *addrs);
    size_t *idx = calloc(n ? n : 1, sizeof *idx);
    bool ok = true;
    for (size_t i = 0; i < n && ok; i++) {
        char *why = NULL;
        idx[i] = i;
        if (!bn_parse_address(addresses[i], &addrs[i], &why)) ok = gw_invalid_address(err, addresses[i], "%s", why);
        free(why);
    }
    if (ok) read_status(f, false);
    if (ok && f->lost) ok = lost_err(err);
    qsort_r(idx, n, sizeof *idx, cmp_obj, addrs); /* the properties of one object side by side */
    for (size_t i = 0; ok && i < n;) {
        size_t k = n - i < (size_t)f->max_per_request ? n - i : (size_t)f->max_per_request;
        if (f->rpm_unsupported) {
            ok = read_each(f, addrs, idx + i, k, out, err);
            i += k;
            continue;
        }
        int rc = read_batch(f, addrs, idx + i, k, out, err);
        if (rc == -1) {
            f->max_per_request = f->max_per_request > 1 ? f->max_per_request / 2 : 1;
            gw_conn_log(f->x, GW_LOG_INFO, "answers too long for one APDU: %d properties per request from now on",
                        f->max_per_request);
            continue;
        }
        if (rc == -2) {
            f->rpm_unsupported = true;
            gw_conn_log(f->x, GW_LOG_INFO, "the device does not support ReadPropertyMultiple: reading with ReadProperty");
            continue;
        }
        ok = rc == 1 && !f->lost;
        if (!ok && !err->message) lost_err(err);
        i += k;
    }
    free(addrs);
    free(idx);
    return ok;
}

static bool write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    bnc *f = p;
    bn_addr a;
    char *why = NULL;
    if (!bn_parse_address(address, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    if (bn_write_type(&a) == BN_W_NONE) return gw_invalid_address(err, address, "%s", bn_why_readonly(&a));
    int prio = (int)gw_json_num(options, "priority", f->write_priority);
    if (prio < 1 || prio > 16) return gw_fail(err, "invalid_request", 422, "priority is 1 to 16");
    uint8_t params[BN_MAX_APDU];
    bn_buf w = {params, sizeof params, 0, false};
    if (!bn_req_write_property(&w, &a, v->value, prio, &why)) {
        gw_fail(err, "invalid_request", 422, "%s: %s", address, why ? why : "the value is too large");
        free(why);
        return false;
    }
    bn_apdu ap;
    int e = bnc_request(f, BN_SVC_WRITE_PROPERTY, params, w.len, &ap);
    if (e == ECONNABORTED) return lost_err(err);
    if (e == ETIMEDOUT) return gw_fail(err, GW_E_IO, 0, "the device did not answer the write in time");
    char buf[96];
    switch (ap.type) {
    case BN_PDU_SIMPLE_ACK: return true;
    case BN_PDU_ERROR:
        return gw_fail(err, GW_E_IO, 0, "the device refused the write to %s: %s", address,
                       bn_error_text(ap.err_class, ap.err_code, buf, sizeof buf));
    case BN_PDU_REJECT:
        return gw_fail(err, GW_E_IO, 0, "the device rejected the write to %s: %s", address, bn_reject_text(ap.reason));
    case BN_PDU_ABORT:
        return gw_fail(err, GW_E_IO, 0, "the device aborted the write to %s: %s", address, bn_abort_text(ap.reason));
    default: return gw_fail(err, GW_E_IO, 0, "the device sent an unexpected answer to the write");
    }
}

const gw_conn_kind gw_kind_bacnet = {
    .kind = "bacnet",
    .device = true, .plc_state = plc_state,
    .offline_queue_key = "max_queue",
    .offline_queue_default = 0,
    .check_config = check_config,
    .validate_address = validate_address,
    .start = start,
    .stop = stop,
    .read = bnc_read_values,
    .write = write_value,
    .browse = bnc_browse,
    .browse_page = bnc_browse_page,
};
