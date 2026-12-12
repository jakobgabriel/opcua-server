#define _GNU_SOURCE
#include "gw_schema.h"

#include <math.h>
#include <pthread.h>
#include <regex.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

typedef struct {
    const cJSON *root;
    cJSON *errors;
    int depth;
} ctx;

static void validate(ctx *c, const cJSON *schema, const cJSON *inst, const char *ptr);

static void add_err(ctx *c, const char *ptr, char *msg /* owned */) {
    if (!c->errors) {
        free(msg);
        return;
    }
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", ptr);
    cJSON_AddStringToObject(e, "message", msg);
    cJSON_AddItemToArray(c->errors, e);
    free(msg);
}

static char *child_ptr(const char *ptr, const char *key) {
    char *esc = gw_json_pointer_escape(key);
    char *out = gw_printf("%s/%s", ptr, esc);
    free(esc);
    return out;
}

static char *index_ptr(const char *ptr, int i) { return gw_printf("%s/%d", ptr, i); }

static char *repr(const cJSON *v) {
    char *s = gw_json_print(v);
    if (strlen(s) > 80) {
        s[77] = s[78] = s[79] = '.';
        s[80] = 0;
    }
    return s;
}

static const cJSON *resolve_ref(const cJSON *root, const char *ref) {
    if (!ref || ref[0] != '#') return NULL;
    return gw_json_pointer((cJSON *)root, ref + 1);
}

static bool is_type(const cJSON *v, const char *t) {
    if (!strcmp(t, "object")) return cJSON_IsObject(v);
    if (!strcmp(t, "array")) return cJSON_IsArray(v);
    if (!strcmp(t, "string")) return cJSON_IsString(v);
    if (!strcmp(t, "number")) return cJSON_IsNumber(v);
    if (!strcmp(t, "integer")) return gw_json_is_int(v);
    if (!strcmp(t, "boolean")) return cJSON_IsBool(v);
    if (!strcmp(t, "null")) return cJSON_IsNull(v);
    return false;
}

/* ECMA-262 regex -> POSIX ERE for the patterns config schemas use. */
static char *ecma_to_ere(const char *p) {
    gw_sb sb = {0};
    bool in_class = false, class_dash = false;
    for (const char *s = p; *s; s++) {
        if (*s == '\\' && s[1]) {
            char e = *++s;
            const char *cls = e == 'd' ? "0-9" : e == 'w' ? "A-Za-z0-9_" : e == 's' ? "[:space:]" : NULL;
            if (in_class) {
                if (cls) gw_sb_add(&sb, cls);
                else if (e == '-') class_dash = true;
                else if (e == ']') gw_sb_add(&sb, "]"); /* best effort */
                else gw_sb_addc(&sb, e);
            } else {
                if (cls) gw_sb_addf(&sb, "[%s]", cls);
                else if (e == 'D') gw_sb_add(&sb, "[^0-9]");
                else if (strchr(".^$|?*+()[]{}\\/", e)) {
                    if (e == '/') gw_sb_addc(&sb, '/');
                    else {
                        gw_sb_addc(&sb, '\\');
                        gw_sb_addc(&sb, e);
                    }
                } else gw_sb_addc(&sb, e);
            }
            continue;
        }
        if (!in_class && *s == '[') {
            in_class = true;
            class_dash = false;
            gw_sb_addc(&sb, '[');
            if (s[1] == '^') gw_sb_addc(&sb, *++s);
            continue;
        }
        if (in_class && *s == ']') {
            if (class_dash) gw_sb_addc(&sb, '-');
            in_class = false;
            gw_sb_addc(&sb, ']');
            continue;
        }
        gw_sb_addc(&sb, *s);
    }
    return gw_sb_take(&sb);
}

/* Small cache of compiled patterns; schemas are static for the process lifetime. */
typedef struct pat {
    char *src;
    regex_t re;
    bool ok;
    struct pat *next;
} pat;
static pat *g_pats;
static pthread_mutex_t g_pat_mu = PTHREAD_MUTEX_INITIALIZER;

