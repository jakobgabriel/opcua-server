/* NodeSet2 files loaded at runtime (/api/v1/nodesets) and method bindings that
 * implement the methods those files declare (/api/v1/method-bindings).
 * Gateway thread only, except gw_nodesets_note_config. */
#ifndef GW_NODESETS_H
#define GW_NODESETS_H

#include "gw.h"
#include "gw_api.h"

typedef struct gw_nodesets gw_nodesets;
typedef struct gw_bindings gw_bindings;

/* Whether this build can load NodeSet2 files (open62541's nodeset loader). */
bool gw_nodesets_supported(void);

gw_nodesets *gw_nodesets_new(gw_gateway *gw);
void gw_nodesets_free(gw_nodesets *n);
/* main(), before gw_start: a nodeset_files entry and the result of loading it. */
void gw_nodesets_note_config(gw_gateway *gw, const char *file, UA_StatusCode rc);
/* From gw_start: lists the config files and restores the persisted uploads and
 * bindings once the server loop runs. */
void gw_nodesets_start(gw_gateway *gw);
void gw_nodesets_snapshot(gw_gateway *gw, cJSON *doc);

/* The binding (id) of a method node, or NULL. nsu_id is "nsu=<uri>;i=...". */
const char *gw_bindings_for_method(gw_gateway *gw, const char *nsu_id);
/* Bind or release every binding whose method appeared or vanished. */
void gw_bindings_refresh(gw_gateway *gw);
gw_bindings *gw_bindings_new(gw_gateway *gw);
void gw_bindings_free(gw_bindings *b);
void gw_bindings_snapshot(gw_gateway *gw, cJSON *doc);
void gw_bindings_restore(gw_gateway *gw); /* persisted bindings, after the nodesets */

/* "nsu=<uri>;i=1" | "ns=2;s=x" | "i=85" -> a NodeId of this server; false when the
 * namespace is not registered or the text is not a NodeId. */
bool gw_nodeid_resolve(gw_gateway *gw, const char *text, UA_NodeId *out);
/* A server NodeId as "nsu=<uri>;..." ("i=85" for namespace 0). */
char *gw_nodeid_nsu(gw_gateway *gw, const UA_NodeId *id);

/* What a NodeSet2 document declares: {namespaces, nodes (nsu ids outside ns0),
 * ns0_nodes, methods: [{node_id, browse_name, display_name?, parent?}]}; NULL
 * with err (invalid_nodeset) when it is not one. */
cJSON *gw_nodeset_scan(const char *xml, size_t len, gw_err *err);

extern const gw_api_route gw_api_nodeset_routes[];
extern const gw_api_route gw_api_binding_routes[];

#endif
