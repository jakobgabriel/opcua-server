/* The effective configuration; see gw_cfgsrc.h for the rules. */
#define _GNU_SOURCE
#include "gw_cfgsrc.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static const char *const ID_KEYS[] = {"id", "name", "user", NULL};

/* ------------------------------------------------------------------ files */

static bool read_json_file(const char *path, bool required, cJSON **out, gw_err *err) {
    *out = NULL;
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (!required && errno == ENOENT) return true;
        return gw_fail(err, "invalid_config", 422, "cannot read %s: %s", path, strerror(errno));
    }
    gw_sb sb = {0};
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) gw_sb_addn(&sb, buf, n);
    fclose(f);
    char *text = gw_sb_take(&sb);
    const char *end = NULL;
    cJSON *doc = cJSON_ParseWithOpts(text, &end, true);
    if (!doc) {
        int line = 1;
        for (const char *p = text; end && p < end; p++)
            if (*p == '\n') line++;
        free(text);
        return gw_fail(err, "invalid_config", 422, "%s is not valid JSON (near line %d)", path, line);
    }
    free(text);
    if (!cJSON_IsObject(doc)) {
        cJSON_Delete(doc);
        return gw_fail(err, "invalid_config", 422, "%s: the top level must be a JSON object", path);
    }
    *out = doc;
    return true;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* ------------------------------------------------------------------ merge */

/* The identity key shared by every element of a and b (either may be NULL),
 * or NULL when the arrays are not keyed. */
static const char *identity_key(const cJSON *a, const cJSON *b) {
    for (const char *const *k = ID_KEYS; *k; k++) {
        bool all = true, any = false;
        const cJSON *arrs[2] = {a, b};
        for (int i = 0; i < 2 && all; i++) {
            const cJSON *e;
            cJSON_ArrayForEach(e, arrs[i]) {
                any = true;
                const cJSON *id = cJSON_GetObjectItemCaseSensitive(e, *k);
                if (!cJSON_IsObject(e) || !cJSON_IsString(id)) {
                    all = false;
                    break;
                }
            }
        }
        if (all && any) return *k;
    }
    return NULL;
}

static bool is_delete_marker(const cJSON *e) { return cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(e, "$delete")); }

static cJSON *merge_into(cJSON *base, const cJSON *over);

/* A fresh copy of `over` with the merge directives applied to nothing. */
static cJSON *materialise(const cJSON *over) { return merge_into(NULL, over); }

/* The identity of an array element, or NULL; an element merged with "$replace" can lose it. */
static const char *id_of(const cJSON *e, const char *key) {
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(e, key);
    return cJSON_IsString(id) ? id->valuestring : NULL;
}

static cJSON *merge_arrays(cJSON *base, const cJSON *over) {
    const char *key = cJSON_GetArraySize(over) > 0 ? identity_key(base, over) : NULL;
    if (!key) {
        cJSON_Delete(base);
        cJSON *out = cJSON_CreateArray();
        const cJSON *e;
        cJSON_ArrayForEach(e, over) {
            if (is_delete_marker(e)) continue;
            cJSON_AddItemToArray(out, materialise(e));
        }
        return out;
    }
    const cJSON *e;
    cJSON_ArrayForEach(e, over) {
        const char *id = id_of(e, key);
        int idx = 0;
        cJSON *match = NULL, *b;
        cJSON_ArrayForEach(b, base) {
            const char *bid = id_of(b, key);
            if (id && bid && !strcmp(bid, id)) {
                match = b;
                break;
            }
            idx++;
        }
        if (is_delete_marker(e)) {
            if (match) cJSON_DeleteItemFromArray(base, idx);
            continue;
        }
        if (match) {
            cJSON *detached = cJSON_DetachItemFromArray(base, idx);
            cJSON_InsertItemInArray(base, idx, merge_into(detached, e));
        } else {
            cJSON_AddItemToArray(base, materialise(e));
        }
    }
    return base;
}

/* Merge `over` into `base` (consumed; NULL = nothing) and return the result. */
static cJSON *merge_into(cJSON *base, const cJSON *over) {
    if (cJSON_IsObject(over)) {
        const cJSON *rep = cJSON_GetObjectItemCaseSensitive(over, "$replace");
        if (rep) {
            cJSON_Delete(base);
            return materialise(rep);
        }
        if (!cJSON_IsObject(base)) {
            cJSON_Delete(base);
            base = cJSON_CreateObject();
        }
        const cJSON *it;
        cJSON_ArrayForEach(it, over) {
            if (!strcmp(it->string, "$delete")) continue;
            if (cJSON_IsNull(it)) {
                cJSON_DeleteItemFromObjectCaseSensitive(base, it->string);
                continue;
            }
            cJSON *old = cJSON_DetachItemFromObjectCaseSensitive(base, it->string);
            cJSON_AddItemToObject(base, it->string, merge_into(old, it));
        }
        return base;
    }
    if (cJSON_IsArray(over)) {
        if (!cJSON_IsArray(base)) {
            cJSON_Delete(base);
            base = cJSON_CreateArray();
        }
        return merge_arrays(base, over);
    }
    cJSON_Delete(base);
    return cJSON_Duplicate(over, true);
}

