/* The connector kinds compiled into the gateway. */
#include "gw_conn.h"

extern const gw_conn_kind gw_kind_modbus, gw_kind_mqtt, gw_kind_rest, gw_kind_opcua, gw_kind_sparkplug, gw_kind_websocket;

const gw_conn_kind *const gw_builtin_kinds[] = {
    &gw_kind_modbus,
    &gw_kind_mqtt,
    &gw_kind_rest,
    &gw_kind_opcua,
    &gw_kind_sparkplug,
    &gw_kind_websocket,
    NULL,
};
