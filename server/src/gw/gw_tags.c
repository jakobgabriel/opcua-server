#define _GNU_SOURCE
#include "gw_tags.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

struct gw_tags {
    gw_tag **v; /* sorted by name */
    size_t n, cap;
    gw_tag_listener *listeners;
    size_t nlisteners;
    bool (*before_delete)(void *ctx, gw_tag *tag, gw_err *err);
    void *before_delete_ctx;
};

gw_tags *gw_tags_new(void) { return calloc(1, sizeof(gw_tags)); }

void gw_tags_free(gw_tags *t) {
    if (!t) return;
    for (size_t i = 0; i < t->n; i++) gw_tag_free(t->v[i]);
    free(t->v);
    free(t->listeners);
    free(t);
}

void gw_tags_add_listener(gw_tags *t, const gw_tag_listener *l) {
    t->listeners = realloc(t->listeners, (t->nlisteners + 1) * sizeof *l);
    t->listeners[t->nlisteners++] = *l;
}

void gw_tags_set_before_delete(gw_tags *t, bool (*fn)(void *, gw_tag *, gw_err *), void *ctx) {
    t->before_delete = fn;
    t->before_delete_ctx = ctx;
}

size_t gw_tags_count(const gw_tags *t) { return t->n; }
gw_tag *gw_tags_at(const gw_tags *t, size_t i) { return i < t->n ? t->v[i] : NULL; }

/* first index with name >= key */
static size_t lower_bound(const gw_tags *t, const char *key) {
    size_t lo = 0, hi = t->n;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (strcmp(t->v[mid]->name, key) < 0) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

size_t gw_tags_upper_bound(const gw_tags *t, const char *after) {
    if (!after) return 0;
    size_t i = lower_bound(t, after);
    if (i < t->n && strcmp(t->v[i]->name, after) == 0) i++;
    return i;
}

gw_tag *gw_tags_find(const gw_tags *t, const char *name) {
    if (!name) return NULL;
    size_t i = lower_bound(t, name);
    return i < t->n && strcmp(t->v[i]->name, name) == 0 ? t->v[i] : NULL;
}

gw_tag *gw_tags_get(const gw_tags *t, const char *name, gw_err *err) {
    gw_tag *tag = gw_tags_find(t, name);
    if (!tag) {
        char *w = gw_printf("tag '%s'", name ? name : "");
        gw_not_found(err, w);
        free(w);
    }
    return tag;
}

bool gw_tag_valid_name(const char *name) {
    if (!name || !*name || strlen(name) > GW_TAG_NAME_MAX) return false;
    bool seg_empty = true;
    for (const char *p = name; *p; p++) {
        if (*p == '/') {
            if (seg_empty) return false;
            seg_empty = true;
        } else if (isalnum((unsigned char)*p) || *p == '_' || *p == '-') {
            seg_empty = false;
        } else {
            return false;
        }
    }
    return !seg_empty;
}

void gw_tag_free(gw_tag *tag) {
    if (!tag) return;
    free(tag->name);
    free(tag->datatype);
    free(tag->unit);
    free(tag->description);
    cJSON_Delete(tag->display_path);
    free(tag->origin);
    gw_value_clear(&tag->cur);
    free(tag);
}

static int count_char(const char *s, char c) {
    int n = 0;
    for (; *s; s++) n += *s == c;
    return n;
}

gw_tag *gw_tag_build(const cJSON *spec, const char *origin, gw_err *err) {
    const cJSON *nm = cJSON_GetObjectItem(spec, "name");
    if (!cJSON_IsString(nm) || !gw_tag_valid_name(nm->valuestring)) {
        gw_fail_ptr(err, "invalid_name", 422, "/name", "invalid tag name",
                    "tag names are '/'-separated segments of [A-Za-z0-9_-], at most 255 characters");
        return NULL;
    }
    const char *name = nm->valuestring;
    const cJSON *dtj = cJSON_GetObjectItem(spec, "datatype");
    gw_datatype dt;
    if (!cJSON_IsString(dtj) || !gw_datatype_parse(dtj->valuestring, &dt)) {
        char *r = gw_json_print(dtj);
        gw_fail_ptr(err, "invalid_datatype", 422, "/datatype", "unknown datatype", "unknown datatype %s", r);
        free(r);
        return NULL;
    }
    const char *access = gw_json_str(spec, "access", "readwrite");
    const cJSON *aj = cJSON_GetObjectItem(spec, "access");
    if ((aj && !cJSON_IsString(aj)) || (strcmp(access, "read") && strcmp(access, "readwrite"))) {
        gw_fail_ptr(err, "invalid_config", 422, "/access", "must be read or readwrite", "access must be read or readwrite");
        return NULL;
    }
    const cJSON *dp = cJSON_GetObjectItem(spec, "display_path");
    if (dp && !cJSON_IsNull(dp)) {
        bool ok = cJSON_IsArray(dp) && cJSON_GetArraySize(dp) == count_char(name, '/') + 1;
        const cJSON *x;
        cJSON_ArrayForEach(x, dp) ok = ok && cJSON_IsString(x) && *x->valuestring;
        if (!ok) {
            gw_fail_ptr(err, "invalid_config", 422, "/display_path", "one entry per name segment",
                        "display_path needs one non-empty name per segment");
            return NULL;
        }
    }
    const cJSON *eur = cJSON_GetObjectItem(spec, "eu_range");
    if (eur && !cJSON_IsNull(eur)) {
        const cJSON *lo = cJSON_GetObjectItem(eur, "low"), *hi = cJSON_GetObjectItem(eur, "high");
        if (!cJSON_IsObject(eur) || cJSON_GetArraySize(eur) != 2 || !cJSON_IsNumber(lo) || !cJSON_IsNumber(hi)) {
            gw_fail_ptr(err, "invalid_config", 422, "/eu_range", "needs numeric low and high",
                        "eu_range is {\"low\": number, \"high\": number}");
            return NULL;
        }
    }
    gw_tag *tag = calloc(1, sizeof *tag);
    tag->name = strdup(name);
    tag->datatype = strdup(dtj->valuestring);
    tag->dt = dt;
    tag->writable = strcmp(access, "readwrite") == 0;
    const cJSON *u = cJSON_GetObjectItem(spec, "unit"), *d = cJSON_GetObjectItem(spec, "description");
    tag->unit = cJSON_IsString(u) ? strdup(u->valuestring) : NULL;
    tag->description = cJSON_IsString(d) ? strdup(d->valuestring) : NULL;
    tag->display_path = dp && !cJSON_IsNull(dp) ? cJSON_Duplicate(dp, true) : NULL;
    if (eur && !cJSON_IsNull(eur)) {
        tag->has_eu = true;
        tag->eu_low = cJSON_GetObjectItem(eur, "low")->valuedouble;
        tag->eu_high = cJSON_GetObjectItem(eur, "high")->valuedouble;
    }
    tag->origin = strdup(origin ? origin : "api");
    gw_value_init(&tag->cur, NULL, GW_Q_UNCERTAIN);
    tag->created = gw_now_ms();
    return tag;
}

static void add_str_or_null(cJSON *o, const char *k, const char *v) {
    if (v) cJSON_AddStringToObject(o, k, v);
    else cJSON_AddNullToObject(o, k);
}

cJSON *gw_tag_meta_json(const gw_tag *tag) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "name", tag->name);
    cJSON_AddStringToObject(o, "datatype", tag->datatype);
    cJSON_AddStringToObject(o, "access", tag->writable ? "readwrite" : "read");
    add_str_or_null(o, "unit", tag->unit);
    add_str_or_null(o, "description", tag->description);
    cJSON_AddItemToObject(o, "display_path", tag->display_path ? cJSON_Duplicate(tag->display_path, true) : cJSON_CreateNull());
    if (tag->has_eu) {
        cJSON *e = cJSON_AddObjectToObject(o, "eu_range");
        cJSON_AddNumberToObject(e, "low", tag->eu_low);
        cJSON_AddNumberToObject(e, "high", tag->eu_high);
    } else {
        cJSON_AddNullToObject(o, "eu_range");
    }
    cJSON_AddStringToObject(o, "origin", tag->origin);
    return o;
}

