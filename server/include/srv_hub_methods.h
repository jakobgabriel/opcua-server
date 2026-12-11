#ifndef SRV_HUB_METHODS_H
#define SRV_HUB_METHODS_H

#include <open62541/server.h>

/* Methods implemented by the hub (spec server/hub-methods).
 *
 * The hub adds Method nodes to SRV_HUB_NS_URI as an ordinary client. The server
 * marks them asynchronous; each call is held and announced as a
 * HubMethodCallEventType event on Hub/_Calls. The hub answers with
 * Hub/_Calls/Complete(CallId, StatusCode, OutputArguments). Calls answer
 * BadServerNotConnected while no hub session subscribes to _Calls, and BadTimeout
 * after hub.method_timeout_ms. */
UA_StatusCode srv_hub_methods_install(UA_Server *server, int timeout_ms);

/* Called by the access-control wrapper for every Method node the hub adds. */
void srv_hub_methods_method_added(const UA_NodeId *id);

#endif