bool gw_regex_search(const char *pattern, const char *s) {
    pthread_mutex_lock(&g_pat_mu);
    pat *p = g_pats;
    while (p && strcmp(p->src, pattern)) p = p->next;
    if (!p) {
        p = calloc(1, sizeof *p);
        p->src = strdup(pattern);
        char *ere = ecma_to_ere(pattern);
        p->ok = regcomp(&p->re, ere, REG_EXTENDED | REG_NOSUB) == 0;
        free(ere);
        p->next = g_pats;
        g_pats = p;
    }
    bool ok = p->ok && regexec(&p->re, s, 0, NULL, 0) == 0;
    pthread_mutex_unlock(&g_pat_mu);
    return ok;
}

static bool valid(ctx *c, const cJSON *schema, const cJSON *inst) {
    ctx sub = {.root = c->root, .errors = cJSON_CreateArray(), .depth = c->depth};
    validate(&sub, schema, inst, "");
    bool ok = cJSON_GetArraySize(sub.errors) == 0;
    cJSON_Delete(sub.errors);
    return ok;
}

static void validate_object(ctx *c, const cJSON *schema, const cJSON *inst, const char *ptr) {
    const cJSON *req = cJSON_GetObjectItemCaseSensitive(schema, "required");
    const cJSON *k;
    cJSON_ArrayForEach(k, req) {
        if (cJSON_IsString(k) && !cJSON_GetObjectItemCaseSensitive(inst, k->valuestring)) {
            char *cp = child_ptr(ptr, k->valuestring);
            add_err(c, cp, gw_printf("'%s' is required", k->valuestring));
            free(cp);
        }
    }
    const cJSON *dreq = cJSON_GetObjectItemCaseSensitive(schema, "dependentRequired");
    const cJSON *d;
    cJSON_ArrayForEach(d, dreq) {
        if (!cJSON_GetObjectItemCaseSensitive(inst, d->string)) continue;
        cJSON_ArrayForEach(k, d) {
            if (cJSON_IsString(k) && !cJSON_GetObjectItemCaseSensitive(inst, k->valuestring)) {
                char *cp = child_ptr(ptr, k->valuestring);
                add_err(c, cp, gw_printf("'%s' is a dependency of '%s'", k->valuestring, d->string));
                free(cp);
            }
        }
    }
    int n = cJSON_GetArraySize(inst);
    const cJSON *mn = cJSON_GetObjectItemCaseSensitive(schema, "minProperties");
    const cJSON *mx = cJSON_GetObjectItemCaseSensitive(schema, "maxProperties");
    if (cJSON_IsNumber(mn) && n < mn->valuedouble) {
        char *r = repr(inst);
        add_err(c, ptr, gw_printf("%s should be non-empty", r));
        free(r);
    }
    if (cJSON_IsNumber(mx) && n > mx->valuedouble) {
        char *r = repr(inst);
        add_err(c, ptr, gw_printf("%s has too many properties", r));
        free(r);
    }
    const cJSON *props = cJSON_GetObjectItemCaseSensitive(schema, "properties");
    const cJSON *pprops = cJSON_GetObjectItemCaseSensitive(schema, "patternProperties");
    const cJSON *addl = cJSON_GetObjectItemCaseSensitive(schema, "additionalProperties");
    const cJSON *pnames = cJSON_GetObjectItemCaseSensitive(schema, "propertyNames");
    gw_sb extra = {0};
    int nextra = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, inst) {
        char *cp = child_ptr(ptr, it->string);
        bool matched = false;
        const cJSON *ps = cJSON_GetObjectItemCaseSensitive(props, it->string);
        if (ps) {
            matched = true;
            validate(c, ps, it, cp);
        }
        const cJSON *pp;
        cJSON_ArrayForEach(pp, pprops) {
            if (gw_regex_search(pp->string, it->string)) {
                matched = true;
                validate(c, pp, it, cp);
            }
        }
        if (pnames) {
            cJSON *nm = cJSON_CreateString(it->string);
            if (!valid(c, pnames, nm)) add_err(c, cp, gw_printf("'%s' is not a valid property name", it->string));
            cJSON_Delete(nm);
        }
        if (!matched && addl) {
            if (cJSON_IsFalse(addl)) {
                gw_sb_addf(&extra, "%s'%s'", nextra ? ", " : "", it->string);
                nextra++;
            } else if (cJSON_IsObject(addl)) {
                validate(c, addl, it, cp);
            }
        }
        free(cp);
    }
    if (nextra) {
        char *names = gw_sb_take(&extra);
        add_err(c, ptr, gw_printf("Additional properties are not allowed (%s %s unexpected)", names,
                                  nextra == 1 ? "was" : "were"));
        free(names);
    }
    gw_sb_free(&extra);
}

