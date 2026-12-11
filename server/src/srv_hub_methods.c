#include "srv_hub_methods.h"

#include "srv_hub_access.h"

#include <open62541/types.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DRAIN_INTERVAL_MS 20.0

#if UA_MULTITHREADING >= 100 && defined(UA_ENABLE_SUBSCRIPTIONS_EVENTS)

typedef struct {
    char id[32];
    void *ctx;          /* the server's async operation */
    UA_DateTime timeout;
} PendingCall;

static struct {
    UA_UInt16 ns;
    UA_NodeId calls;       /* Hub/_Calls */
    UA_NodeId event_type;  /* HubMethodCallEventType */
    UA_NodeId *sub_sessions; /* hub session of each event subscription on _Calls */
    size_t sub_sessions_count;
    UA_NodeId *new_methods;
    size_t new_methods_count;
    PendingCall *calls_tab;
    size_t calls_count;
    UA_UInt64 next_id;
} g;

void srv_hub_methods_method_added(const UA_NodeId *id) {
    UA_NodeId *n = (UA_NodeId *)realloc(g.new_methods, (g.new_methods_count + 1) * sizeof(UA_NodeId));
    if (!n) return;
    g.new_methods = n;
    if (UA_NodeId_copy(id, &g.new_methods[g.new_methods_count]) == UA_STATUSCODE_GOOD) g.new_methods_count++;
}

static bool hub_listening(UA_Server *server);

static void answer(UA_Server *server, void *ctx, UA_StatusCode code) {
    UA_AsyncOperationResponse resp;
    memset(&resp, 0, sizeof(resp));
    UA_CallMethodResult_init(&resp.callMethodResult);
    resp.callMethodResult.statusCode = code;
    UA_Server_setAsyncOperationResult(server, &resp, ctx);
}

static void forget(size_t i) {
    g.calls_tab[i] = g.calls_tab[g.calls_count - 1];
    g.calls_count--;
}

static UA_StatusCode announce(UA_Server *server, const UA_CallMethodRequest *req, void *ctx, UA_DateTime to) {
    UA_NodeId ev;
    UA_StatusCode rc = UA_Server_createEvent(server, g.event_type, &ev);
    if (rc != UA_STATUSCODE_GOOD) return rc;

    PendingCall pc;
    memset(&pc, 0, sizeof(pc));
    snprintf(pc.id, sizeof(pc.id), "c%llu", (unsigned long long)++g.next_id);
    pc.ctx = ctx;
    pc.timeout = to;

    UA_String cid = UA_STRING(pc.id);
    UA_Server_writeObjectProperty_scalar(server, ev, UA_QUALIFIEDNAME(0, "CallId"), &cid, &UA_TYPES[UA_TYPES_STRING]);
    UA_Server_writeObjectProperty_scalar(server, ev, UA_QUALIFIEDNAME(0, "ObjectId"), &req->objectId,
                                         &UA_TYPES[UA_TYPES_NODEID]);
    UA_Server_writeObjectProperty_scalar(server, ev, UA_QUALIFIEDNAME(0, "MethodId"), &req->methodId,
                                         &UA_TYPES[UA_TYPES_NODEID]);
    UA_Variant args;
    UA_Variant_init(&args);
    UA_Variant_setArray(&args, req->inputArguments, req->inputArgumentsSize, &UA_TYPES[UA_TYPES_VARIANT]);
    if (req->inputArgumentsSize == 0) args.data = UA_EMPTY_ARRAY_SENTINEL;
    UA_Server_writeObjectProperty(server, ev, UA_QUALIFIEDNAME(0, "InputArguments"), args);
    UA_String user = UA_STRING("");
    UA_Server_writeObjectProperty_scalar(server, ev, UA_QUALIFIEDNAME(0, "SessionUser"), &user,
                                         &UA_TYPES[UA_TYPES_STRING]);
    UA_DateTime now = UA_DateTime_now();
    UA_Server_writeObjectProperty_scalar(server, ev, UA_QUALIFIEDNAME(0, "Time"), &now, &UA_TYPES[UA_TYPES_DATETIME]);
    UA_UInt16 sev = 1;
    UA_Server_writeObjectProperty_scalar(server, ev, UA_QUALIFIEDNAME(0, "Severity"), &sev, &UA_TYPES[UA_TYPES_UINT16]);
    UA_LocalizedText msg = UA_LOCALIZEDTEXT("en-US", "hub method call");
    UA_Server_writeObjectProperty_scalar(server, ev, UA_QUALIFIEDNAME(0, "Message"), &msg,
                                         &UA_TYPES[UA_TYPES_LOCALIZEDTEXT]);

    PendingCall *n = (PendingCall *)realloc(g.calls_tab, (g.calls_count + 1) * sizeof(PendingCall));
    if (!n) return UA_STATUSCODE_BADOUTOFMEMORY;
    g.calls_tab = n;
    g.calls_tab[g.calls_count++] = pc;
    rc = UA_Server_triggerEvent(server, ev, g.calls, NULL, true);
    if (rc != UA_STATUSCODE_GOOD) g.calls_count--;
    return rc;
}

