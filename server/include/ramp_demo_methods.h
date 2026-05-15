#ifndef RAMP_DEMO_METHODS_H
#define RAMP_DEMO_METHODS_H

#include <open62541/server.h>

UA_StatusCode ramp_demo_methods_add(UA_Server *server,
                                    UA_UInt16 ns_idx,
                                    const UA_NodeId *parent);

#endif
