/* Connector kinds: capabilities, the table of kinds and their schemas with the settings every kind shares. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "gw_conn.h"
#include "gw_schema.h"
#include "gw_util.h"
#include "gw_wqueue.h"
#include "gw_write_policy.h"

/* ------------------------------------------------------------ capabilities */

static const char *const CAP_NAMES[] = {"read", "write", "subscribe", "publish", "browse",
                                        "inbound", "call", "events", "history"};
#define NCAPS (sizeof CAP_NAMES / sizeof *CAP_NAMES)

unsigned gw_cap_parse(const char *s) {
    for (size_t i = 0; i < NCAPS; i++)
        if (gw_str_eq(s, CAP_NAMES[i])) return 1u << i;
    return 0;
}

cJSON *gw_caps_json(unsigned caps) {
    /* sorted by name */
    const char *names[NCAPS];
    size_t n = 0;
    for (size_t i = 0; i < NCAPS; i++)
        if (caps & (1u << i)) names[n++] = CAP_NAMES[i];
    for (size_t i = 1; i < n; i++)
        for (size_t j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) {
            const char *t = names[j];
            names[j] = names[j - 1];
            names[j - 1] = t;
        }
    cJSON *a = cJSON_CreateArray();
    for (size_t i = 0; i < n; i++) cJSON_AddItemToArray(a, cJSON_CreateString(names[i]));
    return a;
}

char *gw_caps_names(unsigned caps) {
    gw_sb sb = {0};
    for (size_t i = 0; i < NCAPS; i++)
        if (caps & (1u << i)) {
            if (sb.len) gw_sb_addc(&sb, '/');
            gw_sb_add(&sb, CAP_NAMES[i]);
        }
    return gw_sb_take(&sb);
}

/* ------------------------------------------------------------------ kinds */

/* gw_kinds.c: the kinds compiled in, NULL-terminated. */
extern const gw_conn_kind *const gw_builtin_kinds[];

#define MAX_KINDS 16
static const gw_conn_kind *g_extra_kinds[MAX_KINDS];
static size_t g_nextra;

const gw_conn_kind *gw_conn_kind_get(const char *kind) {
    for (const gw_conn_kind *const *k = gw_builtin_kinds; *k; k++)
        if (gw_str_eq((*k)->kind, kind)) return *k;
    for (size_t i = 0; i < g_nextra; i++)
        if (gw_str_eq(g_extra_kinds[i]->kind, kind)) return g_extra_kinds[i];
    return NULL;
}

void gw_conn_register_kind(const gw_conn_kind *k) {
    for (size_t i = 0; i < g_nextra; i++)
        if (gw_str_eq(g_extra_kinds[i]->kind, k->kind)) {
            g_extra_kinds[i] = k;
            return;
        }
    if (g_nextra < MAX_KINDS) g_extra_kinds[g_nextra++] = k;
}

static cJSON *reconnect_schema(void) {
    return cJSON_Parse("{\"type\":\"object\",\"additionalProperties\":false,\"properties\":{"
                       "\"initial_ms\":{\"type\":\"integer\",\"minimum\":10,\"default\":1000},"
                       "\"factor\":{\"type\":\"number\",\"minimum\":1,\"default\":2},"
                       "\"max_ms\":{\"type\":\"integer\",\"minimum\":10,\"default\":60000},"
                       "\"jitter\":{\"type\":\"number\",\"minimum\":0,\"maximum\":1,\"default\":0.2}}}");
}

/* Registered test kinds have no embedded document. */
static cJSON *kind_doc(const char *kind) {
    const cJSON *doc = gw_connector_kind_doc(kind);
    if (doc) return cJSON_Duplicate(doc, true);
    const gw_conn_kind *k = gw_conn_kind_get(kind);
    if (!k) return NULL;
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "id", kind);
    cJSON_AddStringToObject(d, "title", kind);
    cJSON_AddStringToObject(d, "version", "1.0.0");
    cJSON_AddItemToObject(d, "capabilities", gw_caps_json(k->caps ? k->caps(NULL) : 0));
    cJSON_AddStringToObject(d, "address_syntax", "");
    cJSON_AddItemToObject(d, "config_schema", cJSON_Parse("{\"type\":\"object\"}"));
    return d;
}

cJSON *gw_conn_kind_describe(const char *kind) {
    if (!gw_conn_kind_get(kind)) return NULL;
    cJSON *d = kind_doc(kind);
    cJSON *schema = cJSON_GetObjectItem(d, "config_schema");
    if (!cJSON_IsObject(schema)) {
        cJSON_DeleteItemFromObject(d, "config_schema");
        schema = cJSON_AddObjectToObject(d, "config_schema");
    }
    cJSON *props = cJSON_GetObjectItem(schema, "properties");
    if (!props) props = cJSON_AddObjectToObject(schema, "properties");
    if (!cJSON_GetObjectItem(props, "reconnect")) cJSON_AddItemToObject(props, "reconnect", reconnect_schema());
    const gw_conn_kind *k = gw_conn_kind_get(kind);
    if (k->device) cJSON_AddItemToObject(props, "write_policy", gw_wpol_schema(k->plc_state != NULL));
    if (k->device) cJSON_AddItemToObject(props, "writes", gw_wqueue_schema());
    if (!cJSON_GetObjectItem(schema, "type")) cJSON_AddStringToObject(schema, "type", "object");
    return d;
}

cJSON *gw_conn_full_schema(const char *kind) {
    cJSON *d = gw_conn_kind_describe(kind);
    if (!d) return NULL;
    cJSON *s = cJSON_DetachItemFromObject(d, "config_schema");
    cJSON_Delete(d);
    return s;
}

cJSON *gw_conn_config_errors(const gw_conn_kind *k, const cJSON *schema, const cJSON *config, const char *prefix) {
    cJSON *errors = gw_schema_validate(schema, schema, config, prefix);
    if (cJSON_GetArraySize(errors)) return errors;
    cJSON *extra = k->check_config ? k->check_config(config) : NULL;
    if (k->device && !cJSON_GetArraySize(extra)) {
        cJSON_Delete(extra);
        extra = gw_wpol_check(cJSON_GetObjectItem(config, "write_policy"));
    }
    const cJSON *e;
    cJSON_ArrayForEach(e, extra) {
        char *p = gw_printf("%s%s", prefix, gw_json_str(e, "pointer", ""));
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "pointer", p);
        cJSON_AddStringToObject(o, "message", gw_json_str(e, "message", ""));
        cJSON_AddItemToArray(errors, o);
        free(p);
    }
    cJSON_Delete(extra);
    return errors;
}

unsigned gw_conn_declared_caps(const char *kind) {
    const cJSON *doc = gw_connector_kind_doc(kind);
    unsigned caps = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(doc, "capabilities")) caps |= gw_cap_parse(it->valuestring);
    return caps;
}
