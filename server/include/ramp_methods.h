#ifndef RAMP_METHODS_H
#define RAMP_METHODS_H

#include <open62541/server.h>
#include "ramp_config.h"

/* Register config-driven OPC UA methods under `parent` in namespace `ns_idx`.
   Each method is backed by a built-in C action template (see RampMethodType). */
UA_StatusCode ramp_methods_add_all(UA_Server *server, UA_UInt16 ns_idx,
                                   const UA_NodeId *parent,
                                   const RampMethod *methods, size_t count);

#endif