cJSON *gw_cfg_merge(cJSON *base, const cJSON *over) { return merge_into(base, over); }

/* ---------------------------------------------------------------- paths */

cJSON *gw_cfg_parse_value(const char *text) {
    const char *end = NULL;
    cJSON *v = cJSON_ParseWithOpts(text, &end, true);
    return v ? v : cJSON_CreateString(text);
}

static bool is_index(const char *s) {
    if (!*s) return false;
    for (const char *p = s; *p; p++)
        if (!isdigit((unsigned char)*p)) return false;
    return true;
}

/* The identity key for elements of the array named `parent_key`. */
static const char *id_key_for(const cJSON *arr, const char *parent_key) {
    const cJSON *first = cJSON_GetArrayItem(arr, 0);
    for (const char *const *k = ID_KEYS; *k; k++)
        if (cJSON_IsString(cJSON_GetObjectItemCaseSensitive(first, *k))) return *k;
    if (parent_key) {
        if (!strcmp(parent_key, "username_password")) return "user";
        if (!strcmp(parent_key, "tags") || !strcmp(parent_key, "simulators") || !strcmp(parent_key, "tokens") ||
            !strcmp(parent_key, "topics"))
            return "name";
    }
    return "id";
}

static cJSON *object_key(cJSON *obj, const char *seg, const char **key_out) {
    cJSON *it;
    cJSON_ArrayForEach(it, obj) {
        if (!strcasecmp(it->string, seg)) {
            *key_out = it->string;
            return it;
        }
    }
    *key_out = NULL;
    return NULL;
}

static char *lower(const char *s) {
    char *o = gw_strdup(s);
    for (char *p = o; *p; p++) *p = (char)tolower((unsigned char)*p);
    return o;
}

static gw_strv split_path(const char *path, const char *sep) {
    gw_strv sv = {0};
    size_t sl = strlen(sep);
    const char *p = path;
    for (;;) {
        const char *q = strstr(p, sep);
        if (!q) {
            gw_strv_push(&sv, p);
            break;
        }
        char *seg = gw_strndup(p, (size_t)(q - p));
        gw_strv_push(&sv, seg);
        free(seg);
        p = q + sl;
    }
    return sv;
}

