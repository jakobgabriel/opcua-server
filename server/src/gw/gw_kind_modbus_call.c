/* The "modbus" connector kind: register bits and the device's services as methods
 * (POST /connectors/{id}/call): mask write, read/write multiple registers, report server id,
 * device identification, the requests-in-flight state and, with allow_raw_requests, any
 * function as a raw request. */
#define _GNU_SOURCE
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_kind_modbus_int.h"
#include "gw_util.h"

/* ---- register bits */

static bool device_failed(int result, gw_err *err) {
    char eb[128];
    return gw_fail(err, GW_E_IO, 0, "%s", mbcl_strerror(result, eb, sizeof eb));
}

bool mbk_write_bit(mbc *m, const mb_addr *a, bool v, gw_err *err) {
    uint16_t bit = (uint16_t)(1u << a->bit), regs[2] = {(uint16_t)~bit, v ? bit : 0};
    int rc;
    if (m->mask_write) {
        mbcl_req r = {.unit = (uint8_t)a->unit, .fc = MBCL_FC_MASK_WRITE, .addr = (uint16_t)a->offset, .count = 1,
                      .regs = regs};
        if ((rc = mbk_run(m, &r, 1)) < 0) return mbk_conn_failed(m, rc, err);
        if (r.result != MBCL_E_EXCEPTION(1)) return !r.result || device_failed(r.result, err);
        m->mask_write = false; /* the device has no function 22 */
        gw_conn_log(m->x, GW_LOG_WARN, "the device has no mask write register: register bits are read, changed, written");
    }
    if (a->unit == 0) return gw_fail(err, "invalid_request", 422, "a broadcast cannot read the register to change its bit");
    uint16_t reg = 0;
    mbcl_req r = {.unit = (uint8_t)a->unit, .fc = MBCL_FC_READ_HR, .addr = (uint16_t)a->offset, .count = 1, .regs = &reg};
    if ((rc = mbk_run(m, &r, 1)) < 0) return mbk_conn_failed(m, rc, err);
    if (r.result) return device_failed(r.result, err);
    reg = (uint16_t)((reg & regs[0]) | regs[1]);
    r.fc = m->single_write ? MBCL_FC_WRITE_REG : MBCL_FC_WRITE_REGS;
    if ((rc = mbk_run(m, &r, 1)) < 0) return mbk_conn_failed(m, rc, err);
    return !r.result || device_failed(r.result, err);
}

/* ---- methods */

typedef enum { M_DEVICE_ID, M_SERVER_ID, M_MASK_WRITE, M_READ_WRITE, M_IN_FLIGHT, M_RAW, M_COUNT } method_id;

static const char *const NAMES[M_COUNT] = {"read_device_identification", "report_server_id", "mask_write_register",
                                           "read_write_registers", "in_flight", "raw_request"};

static int method_of(const char *name) {
    for (int i = 0; i < M_COUNT; i++)
        if (!strcmp(name, NAMES[i])) return i;
    return -1;
}

bool mbk_valid_method(const char *name, gw_err *err) {
    if (method_of(name) >= 0) return true;
    char list[256] = "";
    for (int i = 0; i < M_COUNT; i++) strcat(strcat(list, i ? ", " : ""), NAMES[i]);
    return gw_invalid_address(err, name, "no such Modbus method; one of: %s", list);
}

/* arguments: by name, or by position */
static const cJSON *arg(const cJSON *args, const char *name, int pos) {
    return cJSON_IsArray(args) ? cJSON_GetArrayItem(args, pos) : cJSON_GetObjectItem(args, name);
}

static bool bad_arg(gw_err *err, const char *name, const char *why) {
    char ptr[64];
    snprintf(ptr, sizeof ptr, "/args/%s", name);
    gw_fail(err, "invalid_arguments", 422, "%s: %s", name, why);
    gw_err_add(err, ptr, why);
    return false;
}

static bool int_arg(const cJSON *args, const char *name, int pos, int lo, int hi, int def, int *out, gw_err *err) {
    const cJSON *v = arg(args, name, pos);
    if (!v || cJSON_IsNull(v)) {
        if (def < lo) return bad_arg(err, name, "required");
        *out = def;
        return true;
    }
    if (!cJSON_IsNumber(v) || v->valuedouble != (int)v->valuedouble || v->valueint < lo || v->valueint > hi) {
        char why[64];
        snprintf(why, sizeof why, "an integer from %d to %d", lo, hi);
        return bad_arg(err, name, why);
    }
    *out = v->valueint;
    return true;
}

/* A holding register address, as the connector writes them (unit and address_base apply) */
static bool reg_arg(mbc *m, const cJSON *args, const char *name, int pos, mb_addr *a, gw_err *err) {
    const cJSON *v = arg(args, name, pos);
    char *why = NULL;
    if (!cJSON_IsString(v)) return bad_arg(err, name, "a register address such as hr/100");
    if (!mb_parse_address(v->valuestring, &m->d, a, &why)) {
        bad_arg(err, name, why);
        free(why);
        return false;
    }
    if (a->table != MB_HR || a->has_bit || a->type != MB_U16)
        return bad_arg(err, name, "a holding register of type uint16, such as hr/100");
    return true;
}

