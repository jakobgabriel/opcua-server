/* Temporary: hooks of modules not ported yet (bridges). */
#include "gw_api.h"
#include "gw_conn.h"
#include "gw_core.h"

void gw_bridges_readiness(gw_gateway *gw, cJSON *failing) {}
void gw_bridges_snapshot(gw_gateway *gw, cJSON *doc) { cJSON_AddArrayToObject(doc, "bridges"); }
bool gw_bridges_load(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err) { return gw_fail(err, "not_implemented", 501, "bridges are not ported yet"); }
void gw_bridges_init(gw_gateway *gw) {}
void gw_bridges_shutdown(gw_gateway *gw) {}
cJSON *gw_bridges_using_connector(gw_gateway *gw, const char *id) { return cJSON_CreateArray(); }
bool gw_bridges_delete(gw_gateway *gw, const char *id, bool force, gw_err *err) { return true; }
const gw_api_route gw_api_bridge_routes[] = {{NULL, NULL, 0, NULL}};
const gw_ws_handler *gw_api_ws_route(gw_gateway *gw, const char *path) { return NULL; }
