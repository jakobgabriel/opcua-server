#include "ramp_log.h"

#include <open62541/plugin/log_stdout.h>
#include <string.h>

static UA_LogLevel parse_level(const char *s) {
    if (!s) return UA_LOGLEVEL_INFO;
    if (strcmp(s, "trace") == 0) return UA_LOGLEVEL_TRACE;
    if (strcmp(s, "debug") == 0) return UA_LOGLEVEL_DEBUG;
    if (strcmp(s, "info") == 0) return UA_LOGLEVEL_INFO;
    if (strcmp(s, "warning") == 0 || strcmp(s, "warn") == 0) return UA_LOGLEVEL_WARNING;
    if (strcmp(s, "error") == 0) return UA_LOGLEVEL_ERROR;
    if (strcmp(s, "fatal") == 0) return UA_LOGLEVEL_FATAL;
    return UA_LOGLEVEL_INFO;
}

void ramp_log_apply(UA_ServerConfig *cfg, const RampLog *log_cfg) {
    if (!cfg || !log_cfg) return;
    UA_LogLevel lvl = parse_level(log_cfg->level);
    if (cfg->logging && cfg->logging->clear) {
        cfg->logging->clear(cfg->logging);
    }
    cfg->logging = UA_Log_Stdout_new(lvl);
}
