/* The connector runtime every kind shares, for the core: the lifecycle state machine, reconnection
 * with backoff, re-subscribing, the offline write queue, statistics, secret masking, the persistent
 * per-connector store, and what routes, bridges and the REST API use of it. Connector modules do not
 * see this header: theirs is server/api/gw_conn.h. */
#ifndef GW_CONNS_H
#define GW_CONNS_H

#include "gw.h"
#include "gw_conn.h"

unsigned gw_cap_parse(const char *s);    /* 0 when unknown */
cJSON *gw_caps_json(unsigned caps);      /* sorted array of names */
char *gw_caps_names(unsigned caps);      /* "subscribe/inbound" */

/* The kinds of the modules in this build (gw_modules.h) plus any registered with
 * gw_conn_register_kind (tests). */
const gw_conn_kind *gw_conn_kind_get(const char *kind);
void gw_conn_register_kind(const gw_conn_kind *k);
/* {id,title,version,capabilities,address_syntax,config_schema} with the common
 * "reconnect" settings added to the schema. */
cJSON *gw_conn_kind_describe(const char *kind);
cJSON *gw_conn_full_schema(const char *kind); /* new document */
/* A config against its kind's full schema, then what the schema cannot express: [{pointer, message}]. */
cJSON *gw_conn_config_errors(const gw_conn_kind *k, const cJSON *schema, const cJSON *config, const char *prefix);
unsigned gw_conn_declared_caps(const char *kind); /* of its document */

/* For the core's own kinds only: the gateway behind an instance. */
gw_gateway *gw_conn_ctx_gw(const gw_conn_ctx *x);

/* -------------------------------------------- the runtime (gateway thread) */

typedef enum {
    GW_CS_STOPPED, GW_CS_STARTING, GW_CS_RUNNING, GW_CS_DEGRADED, GW_CS_RECONNECTING, GW_CS_FAILED
} gw_conn_state;
const char *gw_conn_state_name(gw_conn_state s);

gw_conn *gw_conn_get(gw_gateway *gw, const char *id, gw_err *err); /* 404 */
gw_conn *gw_conn_by_uid(gw_gateway *gw, uint64_t uid); /* NULL when that instance is gone */
size_t gw_conn_count(gw_gateway *gw);
gw_conn *gw_conn_at(gw_gateway *gw, size_t i); /* sorted by id */

const char *gw_conn_id(const gw_conn *c);
const char *gw_conn_kind_name(const gw_conn *c);
const char *gw_conn_origin(const gw_conn *c);
gw_conn_state gw_conn_get_state(const gw_conn *c);
bool gw_conn_active(const gw_conn *c);
bool gw_conn_enabled(const gw_conn *c);
unsigned gw_conn_caps(const gw_conn *c);
bool gw_conn_has(const gw_conn *c, unsigned cap);
cJSON *gw_conn_to_json(const gw_conn *c);
cJSON *gw_conn_status(const gw_conn *c);
const char *gw_conn_last_error(const gw_conn *c);
bool gw_conn_is_device(const gw_conn *c);
const struct gw_wpol *gw_conn_write_policy(const gw_conn *c); /* NULL: none */

/* Address helpers (pure, no connection needed). */
bool gw_conn_matches(gw_conn *c, const char *pattern, const char *address);
gw_strv gw_conn_wildcard_parts(gw_conn *c, const char *pattern, const char *address);
bool gw_conn_has_wildcards(gw_conn *c, const char *address);

/* Capability check: 409 capability_not_supported unless one of `caps` is there. */
bool gw_conn_require(gw_conn *c, unsigned caps, gw_err *err);

/* Run op on connector c; `done` is always called (possibly before this returns). */
void gw_conn_run(gw_conn *c, gw_op *op);

/* ---- management (used by the API and by load). */
gw_conn *gw_conns_create(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err);
gw_conn *gw_conns_replace(gw_gateway *gw, const char *id, const cJSON *spec, gw_err *err);
gw_conn *gw_conns_patch(gw_gateway *gw, const char *id, const cJSON *patch, gw_err *err);
gw_conn *gw_conns_set_enabled(gw_gateway *gw, const char *id, bool enabled, gw_err *err);
bool gw_conns_delete(gw_gateway *gw, const char *id, bool cascade, gw_err *err);
/* For runtime features that own objects (edge mode): validate a spec without creating it;
 * create or update (unchanged: no-op; another kind: recreated); remove with its routes and bridges. */
bool gw_conns_check(gw_gateway *gw, const cJSON *spec, gw_err *err);
gw_conn *gw_conns_put(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err);
void gw_conns_remove(gw_gateway *gw, const char *id);

/* Routes and bridges using a connector (implemented by those modules). */
cJSON *gw_routes_using_connector(gw_gateway *gw, const char *id);  /* array of ids */
/* Validate again the routes and bridges using the connector (after a config change);
 * false with err naming the first that no longer validates. */
bool gw_routes_check_connector(gw_gateway *gw, const char *id, gw_err *err);
bool gw_bridges_check_connector(gw_gateway *gw, const char *id, gw_err *err);
/* A config resource of a connector (gw_conn_kind.resource); 0 with err on failure. */
int gw_conns_resource(gw_gateway *gw, const char *id, const char *name, const char *method, const char *item,
                      const cJSON *json, const char *text, cJSON **out, gw_err *err);
cJSON *gw_bridges_using_connector(gw_gateway *gw, const char *id); /* array of ids */
bool gw_routes_delete(gw_gateway *gw, const char *id, bool force, gw_err *err);
bool gw_bridges_delete(gw_gateway *gw, const char *id, bool force, gw_err *err);
/* As gw_conns_check/put for bridges. check: the schema and the type's template only (connectors may not exist yet). */
bool gw_bridges_check(gw_gateway *gw, const cJSON *spec, gw_err *err);
bool gw_bridges_put(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err);
/* Rebuild the bridges of a type whose target.name_template contains template_part
 * (NULL: all) from their specs: their items are placed again. */
/* For bridges of type whose name_template contains template_part: the placeholder's value changed
 * for key; the type places those items again (or the bridge is rebuilt when it cannot). */
void gw_bridges_relocate(gw_gateway *gw, const char *type, const char *template_part, const char *key);
/* Call fn for every bridge of type (enabled or not), with its target and its name template. */
typedef void (*gw_bridge_visit_fn)(void *ctx, const char *id, const cJSON *target, const char *name_template);
void gw_bridges_visit(gw_gateway *gw, const char *type, gw_bridge_visit_fn fn, void *ctx);

#define GW_BUILTIN_LOCAL_ID "local"

#endif
