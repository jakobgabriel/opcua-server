/* The method ExecuteScript: runs a piece of JavaScript (src/js) on the server, with the rights of its caller.
 * It runs on the server thread, because only a synchronous method knows its session; "scripts" of the
 * configuration limits the time it may take. */
#ifndef SRV_SCRIPT_H
#define SRV_SCRIPT_H

#include <open62541/server.h>
#include <stdbool.h>

#include "srv_config.h"

/* Adds the object Scripting with the method; after the gateway's namespace is there. */
UA_StatusCode srv_script_add(UA_Server *server, const SrvConfig *cfg);
void srv_script_clear(void);

/* For the access control */
bool srv_script_is_method(const UA_NodeId *method);
bool srv_script_may_run(UA_Server *server, const UA_NodeId *session);

#endif
