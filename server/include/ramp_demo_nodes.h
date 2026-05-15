#ifndef RAMP_DEMO_NODES_H
#define RAMP_DEMO_NODES_H

#include <open62541/server.h>
#include "ramp_config.h"

#define RAMP_DEMO_NS_URI "urn:opcua-ramp:demo"
#define RAMP_DEMO_FOLDER_NAME "Demo"

UA_StatusCode ramp_demo_nodes_init(UA_Server *server,
                                   UA_UInt16 *demo_namespace_idx,
                                   UA_NodeId *demo_folder_id);

UA_StatusCode ramp_demo_nodes_add_variable(UA_Server *server,
                                           UA_UInt16 ns_idx,
                                           const UA_NodeId *parent,
                                           const char *browse_name,
                                           UA_NodeId *out_node_id);

#endif
