#include "ramp_historizing.h"

#include <stdio.h>

#ifdef UA_ENABLE_HISTORIZING
#include <open62541/plugin/historydata/history_data_backend_memory.h>
#include <open62541/plugin/historydata/history_data_gathering_default.h>
#include <open62541/plugin/historydata/history_database_default.h>
#endif

int ramp_historizing_apply(UA_Server *server, const RampHistorizing *cfg) {
    if (!cfg || !cfg->enabled) return 0;
#ifdef UA_ENABLE_HISTORIZING
    UA_ServerConfig *sc = UA_Server_getConfig(server);
    UA_HistoryDataGathering gathering =
        UA_HistoryDataGathering_Default(16);
    sc->historyDatabase = UA_HistoryDatabase_default(gathering);
    fprintf(stderr, "ramp_historizing: in-memory backend enabled (max %d values/node)\n",
            cfg->max_values_per_node);
    return 0;
#else
    (void)server;
    fprintf(stderr, "ramp_historizing: built without UA_ENABLE_HISTORIZING; ignoring\n");
    return 0;
#endif
}