cJSON *gw_tag_to_json(const gw_tag *tag) {
    cJSON *o = gw_tag_meta_json(tag);
    gw_value_add_json(o, &tag->cur);
    return o;
}

cJSON *gw_tag_spec(const gw_tag *tag) {
    cJSON *o = gw_tag_meta_json(tag);
    cJSON_DeleteItemFromObject(o, "origin");
    /* drop nulls */
    cJSON *it = o->child;
    while (it) {
        cJSON *next = it->next;
        if (cJSON_IsNull(it)) cJSON_Delete(cJSON_DetachItemViaPointer(o, it));
        it = next;
    }
    return o;
}

static void insert_sorted(gw_tags *t, gw_tag *tag) {
    size_t i = lower_bound(t, tag->name);
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 64;
        t->v = realloc(t->v, t->cap * sizeof *t->v);
    }
    memmove(&t->v[i + 1], &t->v[i], (t->n - i) * sizeof *t->v);
    t->v[i] = tag;
    t->n++;
}

static void remove_at(gw_tags *t, size_t i) {
    memmove(&t->v[i], &t->v[i + 1], (t->n - i - 1) * sizeof *t->v);
    t->n--;
}

static void notify_created(gw_tags *t, gw_tag *tag) {
    for (size_t i = 0; i < t->nlisteners; i++)
        if (t->listeners[i].created) t->listeners[i].created(t->listeners[i].ctx, tag);
}

static void notify_deleted(gw_tags *t, gw_tag *tag) {
    for (size_t i = 0; i < t->nlisteners; i++)
        if (t->listeners[i].deleted) t->listeners[i].deleted(t->listeners[i].ctx, tag);
}

