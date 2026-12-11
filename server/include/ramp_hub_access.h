#ifndef RAMP_HUB_ACCESS_H
#define RAMP_HUB_ACCESS_H

#include <open62541/server.h>
#include "ramp_config.h"

/* Namespace the hub service owns. Registered by the server at startup so the
 * hub (an ordinary OPC UA client) can create nodes in it. */
#define RAMP_HUB_NS_URI "urn:opcua-ramp:hub"

/* Wraps the access control installed in cfg (must already be set, e.g. by
 * UA_AccessControl_default):
 *  - AddNodes / DeleteNodes / AddReferences / DeleteReferences are allowed only
 *    for sessions whose user has role "hub", and only inside RAMP_HUB_NS_URI
 *    (unless auth->allow_node_management_all is true, which restores the
 *    library default of allowing everyone).
 *  - Variables the hub adds with a UserAccessLevel lacking CurrentWrite are
 *    read-only for every non-hub session, while the hub can still write them. */
int ramp_hub_access_install(UA_ServerConfig *cfg, const RampAuth *auth);

#endif
