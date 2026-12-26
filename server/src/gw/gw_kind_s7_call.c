/* The "s7" connector kind: the PLC services as methods (POST /connectors/{id}/call). Reading
 * services are always there; services that change the PLC (start, stop, clock, blocks, raw
 * PDUs) only with allow_plc_control. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "gw_conn.h"
#include "gw_s7comm.h"
#include "gw_util.h"
#include "gw_kind_s7_int.h"

#define MAX_UPLOAD (1 << 20)

typedef enum {
    M_GET_CLOCK, M_READ_SZL, M_SZL_LIST, M_LIST_BLOCKS, M_BLOCK_INFO, M_UPLOAD, M_DB_GET, M_PROTECTION, M_CP_INFO,
    M_SET_PASSWORD, M_CLEAR_PASSWORD,
    /* change the PLC */
    M_SET_CLOCK, M_STOP, M_HOT_START, M_COLD_START, M_COPY_RAM_TO_ROM, M_COMPRESS, M_DOWNLOAD, M_DELETE, M_DB_FILL,
    M_EXCHANGE, M_COUNT
} method_id;

static const char *const NAMES[M_COUNT] = {
    "get_clock", "read_szl", "szl_list", "list_blocks", "block_info", "upload_block", "db_get", "get_protection",
    "get_cp_info", "set_session_password", "clear_session_password", "set_clock", "plc_stop", "plc_hot_start",
    "plc_cold_start", "copy_ram_to_rom", "compress", "download_block", "delete_block", "db_fill", "exchange"};

static int method_of(const char *name) {
    for (int i = 0; i < M_COUNT; i++)
        if (!strcmp(name, NAMES[i])) return i;
    return -1;
}

bool s7k_valid_method(const char *name, gw_err *err) {
    if (method_of(name) >= 0) return true;
    char list[600] = "";
    for (int i = 0; i < M_COUNT; i++) strcat(strcat(list, i ? ", " : ""), NAMES[i]);
    return gw_invalid_address(err, name, "no such S7 service; one of: %s", list);
}

/* ---- arguments: by name, or by position */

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

static bool block_type_arg(const cJSON *args, int pos, uint8_t *type, gw_err *err) {
    static const struct {
        const char *name;
        uint8_t code;
    } T[] = {{"OB", S7C_BLK_OB}, {"DB", S7C_BLK_DB}, {"SDB", S7C_BLK_SDB}, {"FC", S7C_BLK_FC},
             {"SFC", S7C_BLK_SFC}, {"FB", S7C_BLK_FB}, {"SFB", S7C_BLK_SFB}};
    const cJSON *v = arg(args, "type", pos);
    for (size_t i = 0; cJSON_IsString(v) && i < sizeof T / sizeof *T; i++)
        if (!strcasecmp(v->valuestring, T[i].name)) return *type = T[i].code, true;
    return bad_arg(err, "type", "one of OB, DB, SDB, FC, SFC, FB, SFB");
}

static const char *block_type_name(uint8_t t) {
    switch (t) {
    case S7C_BLK_OB: return "OB";
    case S7C_BLK_DB: return "DB";
    case S7C_BLK_SDB: return "SDB";
    case S7C_BLK_FC: return "FC";
    case S7C_BLK_SFC: return "SFC";
    case S7C_BLK_FB: return "FB";
    case S7C_BLK_SFB: return "SFB";
    }
    return "unknown";
}

/* ---- results */

static void add_b64(cJSON *o, const char *key, const uint8_t *b, size_t n) {
    char *s = gw_base64_encode(b, n, false);
    cJSON_AddStringToObject(o, key, s ? s : "");
    free(s);
}

static void add_time(cJSON *o, const char *key, int64_t unix_ms) {
    if (!unix_ms) return;
    char b[32];
    gw_ts_format(unix_ms, b);
    cJSON_AddStringToObject(o, key, b);
}

static cJSON *block_json(const s7c_block_info *bi) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", block_type_name(bi->type));
    cJSON_AddNumberToObject(o, "number", bi->number);
    cJSON_AddNumberToObject(o, "language", bi->lang);
    cJSON_AddNumberToObject(o, "flags", bi->flags);
    cJSON_AddNumberToObject(o, "mc7_size", bi->mc7_size);
    cJSON_AddNumberToObject(o, "load_size", bi->load_size);
    cJSON_AddNumberToObject(o, "local_data", bi->local_data);
    cJSON_AddNumberToObject(o, "sbb_length", bi->sbb_length);
    cJSON_AddNumberToObject(o, "checksum", bi->checksum);
    if (bi->version) cJSON_AddNumberToObject(o, "version", bi->version);
    if (bi->author[0]) cJSON_AddStringToObject(o, "author", bi->author);
    if (bi->family[0]) cJSON_AddStringToObject(o, "family", bi->family);
    if (bi->name[0]) cJSON_AddStringToObject(o, "name", bi->name);
    add_time(o, "code_date", bi->code_time);
    add_time(o, "interface_date", bi->intf_time);
    return o;
}