static void validate_array(ctx *c, const cJSON *schema, const cJSON *inst, const char *ptr) {
    int n = cJSON_GetArraySize(inst);
    const cJSON *mn = cJSON_GetObjectItemCaseSensitive(schema, "minItems");
    const cJSON *mx = cJSON_GetObjectItemCaseSensitive(schema, "maxItems");
    char *r = NULL;
    if (cJSON_IsNumber(mn) && n < mn->valuedouble) {
        r = repr(inst);
        add_err(c, ptr, n == 0 ? gw_printf("%s should be non-empty", r) : gw_printf("%s is too short", r));
    }
    if (cJSON_IsNumber(mx) && n > mx->valuedouble) {
        if (!r) r = repr(inst);
        add_err(c, ptr, gw_printf("%s is too long", r));
    }
    if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(schema, "uniqueItems"))) {
        for (int i = 0; i < n; i++)
            for (int j = i + 1; j < n; j++)
                if (gw_json_equal(cJSON_GetArrayItem(inst, i), cJSON_GetArrayItem(inst, j))) {
                    if (!r) r = repr(inst);
                    add_err(c, ptr, gw_printf("%s has non-unique elements", r));
                    i = j = n;
                }
    }
    free(r);
    const cJSON *prefix = cJSON_GetObjectItemCaseSensitive(schema, "prefixItems");
    int np = cJSON_GetArraySize(prefix);
    const cJSON *items = cJSON_GetObjectItemCaseSensitive(schema, "items");
    int i = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, inst) {
        char *ip = index_ptr(ptr, i);
        if (i < np) validate(c, cJSON_GetArrayItem(prefix, i), it, ip);
        else if (cJSON_IsObject(items)) validate(c, items, it, ip);
        else if (cJSON_IsFalse(items)) add_err(c, ip, gw_strdup("additional items are not allowed"));
        free(ip);
        i++;
    }
}

static void validate_scalar(ctx *c, const cJSON *schema, const cJSON *inst, const char *ptr) {
    if (cJSON_IsString(inst)) {
        size_t len = 0; /* code points */
        for (const unsigned char *p = (const unsigned char *)inst->valuestring; *p; p++)
            if ((*p & 0xC0) != 0x80) len++;
        const cJSON *mn = cJSON_GetObjectItemCaseSensitive(schema, "minLength");
        const cJSON *mx = cJSON_GetObjectItemCaseSensitive(schema, "maxLength");
        const cJSON *pat = cJSON_GetObjectItemCaseSensitive(schema, "pattern");
        if (cJSON_IsNumber(mn) && len < mn->valuedouble) {
            char *r = repr(inst);
            add_err(c, ptr, len == 0 ? gw_printf("%s should be non-empty", r) : gw_printf("%s is too short", r));
            free(r);
        }
        if (cJSON_IsNumber(mx) && len > mx->valuedouble) {
            char *r = repr(inst);
            add_err(c, ptr, gw_printf("%s is too long", r));
            free(r);
        }
        if (cJSON_IsString(pat) && !gw_regex_search(pat->valuestring, inst->valuestring)) {
            char *r = repr(inst);
            add_err(c, ptr, gw_printf("%s does not match '%s'", r, pat->valuestring));
            free(r);
        }
    }
    if (cJSON_IsNumber(inst)) {
        double v = inst->valuedouble;
        const char *keys[] = {"minimum", "maximum", "exclusiveMinimum", "exclusiveMaximum", "multipleOf"};
        for (int k = 0; k < 5; k++) {
            const cJSON *b = cJSON_GetObjectItemCaseSensitive(schema, keys[k]);
            if (!cJSON_IsNumber(b)) continue;
            double m = b->valuedouble;
            bool bad = (k == 0 && v < m) || (k == 1 && v > m) || (k == 2 && v <= m) || (k == 3 && v >= m) ||
                       (k == 4 && m != 0 && fabs(fmod(v, m)) > 1e-9 && fabs(fmod(v, m) - m) > 1e-9);
            if (!bad) continue;
            char *r = repr(inst), *mr = repr(b);
            static const char *fmt[] = {"%s is less than the minimum of %s", "%s is greater than the maximum of %s",
                                        "%s is less than or equal to the minimum of %s",
                                        "%s is greater than or equal to the maximum of %s", "%s is not a multiple of %s"};
            add_err(c, ptr, gw_printf(fmt[k], r, mr));
            free(r);
            free(mr);
        }
    }
}

