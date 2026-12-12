#ifndef SRV_DEMO_NODES_H
#define SRV_DEMO_NODES_H

#include <open62541/server.h>
#include "srv_config.h"

#define SRV_DEMO_NS_URI "urn:opcua-server:demo"
#define SRV_DEMO_FOLDER_NAME "Demo"

UA_StatusCode srv_demo_nodes_init(UA_Server *server,
                                   UA_UInt16 *demo_namespace_idx,
                                   UA_NodeId *demo_folder_id,
                                   bool with_folder); /* false: only the namespace */

UA_StatusCode srv_demo_nodes_add_variable(UA_Server *server,
                                           UA_UInt16 ns_idx,
                                           const UA_NodeId *parent,
                                           const char *browse_name,
                                           UA_NodeId *out_node_id);

#endif
