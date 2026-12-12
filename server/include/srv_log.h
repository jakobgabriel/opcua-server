#ifndef SRV_LOG_H
#define SRV_LOG_H

#include <open62541/server.h>
#include "srv_config.h"

/* Sets the level (server and gateway) and the format (log.format: text|json). */
void srv_log_configure(const SrvLog *log_cfg);

/* A logger for UA_ServerConfig.logging that writes through the same sink as the gateway.
 * Install it before the server config is built, so the event loop and PKI use it. */
UA_Logger *srv_log_new(const SrvLog *log_cfg);

/* printf-style message from the server's own modules; one log entry per line. */
void srv_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
