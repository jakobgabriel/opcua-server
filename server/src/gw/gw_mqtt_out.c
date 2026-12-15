/* MQTT client: what goes to the broker (publish, subscribe), packet identifiers and the QoS 1/2
 * messages in flight; see gw_mqtt_sess.h. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "gw_mqtt_sess.h"

/* ---------------------------------------------------------------- identifiers */

int gw_mqtt_take_id(gw_mqtt *c) {
    for (int tries = 0; tries < 65535; tries++) {
        uint16_t id = ++c->next_id ? c->next_id : ++c->next_id; /* never 0 */
        if (!(c->ids[id >> 3] & (1u << (id & 7)))) {
            c->ids[id >> 3] |= (uint8_t)(1u << (id & 7));
            return id;
        }
    }
    return -1;
}

void gw_mqtt_free_id(gw_mqtt *c, uint16_t id) { c->ids[id >> 3] &= (uint8_t)~(1u << (id & 7)); }

void gw_mqtt_wake(gw_mqtt *c) {
    if (c->wake_sent) return; /* the thread has not run since the last one: it sees this too */
    c->wake_sent = true;
    char b = 1;
    while (write(c->wake[1], &b, 1) < 0 && errno == EINTR) {
    }
}

/* ---------------------------------------------------------------- in flight */

static void add_flight(gw_mqtt *c, uint16_t id, int qos) {
    if (c->nfl == c->capfl) {
        c->capfl = c->capfl ? c->capfl * 2 : 16;
        c->fl = realloc(c->fl, c->capfl * sizeof *c->fl);
        if (!c->fl) abort();
    }
    c->fl[c->nfl++] = (gw_mqtt_flight){id, (uint8_t)qos, (uint8_t)(qos == 1 ? GW_MQTT_PUBACK : GW_MQTT_PUBREC)};
}

/* Queued messages move into the window as acknowledgements free it. */
static void release_queued(gw_mqtt *c) {
    while (c->nq && c->nfl < c->window) {
        gw_mqtt_queued *m = &c->q[c->qhead];
        gw_sb_addn(&c->out, (const char *)m->pkt, m->len);
        add_flight(c, m->id, m->qos);
        free(m->pkt);
        c->qhead = (c->qhead + 1) % c->capq;
        c->nq--;
    }
}

static void enqueue(gw_mqtt *c, uint16_t id, int qos, const uint8_t *pkt, size_t len) {
    if (c->nq == c->capq) { /* grow the ring, unwrapping it */
        size_t cap = c->capq ? c->capq * 2 : 64;
        gw_mqtt_queued *q = malloc(cap * sizeof *q);
        if (!q) abort();
        for (size_t i = 0; i < c->nq; i++) q[i] = c->q[(c->qhead + i) % c->capq];
        free(c->q);
        c->q = q;
        c->capq = cap;
        c->qhead = 0;
    }
    gw_mqtt_queued *m = &c->q[(c->qhead + c->nq++) % c->capq];
    m->id = id;
    m->qos = (uint8_t)qos;
    m->len = len;
    m->pkt = malloc(len);
    if (!m->pkt) abort();
    memcpy(m->pkt, pkt, len);
}

static void finished(gw_mqtt *c, uint16_t id, bool ok) {
    c->acked[c->nacked++ % 64] = ok ? id : -(int)id;
    gw_mqtt_free_id(c, id);
    pthread_cond_broadcast(&c->cv);
}

void gw_mqtt_on_ack(gw_mqtt *c, const gw_mqtt_pkt *p) {
    for (size_t i = 0; i < c->nfl; i++) {
        gw_mqtt_flight *f = &c->fl[i];
        if (f->id != p->id || f->wait != p->type) continue;
        if (p->type == GW_MQTT_PUBREC && p->reason < 0x80) { /* QoS 2, step 2: release */
            f->wait = GW_MQTT_PUBCOMP;
            gw_mqtt_build_ack(&c->out, GW_MQTT_PUBREL, p->id);
            return;
        }
        finished(c, f->id, p->reason < 0x80);
        c->fl[i] = c->fl[--c->nfl];
        release_queued(c);
        return;
    }
    if (p->type == GW_MQTT_PUBREC) gw_mqtt_build_ack(&c->out, GW_MQTT_PUBREL, p->id); /* unknown: let the broker finish */
}

void gw_mqtt_clear_flights(gw_mqtt *c) {
    while (c->nq) {
        free(c->q[c->qhead].pkt);
        c->qhead = (c->qhead + 1) % c->capq;
        c->nq--;
    }
    free(c->q);
    free(c->fl);
    c->q = NULL;
    c->fl = NULL;
    c->nfl = c->capfl = c->capq = c->qhead = 0;
}

/* ---------------------------------------------------------------- publish */

