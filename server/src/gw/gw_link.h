/* A long-lived MQTT session of a runtime feature (edge config/status, the
 * central registry), not of a connector: it connects on its own I/O loop,
 * reconnects with backoff, subscribes its filters after every connect and hands
 * messages to the gateway thread. Callbacks run on the gateway thread and are
 * never called after gw_link_stop. */
#ifndef GW_LINK_H
#define GW_LINK_H

#include <cJSON.h>
#include <stdbool.h>

#include "gw.h"
#include "gw_mqtt.h"

typedef struct gw_link gw_link;

typedef struct {
    void (*up)(gw_gateway *gw, void *ctx);   /* connected and subscribed */
    void (*down)(gw_gateway *gw, void *ctx, const char *reason);
    void (*message)(gw_gateway *gw, void *ctx, const char *topic, const char *payload, int len, bool retain);
} gw_link_handlers;

/* broker: broker settings as for the mqtt kind (broker_url, username, password,
 * tls, keepalive_s, connect_timeout_s). filters: NULL-terminated, QoS 1. */
gw_link *gw_link_start(gw_gateway *gw, const char *name, const cJSON *broker, const char *client_id,
                       const gw_mqtt_will *will, const char *const *filters, gw_link_handlers h, void *ctx);
/* Any thread. QoS 1. False (err set) while not connected. */
bool gw_link_publish(gw_link *l, const char *topic, const void *payload, int len, bool retain, gw_err *err);
bool gw_link_connected(gw_link *l);
cJSON *gw_link_status(gw_link *l); /* {connected, since, last_error} */
/* Disconnects (a clean disconnect: no last will) and joins the I/O loop. Gateway thread. */
void gw_link_stop(gw_link *l);
void gw_link_free(gw_link *l); /* after the gateway loop has stopped */

#endif
