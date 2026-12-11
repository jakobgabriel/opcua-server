#ifndef SRV_HISTORIZING_H
#define SRV_HISTORIZING_H

#include <open62541/server.h>
#include "srv_config.h"

int srv_historizing_apply(UA_Server *server, const SrvHistorizing *cfg);

#endif
