/* Temporary: hooks of modules not ported yet. */
#include "gw_api.h"
#include "gw_core.h"

void gw_conns_readiness(gw_gateway *gw, cJSON *failing) {}
void gw_bridges_readiness(gw_gateway *gw, cJSON *failing) {}
void gw_conns_snapshot(gw_gateway *gw, cJSON *doc) { cJSON_AddArrayToObject(doc, "connectors"); }
void gw_routes_snapshot(gw_gateway *gw, cJSON *doc) { cJSON_AddArrayToObject(doc, "routes"); }
void gw_bridges_snapshot(gw_gateway *gw, cJSON *doc) { cJSON_AddArrayToObject(doc, "bridges"); }
bool gw_conns_load(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err) { return gw_fail(err, "not_implemented", 501, "connectors are not ported yet"); }
bool gw_routes_load(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err) { return gw_fail(err, "not_implemented", 501, "routes are not ported yet"); }
bool gw_bridges_load(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err) { return gw_fail(err, "not_implemented", 501, "bridges are not ported yet"); }
void gw_conns_init(gw_gateway *gw) {}
void gw_routes_init(gw_gateway *gw) {}
void gw_bridges_init(gw_gateway *gw) {}
void gw_bridges_shutdown(gw_gateway *gw) {}
void gw_routes_shutdown(gw_gateway *gw) {}
void gw_conns_shutdown(gw_gateway *gw) {}
const gw_api_route gw_api_connector_routes[] = {{NULL, NULL, 0, NULL}};
const gw_api_route gw_api_route_routes[] = {{NULL, NULL, 0, NULL}};
const gw_api_route gw_api_bridge_routes[] = {{NULL, NULL, 0, NULL}};
const gw_ws_handler *gw_api_ws_route(gw_gateway *gw, const char *path) { return NULL; }
