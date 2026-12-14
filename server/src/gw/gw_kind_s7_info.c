/* The "s7" connector kind: browse (data blocks and memory areas) and describe (an address,
 * or the CPU: identification and state). */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "gw_conn.h"
#include "gw_s7.h"
#include "gw_s7comm.h"
#include "gw_kind_s7_int.h"

/* Root: the data blocks and the memory areas, in one request however many blocks the
 * CPU has (a block's size costs a request of its own, so it is in describe). A data
 * block lists nothing: S7comm carries no symbols. */

#define S7_MAX_BLOCKS 0x10000

cJSON *s7k_browse(void *p, const char *node, gw_err *err) {
    s7c *c = p;
    cJSON *items = cJSON_CreateArray();
    if (node && *node) return items;
    uint16_t *list = malloc(S7_MAX_BLOCKS * sizeof *list);
    if (!list) {
        cJSON_Delete(items);
        return gw_fail(err, "internal", 500, "out of memory"), NULL;
    }
    size_t count = 0;
    int rc = s7c_list_dbs(c->cli, list, S7_MAX_BLOCKS, &count);
    char eb[256];
    if (rc && s7k_conn_error(rc)) {
        free(list);
        cJSON_Delete(items);
        s7k_lost(c, rc, err);
        return NULL;
    }
    if (!rc) {
        for (size_t i = 0; i < count; i++) {
            char addr[32], name[16];
            snprintf(addr, sizeof addr, "DB%u.DBB0", list[i]);
            snprintf(name, sizeof name, "DB%u", list[i]);
            cJSON *it = gw_browse_item(addr, name, NULL, "DataBlock", NULL, false);
            cJSON_AddNumberToObject(it, "db_number", list[i]);
            cJSON_AddItemToArray(items, it);
        }
    } else {
        gw_conn_log(c->x, GW_LOG_DEBUG, "listing data blocks: %s", s7k_item_why(rc, eb, sizeof eb));
    }
    free(list);
    static const struct {
        const char *addr, *name, *dn;
    } AREAS[] = {{"IB0", "I", "Inputs"}, {"QB0", "Q", "Outputs"}, {"MB0", "M", "Bit memory"}};
    for (size_t i = 0; i < 3; i++)
        cJSON_AddItemToArray(items, gw_browse_item(AREAS[i].addr, AREAS[i].name, AREAS[i].dn, "Area", NULL, false));
    return items;
}

static void add_text(cJSON *o, const char *key, const char *s) {
    char b[64];
    size_t n = strnlen(s, sizeof b - 1);
    memcpy(b, s, n);
    while (n && b[n - 1] == ' ') n--;
    b[n] = 0;
    if (n) cJSON_AddStringToObject(o, key, b);
}

/* The CPU: order code, firmware, names, RUN/STOP, PDU size. NULL when the connection broke. */
static cJSON *cpu_json(s7c *c, gw_err *err) {
    s7c_cpu_info ci;
    int rc = s7c_get_cpu_info(c->cli, &ci);
    if (s7k_conn_error(rc)) return s7k_lost(c, rc, err), NULL;
    cJSON *o = cJSON_CreateObject();
    add_text(o, "module_type", ci.module_type);
    add_text(o, "serial_number", ci.serial_number);
    add_text(o, "plant_id", ci.as_name);
    add_text(o, "module_name", ci.module_name);
    add_text(o, "order_code", ci.order_code);
    if (ci.fw[0] >= 0) {
        char fw[24];
        snprintf(fw, sizeof fw, "V%d.%d.%d", ci.fw[0], ci.fw[1], ci.fw[2]);
        cJSON_AddStringToObject(o, "firmware", fw);
    }
    int st = S7C_CPU_UNKNOWN;
    rc = s7c_cpu_state(c->cli, &st);
    if (s7k_conn_error(rc)) {
        cJSON_Delete(o);
        return s7k_lost(c, rc, err), NULL;
    }
    cJSON_AddStringToObject(o, "state", st == S7C_CPU_RUN ? "run" : st == S7C_CPU_STOP ? "stop" : "unknown");
    cJSON_AddNumberToObject(o, "pdu_size", c->pdu);
    return o;
}

/* How an address is read (area, offset, type, size, datatype), and the CPU. */
cJSON *s7k_describe(void *p, const char *address, gw_err *err) {
    s7c *c = p;
    s7_addr a;
    char *why = NULL;
    if (!s7_parse_address_udt(address, c->udts, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return NULL;
    }
    cJSON *cpu = cpu_json(c, err);
    if (!cpu) return NULL;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "address", address);
    cJSON_AddStringToObject(o, "area", s7_area_name(a.area));
    if (a.area == S7_DB) {
        cJSON_AddNumberToObject(o, "db", a.db);
        int mc7 = 0;
        int brc = s7c_db_size(c->cli, (int)a.db, &mc7);
        if (brc && s7k_conn_error(brc)) {
            cJSON_Delete(o);
            cJSON_Delete(cpu);
            s7k_lost(c, brc, err);
            return NULL;
        }
        if (!brc) cJSON_AddNumberToObject(o, "db_size", mc7);
    }
    cJSON_AddNumberToObject(o, s7k_tc(a.area) ? "number" : "byte", a.start);
    if (a.type == S7_BOOL) cJSON_AddNumberToObject(o, "bit", a.bit);
    cJSON_AddStringToObject(o, "type", a.type == S7_UDT ? s7_struct_name(a.udt) : s7_type_name(a.type));
    if (a.count) cJSON_AddNumberToObject(o, "count", a.count);
    cJSON_AddNumberToObject(o, "size", s7_size(&a));
    if (a.type == S7_UDT) {
        cJSON_AddNumberToObject(o, "udt_size", s7_struct_size(a.udt));
        /* the members of the first element, each with its own address */
        s7_addr first = a;
        first.count = 0;
        cJSON_AddItemToObject(o, "members", s7_struct_members(&first, 2000));
    }
    cJSON_AddStringToObject(o, "datatype", s7_datatype(&a));
    cJSON_AddBoolToObject(o, "writable", !s7_not_writable(&a));
    cJSON_AddItemToObject(o, "cpu", cpu);
    return o;
}
