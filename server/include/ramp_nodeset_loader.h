#ifndef RAMP_NODESET_LOADER_H
#define RAMP_NODESET_LOADER_H

#include <open62541/server.h>
#include "ramp_config.h"

int ramp_nodeset_loader_load_all(UA_Server *server,
                                 char **files,
                                 size_t files_count);

#endif
