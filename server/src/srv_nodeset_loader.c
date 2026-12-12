#include "srv_log.h"
#include "srv_nodeset_loader.h"

#include <stdio.h>

/* OPCUA_HAVE_NODESETLOADER comes from CMake (open62541 does not export
 * UA_ENABLE_NODESETLOADER in its installed config header). */
#ifdef OPCUA_HAVE_NODESETLOADER
#include <open62541/plugin/nodesetloader.h>
#endif

UA_StatusCode srv_nodeset_loader_load(UA_Server *server, const char *file) {
#ifdef OPCUA_HAVE_NODESETLOADER
    srv_printf("srv_nodeset_loader: loading %s\n", file);
    UA_StatusCode rc = UA_Server_loadNodeset(server, file, NULL);
    if (rc != UA_STATUSCODE_GOOD)
        srv_printf("srv_nodeset_loader: failed to load %s: 0x%08x\n", file, (unsigned)rc);
    return rc;
#else
    (void)server;
    srv_printf("srv_nodeset_loader: built without the open62541 nodeset loader; %s ignored\n", file);
    return UA_STATUSCODE_BADNOTSUPPORTED;
#endif
}

int srv_nodeset_loader_load_all(UA_Server *server, char **files, size_t files_count) {
    int failures = 0;
    for (size_t i = 0; i < files_count; i++)
        if (files[i] && srv_nodeset_loader_load(server, files[i]) != UA_STATUSCODE_GOOD) failures++;
    return failures;
}
