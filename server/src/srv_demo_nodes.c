#include "srv_log.h"
#include "srv_demo_nodes.h"

#include <open62541/server.h>
#include <open62541/types.h>

#include <stdio.h>

UA_StatusCode srv_demo_nodes_init(UA_Server *server,
                                   UA_UInt16 *demo_namespace_idx,
                                   UA_NodeId *demo_folder_id,
                                   bool with_folder) {
    UA_UInt16 ns_idx = UA_Server_addNamespace(server, SRV_DEMO_NS_URI);
    if (demo_namespace_idx) *demo_namespace_idx = ns_idx;
    if (!with_folder) return UA_STATUSCODE_GOOD;

    UA_ObjectAttributes attr = UA_ObjectAttributes_default;
    attr.displayName = UA_LOCALIZEDTEXT("en-US", SRV_DEMO_FOLDER_NAME);
    attr.description = UA_LOCALIZEDTEXT("en-US", "OPC UA Server demo content");

    UA_NodeId folder_id = UA_NODEID_STRING(ns_idx, "Demo");
    UA_StatusCode rc = UA_Server_addObjectNode(
        server,
        folder_id,
        UA_NODEID_NUMERIC(0, UA_NS0ID_OBJECTSFOLDER),
        UA_NODEID_NUMERIC(0, UA_NS0ID_ORGANIZES),
        UA_QUALIFIEDNAME(ns_idx, SRV_DEMO_FOLDER_NAME),
        UA_NODEID_NUMERIC(0, UA_NS0ID_FOLDERTYPE),
        attr,
        NULL,
        NULL
    );
    if (rc != UA_STATUSCODE_GOOD) {
        srv_printf("srv_demo_nodes: addObjectNode(Demo) failed: 0x%08x\n", (unsigned)rc);
        return rc;
    }
    if (demo_folder_id) *demo_folder_id = folder_id;
    return UA_STATUSCODE_GOOD;
}

UA_StatusCode srv_demo_nodes_add_variable(UA_Server *server,
                                           UA_UInt16 ns_idx,
                                           const UA_NodeId *parent,
                                           const char *browse_name,
                                           UA_NodeId *out_node_id) {
    UA_VariableAttributes attr = UA_VariableAttributes_default;
    attr.displayName = UA_LOCALIZEDTEXT("en-US", (char *)browse_name);
    attr.dataType = UA_TYPES[UA_TYPES_DOUBLE].typeId;
    attr.accessLevel = UA_ACCESSLEVELMASK_READ | UA_ACCESSLEVELMASK_HISTORYREAD;
    attr.minimumSamplingInterval = 100.0;
    UA_Double zero = 0.0;
    UA_Variant_setScalar(&attr.value, &zero, &UA_TYPES[UA_TYPES_DOUBLE]);

    UA_NodeId requested = UA_NODEID_STRING(ns_idx, (char *)browse_name);
    UA_StatusCode rc = UA_Server_addVariableNode(
        server,
        requested,
        *parent,
        UA_NODEID_NUMERIC(0, UA_NS0ID_ORGANIZES),
        UA_QUALIFIEDNAME(ns_idx, (char *)browse_name),
        UA_NODEID_NUMERIC(0, UA_NS0ID_BASEDATAVARIABLETYPE),
        attr,
        NULL,
        out_node_id
    );
    return rc;
}