static bool publish(gw_mqtt *c, const char *topic, const void *payload, int len, int qos, bool retain,
                    gw_mqtt_props *props, int *mid, gw_err *err) {
    const char *why = gw_mqtt_check_topic(topic, false);
    if (!why && (qos < 0 || qos > 2 || len < 0)) why = "invalid QoS or length";
    if (!why) why = gw_mqtt_props_check(props);
    if (why) {
        gw_mqtt_props_free(props);
        return gw_fail(err, GW_E_IO, 0, "publish failed: %s", why);
    }
    pthread_mutex_lock(&c->mu);
    bool ok = false;
    int id = 0;
    if (!c->connected) why = "not connected";
    else if (c->out.len - c->out_off > GW_MQTT_OUT_MAX) why = "send buffer full (the broker does not keep up)";
    else if (qos > c->max_qos) why = "QoS not supported by the broker";
    else if (retain && !c->retain_ok) why = "retain not supported by the broker";
    else if (qos && (id = gw_mqtt_take_id(c)) < 0) why = "too many messages in flight";
    if (!why) { /* built in place at the end of out; moved to the queue when the window is full */
        size_t start = c->out.len;
        size_t n = gw_mqtt_build_publish(&c->out, c->v5, topic, payload, (size_t)len, qos, retain, false, (uint16_t)id, props);
        if (n > c->max_packet || n > GW_MQTT_MAX_PACKET) {
            c->out.len = start;
            why = "message too large for the broker";
            if (qos) gw_mqtt_free_id(c, (uint16_t)id);
        } else if (!qos || c->nfl < c->window) {
            if (qos) add_flight(c, (uint16_t)id, qos);
            ok = true;
        } else {
            enqueue(c, (uint16_t)id, qos, (const uint8_t *)c->out.buf + start, n);
            c->out.len = start;
            ok = true;
        }
    }
    if (ok) gw_mqtt_wake(c);
    pthread_mutex_unlock(&c->mu);
    gw_mqtt_props_free(props);
    if (mid) *mid = id;
    return ok || gw_fail(err, GW_E_IO, 0, "publish failed: %s", why);
}

bool gw_mqtt_publish(gw_mqtt *c, const char *topic, const void *payload, int len, int qos, bool retain,
                     gw_mqtt_props *props, gw_err *err) {
    return publish(c, topic, payload, len, qos, retain, c->v5 ? props : (gw_mqtt_props_free(props), NULL), NULL, err);
}

bool gw_mqtt_publish_wait(gw_mqtt *c, const char *topic, const void *payload, int len, int qos, bool retain,
                          int timeout_ms, gw_err *err) {
    int mid = 0;
    if (!publish(c, topic, payload, len, qos, retain, NULL, &mid, err)) return false;
    if (qos == 0 || (c->th_running && pthread_equal(pthread_self(), c->th))) return true;
    struct timespec dl;
    clock_gettime(CLOCK_MONOTONIC, &dl);
    long long ns = (long long)dl.tv_nsec + (long long)timeout_ms * 1000000LL;
    dl.tv_sec += (time_t)(ns / 1000000000LL);
    dl.tv_nsec = (long)(ns % 1000000000LL);
    int result = 0; /* 1 acked, -1 refused */
    pthread_mutex_lock(&c->mu);
    for (;;) {
        for (unsigned i = 0; i < 64 && i < c->nacked && !result; i++) {
            int a = c->acked[(c->nacked - 1 - i) % 64];
            if (a == mid) result = 1;
            else if (a == -mid) result = -1;
        }
        if (result || !c->connected) break;
        if (pthread_cond_timedwait(&c->cv, &c->mu, &dl) != 0) break;
    }
    bool connected = c->connected;
    pthread_mutex_unlock(&c->mu);
    if (result == 1) return true;
    if (result == -1) return gw_fail(err, GW_E_IO, 0, "the broker refused the message on %s", topic);
    if (!connected) return gw_fail(err, GW_E_IO, 0, "connection lost publishing on %s", topic);
    return gw_fail(err, GW_E_IO, 0, "no acknowledgement within %d ms for %s", timeout_ms, topic);
}

/* ---------------------------------------------------------------- subscribe */

static bool sub(gw_mqtt *c, const char *filter, int qos, bool unsub, gw_err *err) {
    const char *why = gw_mqtt_check_topic(filter, true);
    if (!why && (qos < 0 || qos > 2)) why = "invalid QoS";
    if (why) return gw_fail(err, GW_E_IO, 0, "subscribe failed: %s", why);
    pthread_mutex_lock(&c->mu);
    int id = c->connected ? gw_mqtt_take_id(c) : -1;
    if (id > 0) { /* the identifier is freed by the SUBACK/UNSUBACK */
        if (unsub) gw_mqtt_build_unsubscribe(&c->out, c->v5, (uint16_t)id, filter);
        else gw_mqtt_build_subscribe(&c->out, c->v5, (uint16_t)id, filter, qos);
        gw_mqtt_wake(c);
    }
    bool connected = c->connected;
    pthread_mutex_unlock(&c->mu);
    if (id > 0) return true;
    return gw_fail(err, GW_E_IO, 0, "subscribe failed: %s", connected ? "too many messages in flight" : "not connected");
}

bool gw_mqtt_subscribe(gw_mqtt *c, const char *filter, int qos, gw_err *err) { return sub(c, filter, qos, false, err); }

void gw_mqtt_unsubscribe(gw_mqtt *c, const char *filter) { sub(c, filter, 0, true, NULL); }
