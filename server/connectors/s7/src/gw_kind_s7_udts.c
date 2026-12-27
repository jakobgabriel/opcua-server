/* The "s7" connector kind: UDT layouts over REST (GET, PUT, DELETE /connectors/{id}/udts)
 * and the live reconfigure of the udts config. */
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

/* ------------------------------------------------- UDTs over REST, live */

/* A changed udts config: the new layouts take effect for the next read, without a reconnect. */
void s7k_reconfigure(void *p, const cJSON *config) {
    s7c *c = p;
    const cJSON *udts = cJSON_GetObjectItem(config, "udts");
    s7_udts *u = NULL;
    if (udts) {
        char *why = NULL, *where = NULL;
        u = s7_udts_load(udts, &why, &where);
        if (!u) { /* a file changed since the check: keep what runs */
            gw_conn_log(c->x, GW_LOG_WARN, "udts not applied: %s", why);
            free(why);
            free(where);
            return;
        }
    }
    s7_udts_free(c->udts);
    c->udts = u;
    gw_conn_log(c->x, GW_LOG_INFO, "%zu UDT layouts in use", s7_udts_count(u));
}

static cJSON *child_ci(const cJSON *o, const char *name) {
    cJSON *it;
    cJSON_ArrayForEach(it, o) if (it->string && !strcasecmp(it->string, name)) return it;
    return NULL;
}

/* One UDT: name, size, where it is declared; with members (offsets) and its source or layout. */
static cJSON *udt_view(const s7_udts *u, const cJSON *udts, const char *name, bool full) {
    const s7_struct *st = s7_udts_find(u, name);
    if (!st) return NULL;
    cJSON *o = cJSON_CreateObject();
    const char *where = s7_struct_where(st);
    cJSON_AddStringToObject(o, "name", s7_struct_name(st));
    cJSON_AddNumberToObject(o, "size", s7_struct_size(st));
    const char *origin = !strncmp(where, "types/", 6) ? "layout" : !strncmp(where, "sources/", 8) ? "source" : "file";
    cJSON_AddStringToObject(o, "origin", origin);
    cJSON_AddStringToObject(o, "declared_at", where);
    if (!full) return o;
    s7_addr a = {.area = S7_DB, .db = 1, .type = S7_UDT, .udt = st};
    cJSON *members = s7_struct_members(&a, 10000), *m;
    cJSON_ArrayForEach(m, members) cJSON_DeleteItemFromObject(m, "address"); /* offsets: the UDT has no place yet */
    cJSON_AddItemToObject(o, "members", members);
    if (!strcmp(origin, "source")) {
        /* the source the UDT came from: "sources/<key>:<line>" */
        char key[160];
        snprintf(key, sizeof key, "%s", where + 8);
        char *colon = strrchr(key, ':');
        if (colon) *colon = 0;
        const cJSON *src = cJSON_GetObjectItem(cJSON_GetObjectItem(udts, "sources"), key);
        if (cJSON_IsString(src)) cJSON_AddStringToObject(o, "source", src->valuestring);
    } else if (!strcmp(origin, "layout")) {
        const cJSON *l = child_ci(cJSON_GetObjectItem(udts, "types"), s7_struct_name(st));
        if (l) cJSON_AddItemToObject(o, "layout", cJSON_Duplicate(l, true));
    }
    return o;
}

static bool load_err(gw_err *err, int status, const char *what, char *why, char *where) {
    gw_fail(err, status == 409 ? "in_use" : "invalid_config", status, "%s%s", what, why ? why : "invalid");
    free(why);
    free(where);
    return false;
}

/* GET /connectors/{id}/udts[/{name}], PUT (a TIA source as text, {"source": ...} or a
 * layout {"members": [...]}) and DELETE /connectors/{id}/udts/{name}. */
