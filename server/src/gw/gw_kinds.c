/* The connector kinds compiled into the gateway. */
#include "gw_conn.h"

extern const gw_conn_kind gw_kind_ads, gw_kind_bacnet, gw_kind_cip, gw_kind_fins, gw_kind_keyence, gw_kind_melsec, gw_kind_modbus, gw_kind_mqtt, gw_kind_rest, gw_kind_opcua, gw_kind_panasonic, gw_kind_pccc, gw_kind_sparkplug, gw_kind_websocket,
    gw_kind_s7, gw_kind_s7plus;

const gw_conn_kind *const gw_builtin_kinds[] = {
    &gw_kind_ads,
    &gw_kind_bacnet,
    &gw_kind_cip,
    &gw_kind_fins,
    &gw_kind_keyence,
    &gw_kind_panasonic,
    &gw_kind_melsec,
    &gw_kind_modbus,
    &gw_kind_mqtt,
    &gw_kind_rest,
    &gw_kind_opcua,
    &gw_kind_pccc,
    &gw_kind_s7,
    &gw_kind_s7plus,
    &gw_kind_sparkplug,
    &gw_kind_websocket,
    NULL,
};
