/* Browse of the "bacnet" connector kind: the objects of the device (its object-list) with their
 * object-name, read once per connection and then answered from memory, paged and filtered. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "gw_kind_bacnet.h"
#include "gw_util.h"

#define MAX_OBJECTS 100000

/* the values of the given addresses (strings), NULL where a read failed; false when the
 * connection was lost */
static bool read_strings(bnc *f, char **addrs, size_t n, cJSON **vals, gw_err *err) {
    gw_value *v = calloc(n ? n : 1, sizeof *v);
    for (size_t i = 0; i < n; i++) gw_value_init(&v[i], NULL, GW_Q_BAD);
    bool ok = bnc_read_values(f, (const char *const *)addrs, n, v, err);
    for (size_t i = 0; i < n; i++) {
        vals[i] = ok && v[i].quality != GW_Q_BAD && v[i].value ? cJSON_Duplicate(v[i].value, true) : NULL;
        gw_value_clear(&v[i]);
    }
    free(v);
    return ok;
}

/* the object-list as strings ("analog-input:3"): whole, or element by element when it is too
 * long for one answer */
static cJSON *object_list(bnc *f, gw_err *err) {
    bn_addr a = {BN_OBJ_DEVICE, f->device, BN_PROP_OBJECT_LIST, BN_NO_INDEX};
    int e;
    char *why = NULL;
    cJSON *list = bnc_read_one(f, &a, &e, &why);
    if (list && cJSON_IsArray(list)) {
        free(why);
        return list;
    }
    cJSON_Delete(list);
    if (e) {
        free(why);
        gw_fail(err, GW_E_IO, 0, "the device did not return its object-list");
        return NULL;
    }
    free(why);
    a.index = 0; /* the number of elements */
    cJSON *count = bnc_read_one(f, &a, &e, &why);
    if (!cJSON_IsNumber(count)) {
        gw_fail(err, GW_E_IO, 0, "the device did not return its object-list: %s", why ? why : "no count");
        free(why);
        cJSON_Delete(count);
        return NULL;
    }
    size_t n = count->valuedouble > MAX_OBJECTS ? MAX_OBJECTS : (size_t)count->valuedouble;
    cJSON_Delete(count);
    char **addrs = calloc(n ? n : 1, sizeof *addrs);
    cJSON **vals = calloc(n ? n : 1, sizeof *vals);
    for (size_t i = 0; i < n; i++) addrs[i] = gw_printf("device:%u.object-list[%zu]", f->device, i + 1);
    list = NULL;
    if (read_strings(f, addrs, n, vals, err)) {
        list = cJSON_CreateArray();
        for (size_t i = 0; i < n; i++)
            if (cJSON_IsString(vals[i])) cJSON_AddItemToArray(list, cJSON_CreateString(vals[i]->valuestring));
    }
    for (size_t i = 0; i < n; i++) free(addrs[i]), cJSON_Delete(vals[i]);
    free(addrs);
    free(vals);
    return list;
}

static bool load(bnc *f, gw_err *err) {
    if (f->objects) return true;
    cJSON *list = object_list(f, err);
    if (!list) return false;
    size_t n = (size_t)cJSON_GetArraySize(list);
    if (n > MAX_OBJECTS) n = MAX_OBJECTS;
    char **addrs = calloc(n ? n : 1, sizeof *addrs);
    cJSON **names = calloc(n ? n : 1, sizeof *names);
    size_t i = 0;
    const cJSON *o;
    cJSON_ArrayForEach(o, list) {
        if (i >= n) break;
        addrs[i++] = gw_printf("%s.object-name", cJSON_IsString(o) ? o->valuestring : "?");
    }
    bool ok = read_strings(f, addrs, n, names, err);
    if (ok) {
        f->objects = cJSON_CreateArray();
        i = 0;
        cJSON_ArrayForEach(o, list) {
            if (i >= n) break;
            const char *addr = cJSON_IsString(o) ? o->valuestring : NULL;
            cJSON *it = cJSON_CreateObject();
            cJSON_AddStringToObject(it, "address", addr ? addr : "");
            cJSON_AddStringToObject(it, "name", cJSON_IsString(names[i]) ? names[i]->valuestring : addr ? addr : "");
            cJSON_AddItemToArray(f->objects, it);
            i++;
        }
    }
    for (i = 0; i < n; i++) free(addrs[i]), cJSON_Delete(names[i]);
    free(addrs);
    free(names);
    cJSON_Delete(list);
    return ok;
}

static const char *datatype_of(const char *address) {
    bn_addr a;
    char *why = NULL;
    if (!bn_parse_address(address, &a, &why)) {
        free(why);
        return NULL;
    }
    if (bn_is_analog(a.type)) return "float";
    if (bn_is_binary(a.type)) return "bool";
    if (bn_is_multistate(a.type) || a.type == 48) return "uint32";
    if (a.type == 45) return "int32";
    if (a.type == 40) return "string";
    return NULL;
}

cJSON *bnc_browse_page(void *p, const char *node, const char *filter, size_t offset, size_t limit, size_t *total,
                       gw_err *err) {
    bnc *f = p;
    if (node && *node) {
        gw_invalid_address(err, node, "the device's objects have no children; browse lists them all at the top");
        return NULL;
    }
    if (!load(f, err)) return NULL;
    cJSON *items = cJSON_CreateArray();
    size_t seen = 0, kept = 0;
    const cJSON *o;
    cJSON_ArrayForEach(o, f->objects) {
        const char *addr = gw_json_str(o, "address", ""), *name = gw_json_str(o, "name", "");
        if (filter && *filter && !strcasestr(name, filter) && !strcasestr(addr, filter)) continue;
        bool in = seen >= offset && kept < limit;
        seen++;
        if (!in) continue;
        kept++;
        const char *dt = datatype_of(addr);
        cJSON_AddItemToArray(items, gw_browse_item(addr, name, NULL, "Variable", dt, false));
    }
    *total = seen;
    return items;
}

cJSON *bnc_browse(void *p, const char *node, gw_err *err) {
    size_t total = 0;
    return bnc_browse_page(p, node, NULL, 0, SIZE_MAX, &total, err);
}
