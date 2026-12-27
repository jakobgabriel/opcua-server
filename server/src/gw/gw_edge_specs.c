#define _GNU_SOURCE
#include "gw_edge_specs.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_core.h"
#include "gw_edge.h"
#include "gw_modules.h"
#include "gw_write_policy.h"

#define DEFAULT_DEVICE "PLC"

void gw_edge_add_error(cJSON *errors, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *m = NULL;
    if (vasprintf(&m, fmt, ap) < 0) m = NULL;
    va_end(ap);
    cJSON_AddItemToArray(errors, cJSON_CreateString(m ? m : "error"));
    free(m);
}

void gw_edge_add_err(cJSON *errors, const char *what, gw_err *e) {
    gw_sb sb = {0};
    gw_sb_addf(&sb, "%s: %s", what, e->message ? e->message : "invalid");
    const cJSON *x;
    cJSON_ArrayForEach(x, e->errors) {
        const char *ptr = gw_json_str(x, "pointer", ""), *msg = gw_json_str(x, "message", "");
        gw_sb_addf(&sb, "; %s %s", ptr, msg);
    }
    char *s = gw_sb_take(&sb);
    cJSON_AddItemToArray(errors, cJSON_CreateString(s));
    free(s);
}

void gw_edge_specs_free(gw_edge_specs *s) {
    cJSON_Delete(s->plc);
    cJSON_Delete(s->points);
    cJSON_Delete(s->uns);
    cJSON_Delete(s->publish);
    memset(s, 0, sizeof *s);
}

static const char *device_of(const cJSON *doc) {
    return gw_json_str(cJSON_GetObjectItem(doc, "sparkplug"), "device_id", DEFAULT_DEVICE);
}

/* All of them: JSON may name a key twice, and one left over would win over the edge's own. */
static void remove_policy(cJSON *cfg) {
    while (cJSON_GetObjectItem(cfg, "write_policy")) cJSON_DeleteItemFromObject(cfg, "write_policy");
}

