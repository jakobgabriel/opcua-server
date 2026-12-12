#define _GNU_SOURCE
#include "srv_log.h"

#include "gw/gw_util.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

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

static const char *level_name(UA_LogLevel l) {
    switch (l) {
    case UA_LOGLEVEL_TRACE: return "trace";
    case UA_LOGLEVEL_DEBUG: return "debug";
    case UA_LOGLEVEL_INFO: return "info";
    case UA_LOGLEVEL_WARNING: return "warn";
    case UA_LOGLEVEL_ERROR: return "error";
    case UA_LOGLEVEL_FATAL: return "fatal";
    default: return "info";
    }
}

static const char *category_name(UA_LogCategory c) {
    switch (c) {
    case UA_LOGCATEGORY_NETWORK: return "network";
    case UA_LOGCATEGORY_SECURECHANNEL: return "channel";
    case UA_LOGCATEGORY_SESSION: return "session";
    case UA_LOGCATEGORY_SERVER: return "server";
    case UA_LOGCATEGORY_CLIENT: return "client";
    case UA_LOGCATEGORY_USERLAND: return "userland";
    case UA_LOGCATEGORY_SECURITYPOLICY: return "securitypolicy";
    case UA_LOGCATEGORY_EVENTLOOP: return "eventloop";
    case UA_LOGCATEGORY_PUBSUB: return "pubsub";
    case UA_LOGCATEGORY_DISCOVERY: return "discovery";
    default: return "server";
    }
}

typedef struct {
    UA_LogLevel min;
} srv_logger_ctx;

static void srv_ua_log(void *context, UA_LogLevel level, UA_LogCategory category, const char *msg, va_list args) {
    srv_logger_ctx *ctx = context;
    if (ctx && level < ctx->min) return;
    char buf[4096];
    vsnprintf(buf, sizeof buf, msg, args);
    gw_log_write(level_name(level), "server", category_name(category), buf);
}

static void srv_ua_log_clear(UA_Logger *logger) {
    free(logger->context);
    logger->context = NULL;
    free(logger);
}

static UA_LogLevel g_min = UA_LOGLEVEL_INFO;

void srv_log_configure(const SrvLog *log_cfg) {
    if (!log_cfg) return;
    g_min = parse_level(log_cfg->level);
    gw_log_set_json(log_cfg->format && strcmp(log_cfg->format, "json") == 0);
    gw_log_level gl;
    if (gw_log_level_parse(log_cfg->level, &gl)) gw_log_set_level(gl);
}

UA_Logger *srv_log_new(const SrvLog *log_cfg) {
    srv_log_configure(log_cfg);
    UA_Logger *lg = calloc(1, sizeof *lg);
    srv_logger_ctx *ctx = calloc(1, sizeof *ctx);
    if (!lg || !ctx) {
        free(lg);
        free(ctx);
        return NULL;
    }
    ctx->min = g_min;
    lg->log = srv_ua_log;
    lg->context = ctx;
    lg->clear = srv_ua_log_clear;
    return lg;
}

/* Messages of the server's own modules: warn when they report a problem, info otherwise. */
static const char *guess_level(const char *m) {
    static const char *bad[] = {"error", "fail", "cannot", "invalid", "ignor", "not ", "unknown", "missing", "refus"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++)
        if (strcasestr(m, bad[i])) return "warn";
    return "info";
}

void srv_printf(const char *fmt, ...) {
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    const char *lvl = guess_level(buf);
    if (!strcmp(lvl, "info") && g_min > UA_LOGLEVEL_INFO) return;
    /* multi-line messages become one entry per line */
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save))
        if (*line) gw_log_write(lvl, "server", NULL, line);
}
