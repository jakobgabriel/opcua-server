#ifndef SRV_SETTINGS_H
#define SRV_SETTINGS_H

#include <open62541/server.h>
#include "srv_config.h"

/* endpoint.urls / host / port, transport sizes, every limits.* key, build_info.*,
 * shutdown_delay_ms. Keys that are absent keep open62541's defaults. */
int srv_settings_apply(UA_ServerConfig *uacfg, const SrvConfig *cfg);

/* The URL the in-process gateway uses to reach this server (malloc'd). */
char *srv_settings_local_url(const SrvConfig *cfg);

/* discovery.lds_url: register after start-up, re-register periodically. */
void srv_settings_lds_start(UA_Server *server, const SrvConfig *cfg);
void srv_settings_lds_stop(UA_Server *server, const SrvConfig *cfg);

#endif