/* Main-loop callback: mark new hub methods async, hand new calls to the hub, drop expired ones. */
static void drain(UA_Server *server, void *data) {
    (void)data;
    for (size_t i = 0; i < g.new_methods_count; i++) {
        UA_Server_setMethodNodeAsync(server, g.new_methods[i], true);
        UA_NodeId_clear(&g.new_methods[i]);
    }
    g.new_methods_count = 0;

    UA_DateTime now = UA_DateTime_now();
    for (size_t i = 0; i < g.calls_count;) {
        if (g.calls_tab[i].timeout && now > g.calls_tab[i].timeout) forget(i); /* answered BadTimeout by the server */
        else i++;
    }

    UA_AsyncOperationType type;
    const UA_AsyncOperationRequest *req = NULL;
    void *ctx = NULL;
    UA_DateTime to = 0;
    while (UA_Server_getAsyncOperationNonBlocking(server, &type, &req, &ctx, &to)) {
        if (type != UA_ASYNCOPERATIONTYPE_CALL) continue;
        if (!hub_listening(server)) {
            answer(server, ctx, UA_STATUSCODE_BADSERVERNOTCONNECTED);
            continue;
        }
        UA_StatusCode rc = announce(server, &req->callMethodRequest, ctx, to);
        if (rc != UA_STATUSCODE_GOOD) answer(server, ctx, rc);
    }
}

static void on_monitored_item(UA_Server *server, const UA_NodeId *sessionId, void *sessionContext,
                              const UA_NodeId *nodeId, void *nodeContext, UA_UInt32 attributeId,
                              UA_Boolean removed) {
    (void)sessionContext;
    (void)nodeContext;
    if (attributeId != UA_ATTRIBUTEID_EVENTNOTIFIER || !UA_NodeId_equal(nodeId, &g.calls)) return;
    if (!sessionId) return; /* session already closed: see hub_listening */
    if (removed) {
        for (size_t i = 0; i < g.sub_sessions_count; i++) {
            if (!UA_NodeId_equal(&g.sub_sessions[i], sessionId)) continue;
            UA_NodeId_clear(&g.sub_sessions[i]);
            g.sub_sessions[i] = g.sub_sessions[--g.sub_sessions_count];
            break;
        }
        return;
    }
    if (!srv_session_is_hub(server, sessionId)) return;
    UA_NodeId *n = (UA_NodeId *)realloc(g.sub_sessions, (g.sub_sessions_count + 1) * sizeof(UA_NodeId));
    if (!n) return;
    g.sub_sessions = n;
    if (UA_NodeId_copy(sessionId, &g.sub_sessions[g.sub_sessions_count]) != UA_STATUSCODE_GOOD) return;
    g.sub_sessions_count++;
}

/* Whether a hub session listens on _Calls. Removals of items whose session already closed
 * arrive without a session id, so entries of sessions that are gone are dropped here. */
static bool hub_listening(UA_Server *server) {
    for (size_t i = 0; i < g.sub_sessions_count;) {
        if (srv_session_is_hub(server, &g.sub_sessions[i])) return true;
        UA_NodeId_clear(&g.sub_sessions[i]);
        g.sub_sessions[i] = g.sub_sessions[--g.sub_sessions_count];
    }
    return false;
}

static UA_StatusCode complete_cb(UA_Server *server, const UA_NodeId *sessionId, void *sessionContext,
                                 const UA_NodeId *methodId, void *methodContext, const UA_NodeId *objectId,
                                 void *objectContext, size_t inputSize, const UA_Variant *input,
                                 size_t outputSize, UA_Variant *output) {
    if (!srv_session_is_hub(server, sessionId)) return UA_STATUSCODE_BADUSERACCESSDENIED;
    if (inputSize < 2 || !UA_Variant_hasScalarType(&input[0], &UA_TYPES[UA_TYPES_STRING]) ||
        !UA_Variant_hasScalarType(&input[1], &UA_TYPES[UA_TYPES_STATUSCODE]))
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    const UA_String *cid = (const UA_String *)input[0].data;
    UA_DateTime now = UA_DateTime_now();
    for (size_t i = 0; i < g.calls_count; i++) {
        PendingCall *pc = &g.calls_tab[i];
        if (strlen(pc->id) != cid->length || memcmp(pc->id, cid->data, cid->length) != 0) continue;
        if (pc->timeout && now > pc->timeout) {
            forget(i);
            return UA_STATUSCODE_BADINVALIDARGUMENT;
        }
        UA_AsyncOperationResponse resp;
        memset(&resp, 0, sizeof(resp));
        UA_CallMethodResult_init(&resp.callMethodResult);
        resp.callMethodResult.statusCode = *(const UA_StatusCode *)input[1].data;
        if (inputSize > 2 && input[2].type == &UA_TYPES[UA_TYPES_VARIANT] && input[2].arrayLength > 0) {
            resp.callMethodResult.outputArguments = (UA_Variant *)input[2].data; /* copied by the server */
            resp.callMethodResult.outputArgumentsSize = input[2].arrayLength;
        }
        UA_Server_setAsyncOperationResult(server, &resp, pc->ctx);
        forget(i);
        return UA_STATUSCODE_GOOD;
    }
    return UA_STATUSCODE_BADINVALIDARGUMENT;
}