int s7k_resource(const cJSON *config, const char *name, const char *method, const char *item, const cJSON *json,
                 const char *text, cJSON **new_config, cJSON **out, gw_err *err) {
    (void)name;
    const cJSON *udts = cJSON_GetObjectItem(config, "udts");
    char *why = NULL, *where = NULL;
    if (!strcmp(method, "GET")) {
        s7_udts *u = udts ? s7_udts_load(udts, &why, &where) : s7_udts_new();
        if (!u) return load_err(err, 409, "the udts do not load: ", why, where);
        if (!item) {
            cJSON *items = cJSON_CreateArray();
            gw_strv names = s7_udts_names(u);
            for (size_t i = 0; i < names.n; i++) cJSON_AddItemToArray(items, udt_view(u, udts, names.v[i], false));
            gw_strv_free(&names);
            *out = cJSON_CreateObject();
            cJSON_AddItemToObject(*out, "items", items);
        } else {
            *out = udt_view(u, udts, item, true);
            if (!*out) gw_fail(err, "not_found", 404, "no UDT '%s'", item);
        }
        s7_udts_free(u);
        return *out ? 200 : 0;
    }
    if (!item || !*item || strlen(item) > 128 || strpbrk(item, "\"/\\"))
        return gw_fail(err, "invalid_request", 400, "a UDT name has 1..128 characters, without quotes or slashes"), 0;
    cJSON *nc = cJSON_Duplicate(config, true);
    cJSON *nu = cJSON_GetObjectItem(nc, "udts");
    if (!nu) nu = cJSON_AddObjectToObject(nc, "udts");
    bool existed = false;
    static const char *const PARTS[] = {"sources", "types"};
    for (int i = 0; i < 2; i++) {
        cJSON *part = cJSON_GetObjectItem(nu, PARTS[i]), *old = child_ci(part, item);
        if (old) {
            cJSON_Delete(cJSON_DetachItemViaPointer(part, old));
            existed = true;
        }
        if (part && !cJSON_GetArraySize(part)) cJSON_DeleteItemFromObject(nu, PARTS[i]);
    }
    if (!strcmp(method, "PUT")) {
        const char *src = NULL;
        const cJSON *layout = NULL;
        if (cJSON_IsString(json)) src = json->valuestring;
        else if (cJSON_IsString(cJSON_GetObjectItem(json, "source"))) src = cJSON_GetObjectItem(json, "source")->valuestring;
        else if (cJSON_IsObject(json) && cJSON_GetObjectItem(json, "members")) layout = json;
        else if (!json && text && *text) src = text;
        if (!src && !layout) {
            cJSON_Delete(nc);
            return gw_fail(err, "invalid_request", 400,
                           "send the TIA Portal source as text/plain, {\"source\": \"...\"}, or a layout "
                           "{\"members\": [...]}"), 0;
        }
        if (src && strlen(src) > (4u << 20)) {
            cJSON_Delete(nc);
            return gw_fail(err, "invalid_request", 413, "the source is larger than 4 MiB"), 0;
        }
        const char *part = src ? "sources" : "types";
        cJSON *dst = cJSON_GetObjectItem(nu, part);
        if (!dst) dst = cJSON_AddObjectToObject(nu, part);
        cJSON_AddItemToObject(dst, item, src ? cJSON_CreateString(src) : cJSON_Duplicate(layout, true));
    } else if (!existed) { /* DELETE of what is not in sources or types */
        s7_udts *u = udts ? s7_udts_load(udts, &why, &where) : NULL;
        const s7_struct *st = s7_udts_find(u, item);
        if (st) gw_fail(err, "in_use", 409, "UDT '%s' is declared in %s: remove it from udts.files", item, s7_struct_where(st));
        else gw_fail(err, "not_found", 404, "no UDT '%s'", item);
        s7_udts_free(u);
        free(why);
        free(where);
        cJSON_Delete(nc);
        return 0;
    }
    if (!cJSON_GetArraySize(nu)) cJSON_DeleteItemFromObject(nc, "udts");
    nu = cJSON_GetObjectItem(nc, "udts");
    s7_udts *u = nu ? s7_udts_load(nu, &why, &where) : s7_udts_new();
    if (!u) {
        cJSON_Delete(nc);
        return load_err(err, strcmp(method, "PUT") ? 409 : 422, strcmp(method, "PUT") ? "other UDTs need it: " : "", why, where);
    }
    if (!strcmp(method, "PUT")) {
        *out = udt_view(u, nu, item, true);
        if (!*out) { /* a layout named differently cannot happen; a source must declare it (load checks) */
            s7_udts_free(u);
            cJSON_Delete(nc);
            return gw_fail(err, "invalid_request", 422, "the source does not declare TYPE \"%s\"", item), 0;
        }
    }
    s7_udts_free(u);
    *new_config = nc;
    return !strcmp(method, "PUT") ? (existed ? 200 : 201) : 204;
}
