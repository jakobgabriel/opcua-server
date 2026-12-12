#ifndef SRV_NODESET_LOADER_H
#define SRV_NODESET_LOADER_H

#include <open62541/server.h>
#include "srv_config.h"

/* One NodeSet2 file; BadNotSupported when the loader is not built in. */
UA_StatusCode srv_nodeset_loader_load(UA_Server *server, const char *file);

int srv_nodeset_loader_load_all(UA_Server *server,
                                 char **files,
                                 size_t files_count);

#endif
