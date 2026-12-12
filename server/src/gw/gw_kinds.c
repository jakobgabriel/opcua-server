/* The connector kinds compiled into the gateway. */
#include "gw_conn.h"

extern const gw_conn_kind gw_kind_mqtt, gw_kind_rest;

const gw_conn_kind *const gw_builtin_kinds[] = {
    &gw_kind_mqtt,
    &gw_kind_rest,
    NULL,
};

/* Config of the builtin "local" connector (an OPC UA client of this server). */
cJSON *gw_local_connector_config(gw_gateway *gw) { return NULL; }