static void add_b64(cJSON *o, const char *key, const uint8_t *b, size_t n) {
    char *s = gw_base64_encode(b, n, false);
    cJSON_AddStringToObject(o, key, s ? s : "");
    free(s);
}

static cJSON *device_id_json(const mbcl_device_id *id) {
    static const char *const NAME[7] = {"VendorName", "ProductCode", "MajorMinorRevision", "VendorUrl",
                                        "ProductName", "ModelName", "UserApplicationName"};
    cJSON *o = cJSON_CreateObject(), *objs = cJSON_AddObjectToObject(o, "objects");
    cJSON_AddNumberToObject(o, "conformity", id->conformity);
    for (size_t i = 0; i < id->n; i++) {
        const mbcl_object *ob = &id->obj[i];
        char key[32];
        if (ob->id < 7) snprintf(key, sizeof key, "%s", NAME[ob->id]);
        else snprintf(key, sizeof key, "0x%02X", ob->id);
        bool text = true;
        for (int k = 0; k < ob->len; k++) text = text && (isprint((unsigned char)ob->value[k]) || ob->value[k] == ' ');
        if (cJSON_GetObjectItem(objs, key)) continue; /* a device that repeats an object: the first one */
        if (text) cJSON_AddStringToObject(objs, key, ob->value);
        else add_b64(objs, key, (const uint8_t *)ob->value, ob->len);
    }
    return o;
}

static cJSON *result(cJSON *outputs) {
    cJSON *r = cJSON_CreateObject(), *list = cJSON_CreateArray(), *it;
    cJSON_ArrayForEach(it, outputs) cJSON_AddItemToArray(list, cJSON_Duplicate(it, true));
    cJSON_AddItemToObject(r, "outputs", outputs);
    cJSON_AddItemToObject(r, "output_list", list);
    cJSON_AddStringToObject(r, "status", "Good");
    return r;
}

/* rc < 0: the connection is gone; > 0: the device said no or did not answer */
static cJSON *failed(mbc *m, int rc, cJSON *o, gw_err *err) {
    cJSON_Delete(o);
    if (rc < 0) return mbk_conn_failed(m, rc, err), NULL;
    char eb[128];
    gw_fail(err, "method_failed", 502, "%s", mbcl_strerror(rc, eb, sizeof eb));
    return NULL;
}

static int run_one(mbc *m, mbcl_req *r) {
    int rc = mbk_run(m, r, 1);
    return rc < 0 ? rc : r->result;
}

bool mbk_call_writes(const char *method) {
    int id = method_of(method);
    return id < 0 || id == M_MASK_WRITE || id == M_READ_WRITE || id == M_RAW;
}