bool gw_cfg_set(cJSON *doc, const char *path, const char *sep, cJSON *value, gw_err *err) {
    gw_strv segs = split_path(path, sep);
    bool ok = false;
    cJSON *cur = doc;
    const char *cur_name = NULL; /* key under which `cur` sits in its parent */
    for (size_t i = 0; i < segs.n; i++) {
        const char *seg = segs.v[i];
        bool last = i + 1 == segs.n;
        if (!*seg) {
            gw_fail(err, "invalid_config", 422, "override %s: empty path segment", path);
            goto out;
        }
        if (cJSON_IsObject(cur)) {
            const char *key;
            cJSON *child = object_key(cur, seg, &key);
            char *k = key ? gw_strdup(key) : lower(seg);
            if (last) {
                cJSON_DeleteItemFromObjectCaseSensitive(cur, k);
                if (!cJSON_IsNull(value)) cJSON_AddItemToObject(cur, k, value), value = NULL;
                free(k);
                ok = true;
                goto out;
            }
            if (child && !cJSON_IsObject(child) && !cJSON_IsArray(child) && !cJSON_IsNull(child)) {
                gw_fail(err, "invalid_config", 422, "override %s: '%s' is a %s, not an object", path, k,
                        cJSON_IsString(child) ? "string" : cJSON_IsNumber(child) ? "number" : "boolean");
                free(k);
                goto out;
            }
            if (!child || cJSON_IsNull(child)) {
                cJSON_DeleteItemFromObjectCaseSensitive(cur, k);
                child = cJSON_AddObjectToObject(cur, k);
            }
            cur_name = child->string;
            free(k);
            cur = child;
        } else if (cJSON_IsArray(cur)) {
            int size = cJSON_GetArraySize(cur);
            cJSON *child = NULL;
            int idx = -1;
            if (is_index(seg)) {
                idx = atoi(seg);
                if (idx > size) {
                    gw_fail(err, "invalid_config", 422, "override %s: index %d is past the end (%d elements)", path, idx,
                            size);
                    goto out;
                }
                child = cJSON_GetArrayItem(cur, idx);
            } else {
                const char *idk = id_key_for(cur, cur_name);
                cJSON *e;
                int j = 0;
                cJSON_ArrayForEach(e, cur) {
                    if (gw_str_eq(gw_json_str(e, idk, NULL), seg)) {
                        child = e;
                        idx = j;
                        break;
                    }
                    j++;
                }
                if (!child) {
                    child = cJSON_CreateObject();
                    cJSON_AddStringToObject(child, idk, seg);
                    cJSON_AddItemToArray(cur, child);
                    idx = size;
                }
            }
            if (last) {
                if (cJSON_IsNull(value)) {
                    if (child) cJSON_DeleteItemFromArray(cur, idx);
                } else if (!is_index(seg)) {
                    /* an element addressed by identity merges, keeping its identity */
                    cJSON *detached = cJSON_DetachItemFromArray(cur, idx);
                    cJSON_InsertItemInArray(cur, idx, merge_into(detached, value));
                } else if (child) {
                    cJSON_ReplaceItemInArray(cur, idx, value), value = NULL;
                } else {
                    cJSON_AddItemToArray(cur, value), value = NULL;
                }
                ok = true;
                goto out;
            }
            if (!child) {
                child = cJSON_CreateObject();
                cJSON_AddItemToArray(cur, child);
            }
            cur_name = NULL;
            cur = child;
        } else {
            gw_fail(err, "invalid_config", 422, "override %s: cannot descend into a scalar at '%s'", path, seg);
            goto out;
        }
    }
out:
    cJSON_Delete(value);
    gw_strv_free(&segs);
    return ok;
}

/* ---------------------------------------------------------- interpolation */

static bool interpolate_string(const char *in, char **out, const char *pointer, gw_err *err) {
    gw_sb sb = {0};
    const char *p = in;
    while (*p) {
        if (p[0] == '$' && p[1] == '$' && p[2] == '{') {
            gw_sb_add(&sb, "${");
            p += 3;
            continue;
        }
        if (p[0] == '$' && p[1] == '{') {
            const char *close = strchr(p + 2, '}');
            if (!close) {
                gw_sb_add(&sb, p);
                break;
            }
            char *expr = gw_strndup(p + 2, (size_t)(close - p - 2));
            char *def = strstr(expr, ":-");
            if (def) *def = 0, def += 2;
            bool valid = *expr != 0;
            for (char *c = expr; *c; c++)
                if (!(isalnum((unsigned char)*c) || *c == '_')) valid = false;
            if (!valid) {
                gw_fail_ptr(err, "invalid_config", 422, pointer, "invalid ${...} reference",
                            "%s: invalid variable reference ${%s}", pointer, expr);
                free(expr);
                gw_sb_free(&sb);
                return false;
            }
            const char *val = getenv(expr);
            if (def && (!val || !*val)) val = def;
            if (!val) {
                gw_fail_ptr(err, "invalid_config", 422, pointer, "environment variable not set",
                            "%s: environment variable %s is not set", pointer, expr);
                free(expr);
                gw_sb_free(&sb);
                return false;
            }
            gw_sb_add(&sb, val);
            free(expr);
            p = close + 1;
            continue;
        }
        gw_sb_addc(&sb, *p++);
    }
    *out = gw_sb_take(&sb);
    return true;
}

static bool interpolate(cJSON *node, const char *pointer, gw_err *err) {
    if (cJSON_IsString(node) && node->valuestring && strstr(node->valuestring, "${")) {
        char *s = NULL;
        if (!interpolate_string(node->valuestring, &s, pointer, err)) return false;
        cJSON_SetValuestring(node, s);
        free(s);
        return true;
    }
    if (!cJSON_IsObject(node) && !cJSON_IsArray(node)) return true;
    int i = 0;
    cJSON *c;
    cJSON_ArrayForEach(c, node) {
        char *ptr;
        if (cJSON_IsObject(node)) {
            char *k = gw_json_pointer_escape(c->string);
            ptr = gw_printf("%s/%s", pointer, k);
            free(k);
        } else {
            ptr = gw_printf("%s/%d", pointer, i);
        }
        bool ok = interpolate(c, ptr, err);
        free(ptr);
        if (!ok) return false;
        i++;
    }
    return true;
}

bool gw_cfg_interpolate(cJSON *doc, gw_err *err) { return interpolate(doc, "", err); }

