#include "srv_log.h"
#include "srv_historizing.h"
#include "srv_hub_access.h"

#include <stdio.h>
#include <string.h>

#ifdef UA_ENABLE_HISTORIZING
#include <open62541/plugin/historydata/history_data_backend_memory.h>
#include <open62541/plugin/historydata/history_data_gathering_default.h>
#include <open62541/plugin/historydata/history_database_default.h>

static UA_HistoryDataGathering g_gathering;
static UA_HistorizingNodeIdSettings g_settings;
static UA_StatusCode (*g_prev_constructor)(UA_Server *, const UA_NodeId *, void *,
                                           const UA_NodeId *, void **) = NULL;

static void (*g_prev_destructor)(UA_Server *, const UA_NodeId *, void *, const UA_NodeId *, void *) = NULL;
static void (*g_store)(UA_Server *, void *, const UA_NodeId *, void *, const UA_NodeId *, UA_Boolean,
                       const UA_DataValue *) = NULL;

/* A write may come without a source time. The memory backend refuses to read a history whose first value has
 * none, so such a value gets the time at which the server has it. */
static void store_value(UA_Server *server, void *ctx, const UA_NodeId *sessionId, void *sessionContext,
                        const UA_NodeId *nodeId, UA_Boolean historizing, const UA_DataValue *value) {
    UA_DataValue timed = *value; /* shares the value, which the backend copies */
    if (!timed.hasSourceTimestamp) {
        timed.sourceTimestamp = timed.hasServerTimestamp ? timed.serverTimestamp : UA_DateTime_now();
        timed.hasSourceTimestamp = true;
    }
    g_store(server, ctx, sessionId, sessionContext, nodeId, historizing, &timed);
}

/* Editing a tag replaces its node. While the new one is built, the stack writes placeholders (0, "") into it,
 * which are no history: recording stops here and goes on in the constructor. */
static void hub_history_destructor(UA_Server *server, const UA_NodeId *sessionId, void *sessionContext,
                                   const UA_NodeId *nodeId, void *nodeContext) {
    if (g_gathering.getHistorizingSetting(server, g_gathering.context, nodeId)) {
        UA_HistorizingNodeIdSettings paused = g_settings;
        paused.historizingUpdateStrategy = UA_HISTORIZINGUPDATESTRATEGY_USER;
        g_gathering.updateNodeIdSetting(server, g_gathering.context, nodeId, paused);
    }
    if (g_prev_destructor) g_prev_destructor(server, sessionId, sessionContext, nodeId, nodeContext);
}

/* Variables created at runtime in the hub namespace with Historizing=true are
 * registered for value-set gathering, so every write is kept in history. */
static UA_StatusCode hub_history_constructor(UA_Server *server, const UA_NodeId *sessionId,
                                             void *sessionContext, const UA_NodeId *nodeId,
                                             void **nodeContext) {
    if (g_prev_constructor) {
        UA_StatusCode rc = g_prev_constructor(server, sessionId, sessionContext, nodeId, nodeContext);
        if (rc != UA_STATUSCODE_GOOD) return rc;
    }
    size_t hub_ns = 0;
    if (UA_Server_getNamespaceByName(server, UA_STRING(SRV_HUB_NS_URI), &hub_ns) != UA_STATUSCODE_GOOD ||
        nodeId->namespaceIndex != (UA_UInt16)hub_ns) {
        return UA_STATUSCODE_GOOD;
    }
    UA_NodeClass nc = UA_NODECLASS_UNSPECIFIED;
    if (UA_Server_readNodeClass(server, *nodeId, &nc) != UA_STATUSCODE_GOOD || nc != UA_NODECLASS_VARIABLE) {
        return UA_STATUSCODE_GOOD;
    }
    UA_Boolean historizing = false;
    if (UA_Server_readHistorizing(server, *nodeId, &historizing) != UA_STATUSCODE_GOOD || !historizing) {
        return UA_STATUSCODE_GOOD;
    }
    if (g_gathering.getHistorizingSetting(server, g_gathering.context, nodeId)) { /* the node was replaced */
        g_gathering.updateNodeIdSetting(server, g_gathering.context, nodeId, g_settings);
        return UA_STATUSCODE_GOOD;
    }
    UA_StatusCode rc = g_gathering.registerNodeId(server, g_gathering.context, nodeId, g_settings);
    if (rc != UA_STATUSCODE_GOOD) {
        srv_printf("srv_historizing: cannot register hub node for history (0x%08x)\n", (unsigned)rc);
    }
    return UA_STATUSCODE_GOOD;
}
#endif

int srv_historizing_apply(UA_Server *server, const SrvHistorizing *cfg) {
    if (!cfg || !cfg->enabled) return 0;
#ifdef UA_ENABLE_HISTORIZING
    UA_ServerConfig *sc = UA_Server_getConfig(server);
    size_t max_values = cfg->max_values_per_node > 0 ? (size_t)cfg->max_values_per_node : 1000;

    g_gathering = UA_HistoryDataGathering_Default(cfg->gathering_capacity > 0 ? (size_t)cfg->gathering_capacity : 1024);
    g_store = g_gathering.setValue;
    g_gathering.setValue = store_value;
    sc->historyDatabase = UA_HistoryDatabase_default(g_gathering);

    memset(&g_settings, 0, sizeof(g_settings));
    g_settings.historizingBackend = UA_HistoryDataBackend_Memory(cfg->initial_node_capacity > 0 ? (size_t)cfg->initial_node_capacity : 16, max_values);
    g_settings.maxHistoryDataResponseSize = max_values;
    g_settings.historizingUpdateStrategy = UA_HISTORIZINGUPDATESTRATEGY_VALUESET;

    g_prev_constructor = sc->nodeLifecycle.constructor;
    sc->nodeLifecycle.constructor = hub_history_constructor;
    g_prev_destructor = sc->nodeLifecycle.destructor;
    sc->nodeLifecycle.destructor = hub_history_destructor;

    srv_printf("srv_historizing: in-memory backend enabled (max %zu values/node)\n", max_values);
    return 0;
#else
    (void)server;
    srv_printf("srv_historizing: built without UA_ENABLE_HISTORIZING; ignoring\n");
    return 0;
#endif
}
