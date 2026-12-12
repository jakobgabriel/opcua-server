#ifndef SRV_HUB_ACCESS_H
#define SRV_HUB_ACCESS_H

#include <open62541/server.h>
#include "srv_config.h"

/* Namespace the hub service owns. Registered by the server at startup so the
 * hub (an ordinary OPC UA client) can create nodes in it. */
#include <stdbool.h>

#define SRV_HUB_NS_URI "urn:opcua-server:hub"

/* Wraps the access control installed in cfg (must already be set, e.g. by
 * UA_AccessControl_default):
 *  - AddNodes / DeleteNodes / AddReferences / DeleteReferences are allowed only
 *    for sessions whose user has role "hub", and only inside SRV_HUB_NS_URI
 *    (unless auth->allow_node_management_all is true, which restores the
 *    library default of allowing everyone).
 *  - Variables the hub adds with a UserAccessLevel lacking CurrentWrite are
 *    read-only for every non-hub session, while the hub can still write them. */
int srv_hub_access_install(UA_ServerConfig *cfg, const SrvAuth *auth);

/* Whether the session belongs to a user with role "hub". */
bool srv_session_is_hub(UA_Server *server, const UA_NodeId *sessionId);

#endif