static void validate(ctx *c, const cJSON *schema, const cJSON *inst, const char *ptr) {
    if (cJSON_IsFalse(schema)) {
        add_err(c, ptr, gw_strdup("False schema does not allow this value"));
        return;
    }
    if (!cJSON_IsObject(schema) || c->depth > 64) return;
    c->depth++;
    const cJSON *ref = cJSON_GetObjectItemCaseSensitive(schema, "$ref");
    if (cJSON_IsString(ref)) {
        const cJSON *target = resolve_ref(c->root, ref->valuestring);
        if (target) validate(c, target, inst, ptr);
        else add_err(c, ptr, gw_printf("unresolvable $ref %s", ref->valuestring));
    }
    const cJSON *type = cJSON_GetObjectItemCaseSensitive(schema, "type");
    if (type) {
        bool ok = false;
        if (cJSON_IsString(type)) ok = is_type(inst, type->valuestring);
        const cJSON *t;
        if (cJSON_IsArray(type)) cJSON_ArrayForEach(t, type) ok = ok || (cJSON_IsString(t) && is_type(inst, t->valuestring));
        if (!ok) {
            char *r = repr(inst), *tr = cJSON_IsString(type) ? gw_printf("'%s'", type->valuestring) : repr(type);
            add_err(c, ptr, gw_printf("%s is not of type %s", r, tr));
            free(r);
            free(tr);
            c->depth--;
            return; /* further keyword errors would be noise */
        }
    }
    const cJSON *en = cJSON_GetObjectItemCaseSensitive(schema, "enum");
    if (cJSON_IsArray(en)) {
        bool ok = false;
        const cJSON *e;
        cJSON_ArrayForEach(e, en) ok = ok || gw_json_equal(e, inst);
        if (!ok) {
            char *r = repr(inst), *er = gw_json_print(en);
            add_err(c, ptr, gw_printf("%s is not one of %s", r, er));
            free(r);
            free(er);
        }
    }
    const cJSON *cn = cJSON_GetObjectItemCaseSensitive(schema, "const");
    if (cn && !gw_json_equal(cn, inst)) {
        char *r = repr(cn);
        add_err(c, ptr, gw_printf("%s was expected", r));
        free(r);
    }
    if (cJSON_IsObject(inst)) validate_object(c, schema, inst, ptr);
    else if (cJSON_IsArray(inst)) validate_array(c, schema, inst, ptr);
    else validate_scalar(c, schema, inst, ptr);

    const cJSON *s;
    cJSON_ArrayForEach(s, cJSON_GetObjectItemCaseSensitive(schema, "allOf")) validate(c, s, inst, ptr);
    const cJSON *any = cJSON_GetObjectItemCaseSensitive(schema, "anyOf");
    if (cJSON_IsArray(any)) {
        bool ok = false;
        cJSON_ArrayForEach(s, any) ok = ok || valid(c, s, inst);
        if (!ok) {
            char *r = repr(inst);
            add_err(c, ptr, gw_printf("%s is not valid under any of the given schemas", r));
            free(r);
        }
    }
    const cJSON *one = cJSON_GetObjectItemCaseSensitive(schema, "oneOf");
    if (cJSON_IsArray(one)) {
        int n = 0;
        const cJSON *only = NULL;
        cJSON_ArrayForEach(s, one) if (valid(c, s, inst)) {
            n++;
            only = s;
        }
        (void)only;
        if (n != 1) {
            char *r = repr(inst);
            add_err(c, ptr, n == 0 ? gw_printf("%s is not valid under any of the given schemas", r)
                                   : gw_printf("%s is valid under each of several given schemas", r));
            free(r);
        }
    }
    const cJSON *nt = cJSON_GetObjectItemCaseSensitive(schema, "not");
    if (nt && valid(c, nt, inst)) {
        char *r = repr(inst);
        add_err(c, ptr, gw_printf("%s should not be valid under the given schema", r));
        free(r);
    }
    const cJSON *iff = cJSON_GetObjectItemCaseSensitive(schema, "if");
    if (iff) {
        const cJSON *branch = cJSON_GetObjectItemCaseSensitive(schema, valid(c, iff, inst) ? "then" : "else");
        if (branch) validate(c, branch, inst, ptr);
    }
    c->depth--;
}

