/* Subscribe to Demo/Sine and print updates until N samples are received.
 *   subscribe [opc.tcp://localhost:4840] [count=10] */
#include "common.h"

static int received, wanted;

static void on_change(UA_Client *c, UA_UInt32 sub, void *subctx, UA_UInt32 mon, void *monctx, UA_DataValue *dv) {
    (void)c, (void)sub, (void)subctx, (void)mon, (void)monctx;
    printf("[%3d] Sine = ", ++received);
    example_print(&dv->value);
    printf("\n");
}

int main(int argc, char **argv) {
    const char *url = argc > 1 ? argv[1] : DEFAULT_URL;
    wanted = argc > 2 ? atoi(argv[2]) : 10;
    UA_Client *c = example_client();
    if (UA_Client_connect(c, url) != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "cannot connect to %s\n", url);
        UA_Client_delete(c);
        return 1;
    }
    UA_UInt16 ns = example_ns(c, DEMO_NS);
    UA_CreateSubscriptionRequest sreq = UA_CreateSubscriptionRequest_default();
    sreq.requestedPublishingInterval = 200;
    UA_CreateSubscriptionResponse sresp = UA_Client_Subscriptions_create(c, sreq, NULL, NULL, NULL);
    UA_MonitoredItemCreateRequest mreq = UA_MonitoredItemCreateRequest_default(UA_NODEID_STRING(ns, "Sine"));
    UA_MonitoredItemCreateResult mres = UA_Client_MonitoredItems_createDataChange(
        c, sresp.subscriptionId, UA_TIMESTAMPSTORETURN_BOTH, mreq, NULL, on_change, NULL);
    if (mres.statusCode != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "subscribe failed: %s\n", UA_StatusCode_name(mres.statusCode));
        return 1;
    }
    UA_DateTime end = UA_DateTime_nowMonotonic() + 15 * UA_DATETIME_SEC;
    while (received < wanted && UA_DateTime_nowMonotonic() < end) UA_Client_run_iterate(c, 100);
    UA_Client_Subscriptions_deleteSingle(c, sresp.subscriptionId);
    UA_Client_disconnect(c);
    UA_Client_delete(c);
    return received >= wanted ? 0 : 1;
}
