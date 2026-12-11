#ifndef SRV_SIMULATORS_H
#define SRV_SIMULATORS_H

#include <open62541/server.h>
#include "srv_config.h"

UA_StatusCode srv_simulators_start(UA_Server *server,
                                    UA_UInt16 ns_idx,
                                    const UA_NodeId *parent,
                                    const SrvSimulator *sims,
                                    size_t sims_count);

#endif
