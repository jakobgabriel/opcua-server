/* Tag registry: named, typed data points; the gateway's single internal data model.
 * Owned by the gateway thread. */
#ifndef GW_TAGS_H
#define GW_TAGS_H

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>

#include "gw_err.h"
#include "gw_value.h"

#define GW_TAG_NAME_MAX 255

typedef struct gw_tag {
    char *name;
    char *datatype;      /* as given, e.g. "int32[]" */
    gw_datatype dt;
    bool writable;       /* access == "readwrite" */
    char *unit;
    char *description;
    cJSON *display_path; /* array of strings or NULL */
    bool has_eu;
    double eu_low, eu_high;
    char *origin;        /* "api", "config", "bridge:<id>", "route:<id>" */
    gw_value cur;
    int64_t created;
} gw_tag;

typedef struct {
    void *ctx;
    void (*created)(void *ctx, gw_tag *tag);
    void (*deleted)(void *ctx, gw_tag *tag); /* the tag is freed after all listeners ran */
    void (*value)(void *ctx, gw_tag *tag, const gw_value *rec);
} gw_tag_listener;

typedef struct gw_tags gw_tags;

gw_tags *gw_tags_new(void);
void gw_tags_free(gw_tags *t);
void gw_tags_add_listener(gw_tags *t, const gw_tag_listener *l);
/* Optional check before a tag is deleted (e.g. "a route uses it"). */
void gw_tags_set_before_delete(gw_tags *t, bool (*fn)(void *ctx, gw_tag *tag, gw_err *err), void *ctx);

size_t gw_tags_count(const gw_tags *t);
gw_tag *gw_tags_at(const gw_tags *t, size_t i); /* sorted by name */
gw_tag *gw_tags_find(const gw_tags *t, const char *name);
gw_tag *gw_tags_get(const gw_tags *t, const char *name, gw_err *err);
/* Index of the first tag whose name is > after (or >= when after is NULL: 0). */
size_t gw_tags_upper_bound(const gw_tags *t, const char *after);

bool gw_tag_valid_name(const char *name);
gw_tag *gw_tag_build(const cJSON *spec, const char *origin, gw_err *err);
void gw_tag_free(gw_tag *tag);
cJSON *gw_tag_meta_json(const gw_tag *tag);
cJSON *gw_tag_to_json(const gw_tag *tag);
cJSON *gw_tag_spec(const gw_tag *tag); /* fields needed to recreate the tag */

gw_tag *gw_tags_create(gw_tags *t, const cJSON *spec, const char *origin, gw_err *err);
gw_tag *gw_tags_replace(gw_tags *t, const char *name, const cJSON *spec, gw_err *err);
bool gw_tags_delete(gw_tags *t, const char *name, gw_err *err);
/* Store a new value (coerced to the tag's datatype) and notify listeners. rec is copied. */
gw_tag *gw_tags_write(gw_tags *t, const char *name, const gw_value *rec, gw_err *err);

/* Keyset pagination over sorted names; the cursor is the last name, base64url-encoded.
 * names: strings (borrowed); returns a new array of the page and sets *next (malloc'd or NULL). */
bool gw_paginate(const char *const *names, size_t n, int limit, const char *cursor, const char *prefix,
                 size_t **page, size_t *npage, char **next, gw_err *err);

#endif
