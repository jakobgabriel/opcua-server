#ifndef SRV_SIMULATORS_H
#define SRV_SIMULATORS_H

#include <open62541/server.h>
#include "srv_config.h"

/* One variable per simulator, in the demo namespace, under Objects/<folder>
 * (default "Demo"; folders are created as needed). The node id is the
 * simulator's node_id, else its name in the Demo folder, else "<folder>/<name>". */
UA_StatusCode srv_simulators_start(UA_Server *server, UA_UInt16 ns_idx, const SrvSimulator *sims, size_t sims_count);

/* Stops the simulators and frees their state (before UA_Server_delete). */
void srv_simulators_stop(UA_Server *server);

/* The folder node at a '/'-separated path under Objects, created when missing. */
UA_StatusCode srv_folder_ensure(UA_Server *server, UA_UInt16 ns_idx, const char *path, UA_NodeId *out);

#endif
