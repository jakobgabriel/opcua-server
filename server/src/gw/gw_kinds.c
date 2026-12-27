/* The connector kinds and bridges of the core's own transports: edge mode, the fleet and the
 * WebSocket API are built on them, so every build has them. Everything else is a connector module
 * (server/connectors). */
#include "gw_bridges.h"
#include "gw_conns.h"

extern const gw_conn_kind gw_kind_mqtt, gw_kind_opcua, gw_kind_sparkplug, gw_kind_websocket;
extern const char gw_res_kind_mqtt[], gw_res_kind_opcua[], gw_res_kind_sparkplug[], gw_res_kind_websocket[];

extern const gw_conn_kind *const gw_core_kinds[];
extern const char *const gw_core_kind_docs[];
extern const gw_bridge_type *const gw_core_bridges[];

const gw_conn_kind *const gw_core_kinds[] = {&gw_kind_mqtt, &gw_kind_opcua, &gw_kind_sparkplug, &gw_kind_websocket, NULL};
const char *const gw_core_kind_docs[] = {gw_res_kind_mqtt, gw_res_kind_opcua, gw_res_kind_sparkplug,
                                         gw_res_kind_websocket, NULL};
const gw_bridge_type *const gw_core_bridges[] = {&gw_bridge_ua_mqtt, &gw_bridge_mqtt_in, &gw_bridge_sp_in,
                                                 &gw_bridge_ua_sp,   &gw_bridge_ua_ws,   &gw_bridge_ws_in, NULL};
