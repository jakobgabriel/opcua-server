/* Temporary: bridge types not ported yet. */
#include "gw_bridge.h"

static bool not_yet(gw_gateway *gw, const cJSON *spec, gw_err *err) {
    (void)gw;
    (void)spec;
    return gw_fail(err, "not_implemented", 501, "this bridge type is not ported yet");
}

#define STUB(NAME, TYPE) const gw_bridge_type NAME = {.type = TYPE, .validate = not_yet}
STUB(gw_bridge_sp_in, "sparkplug-to-opcua");
STUB(gw_bridge_ua_mqtt, "opcua-to-mqtt");
STUB(gw_bridge_ua_ws, "opcua-to-websocket");
STUB(gw_bridge_ua_sp, "opcua-to-sparkplug");