static UA_StatusCode add_property(UA_Server *server, const UA_NodeId *parent, const char *name,
                                  UA_UInt32 datatype, UA_Int32 rank) {
    UA_VariableAttributes va = UA_VariableAttributes_default;
    va.displayName = UA_LOCALIZEDTEXT("", (char *)name);
    va.dataType = UA_NODEID_NUMERIC(0, datatype);
    va.valueRank = rank;
    char idbuf[96];
    snprintf(idbuf, sizeof(idbuf), "HubMethodCallEventType/%s", name);
    UA_NodeId id = UA_NODEID_STRING(g.ns, idbuf);
    UA_StatusCode rc = UA_Server_addVariableNode(server, id, *parent, UA_NODEID_NUMERIC(0, UA_NS0ID_HASPROPERTY),
                                                 UA_QUALIFIEDNAME(0, (char *)name),
                                                 UA_NODEID_NUMERIC(0, UA_NS0ID_PROPERTYTYPE), va, NULL, NULL);
    if (rc != UA_STATUSCODE_GOOD) return rc;
    return UA_Server_addReference(server, id, UA_NODEID_NUMERIC(0, UA_NS0ID_HASMODELLINGRULE),
                                  UA_EXPANDEDNODEID_NUMERIC(0, UA_NS0ID_MODELLINGRULE_MANDATORY), true);
}

