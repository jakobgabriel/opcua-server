/* The gateway: tags, connectors, routes, bridges and the REST/WebSocket API, in
 * the opcua-server process. All gateway state is owned by the gateway thread
 * (gw->loop); other threads post closures to it. */
#ifndef GW_H
#define GW_H

#include <cJSON.h>
#include <open62541/server.h>
#include <stdbool.h>

#include "gw_config.h"
#include "gw_err.h"
#include "gw_loop.h"
#include "gw_tags.h"
#include "gw_value.h"

#define GW_HUB_NS_URI "urn:opcua-server:hub"
#define GW_ORIGIN_OPCUA_CLIENT "opcua-client"
#define GW_ORIGIN_EDGE "edge" /* objects built from the edge config (gw_edge.c) */

typedef struct gw_ua gw_ua;
typedef struct gw_bus gw_bus;
typedef struct gw_http gw_http;
typedef struct gw_conns gw_conns;
typedef struct gw_routes gw_routes;
typedef struct gw_bridges gw_bridges;
typedef struct gw_state gw_state;
typedef struct gw_nodesets gw_nodesets;
typedef struct gw_bindings gw_bindings;
typedef struct gw_edge gw_edge;
typedef struct gw_fleet gw_fleet;

struct gw_writes; /* gw_write_guard.c: write freeze and audit */
struct gw_device_tags;
struct gw_wholds; /* gw_write_holds.c: writes that wait for a second person */

typedef struct gw_gateway {
    gw_loop *loop;
    UA_Server *server;
    UA_UInt16 ns; /* index of GW_HUB_NS_URI */
    gw_config cfg;
    cJSON *doc;   /* the whole config file */
    gw_tags *tags;
    gw_ua *ua;
    gw_bus *bus;
    gw_http *http;
    gw_conns *conns;
    gw_routes *routes;
    gw_bridges *bridges;
    gw_state *state;
    gw_nodesets *nodesets; /* NodeSet2 files loaded at runtime */
    gw_bindings *bindings; /* implementations of nodeset methods */
    gw_edge *edge;         /* edge mode (hub.edge), or NULL */
    gw_fleet *fleet;       /* central edge registry (hub.fleet), or NULL */
    struct gw_writes *writes;
    struct gw_wholds *wholds;
    struct gw_device_tags *device_tags;
    struct {
        int64_t window;
        int n;
    } audit_events; /* gw_audit_events.c: this second */
    struct gw_cmd_auth *cmd_auth; /* signed commands between central and edges */
    int64_t started_ms;
    volatile bool stopping;
    /* The builtin "local" connector: this server's own endpoint and the
     * internal hub-role login main() created for it (NULL: anonymous). */
    char *local_url, *local_user, *local_password;
    /* when the server has no None endpoint: the policy, mode and in-memory
     * client certificate ("base64:...") the local connector uses */
    char *local_policy, *local_mode, *local_cert, *local_key;
} gw_gateway;

/* Called by main before UA_Server_run_startup: registers the namespace and the
 * server-side hooks. Returns NULL when the gateway is disabled. */
#define GW_LOCAL_USER "_gateway"

gw_gateway *gw_create(UA_Server *server, cJSON *doc /* owned */, const char *path, gw_err *err);
/* After UA_Server_run_startup: loads config/state and starts the API. */
bool gw_start(gw_gateway *gw, gw_err *err);
void gw_stop(gw_gateway *gw);  /* before UA_Server_run_shutdown */
void gw_free(gw_gateway *gw);

/* Run fn(arg) on the OPC UA server thread and wait (for operations that touch
 * server-internal state outside the API lock, e.g. history backends). */
void gw_run_in_server(gw_gateway *gw, void (*fn)(UA_Server *server, void *arg), void *arg);

#endif
