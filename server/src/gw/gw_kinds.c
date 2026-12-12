/* The connector kinds compiled into the gateway. */
#include "gw_conn.h"

extern const gw_conn_kind gw_kind_mqtt, gw_kind_rest, gw_kind_opcua;

const gw_conn_kind *const gw_builtin_kinds[] = {
    &gw_kind_mqtt,
    &gw_kind_rest,
    &gw_kind_opcua,
    NULL,
};
