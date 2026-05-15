#ifndef RAMP_LOG_H
#define RAMP_LOG_H

#include <open62541/server.h>
#include "ramp_config.h"

void ramp_log_apply(UA_ServerConfig *cfg, const RampLog *log_cfg);

#endif
