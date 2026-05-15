#ifndef RAMP_SIMULATORS_H
#define RAMP_SIMULATORS_H

#include <open62541/server.h>
#include "ramp_config.h"

UA_StatusCode ramp_simulators_start(UA_Server *server,
                                    UA_UInt16 ns_idx,
                                    const UA_NodeId *parent,
                                    const RampSimulator *sims,
                                    size_t sims_count);

#endif
