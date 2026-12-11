#ifndef SRV_SECURITY_H
#define SRV_SECURITY_H

#include <open62541/server.h>
#include "srv_config.h"

int srv_security_apply(UA_Server *server,
                        UA_ServerConfig *cfg,
                        const SrvSecurity *sec,
                        const SrvAuth *auth,
                        const SrvEndpoint *endpoint);

#endif
