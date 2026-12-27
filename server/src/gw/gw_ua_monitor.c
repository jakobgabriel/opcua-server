#include "gw_ua_monitor.h"

#include <open62541/client.h>
#include <stdlib.h>

#include "gw_util.h"

typedef struct {
    bool done, abandoned; /* abandoned: nobody waits any more, the callback frees it */
    UA_StatusCode status;
    UA_UInt32 mon_id;
} answer;

static void on_answer(UA_Client *client, void *arg, UA_UInt32 request_id, void *response) {
    (void)client, (void)request_id;
    answer *a = arg;
    if (a->abandoned) {
        free(a);
        return;
    }
    const UA_CreateMonitoredItemsResponse *r = response;
    a->done = true;
    a->status = r->responseHeader.serviceResult;
    if (a->status != UA_STATUSCODE_GOOD) return;
    if (r->resultsSize != 1) {
        a->status = UA_STATUSCODE_BADUNEXPECTEDERROR;
        return;
    }
    a->status = r->results[0].statusCode;
    a->mon_id = r->results[0].monitoredItemId;
}

UA_StatusCode gw_ua_monitor(UA_Client *client, UA_UInt32 sub_id, const UA_MonitoredItemCreateRequest *item, void *ctx,
                            UA_Client_DataChangeNotificationCallback on_value, UA_Client_EventNotificationCallback on_event,
                            UA_UInt32 *mon_id) {
    UA_SecureChannelState channel;
    UA_Client_getState(client, &channel, NULL, NULL);
    if (channel != UA_SECURECHANNELSTATE_OPEN) return UA_STATUSCODE_BADSERVERNOTCONNECTED;
    UA_UInt32 timeout = UA_Client_getConfig(client)->timeout;
    UA_CreateMonitoredItemsRequest req;
    UA_CreateMonitoredItemsRequest_init(&req);
    req.requestHeader.timeoutHint = timeout; /* the library then answers with BadTimeout */
    req.subscriptionId = sub_id;
    req.timestampsToReturn = UA_TIMESTAMPSTORETURN_BOTH;
    req.itemsToCreate = (UA_MonitoredItemCreateRequest *)(uintptr_t)item; /* copied by the call */
    req.itemsToCreateSize = 1;
    answer *a = calloc(1, sizeof *a);
    UA_StatusCode rc =
        on_event ? UA_Client_MonitoredItems_createEvents_async(client, req, &ctx, &on_event, NULL, on_answer, a, NULL)
                 : UA_Client_MonitoredItems_createDataChanges_async(client, req, &ctx, &on_value, NULL, on_answer, a, NULL);
    if (rc != UA_STATUSCODE_GOOD) { /* not sent: it will not call back */
        free(a);
        return rc;
    }
    int64_t deadline = gw_mono_ms() + timeout + 1000;
    while (!a->done && rc == UA_STATUSCODE_GOOD) {
        if (gw_mono_ms() > deadline) rc = UA_STATUSCODE_BADTIMEOUT;
        else rc = UA_Client_run_iterate(client, 20);
    }
    if (!a->done) {
        a->abandoned = true;
        return rc;
    }
    rc = a->status;
    *mon_id = a->mon_id;
    free(a);
    return rc;
}
