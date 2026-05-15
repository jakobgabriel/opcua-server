#ifndef RAMP_PUBSUB_H
#define RAMP_PUBSUB_H

#include <open62541/server.h>
#include "ramp_config.h"

int ramp_pubsub_apply(UA_Server *server, const RampPubsub *cfg);

#endif