cJSON *mbk_call(void *p, const char *method, const char *object, const cJSON *args, const cJSON *options, gw_err *err) {
    (void)object, (void)options;
    mbc *m = p;
    int id = method_of(method);
    if (id < 0) return mbk_valid_method(method, err), NULL;
    if (id == M_RAW && !m->allow_raw) {
        gw_fail(err, "forbidden", 403, "raw_request sends any function to the device; set allow_raw_requests in the "
                                       "connector to allow it");
        return NULL;
    }
    cJSON *o = cJSON_CreateObject();
    int rc = 0, unit = 0, a = 0, b = 0;
    uint8_t buf[MBCL_MAX_PDU];
    switch ((method_id)id) {
    case M_DEVICE_ID: {
        static const char *const CAT[3] = {"basic", "regular", "extended"};
        const cJSON *c = arg(args, "category", 0);
        int cat = 1;
        if (c && !cJSON_IsNull(c)) {
            cat = 0;
            for (int i = 0; i < 3 && cJSON_IsString(c); i++)
                if (!strcmp(c->valuestring, CAT[i])) cat = i + 1;
            if (!cat) return cJSON_Delete(o), bad_arg(err, "category", "basic, regular or extended"), NULL;
        }
        if (!int_arg(args, "unit", 1, 0, 255, m->d.unit, &unit, err)) return cJSON_Delete(o), NULL;
        mbcl_device_id *dev = malloc(sizeof *dev);
        if (!dev) return cJSON_Delete(o), gw_fail(err, "internal", 500, "out of memory"), NULL;
        rc = mbcl_read_device_id(m->cli, (uint8_t)unit, cat, dev);
        if (rc < 0) {
            char b2[128];
            gw_conn_lost(m->x, "%s", mbcl_strerror(rc, b2, sizeof b2));
        }
        if (!rc) {
            cJSON_Delete(o);
            o = device_id_json(dev);
            cJSON_AddStringToObject(o, "category", CAT[cat - 1]);
        }
        free(dev);
        break;
    }
    case M_SERVER_ID: {
        if (!int_arg(args, "unit", 0, 0, 255, m->d.unit, &unit, err)) return cJSON_Delete(o), NULL;
        mbcl_req r = {.unit = (uint8_t)unit, .fc = MBCL_FC_REPORT_ID, .out = buf, .out_cap = sizeof buf};
        if ((rc = run_one(m, &r))) break;
        /* byte count, server id, run indicator, additional data. The length of the server id is
         * the device's own; one byte, as nearly every device has it, is assumed. */
        if (r.out_len >= 2) cJSON_AddNumberToObject(o, "server_id", buf[1]);
        if (r.out_len >= 3 && (buf[2] == 0 || buf[2] == 0xFF)) cJSON_AddBoolToObject(o, "run", buf[2] == 0xFF);
        add_b64(o, "data", buf + 1, r.out_len - 1);
        break;
    }
    case M_MASK_WRITE: {
        mb_addr ad;
        if (!reg_arg(m, args, "address", 0, &ad, err) || !int_arg(args, "and_mask", 1, 0, 0xFFFF, -1, &a, err) ||
            !int_arg(args, "or_mask", 2, 0, 0xFFFF, -1, &b, err))
            return cJSON_Delete(o), NULL;
        uint16_t regs[2] = {(uint16_t)a, (uint16_t)b};
        mbcl_req r = {.unit = (uint8_t)ad.unit, .fc = MBCL_FC_MASK_WRITE, .addr = (uint16_t)ad.offset, .count = 1,
                      .regs = regs};
        rc = run_one(m, &r);
        break;
    }
    case M_READ_WRITE: {
        mb_addr ra, wa;
        const cJSON *vals = arg(args, "values", 3), *v;
        if (!reg_arg(m, args, "read", 0, &ra, err) ||
            !int_arg(args, "count", 1, 1, MBCL_MAX_READ_REGS, -1, &a, err) || !reg_arg(m, args, "write", 2, &wa, err))
            return cJSON_Delete(o), NULL;
        int nv = cJSON_GetArraySize(vals);
        if (!cJSON_IsArray(vals) || nv < 1 || nv > MBCL_MAX_RW_WRITE)
            return cJSON_Delete(o), bad_arg(err, "values", "1 to 121 register values"), NULL;
        if (ra.unit != wa.unit) return cJSON_Delete(o), bad_arg(err, "write", "the same unit as read"), NULL;
        uint16_t w[MBCL_MAX_RW_WRITE], regs[MBCL_MAX_READ_REGS];
        int i = 0;
        cJSON_ArrayForEach(v, vals) {
            if (!cJSON_IsNumber(v) || v->valuedouble != (int)v->valuedouble || v->valueint < 0 || v->valueint > 0xFFFF)
                return cJSON_Delete(o), bad_arg(err, "values", "register values, 0 to 65535"), NULL;
            w[i++] = (uint16_t)v->valueint;
        }
        mbcl_req r = {.unit = (uint8_t)ra.unit, .fc = MBCL_FC_READ_WRITE, .addr = (uint16_t)ra.offset, .count = (uint16_t)a,
                      .regs = regs, .waddr = (uint16_t)wa.offset, .wcount = (uint16_t)nv, .wregs = w};
        if (ra.offset + a > 65536 || wa.offset + nv > 65536)
            return cJSON_Delete(o), bad_arg(err, "count", "the registers run past 65535"), NULL;
        if ((rc = run_one(m, &r))) break;
        cJSON *l = cJSON_AddArrayToObject(o, "values");
        for (int k = 0; k < a; k++) cJSON_AddItemToArray(l, cJSON_CreateNumber(regs[k]));
        break;
    }
    case M_IN_FLIGHT: {
        int level, ceiling;
        mbcl_in_flight(m->cli, &level, &ceiling);
        cJSON_AddStringToObject(o, "mode", m->rtu ? "rtu" : m->auto_in_flight ? "auto" : "fixed");
        cJSON_AddNumberToObject(o, "level", level);
        cJSON_AddNumberToObject(o, "ceiling", ceiling);
        break;
    }
    case M_RAW: {
        const cJSON *d = arg(args, "data", 1);
        size_t n = 0;
        uint8_t *q = NULL;
        if (!int_arg(args, "function", 0, 1, 127, -1, &a, err) || !int_arg(args, "unit", 2, 0, 255, m->d.unit, &unit, err))
            return cJSON_Delete(o), NULL;
        if (d && !cJSON_IsNull(d) && (!cJSON_IsString(d) || !(q = gw_base64_decode(d->valuestring, &n, false)) ||
                                      n > MBCL_MAX_PDU - 1))
            return free(q), cJSON_Delete(o), bad_arg(err, "data", "the request data after the function code, base64"), NULL;
        mbcl_req r = {.unit = (uint8_t)unit, .fc = (uint8_t)a, .data = q, .data_len = n, .out = buf, .out_cap = sizeof buf};
        rc = run_one(m, &r);
        free(q);
        if (rc == MBCL_E_REQUEST)
            return cJSON_Delete(o), bad_arg(err, "function", "a function with its own fields (use the write or "
                                                             "the other methods), or one whose reply length "
                                                             "an RTU line cannot know"), NULL;
        if (!rc) add_b64(o, "reply", buf, r.out_len);
        break;
    }
    case M_COUNT: break;
    }
    if (rc) return failed(m, rc, o, err);
    return result(o);
}
