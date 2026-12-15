/* MQTT 3.1.1 and 5.0 control packets: building what the client sends and parsing what a broker
 * sends. Our own code, written from the OASIS MQTT 3.1.1 and 5.0 specifications; used by the MQTT
 * client (gw_mqtt.c).
 *
 * Parsing never trusts a length: every field is checked against the packet's remaining length,
 * topics must be valid UTF-8 without NUL or wildcards, and packets a broker may not send (CONNECT,
 * SUBSCRIBE, AUTH, ...), reserved flags and QoS 3 are refused. */
#ifndef GW_MQTT_PKT_H
#define GW_MQTT_PKT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gw_mqtt.h"
#include "gw_mqtt_props.h"
#include "gw_util.h"

enum {
    GW_MQTT_CONNECT = 1, GW_MQTT_CONNACK, GW_MQTT_PUBLISH, GW_MQTT_PUBACK, GW_MQTT_PUBREC, GW_MQTT_PUBREL,
    GW_MQTT_PUBCOMP, GW_MQTT_SUBSCRIBE, GW_MQTT_SUBACK, GW_MQTT_UNSUBSCRIBE, GW_MQTT_UNSUBACK, GW_MQTT_PINGREQ,
    GW_MQTT_PINGRESP, GW_MQTT_DISCONNECT, GW_MQTT_AUTH
};

/* The largest packet the client accepts (announced to MQTT 5 brokers as Maximum Packet Size). */
#define GW_MQTT_MAX_PACKET (64u << 20)

typedef struct {
    int type;
    uint16_t id;             /* packet identifier (PUBLISH QoS > 0, acknowledgements) */
    int reason;              /* CONNACK return or reason code, ack and DISCONNECT reason (0 when absent) */
    bool session_present;    /* CONNACK */
    int qos;                 /* PUBLISH */
    bool retain, dup;        /* PUBLISH */
    char *topic;             /* PUBLISH, malloc'd */
    const uint8_t *payload;  /* PUBLISH: points into the packet body */
    size_t len;
    const uint8_t *codes;    /* SUBACK, UNSUBACK (MQTT 5): reason codes, into the body */
    size_t ncodes;
    gw_mqtt_props props;     /* MQTT 5 */
} gw_mqtt_pkt;

/* Parses a packet that a broker sent: the first byte of the fixed header, then the body of
 * `len` bytes (the remaining length). false with a reason (static text) when it is malformed. */
bool gw_mqtt_pkt_parse(uint8_t header, const uint8_t *body, size_t len, bool v5, gw_mqtt_pkt *out, const char **why);
void gw_mqtt_pkt_clear(gw_mqtt_pkt *p);

/* ---- packets the client sends; each call appends one complete packet to out */
typedef struct {
    bool v5, clean;
    const char *client_id, *username, *password;
    int keepalive_s;
    const gw_mqtt_will *will;
} gw_mqtt_connect_opts;

void gw_mqtt_build_connect(gw_sb *out, const gw_mqtt_connect_opts *o);
/* Returns the size of the packet appended. */
size_t gw_mqtt_build_publish(gw_sb *out, bool v5, const char *topic, const void *payload, size_t len, int qos, bool retain,
                             bool dup, uint16_t id, const gw_mqtt_props *props);
/* PUBACK, PUBREC, PUBREL, PUBCOMP with success. */
void gw_mqtt_build_ack(gw_sb *out, int type, uint16_t id);
void gw_mqtt_build_subscribe(gw_sb *out, bool v5, uint16_t id, const char *filter, int qos);
void gw_mqtt_build_unsubscribe(gw_sb *out, bool v5, uint16_t id, const char *filter);
/* PINGREQ, or DISCONNECT with normal disconnection. */
void gw_mqtt_build_empty(gw_sb *out, int type);

/* Texts for CONNACK codes and reason codes. */
const char *gw_mqtt_connack_string(int code);  /* MQTT 3.1.1 */
const char *gw_mqtt_reason_string(int code);   /* MQTT 5 */

#endif