UA_StatusCode srv_hub_methods_install(UA_Server *server, int timeout_ms) {
    size_t idx = 0;
    UA_StatusCode rc = UA_Server_getNamespaceByName(server, UA_STRING(SRV_HUB_NS_URI), &idx);
    if (rc != UA_STATUSCODE_GOOD) return rc;
    memset(&g, 0, sizeof(g));
    g.ns = (UA_UInt16)idx;

    UA_ServerConfig *cfg = UA_Server_getConfig(server);
    cfg->asyncOperationTimeout = timeout_ms > 0 ? (UA_Double)timeout_ms : 15000.0;
    cfg->monitoredItemRegisterCallback = on_monitored_item;

    /* HubMethodCallEventType */
    g.event_type = UA_NODEID_STRING_ALLOC(g.ns, "HubMethodCallEventType");
    UA_ObjectTypeAttributes ota = UA_ObjectTypeAttributes_default;
    ota.displayName = UA_LOCALIZEDTEXT("", "HubMethodCallEventType");
    rc = UA_Server_addObjectTypeNode(server, g.event_type, UA_NODEID_NUMERIC(0, UA_NS0ID_BASEEVENTTYPE),
                                     UA_NODEID_NUMERIC(0, UA_NS0ID_HASSUBTYPE),
                                     UA_QUALIFIEDNAME(g.ns, "HubMethodCallEventType"), ota, NULL, NULL);
    if (rc != UA_STATUSCODE_GOOD) return rc;
    static const struct { const char *name; UA_UInt32 type; UA_Int32 rank; } props[] = {
        {"CallId", UA_NS0ID_STRING, UA_VALUERANK_SCALAR},
        {"ObjectId", UA_NS0ID_NODEID, UA_VALUERANK_SCALAR},
        {"MethodId", UA_NS0ID_NODEID, UA_VALUERANK_SCALAR},
        {"InputArguments", UA_NS0ID_BASEDATATYPE, UA_VALUERANK_ANY}, /* holds a Variant array */
        {"SessionUser", UA_NS0ID_STRING, UA_VALUERANK_SCALAR},
    };
    for (size_t i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
        rc = add_property(server, &g.event_type, props[i].name, props[i].type, props[i].rank);
        if (rc != UA_STATUSCODE_GOOD) {
            fprintf(stderr, "hub methods: property %s: %s\n", props[i].name, UA_StatusCode_name(rc));
            return rc;
        }
    }

    /* Objects/Hub (the hub's root folder; the hub adopts it) and Hub/_Calls */
    UA_NodeId root = UA_NODEID_STRING(g.ns, "folder:");
    UA_ObjectAttributes oa = UA_ObjectAttributes_default;
    oa.displayName = UA_LOCALIZEDTEXT("", "Hub");
    rc = UA_Server_addObjectNode(server, root, UA_NODEID_NUMERIC(0, UA_NS0ID_OBJECTSFOLDER),
                                 UA_NODEID_NUMERIC(0, UA_NS0ID_ORGANIZES), UA_QUALIFIEDNAME(g.ns, "Hub"),
                                 UA_NODEID_NUMERIC(0, UA_NS0ID_FOLDERTYPE), oa, NULL, NULL);
    if (rc != UA_STATUSCODE_GOOD) return rc;
    g.calls = UA_NODEID_STRING_ALLOC(g.ns, "_Calls");
    UA_ObjectAttributes ca = UA_ObjectAttributes_default;
    ca.displayName = UA_LOCALIZEDTEXT("", "_Calls");
    ca.description = UA_LOCALIZEDTEXT("", "Calls of methods implemented by the hub (hub sessions only)");
    ca.eventNotifier = UA_EVENTNOTIFIER_SUBSCRIBE_TO_EVENT;
    rc = UA_Server_addObjectNode(server, g.calls, root, UA_NODEID_NUMERIC(0, UA_NS0ID_HASCOMPONENT),
                                 UA_QUALIFIEDNAME(g.ns, "_Calls"), UA_NODEID_NUMERIC(0, UA_NS0ID_BASEOBJECTTYPE),
                                 ca, NULL, NULL);
    if (rc != UA_STATUSCODE_GOOD) return rc;

    UA_Argument in[3];
    for (int i = 0; i < 3; i++) UA_Argument_init(&in[i]);
    in[0].name = UA_STRING("CallId");
    in[0].dataType = UA_TYPES[UA_TYPES_STRING].typeId;
    in[0].valueRank = UA_VALUERANK_SCALAR;
    in[1].name = UA_STRING("StatusCode");
    in[1].dataType = UA_TYPES[UA_TYPES_STATUSCODE].typeId;
    in[1].valueRank = UA_VALUERANK_SCALAR;
    in[2].name = UA_STRING("OutputArguments");
    in[2].dataType = UA_NODEID_NUMERIC(0, UA_NS0ID_BASEDATATYPE);
    in[2].valueRank = UA_VALUERANK_ONE_DIMENSION;
    UA_MethodAttributes ma = UA_MethodAttributes_default;
    ma.displayName = UA_LOCALIZEDTEXT("", "Complete");
    ma.executable = true;
    ma.userExecutable = true;
    rc = UA_Server_addMethodNode(server, UA_NODEID_STRING(g.ns, "_Calls/Complete"), g.calls,
                                 UA_NODEID_NUMERIC(0, UA_NS0ID_HASCOMPONENT), UA_QUALIFIEDNAME(g.ns, "Complete"),
                                 ma, complete_cb, 3, in, 0, NULL, NULL, NULL);
    if (rc != UA_STATUSCODE_GOOD) return rc;

    UA_UInt64 cb = 0;
    return UA_Server_addRepeatedCallback(server, drain, NULL, DRAIN_INTERVAL_MS, &cb);
}

#else

/* Without async operations the hub cannot implement methods: answer them with BadNotImplemented. */
static UA_NodeId *g_new;
static size_t g_new_count;

void srv_hub_methods_method_added(const UA_NodeId *id) {
    UA_NodeId *n = (UA_NodeId *)realloc(g_new, (g_new_count + 1) * sizeof(UA_NodeId));
    if (!n) return;
    g_new = n;
    if (UA_NodeId_copy(id, &g_new[g_new_count]) == UA_STATUSCODE_GOOD) g_new_count++;
}

static UA_StatusCode not_implemented(UA_Server *server, const UA_NodeId *sessionId, void *sessionContext,
                                     const UA_NodeId *methodId, void *methodContext, const UA_NodeId *objectId,
                                     void *objectContext, size_t inputSize, const UA_Variant *input,
                                     size_t outputSize, UA_Variant *output) {
    return UA_STATUSCODE_BADNOTIMPLEMENTED;
}

static void stub_new(UA_Server *server, void *data) {
    (void)data;
    for (size_t i = 0; i < g_new_count; i++) {
        UA_Server_setMethodNodeCallback(server, g_new[i], not_implemented);
        UA_NodeId_clear(&g_new[i]);
    }
    g_new_count = 0;
}

UA_StatusCode srv_hub_methods_install(UA_Server *server, int timeout_ms) {
    (void)timeout_ms;
    fprintf(stderr, "srv_hub_methods: open62541 built without UA_MULTITHREADING>=100 or events; "
                    "hub methods answer BadNotImplemented\n");
    UA_UInt64 cb = 0;
    return UA_Server_addRepeatedCallback(server, stub_new, NULL, DRAIN_INTERVAL_MS, &cb);
}

#endif
