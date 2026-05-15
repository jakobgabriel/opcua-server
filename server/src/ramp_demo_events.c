#include "ramp_demo_events.h"

#include <open62541/server.h>
#include <open62541/types.h>

#include <stdio.h>

#ifdef UA_ENABLE_SUBSCRIPTIONS_EVENTS

static void emit_event_cb(UA_Server *server, void *data) {
    (void)data;
    UA_NodeId event_type = UA_NODEID_NUMERIC(0, UA_NS0ID_BASEEVENTTYPE);
    UA_NodeId event_node;
    UA_StatusCode rc = UA_Server_createEvent(server, event_type, &event_node);
    if (rc != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "ramp_demo_events: createEvent failed: 0x%08x\n", (unsigned)rc);
        return;
    }

    UA_DateTime now = UA_DateTime_now();
    UA_Server_writeObjectProperty_scalar(server, event_node,
        UA_QUALIFIEDNAME(0, "Time"), &now, &UA_TYPES[UA_TYPES_DATETIME]);

    UA_UInt16 severity = 200;
    UA_Server_writeObjectProperty_scalar(server, event_node,
        UA_QUALIFIEDNAME(0, "Severity"), &severity, &UA_TYPES[UA_TYPES_UINT16]);

    UA_LocalizedText msg = UA_LOCALIZEDTEXT("en-US", "Periodic demo event from OPC UA Ramp");
    UA_Server_writeObjectProperty_scalar(server, event_node,
        UA_QUALIFIEDNAME(0, "Message"), &msg, &UA_TYPES[UA_TYPES_LOCALIZEDTEXT]);

    UA_String src = UA_STRING("OPCUA-Ramp-Demo");
    UA_Server_writeObjectProperty_scalar(server, event_node,
        UA_QUALIFIEDNAME(0, "SourceName"), &src, &UA_TYPES[UA_TYPES_STRING]);

    UA_ByteString event_id;
    rc = UA_Server_triggerEvent(server,
        event_node,
        UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER),
        &event_id,
        true);
    if (rc != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "ramp_demo_events: triggerEvent failed: 0x%08x\n", (unsigned)rc);
    } else {
        UA_ByteString_clear(&event_id);
    }
}

UA_StatusCode ramp_demo_events_start(UA_Server *server) {
    UA_UInt64 cb_id = 0;
    UA_StatusCode rc = UA_Server_addRepeatedCallback(server, emit_event_cb, NULL, 5000.0, &cb_id);
    if (rc != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "ramp_demo_events: addRepeatedCallback failed: 0x%08x\n", (unsigned)rc);
    }
    return rc;
}

#else /* !UA_ENABLE_SUBSCRIPTIONS_EVENTS */

UA_StatusCode ramp_demo_events_start(UA_Server *server) {
    (void)server;
    fprintf(stderr, "ramp_demo_events: built without UA_ENABLE_SUBSCRIPTIONS_EVENTS, skipping\n");
    return UA_STATUSCODE_GOOD;
}

#endif
