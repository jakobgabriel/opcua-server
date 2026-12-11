#ifndef SRV_LOG_H
#define SRV_LOG_H

#include <open62541/server.h>
#include "srv_config.h"

void srv_log_apply(UA_ServerConfig *cfg, const SrvLog *log_cfg);

#endif