gw_tag *gw_tags_create(gw_tags *t, const cJSON *spec, const char *origin, gw_err *err) {
    gw_tag *tag = gw_tag_build(spec, origin, err);
    if (!tag) return NULL;
    if (gw_tags_find(t, tag->name)) {
        char *w = gw_printf("tag '%s'", tag->name);
        gw_already_exists(err, w);
        free(w);
        gw_tag_free(tag);
        return NULL;
    }
    const cJSON *v = cJSON_GetObjectItem(spec, "value");
    if (v) {
        cJSON *c = gw_coerce(v, tag->dt, err);
        if (!c) {
            gw_tag_free(tag);
            return NULL;
        }
        gw_value_clear(&tag->cur);
        gw_value_init(&tag->cur, c, GW_Q_GOOD);
        gw_value_stamp(&tag->cur);
    }
    insert_sorted(t, tag);
    notify_created(t, tag);
    return tag;
}

gw_tag *gw_tags_replace(gw_tags *t, const char *name, const cJSON *spec, gw_err *err) {
    gw_tag *old = gw_tags_get(t, name, err);
    if (!old) return NULL;
    cJSON *s = cJSON_Duplicate(spec, true);
    cJSON_DeleteItemFromObject(s, "name");
    cJSON_AddStringToObject(s, "name", name);
    gw_tag *nt = gw_tag_build(s, old->origin, err);
    cJSON_Delete(s);
    if (!nt) return NULL;
    nt->created = old->created;
    cJSON *c = gw_coerce(old->cur.value, nt->dt, NULL);
    gw_value_clear(&nt->cur);
    if (c) {
        gw_value_copy(&nt->cur, &old->cur);
        gw_value_set(&nt->cur, c);
    } else {
        gw_value_init(&nt->cur, NULL, GW_Q_UNCERTAIN);
        gw_value_stamp(&nt->cur);
    }
    notify_deleted(t, old);
    size_t i = lower_bound(t, name);
    t->v[i] = nt;
    gw_tag_free(old);
    notify_created(t, nt);
    return nt;
}

bool gw_tags_delete(gw_tags *t, const char *name, gw_err *err) {
    gw_tag *tag = gw_tags_get(t, name, err);
    if (!tag) return false;
    if (t->before_delete && !t->before_delete(t->before_delete_ctx, tag, err)) return false;
    remove_at(t, lower_bound(t, name));
    notify_deleted(t, tag);
    gw_tag_free(tag);
    return true;
}

gw_tag *gw_tags_write(gw_tags *t, const char *name, const gw_value *rec, gw_err *err) {
    gw_tag *tag = gw_tags_get(t, name, err);
    if (!tag) return NULL;
    cJSON *c = gw_coerce(rec->value, tag->dt, err);
    if (!c) return NULL;
    gw_value nv;
    gw_value_copy(&nv, rec);
    gw_value_set(&nv, c);
    if (!nv.server_ts) gw_value_stamp(&nv);
    gw_value_clear(&tag->cur);
    tag->cur = nv;
    for (size_t i = 0; i < t->nlisteners; i++)
        if (t->listeners[i].value) t->listeners[i].value(t->listeners[i].ctx, tag, &tag->cur);
    return tag;
}

static int cmp_idx_names(const void *a, const void *b, void *names) {
    const char *const *n = names;
    return strcmp(n[*(const size_t *)a], n[*(const size_t *)b]);
}

bool gw_paginate(const char *const *names, size_t n, int limit, const char *cursor, const char *prefix,
                 size_t **page, size_t *npage, char **next, gw_err *err) {
    *page = NULL;
    *npage = 0;
    *next = NULL;
    if (limit < 1 || limit > 1000)
        return gw_fail_ptr(err, "invalid_request", 422, "/limit", "1..1000", "limit must be between 1 and 1000");
    size_t *idx = malloc((n ? n : 1) * sizeof *idx), m = 0;
    for (size_t i = 0; i < n; i++)
        if (!prefix || !*prefix || gw_starts_with(names[i], prefix)) idx[m++] = i;
    qsort_r(idx, m, sizeof *idx, cmp_idx_names, (void *)names);
    size_t start = 0;
    if (cursor && *cursor) {
        size_t len;
        uint8_t *after = gw_base64_decode(cursor, &len, true);
        if (!after) {
            free(idx);
            return gw_fail(err, "invalid_request", 422, "bad cursor");
        }
        char *a = gw_bytes_str((const char *)after, len);
        free(after);
        while (start < m && strcmp(names[idx[start]], a) <= 0) start++;
        free(a);
    }
    size_t end = start + (size_t)limit < m ? start + (size_t)limit : m;
    *npage = end - start;
    *page = malloc((*npage ? *npage : 1) * sizeof **page);
    memcpy(*page, idx + start, *npage * sizeof **page);
    if (end < m && *npage) {
        const char *last = names[idx[end - 1]];
        *next = gw_base64_encode((const uint8_t *)last, strlen(last), true);
    }
    free(idx);
    return true;
}
