/* Persistence of API-made changes: objects created through the API, config
 * objects edited through the API and config objects deleted through the API.
 * Writes are atomic (temp file + rename) and debounced. */
#ifndef GW_STATE_H
#define GW_STATE_H

#include <cJSON.h>
#include <stdbool.h>

#include "gw.h"
#include "gw_util.h"

typedef enum { GW_K_CONNECTORS, GW_K_TAGS, GW_K_ROUTES, GW_K_BRIDGES, GW_K__COUNT } gw_kind;
const char *gw_kind_name(gw_kind k);
const char *gw_kind_key(gw_kind k); /* "name" for tags, else "id" */

struct gw_state {
    gw_gateway *gw;
    bool enabled;
    char *path;
    cJSON *loaded; /* the state file as read at startup */
    gw_strv edited[GW_K__COUNT];
    gw_strv deleted[GW_K__COUNT];
    cJSON *connector_store; /* {id: {...}} persisted per connector */
    cJSON *bridge_store;    /* {id: {...}} persisted per bridge */
    uint64_t timer;
};

gw_state *gw_state_new(gw_gateway *gw);
void gw_state_free(gw_state *s);
/* (spec, origin) pairs for a kind: config objects (overridden by the state file
 * when edited through the API) minus deleted ones, then API-made objects. */
cJSON *gw_state_merge(gw_state *s, gw_kind k, const cJSON *config_items); /* [[spec, origin], ...] */
void gw_state_changed(gw_state *s);
void gw_state_edited(gw_state *s, gw_kind k, const char *key, const char *origin);
void gw_state_deleted(gw_state *s, gw_kind k, const char *key, const char *origin);
void gw_state_flush(gw_state *s);
bool gw_write_atomic(const char *path, const cJSON *doc);

/* Implemented by gw.c: the document to persist. */
cJSON *gw_snapshot(gw_gateway *gw);
bool gw_state_is_kept(gw_state *s, gw_kind k, const char *key, const char *origin);

#endif