/* The four objects of a config document; NULL entries for what cannot be built (errors say why). */
void gw_edge_specs_build(const gw_edge_local *e, const cJSON *doc, gw_edge_specs *out, cJSON *errors) {
    memset(out, 0, sizeof *out);
    const cJSON *conn = cJSON_GetObjectItem(doc, "connector");
    const char *kind = gw_json_str(conn, "kind", "");
    const char *btype = gw_edge_bridge_type(kind);
    if (!btype) {
        char *can = gw_edge_kinds_text();
        gw_edge_add_error(errors, "connector kind '%s' cannot run at an edge (%s)", kind, can);
        free(can);
        return;
    }
    const char *device = device_of(doc);

    out->plc = cJSON_CreateObject();
    cJSON_AddStringToObject(out->plc, "id", "plc");
    cJSON_AddStringToObject(out->plc, "kind", kind);
    cJSON *cfg = cJSON_Duplicate(cJSON_GetObjectItem(conn, "config"), true);
    if (!cJSON_IsObject(cfg)) {
        cJSON_Delete(cfg);
        cfg = cJSON_CreateObject();
    }
    gw_strv missing = {0};
    if (e->secrets) gw_edge_resolve_secrets(cfg, e->secrets, &missing);
    for (size_t i = 0; i < missing.n; i++)
        gw_edge_add_error(errors, "secret '%s' is not in this edge's bootstrap (hub.edge.secrets)", missing.v[i]);
    gw_strv_free(&missing);
    if (e->writes_off) {
        remove_policy(cfg);
        cJSON_AddStringToObject(cJSON_AddObjectToObject(cfg, "write_policy"), "mode", "read_only");
    } else if (e->write_policy) {
        cJSON *both = gw_wpol_both(cJSON_GetObjectItemCaseSensitive(cfg, "write_policy"), e->write_policy);
        remove_policy(cfg);
        cJSON_AddItemToObject(cfg, "write_policy", both);
    }
    cJSON_AddItemToObject(out->plc, "config", cfg);

    out->points = cJSON_CreateObject();
    cJSON_AddStringToObject(out->points, "id", "points");
    cJSON_AddStringToObject(out->points, "type", btype);
    cJSON *src = cJSON_Duplicate(cJSON_GetObjectItem(doc, "source"), true);
    if (!cJSON_IsObject(src)) {
        cJSON_Delete(src);
        src = cJSON_CreateObject();
    }
    cJSON_DeleteItemFromObject(src, "connector");
    cJSON_DeleteItemFromObject(src, "points");
    cJSON_AddStringToObject(src, "connector", "plc");
    const cJSON *points = cJSON_GetObjectItem(doc, "points");
    cJSON_AddItemToObject(src, "points", cJSON_IsArray(points) ? cJSON_Duplicate(points, true) : cJSON_CreateArray());
    cJSON_AddItemToObject(out->points, "source", src);
    cJSON *tgt = cJSON_AddObjectToObject(out->points, "target");
    cJSON_AddStringToObject(tgt, "root", device);
    cJSON_AddStringToObject(tgt, "name_template", "{root}/{name}");
    const cJSON *opts = cJSON_GetObjectItem(doc, "options");
    cJSON_AddItemToObject(out->points, "options", cJSON_IsObject(opts) ? cJSON_Duplicate(opts, true) : cJSON_CreateObject());

    out->uns = cJSON_CreateObject();
    cJSON_AddStringToObject(out->uns, "id", "uns");
    cJSON_AddStringToObject(out->uns, "kind", "sparkplug");
    cJSON *sc = cJSON_AddObjectToObject(out->uns, "config");
    static const char *const BROKER_KEYS[] = {"broker_url", "username", "password", "tls",
                                              "keepalive_s", "connect_timeout_s", "protocol_version"};
    for (size_t i = 0; i < sizeof BROKER_KEYS / sizeof BROKER_KEYS[0]; i++) {
        const cJSON *v = cJSON_GetObjectItem(e->broker, BROKER_KEYS[i]);
        if (v) cJSON_AddItemToObject(sc, BROKER_KEYS[i], cJSON_Duplicate(v, true));
    }
    cJSON_AddStringToObject(sc, "role", "edge");
    char *cid = gw_printf("%s-sparkplug", e->id); /* unique on the broker: one per edge */
    cJSON_AddStringToObject(sc, "client_id", cid);
    free(cid);
    cJSON_AddStringToObject(sc, "group_id", gw_json_str(cJSON_GetObjectItem(doc, "sparkplug"), "group_id", ""));
    cJSON_AddStringToObject(sc, "edge_node_id", e->id);
    if (e->host_id) cJSON_AddStringToObject(sc, "primary_host_id", e->host_id);

    out->publish = cJSON_CreateObject();
    cJSON_AddStringToObject(out->publish, "id", "publish");
    cJSON_AddStringToObject(out->publish, "type", "opcua-to-sparkplug");
    cJSON *ps = cJSON_AddObjectToObject(out->publish, "source");
    cJSON_AddStringToObject(ps, "connector", "local");
    cJSON *roots = cJSON_AddArrayToObject(ps, "roots");
    char *root = gw_printf("nsu=" GW_HUB_NS_URI ";s=folder:%s", device);
    cJSON_AddItemToArray(roots, cJSON_CreateString(root));
    free(root);
    cJSON *pt = cJSON_AddObjectToObject(out->publish, "target");
    cJSON_AddStringToObject(pt, "connector", "uns");
    cJSON_AddStringToObject(pt, "devices", "per_root");
    cJSON *po = cJSON_AddObjectToObject(out->publish, "options");
    cJSON *allow = cJSON_CreateArray();
    const cJSON *p;
    cJSON_ArrayForEach(p, points) if (gw_json_bool(p, "writable", false)) {
        const char *name = gw_json_str(p, "name", "");
        char *a = gw_printf("%s/%s", device, name), *b = gw_printf("%s/%s/*", device, name);
        cJSON_AddItemToArray(allow, cJSON_CreateString(a));
        cJSON_AddItemToArray(allow, cJSON_CreateString(b));
        free(a);
        free(b);
    }
    cJSON *wb = cJSON_AddObjectToObject(po, "write_back");
    cJSON_AddBoolToObject(wb, "enabled", cJSON_GetArraySize(allow) > 0);
    cJSON_AddItemToObject(wb, "allow", allow);
}
