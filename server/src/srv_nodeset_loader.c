#include "srv_log.h"
#include "srv_nodeset_loader.h"

#include <stdio.h>

#ifdef UA_ENABLE_NODESETLOADER
#include <open62541/plugin/nodesetloader.h>
#endif

int srv_nodeset_loader_load_all(UA_Server *server, char **files, size_t files_count) {
    if (files_count == 0) return 0;
#ifdef UA_ENABLE_NODESETLOADER
    int failures = 0;
    for (size_t i = 0; i < files_count; i++) {
        if (!files[i]) continue;
        srv_printf("srv_nodeset_loader: loading %s\n", files[i]);
        UA_StatusCode rc = UA_Server_loadNodeset(server, files[i], NULL);
        if (rc != UA_STATUSCODE_GOOD) {
            srv_printf("srv_nodeset_loader: failed to load %s: 0x%08x\n",
                    files[i], (unsigned)rc);
            failures++;
        }
    }
    return failures;
#else
    (void)server;
    (void)files;
    srv_printf(
            "srv_nodeset_loader: built without UA_ENABLE_NODESETLOADER; "
            "%zu nodeset file(s) ignored\n", files_count);
    return (int)files_count;
#endif
}
