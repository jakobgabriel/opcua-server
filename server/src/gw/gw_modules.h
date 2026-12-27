/* The connector kinds and bridge types of this build: the core's own transports (opcua, mqtt,
 * sparkplug, websocket) and the connector modules compiled in (server/connectors, gw_module.h). */
#ifndef GW_MODULES_H
#define GW_MODULES_H

#include "gw_bridges.h"
#include "gw_conns.h"
#include "gw_module.h"

/* Both NULL past the last one. */
const gw_conn_kind *gw_builtin_kind_at(size_t i);
const gw_bridge_type *gw_bridge_type_at(size_t i);
/* The schema document of every kind, parsed, sorted by id: a new array. */
cJSON *gw_modules_kind_docs(void);

/* The bridge type that reads a kind's points for an edge; NULL: the kind cannot run at one. */
const char *gw_edge_bridge_type(const char *kind);
/* "ads, bacnet, ...": the kinds that can. Malloc'd. */
char *gw_edge_kinds_text(void);

/* The kinds of the source tree that were not chosen for this build (generated), NULL-terminated. */
extern const char *const gw_build_left_out[];

/* Why there is no such kind: left out of this build, or unknown. Malloc'd. */
char *gw_no_such_kind(const char *kind);
bool gw_fail_no_kind(gw_err *err, const char *kind); /* 422 unknown_connector_kind; false */

/* Make a schema document say what this build has: the bridge types, their settings and the kinds an
 * edge can run. defs: the object with the definitions; ref: how references into it start. */
void gw_modules_apply_schema(cJSON *defs, const char *ref);

#endif
