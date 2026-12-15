/* MQTT 5 properties: a small list that the MQTT client reads from and writes into packets, and
 * that the MQTT-based kinds use for message properties (content type, response topic,
 * correlation data, user properties). Our own code, written from the MQTT 5.0 specification
 * (section 2.2.2). */
#ifndef GW_MQTT_PROPS_H
#define GW_MQTT_PROPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gw_util.h"

/* Property identifiers (MQTT 5.0, table 2-4) used by the server. */
enum {
    GW_MQTT_PROP_PAYLOAD_FORMAT = 1,
    GW_MQTT_PROP_MESSAGE_EXPIRY = 2,
    GW_MQTT_PROP_CONTENT_TYPE = 3,
    GW_MQTT_PROP_RESPONSE_TOPIC = 8,
    GW_MQTT_PROP_CORRELATION_DATA = 9,
    GW_MQTT_PROP_SUBSCRIPTION_ID = 11,
    GW_MQTT_PROP_SESSION_EXPIRY = 17,
    GW_MQTT_PROP_ASSIGNED_CLIENT_ID = 18,
    GW_MQTT_PROP_SERVER_KEEP_ALIVE = 19,
    GW_MQTT_PROP_REASON_STRING = 31,
    GW_MQTT_PROP_RECEIVE_MAXIMUM = 33,
    GW_MQTT_PROP_TOPIC_ALIAS_MAXIMUM = 34,
    GW_MQTT_PROP_TOPIC_ALIAS = 35,
    GW_MQTT_PROP_MAXIMUM_QOS = 36,
    GW_MQTT_PROP_RETAIN_AVAILABLE = 37,
    GW_MQTT_PROP_USER_PROPERTY = 38,
    GW_MQTT_PROP_MAXIMUM_PACKET_SIZE = 39,
};

typedef struct {
    uint8_t id;
    uint32_t num;   /* byte, two-byte, four-byte and variable-byte integers */
    char *str;      /* UTF-8 strings; the name of a user property */
    char *val;      /* the value of a user property */
    uint8_t *bin;   /* binary data */
    size_t len;     /* of bin */
} gw_mqtt_prop;

typedef struct {
    gw_mqtt_prop *v;
    size_t n, cap;
} gw_mqtt_props;

void gw_mqtt_props_add_int(gw_mqtt_props *p, int id, uint32_t v);
void gw_mqtt_props_add_str(gw_mqtt_props *p, int id, const char *s);
void gw_mqtt_props_add_pair(gw_mqtt_props *p, int id, const char *name, const char *value);
void gw_mqtt_props_add_bin(gw_mqtt_props *p, int id, const void *data, size_t len);
/* The first property with this id, or NULL. */
const gw_mqtt_prop *gw_mqtt_props_get(const gw_mqtt_props *p, int id);
void gw_mqtt_props_free(gw_mqtt_props *p);

/* ---- wire format */
/* Bytes the property list takes on the wire, without its length prefix. */
size_t gw_mqtt_props_size(const gw_mqtt_props *p);
/* Why the list cannot be sent (a string or binary value over 65,535 bytes), or NULL. */
const char *gw_mqtt_props_check(const gw_mqtt_props *p);
/* Appends the length prefix and the properties. */
void gw_mqtt_props_write(gw_sb *out, const gw_mqtt_props *p);
/* Reads a length-prefixed property list at data[*off]; false with a reason (static text) when it
 * runs past len, holds an unknown identifier, a malformed value or invalid UTF-8. */
bool gw_mqtt_props_read(const uint8_t *data, size_t len, size_t *off, gw_mqtt_props *out, const char **why);

/* Variable byte integers (1 to 4 bytes, at most 268,435,455). */
void gw_mqtt_varint_write(gw_sb *out, uint32_t v);
size_t gw_mqtt_varint_size(uint32_t v);
/* false when it runs past len or takes more than 4 bytes. */
bool gw_mqtt_varint_read(const uint8_t *data, size_t len, size_t *off, uint32_t *v);

#endif
