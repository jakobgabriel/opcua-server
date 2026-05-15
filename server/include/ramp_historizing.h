#ifndef RAMP_HISTORIZING_H
#define RAMP_HISTORIZING_H

#include <open62541/server.h>
#include "ramp_config.h"

int ramp_historizing_apply(UA_Server *server, const RampHistorizing *cfg);

#endif
