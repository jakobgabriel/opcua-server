/* MQTT client shared by the mqtt and sparkplug kinds, the opcua-to-mqtt bridge and the edge
 * link: connection with the common broker settings, topic helpers, payload encoding. Our own
 * MQTT 3.1.1/5 client: gw_mqtt.c (connect, network thread), gw_mqtt_out.c (publish, subscribe),
 * gw_mqtt_pkt.c (packets), gw_mqtt_props.c (properties), gw_mqtt_io.c (TCP/TLS), gw_mqtt_topic.c
 * (topics, payloads). */
#ifndef GW_MQTT_H
#define GW_MQTT_H

#include <cJSON.h>
#include <stdbool.h>

#include "gw_err.h"
#include "gw_mqtt_props.h"
#include "gw_util.h"
#include "gw_value.h"

typedef struct gw_mqtt gw_mqtt;

typedef struct {
    const char *topic;
    const char *payload;
    int len;
    int qos;
    bool retain;
} gw_mqtt_will;

/* Runs on the client's network thread. props may be NULL (MQTT 3.1.1). */
typedef void (*gw_mqtt_on_message)(void *ctx, const char *topic, const void *payload, int len, bool retain,
                                   const gw_mqtt_props *props);
/* The established connection was lost (not called after gw_mqtt_close). */
typedef void (*gw_mqtt_on_lost)(void *ctx, const char *reason);

/* Connect with the broker settings of `config` (broker_url, username, password,
 * tls, keepalive_s, connect_timeout_s) and wait for the CONNACK. On failure err
 * is GW_E_PERMANENT (refused credentials, TLS setup) or GW_E_IO. */
gw_mqtt *gw_mqtt_open(const cJSON *config, const char *client_id, bool v5, bool clean, const gw_mqtt_will *will,
                      gw_mqtt_on_message on_message, gw_mqtt_on_lost on_lost, void *ctx, gw_err *err);
void gw_mqtt_close(gw_mqtt *c); /* disconnects and joins the network thread */
bool gw_mqtt_v5(const gw_mqtt *c);
bool gw_mqtt_subscribe(gw_mqtt *c, const char *filter, int qos, gw_err *err);
void gw_mqtt_unsubscribe(gw_mqtt *c, const char *filter);
/* props: consumed (freed) by the call, sent with MQTT 5 only; may be NULL. */
bool gw_mqtt_publish(gw_mqtt *c, const char *topic, const void *payload, int len, int qos, bool retain,
                     gw_mqtt_props *props, gw_err *err);
/* Publish and wait (QoS > 0) for the broker's acknowledgement, at most timeout_ms. Called on the
 * client's own network thread (from on_message) it does not wait. */
bool gw_mqtt_publish_wait(gw_mqtt *c, const char *topic, const void *payload, int len, int qos, bool retain,
                          int timeout_ms, gw_err *err);

/* ---- topics */
const char *gw_mqtt_check_topic(const char *topic, bool wildcards); /* why invalid, or NULL */
bool gw_mqtt_has_wildcards(const char *topic);
/* Levels matched by + and # ('#' contributes every remaining level); false when no match. */
bool gw_mqtt_wildcard_parts(const char *pattern, const char *topic, gw_strv *out);
bool gw_mqtt_matches(const char *pattern, const char *topic);

/* ---- config */
cJSON *gw_mqtt_check_broker_config(const cJSON *config); /* [{pointer, message}] */

/* ---- payloads: "json" (bare value or envelope) and "raw" (UTF-8 text) */
bool gw_mqtt_decode(const void *payload, int len, const char *fmt, gw_value *out, char **why);
char *gw_mqtt_encode(const gw_value *v, const char *fmt, int *len);
bool gw_utf8_valid(const void *s, size_t len);

#endif
