/* The MQTT client session, shared by gw_mqtt.c (connect, network thread, inbound packets) and
 * gw_mqtt_out.c (publish, subscribe, packet identifiers, QoS 1/2 in flight). Internal. */
#ifndef GW_MQTT_SESS_H
#define GW_MQTT_SESS_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "gw_mqtt.h"
#include "gw_mqtt_io.h"
#include "gw_conns.h"
#include "gw_mqtt_pkt.h"

#define GW_MQTT_V3_INFLIGHT 20      /* QoS 1/2 messages in flight to an MQTT 3.1.1 broker */
#define GW_MQTT_OUT_MAX (128u << 20) /* bytes waiting to be sent before publish fails */

typedef struct {
    uint16_t id;
    uint8_t qos;
    uint8_t wait;      /* GW_MQTT_PUBACK, GW_MQTT_PUBREC or GW_MQTT_PUBCOMP */
} gw_mqtt_flight;

typedef struct {
    uint16_t id;
    uint8_t qos;
    uint8_t *pkt;      /* the encoded PUBLISH */
    size_t len;
} gw_mqtt_queued;

struct gw_mqtt {
    gw_mqtt_io *io;
    bool v5;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    pthread_t th;
    bool th_running;
    int wake[2];                 /* a pipe: wakes the network thread */
    /* under mu */
    bool connected, closing;     /* closing: also read without mu (atomic) */
    bool wake_sent;              /* a wake-up is in the pipe and not yet seen by the thread */
    gw_sb out;                   /* bytes to send */
    size_t out_off;              /* bytes of out sent */
    uint8_t ids[8192];           /* packet identifiers in use (bitmap) */
    uint16_t next_id;
    gw_mqtt_flight *fl;          /* outbound QoS 1/2 messages in flight */
    size_t nfl, capfl, window;
    gw_mqtt_queued *q;           /* waiting for a slot in the window */
    size_t qhead, nq, capq;
    int acked[64];               /* ring of the latest finished message ids: id acked, -id refused */
    unsigned nacked;
    uint32_t max_packet;         /* the broker's limits (MQTT 5 CONNACK) */
    int max_qos;
    bool retain_ok;
    /* network thread only */
    long long keepalive_ms, last_tx, last_rx, ping_sent;
    uint16_t *rx2;               /* inbound QoS 2 ids waiting for PUBREL */
    size_t nrx2, caprx2;
    uint8_t *rb;                 /* bytes read; rb[rpos..rlen) not yet parsed */
    size_t rpos, rlen, rcap;
    gw_mqtt_on_message on_message;
    gw_mqtt_on_lost on_lost;
    void *ctx;
};

/* gw_mqtt_out.c, with mu held */
int gw_mqtt_take_id(gw_mqtt *c);          /* -1 when all 65535 are in use */
void gw_mqtt_free_id(gw_mqtt *c, uint16_t id);
void gw_mqtt_wake(gw_mqtt *c);
/* An acknowledgement of an outbound message arrived (PUBACK, PUBREC, PUBCOMP). */
void gw_mqtt_on_ack(gw_mqtt *c, const gw_mqtt_pkt *p);
void gw_mqtt_clear_flights(gw_mqtt *c);

#endif
