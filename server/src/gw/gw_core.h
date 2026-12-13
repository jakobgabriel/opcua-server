/* Gateway-level operations shared by the API, persistence and bridges (origin
 * rules, persistence bookkeeping, readiness). Gateway thread only. */
#ifndef GW_CORE_H
#define GW_CORE_H

#include "gw.h"
#include "gw_state.h"

gw_tag *gw_create_tag(gw_gateway *gw, const cJSON *spec, gw_err *err);
gw_tag *gw_replace_tag(gw_gateway *gw, const char *name, const cJSON *spec, gw_err *err);
bool gw_delete_tag(gw_gateway *gw, const char *name, gw_err *err);

/* Whether an object of this origin may be deleted (builtin, declared_in_config, managed). */
bool gw_check_deletable(gw_gateway *gw, gw_kind kind, const char *origin, const char *what, gw_err *err);

/* Objects of origin GW_ORIGIN_EDGE belong to the edge config: not changed through the API. */
bool gw_check_editable(const char *origin, const char *what, gw_err *err);

/* {"ready": bool, "failing": [...]} */
cJSON *gw_readiness(gw_gateway *gw, bool *ready);

/* Hooks the other modules provide (connectors, routes, bridges). */
void gw_conns_readiness(gw_gateway *gw, cJSON *failing);
void gw_bridges_readiness(gw_gateway *gw, cJSON *failing);
void gw_conns_snapshot(gw_gateway *gw, cJSON *doc);
void gw_routes_snapshot(gw_gateway *gw, cJSON *doc);
void gw_bridges_snapshot(gw_gateway *gw, cJSON *doc);
bool gw_conns_load(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err);
bool gw_routes_load(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err);
bool gw_bridges_load(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err);
void gw_conns_init(gw_gateway *gw);   /* builtin "local" connector */
void gw_routes_init(gw_gateway *gw);
void gw_bridges_init(gw_gateway *gw);
void gw_bridges_shutdown(gw_gateway *gw);
void gw_routes_shutdown(gw_gateway *gw);
void gw_conns_shutdown(gw_gateway *gw);

#endif