/* {outputs, output_list, status} from an object of outputs */
static cJSON *result(cJSON *outputs) {
    cJSON *r = cJSON_CreateObject(), *list = cJSON_CreateArray(), *it;
    cJSON_ArrayForEach(it, outputs) cJSON_AddItemToArray(list, cJSON_Duplicate(it, true));
    cJSON_AddItemToObject(r, "outputs", outputs);
    cJSON_AddItemToObject(r, "output_list", list);
    cJSON_AddStringToObject(r, "status", "Good");
    return r;
}

/* A failed service: the connection is gone, or the PLC (or the caller) said no. */
static cJSON *failed(s7c *c, int rc, cJSON *outputs, gw_err *err) {
    cJSON_Delete(outputs);
    if (!S7C_CONN_OK(rc)) return s7k_lost(c, rc, err), NULL;
    char eb[256];
    gw_fail(err, "method_failed", 502, "%s", s7c_strerror(rc, eb, sizeof eb));
    return NULL;
}

/* ---- the clock as text: YYYY-MM-DDThh:mm:ss[.mmm], local time of the PLC */

static bool parse_time(const char *s, s7c_time *t) {
    if (!strcmp(s, "now")) {
        struct timespec ts;
        struct tm tm;
        clock_gettime(CLOCK_REALTIME, &ts);
        localtime_r(&ts.tv_sec, &tm);
        *t = (s7c_time){tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec,
                        (int)(ts.tv_nsec / 1000000), tm.tm_wday + 1};
        return true;
    }
    int ms = 0, used = 0;
    *t = (s7c_time){0};
    if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d%n", &t->year, &t->month, &t->day, &t->hour, &t->minute, &t->second,
               &used) != 6)
        return false;
    s += used;
    if (*s == '.') {
        int k = 0;
        for (s++; *s >= '0' && *s <= '9'; s++, k++)
            if (k < 3) ms = ms * 10 + (*s - '0');
        while (k > 0 && k < 3) ms *= 10, k++;
    }
    if (*s) return false;
    t->ms = ms;
    struct tm tm = {.tm_year = t->year - 1900, .tm_mon = t->month - 1, .tm_mday = t->day, .tm_hour = 12};
    if (timegm(&tm) == (time_t)-1) return false;
    t->weekday = tm.tm_wday + 1;
    return tm.tm_mday == t->day; /* no 31 February */
}

/* ---- the call */

bool s7k_call_writes(const char *method) {
    int m = method_of(method);
    return m < 0 || m >= M_SET_CLOCK;
}