cJSON *gw_schema_validate(const cJSON *root, const cJSON *schema, const cJSON *inst, const char *prefix) {
    ctx c = {.root = root ? root : schema, .errors = cJSON_CreateArray()};
    validate(&c, schema, inst, prefix ? prefix : "");
    return c.errors;
}

/* ----------------------------------------------------------------- secrets */

/* Tree of secret keys: {key: true} for a secret leaf, {key: {...}} for nested. */
static void secret_paths(const cJSON *schema, cJSON *tree, int depth) {
    if (!cJSON_IsObject(schema) || depth > 16) return;
    const char *combos[] = {"oneOf", "anyOf", "allOf"};
    const cJSON *branches[64];
    int nb = 0;
    branches[nb++] = schema;
    for (int k = 0; k < 3; k++) {
        const cJSON *b;
        cJSON_ArrayForEach(b, cJSON_GetObjectItemCaseSensitive(schema, combos[k])) if (nb < 64) branches[nb++] = b;
    }
    for (int i = 0; i < nb; i++) {
        const cJSON *sub;
        cJSON_ArrayForEach(sub, cJSON_GetObjectItemCaseSensitive(branches[i], "properties")) {
            if (!cJSON_IsObject(sub)) continue;
            if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(sub, "x-secret"))) {
                cJSON_DeleteItemFromObjectCaseSensitive(tree, sub->string);
                cJSON_AddTrueToObject(tree, sub->string);
            } else if (gw_str_eq(gw_json_str(sub, "type", NULL), "object") ||
                       cJSON_GetObjectItemCaseSensitive(sub, "properties") ||
                       cJSON_GetObjectItemCaseSensitive(sub, "oneOf")) {
                cJSON *nested = cJSON_CreateObject();
                secret_paths(sub, nested, depth + 1);
                cJSON *existing = cJSON_GetObjectItemCaseSensitive(tree, sub->string);
                if (cJSON_GetArraySize(nested) == 0) {
                    cJSON_Delete(nested);
                } else if (cJSON_IsObject(existing)) {
                    cJSON *e;
                    while ((e = nested->child)) {
                        cJSON_DetachItemViaPointer(nested, e);
                        cJSON_DeleteItemFromObjectCaseSensitive(existing, e->string);
                        cJSON_AddItemToObject(existing, e->string, e);
                    }
                    cJSON_Delete(nested);
                } else if (!existing) {
                    cJSON_AddItemToObject(tree, sub->string, nested);
                } else {
                    cJSON_Delete(nested);
                }
            }
        }
    }
}