/* ---------------------------------------------------------------- masking */

static bool secret_key(const char *k) {
    static const char *const exact[] = {"password", "token", "token_sha256", "inbound_token", "secret", "client_private_key", NULL};
    for (const char *const *e = exact; *e; e++)
        if (!strcmp(k, *e)) return true;
    return gw_ends_with(k, "_password") || gw_ends_with(k, "_token") || gw_ends_with(k, "_secret");
}

static void mask(cJSON *node) {
    cJSON *next;
    for (cJSON *c = node ? node->child : NULL; c; c = next) {
        next = c->next; /* c is freed when it is replaced */
        if (c->string && secret_key(c->string) && (cJSON_IsString(c) || cJSON_IsNumber(c))) {
            cJSON_ReplaceItemInObjectCaseSensitive(node, c->string, cJSON_CreateString("***"));
            continue;
        }
        if (cJSON_IsObject(c) || cJSON_IsArray(c)) mask(c);
    }
}

cJSON *gw_cfg_masked(const cJSON *doc) {
    cJSON *out = cJSON_Duplicate(doc, true);
    mask(out);
    return out;
}

/* ------------------------------------------------------------------ build */

static bool apply_override(cJSON *doc, const char *what, const char *path, const char *sep, const char *value,
                           gw_err *err) {
    if (!*path) return gw_fail(err, "invalid_config", 422, "%s: empty path", what);
    gw_err e = {0};
    if (!gw_cfg_set(doc, path, sep, gw_cfg_parse_value(value), &e)) {
        gw_fail(err, "invalid_config", 422, "%s: %s", what, e.message ? e.message : "cannot apply");
        gw_err_clear(&e);
        return false;
    }
    return true;
}

cJSON *gw_cfgsrc_build(const gw_cfgsrc *src, gw_err *err) {
    cJSON *doc = cJSON_CreateObject();
    for (size_t i = 0; i < src->files.n; i++) {
        cJSON *f = NULL;
        if (!read_json_file(src->files.v[i], src->files_required || src->files.n > 1, &f, err)) goto fail;
        if (f) doc = merge_into(doc, f);
        cJSON_Delete(f);
    }
    if (src->dir && *src->dir) {
        DIR *d = opendir(src->dir);
        if (!d) {
            gw_fail(err, "invalid_config", 422, "cannot open config directory %s: %s", src->dir, strerror(errno));
            goto fail;
        }
        gw_strv names = {0};
        struct dirent *de;
        while ((de = readdir(d))) {
            if (de->d_name[0] == '.' || !gw_ends_with(de->d_name, ".json")) continue;
            gw_strv_push(&names, de->d_name);
        }
        closedir(d);
        if (names.n) qsort(names.v, names.n, sizeof *names.v, cmp_str);
        for (size_t i = 0; i < names.n; i++) {
            char *p = gw_printf("%s/%s", src->dir, names.v[i]);
            cJSON *f = NULL;
            bool ok = read_json_file(p, true, &f, err);
            free(p);
            if (!ok) {
                gw_strv_free(&names);
                goto fail;
            }
            doc = merge_into(doc, f);
            cJSON_Delete(f);
        }
        gw_strv_free(&names);
    }
    if (src->env) {
        gw_strv vars = {0};
        for (char **e = src->env; *e; e++)
            if (!strncmp(*e, "OPCUA__", 7) && strchr(*e, '=')) gw_strv_push(&vars, *e);
        if (vars.n) qsort(vars.v, vars.n, sizeof *vars.v, cmp_str);
        for (size_t i = 0; i < vars.n; i++) {
            char *eq = strchr(vars.v[i], '=');
            *eq = 0;
            bool ok = apply_override(doc, vars.v[i], vars.v[i] + 7, "__", eq + 1, err);
            *eq = '=';
            if (!ok) {
                gw_strv_free(&vars);
                goto fail;
            }
        }
        gw_strv_free(&vars);
    }
    for (size_t i = 0; i < src->sets.n; i++) {
        char *s = gw_strdup(src->sets.v[i]);
        char *eq = strchr(s, '=');
        bool ok;
        if (!eq) {
            ok = gw_fail(err, "invalid_config", 422, "--set %s: expected path=value", s);
        } else {
            *eq = 0;
            char *what = gw_printf("--set %s", s);
            ok = apply_override(doc, what, s, ".", eq + 1, err);
            free(what);
        }
        free(s);
        if (!ok) goto fail;
    }
    if (!gw_cfg_interpolate(doc, err)) goto fail;
    return doc;
fail:
    cJSON_Delete(doc);
    return NULL;
}