cJSON *s7k_call(void *p, const char *method, const char *object, const cJSON *args, const cJSON *options,
                gw_err *err) {
    (void)object, (void)options;
    s7c *c = p;
    int m = method_of(method);
    if (m < 0) return s7k_valid_method(method, err), NULL;
    if (m >= M_SET_CLOCK && !c->allow_control) {
        gw_fail(err, "forbidden", 403, "%s changes the PLC; set allow_plc_control in the connector to allow it",
                method);
        return NULL;
    }
    cJSON *o = cJSON_CreateObject();
    int rc = 0, a = 0, b = 0;
    uint8_t type = 0;
    size_t n = 0;
    switch ((method_id)m) {
    case M_GET_CLOCK: {
        s7c_time t;
        if ((rc = s7c_get_clock(c->cli, &t))) break;
        char s[40];
        snprintf(s, sizeof s, "%04d-%02d-%02dT%02d:%02d:%02d.%03d", t.year, t.month, t.day, t.hour, t.minute, t.second,
                 t.ms);
        cJSON_AddStringToObject(o, "time", s);
        break;
    }
    case M_READ_SZL: {
        if (!int_arg(args, "id", 0, 0, 0xFFFF, -1, &a, err) || !int_arg(args, "index", 1, 0, 0xFFFF, 0, &b, err))
            return cJSON_Delete(o), NULL;
        uint8_t *buf = malloc(65536);
        if (!buf || (rc = s7c_szl(c->cli, (uint16_t)a, (uint16_t)b, buf, 65536, &n))) {
            free(buf);
            if (!rc) rc = S7C_E_NOMEM;
            break;
        }
        cJSON_AddNumberToObject(o, "id", a);
        cJSON_AddNumberToObject(o, "index", b);
        add_b64(o, "data", buf, n);
        free(buf);
        break;
    }
    case M_SZL_LIST: {
        uint16_t ids[1024];
        if ((rc = s7c_szl_list(c->cli, ids, 1024, &n))) break;
        cJSON *l = cJSON_AddArrayToObject(o, "ids");
        for (size_t i = 0; i < n; i++) cJSON_AddItemToArray(l, cJSON_CreateNumber(ids[i]));
        break;
    }
    case M_LIST_BLOCKS: {
        const cJSON *t = arg(args, "type", 0);
        if (!t || cJSON_IsNull(t)) {
            s7c_block_counts k;
            if ((rc = s7c_list_blocks(c->cli, &k))) break;
            cJSON *cnt = cJSON_AddObjectToObject(o, "counts");
            const struct {
                const char *name;
                int v;
            } C[] = {{"OB", k.ob}, {"FB", k.fb}, {"FC", k.fc}, {"SFB", k.sfb}, {"SFC", k.sfc}, {"DB", k.db}, {"SDB", k.sdb}};
            for (size_t i = 0; i < sizeof C / sizeof *C; i++) cJSON_AddNumberToObject(cnt, C[i].name, C[i].v);
            break;
        }
        if (!block_type_arg(args, 0, &type, err)) return cJSON_Delete(o), NULL;
        uint16_t *list = malloc(0x10000 * sizeof *list);
        if (!list || (rc = s7c_list_blocks_of_type(c->cli, type, list, 0x10000, &n))) {
            free(list);
            if (!rc) rc = S7C_E_NOMEM;
            break;
        }
        cJSON *l = cJSON_AddArrayToObject(o, "numbers");
        for (size_t i = 0; i < n; i++) cJSON_AddItemToArray(l, cJSON_CreateNumber(list[i]));
        free(list);
        break;
    }
    case M_BLOCK_INFO: {
        s7c_block_info bi;
        if (!block_type_arg(args, 0, &type, err) || !int_arg(args, "number", 1, 0, 65535, -1, &a, err))
            return cJSON_Delete(o), NULL;
        if ((rc = s7c_get_block_info(c->cli, type, a, &bi))) break;
        cJSON_AddItemToObject(o, "block", block_json(&bi));
        break;
    }
    case M_UPLOAD: {
        if (!block_type_arg(args, 0, &type, err) || !int_arg(args, "number", 1, 0, 65535, -1, &a, err))
            return cJSON_Delete(o), NULL;
        const cJSON *full = arg(args, "full", 2);
        uint8_t *buf = malloc(MAX_UPLOAD);
        if (!buf || (rc = s7c_upload(c->cli, type, a, cJSON_IsTrue(full), buf, MAX_UPLOAD, &n))) {
            free(buf);
            if (!rc) rc = S7C_E_NOMEM;
            break;
        }
        cJSON_AddNumberToObject(o, "size", (double)n);
        add_b64(o, "data", buf, n);
        free(buf);
        break;
    }
    case M_DB_GET: {
        if (!int_arg(args, "db", 0, 1, 65535, -1, &a, err)) return cJSON_Delete(o), NULL;
        uint8_t *buf = malloc(65536);
        if (!buf || (rc = s7c_db_get(c->cli, a, buf, 65536, &n))) {
            free(buf);
            if (!rc) rc = S7C_E_NOMEM;
            break;
        }
        cJSON_AddNumberToObject(o, "size", (double)n);
        add_b64(o, "data", buf, n);
        free(buf);
        break;
    }
    case M_PROTECTION: {
        s7c_protection pr;
        if ((rc = s7c_get_protection(c->cli, &pr))) break;
        cJSON_AddNumberToObject(o, "sch_schal", pr.sch_schal);
        cJSON_AddNumberToObject(o, "sch_par", pr.sch_par);
        cJSON_AddNumberToObject(o, "sch_rel", pr.sch_rel);
        cJSON_AddNumberToObject(o, "bart_sch", pr.bart_sch);
        cJSON_AddNumberToObject(o, "anl_sch", pr.anl_sch);
        break;
    }
    case M_CP_INFO: {
        s7c_cp_info cp;
        if ((rc = s7c_get_cp_info(c->cli, &cp))) break;
        cJSON_AddNumberToObject(o, "max_pdu", cp.max_pdu);
        cJSON_AddNumberToObject(o, "max_connections", cp.max_connections);
        cJSON_AddNumberToObject(o, "mpi_rate", cp.mpi_rate);
        cJSON_AddNumberToObject(o, "bus_rate", cp.bus_rate);
        break;
    }
    case M_SET_PASSWORD: {
        const cJSON *pw = arg(args, "password", 0);
        if (!cJSON_IsString(pw) || strlen(pw->valuestring) > 8)
            return cJSON_Delete(o), bad_arg(err, "password", "a string of at most 8 characters"), NULL;
        rc = s7c_password(c->cli, pw->valuestring);
        break;
    }
    case M_CLEAR_PASSWORD: rc = s7c_clear_password(c->cli); break;
    case M_SET_CLOCK: {
        const cJSON *t = arg(args, "time", 0);
        s7c_time tm;
        if (!cJSON_IsString(t) || !parse_time(t->valuestring, &tm) || tm.year < 1990 || tm.year > 2089)
            return cJSON_Delete(o), bad_arg(err, "time", "\"now\" or YYYY-MM-DDThh:mm:ss[.mmm], 1990 to 2089"), NULL;
        rc = s7c_set_clock(c->cli, &tm);
        break;
    }
    case M_STOP: rc = s7c_plc_stop(c->cli); break;
    case M_HOT_START: rc = s7c_plc_hot_start(c->cli); break;
    case M_COLD_START: rc = s7c_plc_cold_start(c->cli); break;
    case M_COPY_RAM_TO_ROM:
    case M_COMPRESS:
        if (!int_arg(args, "timeout_ms", 0, 100, 600000, 60000, &a, err)) return cJSON_Delete(o), NULL;
        rc = m == M_COMPRESS ? s7c_compress(c->cli, a) : s7c_copy_ram_to_rom(c->cli, a);
        break;
    case M_DOWNLOAD: {
        const cJSON *d = arg(args, "data", 0);
        uint8_t *im = cJSON_IsString(d) ? gw_base64_decode(d->valuestring, &n, false) : NULL;
        if (!im) return cJSON_Delete(o), bad_arg(err, "data", "the block image, base64 (as upload_block full gives it)"), NULL;
        if (!int_arg(args, "number", 1, 0, 65535, 0, &a, err)) return free(im), cJSON_Delete(o), NULL;
        const cJSON *num = arg(args, "number", 1);
        rc = s7c_download(c->cli, num && !cJSON_IsNull(num) ? a : -1, im, n);
        free(im);
        if (rc == S7C_E_BLOCK) return cJSON_Delete(o), bad_arg(err, "data", "not a valid S7 block image"), NULL;
        break;
    }
    case M_DELETE:
        if (!block_type_arg(args, 0, &type, err) || !int_arg(args, "number", 1, 0, 65535, -1, &a, err))
            return cJSON_Delete(o), NULL;
        rc = s7c_delete_block(c->cli, type, a);
        break;
    case M_DB_FILL:
        if (!int_arg(args, "db", 0, 1, 65535, -1, &a, err) || !int_arg(args, "value", 1, 0, 255, 0, &b, err))
            return cJSON_Delete(o), NULL;
        rc = s7c_db_fill(c->cli, a, (uint8_t)b);
        break;
    case M_EXCHANGE: {
        const cJSON *d = arg(args, "pdu", 0);
        uint8_t *q = cJSON_IsString(d) ? gw_base64_decode(d->valuestring, &n, false) : NULL;
        if (!q || n < 10 || n > 2048 || q[0] != 0x32)
            return free(q), cJSON_Delete(o), bad_arg(err, "pdu", "an S7 PDU (starting 0x32), base64"), NULL;
        uint8_t out[2048];
        size_t on;
        rc = s7c_exchange(c->cli, q, n, out, sizeof out, &on);
        free(q);
        if (!rc) add_b64(o, "reply", out, on);
        break;
    }
    case M_COUNT: break;
    }
    if (rc == S7C_ALREADY) {
        cJSON_AddBoolToObject(o, "already", true); /* start or stop: nothing to do */
        rc = 0;
    }
    if (rc) return failed(c, rc, o, err);
    if (m >= M_SET_CLOCK) gw_conn_log(c->x, GW_LOG_INFO, "PLC service %s done", method);
    return result(o);
}