static cJSON *tree_for(const cJSON *schema) {
    cJSON *t = cJSON_CreateObject();
    secret_paths(schema, t, 0);
    return t;
}

static void mask_walk(cJSON *obj, const cJSON *tree) {
    if (!cJSON_IsObject(obj)) return;
    const cJSON *sub;
    cJSON_ArrayForEach(sub, tree) {
        cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, sub->string);
        if (!v) continue;
        if (cJSON_IsTrue(sub)) {
            if (!cJSON_IsNull(v) && !(cJSON_IsString(v) && !*v->valuestring))
                cJSON_ReplaceItemInObjectCaseSensitive(obj, sub->string, cJSON_CreateString(GW_SECRET_MASK));
        } else {
            mask_walk(v, sub);
        }
    }
}

cJSON *gw_schema_mask_secrets(const cJSON *config, const cJSON *schema) {
    cJSON *out = cJSON_Duplicate(config, true);
    cJSON *t = tree_for(schema);
    mask_walk(out, t);
    cJSON_Delete(t);
    return out;
}

static void merge_walk(cJSON *n, const cJSON *o, const cJSON *tree) {
    if (!cJSON_IsObject(n)) return;
    const cJSON *sub;
    cJSON_ArrayForEach(sub, tree) {
        cJSON *v = cJSON_GetObjectItemCaseSensitive(n, sub->string);
        if (!v) continue;
        const cJSON *ov = cJSON_IsObject(o) ? cJSON_GetObjectItemCaseSensitive(o, sub->string) : NULL;
        if (cJSON_IsTrue(sub)) {
            if (cJSON_IsString(v) && !strcmp(v->valuestring, GW_SECRET_MASK) && ov)
                cJSON_ReplaceItemInObjectCaseSensitive(n, sub->string, cJSON_Duplicate(ov, true));
        } else {
            merge_walk(v, ov, sub);
        }
    }
}

cJSON *gw_schema_merge_secrets(const cJSON *newc, const cJSON *old, const cJSON *schema) {
    cJSON *out = cJSON_Duplicate(newc, true);
    cJSON *t = tree_for(schema);
    merge_walk(out, old, t);
    cJSON_Delete(t);
    return out;
}

static void values_walk(const cJSON *obj, const cJSON *tree, cJSON *found) {
    if (!cJSON_IsObject(obj)) return;
    const cJSON *sub;
    cJSON_ArrayForEach(sub, tree) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, sub->string);
        if (!v) continue;
        if (cJSON_IsTrue(sub)) {
            if (cJSON_IsString(v) && *v->valuestring) cJSON_AddItemToArray(found, cJSON_CreateString(v->valuestring));
        } else {
            values_walk(v, sub, found);
        }
    }
}

cJSON *gw_schema_secret_values(const cJSON *config, const cJSON *schema) {
    cJSON *found = cJSON_CreateArray();
    cJSON *t = tree_for(schema);
    values_walk(config, t, found);
    cJSON_Delete(t);
    return found;
}

void gw_schema_apply_defaults(const cJSON *root, const cJSON *schema, cJSON *obj) {
    if (!cJSON_IsObject(obj) || !cJSON_IsObject(schema)) return;
    const cJSON *ref = cJSON_GetObjectItemCaseSensitive(schema, "$ref");
    if (cJSON_IsString(ref)) {
        const cJSON *t = resolve_ref(root, ref->valuestring);
        if (t && t != schema) gw_schema_apply_defaults(root, t, obj);
    }
    const cJSON *p;
    cJSON_ArrayForEach(p, cJSON_GetObjectItemCaseSensitive(schema, "properties")) {
        cJSON *have = cJSON_GetObjectItemCaseSensitive(obj, p->string);
        const cJSON *def = cJSON_GetObjectItemCaseSensitive(p, "default");
        if (!have && def) cJSON_AddItemToObject(obj, p->string, cJSON_Duplicate(def, true));
        else if (cJSON_IsObject(have)) gw_schema_apply_defaults(root, p, have);
    }
}
