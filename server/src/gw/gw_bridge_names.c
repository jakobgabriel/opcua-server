/* Bridges: name templates, sanitising and the mapping of source names to target names (gw_bridge.h). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bridges.h"

/* ------------------------------------------------------------ naming */

char *gw_sanitize_segment(gw_sanitize s, const char *seg) {
    char *out = strdup(seg);
    for (char *p = out; *p; p++) {
        unsigned char c = (unsigned char)*p;
        switch (s) {
        case GW_SAN_MQTT:
            if (c == '+' || c == '#') *p = '_';
            break;
        case GW_SAN_SPARKPLUG:
            if (c == '/' || c == '+' || c == '#') *p = '_';
            break;
        case GW_SAN_TAG:
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-'))
                *p = '_';
            break;
        }
    }
    if (s == GW_SAN_TAG && !*out) {
        free(out);
        out = strdup("_");
    }
    return out;
}

gw_strv gw_bridge_expand(const char *tmpl, const cJSON *values, char **missing) {
    gw_sb sb = {0};
    *missing = NULL;
    for (const char *p = tmpl; *p;) {
        if (*p == '{') {
            const char *e = p + 1;
            while ((*e >= 'a' && *e <= 'z') || *e == '_') e++;
            if (*e == '}' && e > p + 1) {
                char *key = strndup(p + 1, (size_t)(e - p - 1));
                const cJSON *v = cJSON_GetObjectItem(values, key);
                if (!v) {
                    *missing = key;
                    gw_sb_free(&sb);
                    return (gw_strv){0};
                }
                if (cJSON_IsString(v)) gw_sb_add(&sb, v->valuestring);
                free(key);
                p = e + 1;
                continue;
            }
        }
        gw_sb_addc(&sb, *p++);
    }
    char *s = gw_sb_take(&sb);
    gw_strv out = gw_split(s, '/', true);
    free(s);
    return out;
}

char *gw_bridge_check_template(const char *tmpl, const char *const *allowed) {
    gw_sb bad = {0};
    for (const char *p = tmpl; *p; p++) {
        if (*p != '{') continue;
        const char *e = p + 1;
        while ((*e >= 'a' && *e <= 'z') || *e == '_') e++;
        if (*e != '}' || e == p + 1) continue;
        char *key = strndup(p + 1, (size_t)(e - p - 1));
        bool ok = false;
        for (size_t i = 0; allowed[i] && !ok; i++) ok = !strcmp(allowed[i], key);
        if (!ok) gw_sb_addf(&bad, "%s{%s}", bad.len ? ", " : "", key);
        free(key);
    }
    if (!bad.len) {
        gw_sb_free(&bad);
        return NULL;
    }
    gw_sb msg = {0};
    gw_sb_addf(&msg, "unknown placeholder(s) %s; available: ", bad.buf);
    for (size_t i = 0; allowed[i]; i++) gw_sb_addf(&msg, "%s{%s}", i ? ", " : "", allowed[i]);
    gw_sb_free(&bad);
    return gw_sb_take(&msg);
}

void gw_mapped_free(gw_mapped *m) {
    if (!m) return;
    free((char *)m->name);
    cJSON_Delete(m->display);
    free(m);
}

const gw_mapped *gw_bridge_mapped(gw_bridge *b, const char *source) { return gw_map_get(b->by_source, source); }

const gw_mapped *gw_bridge_assign(gw_bridge *b, const char *source, const gw_strv *segments) {
    gw_mapped *m = gw_map_get(b->by_source, source);
    if (m) return m;
    gw_sb base_sb = {0};
    cJSON *display = cJSON_CreateArray();
    for (size_t i = 0; i < segments->n; i++) {
        if (!*segments->v[i]) continue;
        char *c = gw_sanitize_segment(b->type->sanitize, segments->v[i]);
        if (base_sb.len) gw_sb_addc(&base_sb, '/');
        gw_sb_add(&base_sb, c);
        free(c);
        cJSON_AddItemToArray(display, cJSON_CreateString(segments->v[i]));
    }
    char *base = gw_sb_take(&base_sb);
    const char *prev = gw_json_str(b->remembered, source, NULL);
    size_t bl = strlen(base);
    char *name;
    if (prev && !gw_map_has(b->taken, prev) &&
        (!strcmp(prev, base) || (!strncmp(prev, base, bl) && prev[bl] == '_'))) {
        name = strdup(prev);
    } else {
        name = strdup(base);
        for (int n = 2;; n++) {
            const char *owner = gw_map_get(b->reserved, name);
            bool reserved = owner && strcmp(owner, source);
            if (!gw_map_has(b->taken, name) && !reserved) break;
            free(name);
            name = gw_printf("%s_%d", base, n);
        }
    }
    bool collision = strcmp(name, base) != 0;
    m = calloc(1, sizeof *m);
    m->name = name;
    m->display = display;
    gw_map_set(b->by_source, source, m);
    gw_map_set(b->taken, name, m);
    if (collision) {
        gw_bridge_warn(b, "name_collision", source, "'%s' maps to a name already in use; using '%s'", source, name);
        if (!gw_str_eq(prev, name)) {
            cJSON_DeleteItemFromObject(b->remembered, source);
            cJSON_AddStringToObject(b->remembered, source, name);
            gw_map_set(b->reserved, name, cJSON_GetObjectItem(b->remembered, source)->string);
            gw_bridge_store_changed(b);
        }
    }
    free(base);
    return m;
}

void gw_bridge_release(gw_bridge *b, const char *source) {
    gw_mapped *m = gw_map_del(b->by_source, source);
    if (m) {
        gw_map_del(b->taken, m->name);
        gw_mapped_free(m);
    }
    const char *prev = gw_json_str(b->remembered, source, NULL);
    if (prev) {
        gw_map_del(b->reserved, prev);
        cJSON_DeleteItemFromObject(b->remembered, source);
        gw_bridge_store_changed(b);
    }
}
