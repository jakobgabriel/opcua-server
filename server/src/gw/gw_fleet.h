/* The central edge registry (spec edge-registry): the single source of truth
 * for every edge (PLC container). hub.fleet enables it.
 *
 * Each edge is one file <dir>/<id>.json: UNS path, Sparkplug group, connector
 * kind and config, points, a version that only goes up. A change gives the edge
 * the next version, and its config is signed (Ed25519) and published retained
 * on uns/$edge/<id>/config. The registry follows uns/$edge/+/status and the
 * BIRTHs on its Sparkplug host connector: applied version, state, last seen,
 * online, drift between the BIRTH and the points.
 *
 * sparkplug-to-opcua places registered edges at their UNS path through
 * gw_fleet_uns_path ({uns} in target.name_template). */
#ifndef GW_FLEET_H
#define GW_FLEET_H

#include <cJSON.h>
#include <stdbool.h>

#include "gw.h"

bool gw_fleet_start(gw_gateway *gw, gw_err *err); /* gateway thread; no-op without hub.fleet */
void gw_fleet_shutdown(gw_gateway *gw);
void gw_fleet_free(gw_gateway *gw);

/* The UNS path of the edge whose Sparkplug edge node id is node, or NULL
 * (not registered, or no registry). The pointer is valid until the registry changes. */
const char *gw_fleet_uns_path(gw_gateway *gw, const char *group, const char *node);

/* Parse a status message of an edge; NULL when it is not one. Shared with the fuzzer. */
cJSON *gw_fleet_parse_status(const char *payload, size_t len);

#endif
