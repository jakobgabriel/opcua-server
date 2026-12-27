/* A connector module: one connector kind, its codec and its bridge into OPC UA, in a directory of
 * its own (server/connectors/<kind>, or any other directory: -DOPCUA_EXTRA_CONNECTORS). The build
 * generates the gw_module from the directory's connector.cmake; the core reaches the module through
 * it only, and the module reaches the core through the headers of this directory only. */
#ifndef GW_MODULE_H
#define GW_MODULE_H

#include "gw_bridge.h"
#include "gw_conn.h"

/* The version of the interface in server/api. Raised by a change that needs changes in connector
 * modules; a module names the version it was written for (API in connector.cmake) and the build
 * refuses another one. */
#define GW_CONNECTOR_API 1

typedef struct gw_module {
    int api;                      /* GW_CONNECTOR_API of the headers it was compiled with */
    const gw_conn_kind *kind;
    const char *kind_doc;         /* kind.json: id, title, capabilities, address syntax, config schema */
    const gw_bridge_type *bridge; /* "<kind>-to-opcua", which also lets the kind run at an edge; or NULL */
    const char *bridge_doc;       /* bridge.json: the type and the schema of source, target and options; or NULL */
} gw_module;

#endif
