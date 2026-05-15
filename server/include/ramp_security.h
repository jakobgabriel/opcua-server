#ifndef RAMP_SECURITY_H
#define RAMP_SECURITY_H

#include <open62541/server.h>
#include "ramp_config.h"

int ramp_security_apply(UA_Server *server,
                        UA_ServerConfig *cfg,
                        const RampSecurity *sec,
                        const RampAuth *auth,
                        const RampEndpoint *endpoint);

#endif
