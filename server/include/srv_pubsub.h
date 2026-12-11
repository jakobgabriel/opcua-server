#ifndef SRV_PUBSUB_H
#define SRV_PUBSUB_H

#include <open62541/server.h>
#include "srv_config.h"

int srv_pubsub_apply(UA_Server *server, const SrvPubsub *cfg);

#endif
