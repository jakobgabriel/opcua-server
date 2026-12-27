/* Monitored items of the opcua connector kind. */
#ifndef GW_UA_MONITOR_H
#define GW_UA_MONITOR_H

#include <open62541/client_subscriptions.h>

/* Creates one monitored item and waits for the answer; exactly one of the callbacks is given.
 *
 * Not with the library's synchronous calls: those register the item after they return, so a first
 * value that arrives in the same read as the answer is thrown away. It would be missing until the
 * value changes. The asynchronous calls register it while the answer is processed. */
UA_StatusCode gw_ua_monitor(UA_Client *client, UA_UInt32 sub_id, const UA_MonitoredItemCreateRequest *item, void *ctx,
                            UA_Client_DataChangeNotificationCallback on_value, UA_Client_EventNotificationCallback on_event,
                            UA_UInt32 *mon_id);

#endif
