/* The bridge runtime's own interface, for the core. Connector modules see server/api/gw_bridge.h only. */
#ifndef GW_BRIDGES_H
#define GW_BRIDGES_H

#include "gw_bridge.h"
#include "gw_conns.h"

gw_bridge *gw_bridge_of_tag(gw_gateway *gw, const gw_tag *tag); /* that owns it, or NULL */
gw_bridge *gw_bridge_by_uid(gw_gateway *gw, uint64_t uid);
/* Build the bridges anew from their specs for which affected() is true. */
void gw_bridges_rebuild(gw_gateway *gw, bool (*affected)(const gw_bridge *b, void *ctx), void *ctx);
/* Topic transports (mqtt and websocket): a value to a topic, a raw text, a JSON document. */
bool gw_bridge_is_ws(gw_bridge *b, const char *conn_id);

/* The bridges of the core's own transports (gw_kinds.c); a connector module brings its own. */
extern const gw_bridge_type gw_bridge_mqtt_in, gw_bridge_ws_in, gw_bridge_sp_in, gw_bridge_ua_mqtt, gw_bridge_ua_ws,
    gw_bridge_ua_sp;

#endif
