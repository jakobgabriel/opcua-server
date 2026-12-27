/* The registry of connector kinds and bridge types, and the schemas put together from the modules
 * of this build (gw_modules.h). */
#define _GNU_SOURCE
#include "gw_modules.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

/* gw_kinds.c */
extern const gw_conn_kind *const gw_core_kinds[];
extern const char *const gw_core_kind_docs[];
extern const gw_bridge_type *const gw_core_bridges[];
/* generated (cmake/connectors.cmake) */
extern const gw_module *const gw_build_modules[];

const gw_conn_kind *gw_builtin_kind_at(size_t i) {
    size_t n = 0;
    for (; gw_core_kinds[n]; n++)
        if (n == i) return gw_core_kinds[n];
    for (size_t m = 0; gw_build_modules[m]; m++, n++)
        if (n == i) return gw_build_modules[m]->kind;
    return NULL;
}

const gw_bridge_type *gw_bridge_type_at(size_t i) {
    size_t n = 0;
    for (; gw_core_bridges[n]; n++)
        if (n == i) return gw_core_bridges[n];
    for (size_t m = 0; gw_build_modules[m]; m++)
        if (gw_build_modules[m]->bridge && n++ == i) return gw_build_modules[m]->bridge;
    return NULL;
}

/* An embedded document that does not parse is a broken build. */
static cJSON *parse_doc(const char *text, const char *what) {
    cJSON *d = cJSON_Parse(text);
    if (!d) {
        fprintf(stderr, "the embedded %s does not parse\n", what);
        abort();
    }
    return d;
}

static int by_id(const void *a, const void *b) {
    return strcmp(gw_json_str(*(cJSON *const *)a, "id", ""), gw_json_str(*(cJSON *const *)b, "id", ""));
}

cJSON *gw_modules_kind_docs(void) {
    size_t n = 0, max = 0;
    while (gw_core_kind_docs[max]) max++;
    for (size_t m = 0; gw_build_modules[m]; m++) max++;
    cJSON **docs = calloc(max + 1, sizeof *docs);
    cJSON *out = cJSON_CreateArray();
    if (!docs) return out;
    for (size_t i = 0; gw_core_kind_docs[i]; i++) docs[n++] = parse_doc(gw_core_kind_docs[i], "connector kind");
    for (size_t m = 0; gw_build_modules[m]; m++)
        docs[n++] = parse_doc(gw_build_modules[m]->kind_doc, gw_build_modules[m]->kind->kind);
    qsort(docs, n, sizeof *docs, by_id);
    for (size_t i = 0; i < n; i++) cJSON_AddItemToArray(out, docs[i]);
    free(docs);
    return out;
}

/* ------------------------------------------------------------ kinds at an edge */

const char *gw_edge_bridge_type(const char *kind) {
    for (size_t m = 0; kind && gw_build_modules[m]; m++)
        if (!strcmp(gw_build_modules[m]->kind->kind, kind))
            return gw_build_modules[m]->bridge ? gw_build_modules[m]->bridge->type : NULL;
    return NULL;
}

char *gw_edge_kinds_text(void) {
    gw_sb sb = {0};
    for (size_t m = 0; gw_build_modules[m]; m++)
        if (gw_build_modules[m]->bridge) gw_sb_addf(&sb, "%s%s", sb.len ? ", " : "", gw_build_modules[m]->kind->kind);
    if (!sb.len) gw_sb_add(&sb, "none in this build");
    return gw_sb_take(&sb);
}

char *gw_no_such_kind(const char *kind) {
    for (size_t i = 0; gw_build_left_out[i]; i++)
        if (gw_str_eq(gw_build_left_out[i], kind)) return gw_printf("connector kind '%s' is not in this build", kind);
    return gw_printf("no connector kind '%s' is registered", kind ? kind : "");
}

bool gw_fail_no_kind(gw_err *err, const char *kind) {
    char *why = gw_no_such_kind(kind);
    gw_fail(err, "unknown_connector_kind", 422, "%s", why);
    free(why);
    return false;
}

/* ------------------------------------------------------------ schemas */

/* References in a module's documents start with "#/$defs/". */
static void set_refs(cJSON *j, const char *ref) {
    static const char FROM[] = "#/$defs/";
    for (cJSON *c = j ? j->child : NULL; c; c = c->next) {
        if (cJSON_IsString(c) && gw_str_eq(c->string, "$ref") && !strncmp(c->valuestring, FROM, sizeof FROM - 1)) {
            char *to = gw_printf("%s%s", ref, c->valuestring + sizeof FROM - 1);
            cJSON_SetValuestring(c, to);
            free(to);
        } else
            set_refs(c, ref);
    }
}

static bool core_bridge(const char *type) {
    for (size_t i = 0; gw_core_bridges[i]; i++)
        if (gw_str_eq(gw_core_bridges[i]->type, type)) return true;
    return false;
}

static const char *type_of_clause(const cJSON *clause) {
    const cJSON *props = cJSON_GetObjectItem(cJSON_GetObjectItem(clause, "if"), "properties");
    return gw_json_str(cJSON_GetObjectItem(props, "type"), "const", NULL);
}

/* {if: {properties: {type: {const: T}}}, then: {properties: P}} */
static cJSON *clause_of(const gw_module *m, const char *ref) {
    cJSON *doc = parse_doc(m->bridge_doc, m->bridge->type);
    set_refs(doc, ref);
    cJSON *clause = cJSON_CreateObject();
    cJSON *props = cJSON_AddObjectToObject(cJSON_AddObjectToObject(clause, "if"), "properties");
    cJSON_AddStringToObject(cJSON_AddObjectToObject(props, "type"), "const", m->bridge->type);
    cJSON_AddItemToObject(cJSON_AddObjectToObject(clause, "then"), "properties",
                          cJSON_DetachItemFromObject(doc, "properties"));
    cJSON_Delete(doc);
    return clause;
}

static void set_enum(cJSON *def, const char *prop, cJSON *values) {
    cJSON *p = cJSON_GetObjectItem(cJSON_GetObjectItem(def, "properties"), prop);
    if (cJSON_GetObjectItem(p, "enum")) cJSON_ReplaceItemInObject(p, "enum", values);
    else cJSON_Delete(values);
}

void gw_modules_apply_schema(cJSON *defs, const char *ref) {
    cJSON *bridge = cJSON_GetObjectItem(defs, "bridge"), *all = cJSON_GetObjectItem(bridge, "allOf");
    for (cJSON *c = all ? all->child : NULL, *next; c; c = next) {
        next = c->next;
        const char *type = type_of_clause(c);
        if (type && !core_bridge(type)) cJSON_Delete(cJSON_DetachItemViaPointer(all, c));
    }
    cJSON *types = cJSON_CreateArray(), *edge = cJSON_CreateArray();
    for (size_t i = 0; gw_core_bridges[i]; i++) cJSON_AddItemToArray(types, cJSON_CreateString(gw_core_bridges[i]->type));
    for (size_t m = 0; gw_build_modules[m]; m++) {
        const gw_module *mod = gw_build_modules[m];
        if (!mod->bridge) continue;
        cJSON_AddItemToArray(types, cJSON_CreateString(mod->bridge->type));
        cJSON_AddItemToArray(edge, cJSON_CreateString(mod->kind->kind));
        cJSON_AddItemToArray(all, clause_of(mod, ref));
    }
    set_enum(bridge, "type", types);
    set_enum(cJSON_GetObjectItem(defs, "edge_connector"), "kind", edge);
}
