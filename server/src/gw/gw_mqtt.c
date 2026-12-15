/* MQTT client: connect, the network thread and what the broker sends; see gw_mqtt.h and
 * gw_mqtt_sess.h. Publishing and subscribing are in gw_mqtt_out.c.
 *
 * One network thread per client owns the connection: it writes what the other threads queue in
 * `out`, reads and parses packets (never trusting a length: a packet larger than
 * GW_MQTT_MAX_PACKET or with a malformed remaining length drops the connection), acknowledges
 * inbound QoS 1/2 messages, and keeps the connection alive. The client does not reconnect: the
 * runtime closes it on on_lost and opens a new one, resubscribing. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "gw_mqtt_sess.h"

#define CHUNK (16u << 10)
#define WRITE_MAX (1u << 20)
#define STREAM_PAUSE_US 20
#define STREAM_BYTES 512

static long long now_ms(void) { return (long long)gw_mono_ms(); }

/* ---------------------------------------------------------------- framing */

/* A complete packet at rb[rpos]: 1 (header, body offset in rb, length, size), 0 when more bytes
 * are needed, -1 when the remaining length is malformed or too large. */
static int frame(const gw_mqtt *c, uint8_t *header, size_t *body, size_t *len, size_t *size) {
    size_t avail = c->rlen - c->rpos;
    if (avail < 2) return 0;
    const uint8_t *b = c->rb + c->rpos;
    uint32_t v = 0;
    size_t off = 1;
    if (!gw_mqtt_varint_read(b, avail, &off, &v)) return avail >= 5 ? -1 : 0;
    if (v > GW_MQTT_MAX_PACKET) return -1;
    if (avail - off < v) return 0;
    *header = b[0];
    *body = c->rpos + off;
    *len = v;
    *size = off + v;
    return 1;
}

/* Reads what the socket has into rb. 1 read, 0 nothing, -1 failed (*why). */
static int fill(gw_mqtt *c, const char **why) {
    if (c->rpos) { /* move the start of an incomplete packet to the front */
        memmove(c->rb, c->rb + c->rpos, c->rlen - c->rpos);
        c->rlen -= c->rpos;
        c->rpos = 0;
    }
    if (c->rcap - c->rlen < CHUNK) {
        size_t cap = c->rcap ? c->rcap : CHUNK * 4;
        while (cap - c->rlen < CHUNK) cap *= 2;
        uint8_t *rb = realloc(c->rb, cap);
        if (!rb) abort();
        c->rb = rb;
        c->rcap = cap;
    }
    ssize_t r = gw_mqtt_io_read(c->io, c->rb + c->rlen, c->rcap - c->rlen, why);
    if (r < 0) return -1;
    c->rlen += (size_t)r;
    if (r > 0) c->last_rx = now_ms();
    return r > 0;
}

static void consume(gw_mqtt *c, size_t n) {
    c->rpos += n;
    if (c->rpos < c->rlen) return;
    c->rpos = c->rlen = 0;
    if (c->rcap > 16 * CHUNK) { /* give a large packet's buffer back */
        uint8_t *rb = realloc(c->rb, CHUNK * 4);
        if (rb) c->rb = rb, c->rcap = CHUNK * 4;
    }
}

/* Writes queued bytes. Called with mu held. 0 ok (possibly with bytes left), -1 failed. */
static int flush(gw_mqtt *c, const char **why) {
    while (c->out_off < c->out.len) {
        size_t n = c->out.len - c->out_off;
        ssize_t r = gw_mqtt_io_write(c->io, c->out.buf + c->out_off, n > WRITE_MAX ? WRITE_MAX : n, why);
        if (r < 0) return -1;
        if (r == 0) break;
        c->out_off += (size_t)r;
        c->last_tx = now_ms();
    }
    if (c->out_off == c->out.len) c->out.len = c->out_off = 0;
    else if (c->out_off > (1u << 20)) {
        memmove(c->out.buf, c->out.buf + c->out_off, c->out.len - c->out_off);
        c->out.len -= c->out_off;
        c->out_off = 0;
    }
    return 0;
}

/* Waits until fd is ready for the direction the transport needs, at most until deadline. */
static bool wait_io(gw_mqtt *c, bool write, long long deadline) {
    if (!write && gw_mqtt_io_pending(c->io)) return true;
    long long left = deadline - now_ms();
    if (left <= 0) return false;
    struct pollfd p = {gw_mqtt_io_fd(c->io), (short)(write || gw_mqtt_io_wants_write(c->io) ? POLLOUT : POLLIN), 0};
    int r = poll(&p, 1, left > 1000 ? 1000 : (int)left);
    return r >= 0 || errno == EINTR;
}

/* ---------------------------------------------------------------- inbound */

static void lost(gw_mqtt *c, const char *why) {
    pthread_mutex_lock(&c->mu);
    bool report = c->connected && !c->closing;
    c->connected = false;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    if (report && c->on_lost) {
        char buf[200];
        snprintf(buf, sizeof buf, "broker connection lost: %s", why);
        c->on_lost(c->ctx, buf);
    }
}

static bool rx2_has(gw_mqtt *c, uint16_t id, bool remove) {
    for (size_t i = 0; i < c->nrx2; i++)
        if (c->rx2[i] == id) {
            if (remove) c->rx2[i] = c->rx2[--c->nrx2];
            return true;
        }
    return false;
}

static void deliver(gw_mqtt *c, const gw_mqtt_pkt *p) {
    if (__atomic_load_n(&c->closing, __ATOMIC_ACQUIRE) || !c->on_message) return;
    c->on_message(c->ctx, p->topic, p->payload, (int)p->len, p->retain, c->v5 ? &p->props : NULL);
}

/* Handles one packet; false with *why when the connection must end. */
static bool handle(gw_mqtt *c, const gw_mqtt_pkt *p, const char **why) {
    switch (p->type) {
    case GW_MQTT_PUBLISH:
        if (p->qos == 2) {
            if (!rx2_has(c, p->id, false)) { /* delivered once; a repeat waits for our PUBREC */
                if (c->nrx2 == c->caprx2) {
                    c->caprx2 = c->caprx2 ? c->caprx2 * 2 : 16;
                    c->rx2 = realloc(c->rx2, c->caprx2 * sizeof *c->rx2);
                    if (!c->rx2) abort();
                }
                c->rx2[c->nrx2++] = p->id;
                deliver(c, p);
            }
        } else deliver(c, p);
        if (p->qos) {
            pthread_mutex_lock(&c->mu);
            gw_mqtt_build_ack(&c->out, p->qos == 1 ? GW_MQTT_PUBACK : GW_MQTT_PUBREC, p->id);
            pthread_mutex_unlock(&c->mu);
        }
        return true;
    case GW_MQTT_PUBREL:
        rx2_has(c, p->id, true);
        pthread_mutex_lock(&c->mu);
        gw_mqtt_build_ack(&c->out, GW_MQTT_PUBCOMP, p->id);
        pthread_mutex_unlock(&c->mu);
        return true;
    case GW_MQTT_PUBACK:
    case GW_MQTT_PUBREC:
    case GW_MQTT_PUBCOMP:
        pthread_mutex_lock(&c->mu);
        gw_mqtt_on_ack(c, p);
        pthread_mutex_unlock(&c->mu);
        return true;
    case GW_MQTT_SUBACK:
    case GW_MQTT_UNSUBACK:
        pthread_mutex_lock(&c->mu);
        gw_mqtt_free_id(c, p->id);
        pthread_mutex_unlock(&c->mu);
        return true;
    case GW_MQTT_PINGRESP:
        c->ping_sent = 0;
        return true;
    case GW_MQTT_DISCONNECT:
        *why = c->v5 ? gw_mqtt_reason_string(p->reason) : "disconnected by the broker";
        return false;
    default: /* CONNACK a second time */
        *why = "protocol error: unexpected packet";
        return false;
    }
}

/* Parses and handles every complete packet in rb. */
static bool drain(gw_mqtt *c, const char **why) {
    for (;;) {
        uint8_t header;
        size_t body, len, size;
        int f = frame(c, &header, &body, &len, &size);
        if (f < 0) {
            *why = "protocol error: malformed or oversized packet";
            return false;
        }
        if (f == 0) return true;
        gw_mqtt_pkt p;
        if (!gw_mqtt_pkt_parse(header, c->rb + body, len, c->v5, &p, why)) return false;
        bool ok = handle(c, &p, why); /* reasons are static text */
        gw_mqtt_pkt_clear(&p);
        consume(c, size);
        if (!ok) return false;
    }
}

/* ---------------------------------------------------------------- network thread */

static void *net_thread(void *arg) {
    gw_mqtt *c = arg;
    const char *why = NULL;
    long long close_deadline = 0;
    for (;;) {
        long long now = now_ms();
        pthread_mutex_lock(&c->mu);
        bool closing = c->closing;
        c->wake_sent = false; /* what is queued from here on wakes the thread again */
        if (closing && !close_deadline) close_deadline = now + 1000;
        int fr = flush(c, &why);
        bool pending = c->out_off < c->out.len;
        if (fr == 0 && c->keepalive_ms && !closing) {
            if (c->ping_sent && now - c->ping_sent >= c->keepalive_ms) why = "keepalive timeout", fr = -1;
            else if (!c->ping_sent && (now - c->last_tx >= c->keepalive_ms || now - c->last_rx >= c->keepalive_ms)) {
                gw_mqtt_build_empty(&c->out, GW_MQTT_PINGREQ);
                c->ping_sent = now;
                pending = true;
            }
        }
        pthread_mutex_unlock(&c->mu);
        if (fr < 0) break;
        if (closing && (!pending || now >= close_deadline)) break;
        int tmo = 1000;
        if (c->keepalive_ms) {
            long long next = c->ping_sent ? c->ping_sent + c->keepalive_ms
                                          : (c->last_tx < c->last_rx ? c->last_tx : c->last_rx) + c->keepalive_ms;
            if (next - now < tmo) tmo = next - now < 1 ? 1 : (int)(next - now);
        }
        if (gw_mqtt_io_pending(c->io)) tmo = 0;
        struct pollfd pf[2] = {{gw_mqtt_io_fd(c->io), POLLIN, 0}, {c->wake[0], POLLIN, 0}};
        if (pending || gw_mqtt_io_wants_write(c->io)) pf[0].events |= POLLOUT;
        if (poll(pf, 2, tmo) < 0 && errno != EINTR) {
            why = strerror(errno);
            break;
        }
        if (pf[1].revents) {
            char b[64];
            while (read(c->wake[0], b, sizeof b) > 0) {
            }
        }
        if (pf[0].revents & (POLLIN | POLLHUP | POLLERR) || gw_mqtt_io_pending(c->io) ||
            (pf[0].revents & POLLOUT && gw_mqtt_io_wants_write(c->io))) {
            size_t before = c->rlen - c->rpos;
            int r = fill(c, &why);
            size_t got = c->rlen - c->rpos - before;
            if (r < 0 || (r > 0 && !drain(c, &why))) break;
            /* One read per wake-up, and while messages stream in (a large read, nothing to send) a
             * short pause: the broker's writes pile up into large segments instead of one small
             * segment per few messages, which doubles what a broker on the same host delivers. The
             * messages read are delivered already; acknowledgements and replies are not delayed. */
            if (got >= STREAM_BYTES) {
                pthread_mutex_lock(&c->mu);
                bool idle = c->out_off == c->out.len;
                pthread_mutex_unlock(&c->mu);
                if (idle) usleep(STREAM_PAUSE_US);
            }
        }
    }
    if (why) lost(c, why);
    return NULL;
}

/* ---------------------------------------------------------------- connect */

static bool permanent_reason(bool v5, int rc) {
    if (v5) return rc == 0x84 || rc == 0x85 || rc == 0x86 || rc == 0x87 || rc == 0x8A || rc == 0x8C;
    return rc == 1 || rc == 2 || rc == 4 || rc == 5;
}

static bool parse_url(const char *url, char *host, size_t hostn, int *port, bool *secure) {
    *secure = gw_starts_with(url, "mqtts://");
    if (!*secure && !gw_starts_with(url, "mqtt://")) return false;
    const char *p = url + (*secure ? 8 : 7);
    size_t n;
    bool v6 = *p == '[';
    if (v6) { /* [IPv6] */
        p++;
        n = strcspn(p, "]");
        if (p[n] != ']') return false;
    } else n = strcspn(p, ":/");
    if (!n || n >= hostn) return false;
    memcpy(host, p, n);
    host[n] = 0;
    const char *q = p + n + v6;
    *port = *secure ? 8883 : 1883;
    if (*q == ':') *port = atoi(q + 1);
    return *port > 0 && *port < 65536;
}

/* Sends the CONNECT and reads the CONNACK on the caller's thread. */
static bool handshake(gw_mqtt *c, const gw_mqtt_connect_opts *o, long long deadline, int *code, gw_err *err) {
    gw_mqtt_build_connect(&c->out, o);
    const char *why = NULL;
    while (c->out_off < c->out.len) {
        if (flush(c, &why) < 0) return gw_fail(err, GW_E_IO, 0, "%s", why);
        if (c->out_off < c->out.len && !wait_io(c, true, deadline)) return gw_fail(err, GW_E_IO, 0, "no CONNACK in time");
    }
    for (;;) {
        uint8_t header;
        size_t body, len, size;
        int f = frame(c, &header, &body, &len, &size);
        if (f < 0) return gw_fail(err, GW_E_IO, 0, "protocol error: malformed CONNACK");
        if (f > 0) {
            gw_mqtt_pkt p;
            if (!gw_mqtt_pkt_parse(header, c->rb + body, len, c->v5, &p, &why))
                return gw_fail(err, GW_E_IO, 0, "protocol error: %s", why);
            bool ok = p.type == GW_MQTT_CONNACK;
            if (ok && (*code = p.reason) == 0 && c->v5) {
                const gw_mqtt_prop *x;
                if ((x = gw_mqtt_props_get(&p.props, GW_MQTT_PROP_RECEIVE_MAXIMUM)) && x->num) c->window = x->num;
                if ((x = gw_mqtt_props_get(&p.props, GW_MQTT_PROP_MAXIMUM_PACKET_SIZE)) && x->num) c->max_packet = x->num;
                if ((x = gw_mqtt_props_get(&p.props, GW_MQTT_PROP_MAXIMUM_QOS))) c->max_qos = (int)x->num;
                if ((x = gw_mqtt_props_get(&p.props, GW_MQTT_PROP_RETAIN_AVAILABLE))) c->retain_ok = x->num != 0;
                if ((x = gw_mqtt_props_get(&p.props, GW_MQTT_PROP_SERVER_KEEP_ALIVE)))
                    c->keepalive_ms = (long long)x->num * 1000;
            }
            gw_mqtt_pkt_clear(&p);
            consume(c, size);
            return ok || gw_fail(err, GW_E_IO, 0, "protocol error: expected CONNACK");
        }
        if (!wait_io(c, false, deadline)) return gw_fail(err, GW_E_IO, 0, "no CONNACK in time");
        int r = fill(c, &why);
        if (r < 0) return gw_fail(err, GW_E_IO, 0, "%s", why);
    }
}

gw_mqtt *gw_mqtt_open(const cJSON *config, const char *client_id, bool v5, bool clean, const gw_mqtt_will *will,
                      gw_mqtt_on_message on_message, gw_mqtt_on_lost on_lost, void *ctx, gw_err *err) {
    char host[256];
    int port;
    bool secure;
    if (!parse_url(gw_json_str(config, "broker_url", ""), host, sizeof host, &port, &secure)) {
        gw_fail(err, GW_E_PERMANENT, 0, "invalid broker_url");
        return NULL;
    }
    if (will && will->topic) {
        const char *why = gw_mqtt_check_topic(will->topic, false);
        if (!why && (will->qos < 0 || will->qos > 2 || will->len < 0)) why = "invalid QoS or length";
        if (why) {
            gw_fail(err, GW_E_PERMANENT, 0, "invalid last will: %s", why);
            return NULL;
        }
    }
    gw_mqtt *c = calloc(1, sizeof *c);
    if (!c) abort();
    pthread_mutex_init(&c->mu, NULL);
    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&c->cv, &ca);
    pthread_condattr_destroy(&ca);
    c->wake[0] = c->wake[1] = -1;
    c->v5 = v5;
    c->on_message = on_message;
    c->on_lost = on_lost;
    c->ctx = ctx;
    c->window = v5 ? 65535 : GW_MQTT_V3_INFLIGHT;
    c->max_packet = GW_MQTT_MAX_PACKET;
    c->max_qos = 2;
    c->retain_ok = true;
    int keepalive = (int)gw_json_num(config, "keepalive_s", 30);
    if (keepalive < 0 || keepalive > 65535) keepalive = 30;
    c->keepalive_ms = keepalive * 1000LL;
    double tmo = gw_json_num(config, "connect_timeout_s", 10);
    if (!(tmo > 0) || tmo > 3600) tmo = 10;
    long long deadline = now_ms() + (long long)(tmo * 1000);

    if (pipe2(c->wake, O_CLOEXEC | O_NONBLOCK) != 0) {
        gw_fail(err, GW_E_IO, 0, "cannot create the MQTT wake pipe: %s", strerror(errno));
        gw_mqtt_close(c);
        return NULL;
    }
    gw_err e = {0};
    c->io = gw_mqtt_io_open(host, port, secure, cJSON_GetObjectItem(config, "tls"), (int)(tmo * 1000), &e);
    if (!c->io) {
        gw_fail(err, gw_str_eq(e.code, GW_E_PERMANENT) ? GW_E_PERMANENT : GW_E_IO, 0, "cannot connect to %s:%d: %s", host,
                port, e.message);
        gw_err_clear(&e);
        gw_mqtt_close(c);
        return NULL;
    }
    c->last_tx = c->last_rx = now_ms();
    gw_mqtt_connect_opts o = {v5, clean, client_id, gw_json_str(config, "username", NULL),
                              gw_json_str(config, "password", NULL), keepalive, will};
    int code = 0;
    if (!handshake(c, &o, deadline, &code, &e)) {
        gw_fail(err, GW_E_IO, 0, "cannot connect to %s:%d: %s", host, port, e.message);
        gw_err_clear(&e);
        gw_mqtt_close(c);
        return NULL;
    }
    if (code != 0) {
        const char *why = v5 ? gw_mqtt_reason_string(code) : gw_mqtt_connack_string(code);
        if (permanent_reason(v5, code)) gw_fail(err, GW_E_PERMANENT, 0, "broker refused the connection: %s", why);
        else gw_fail(err, GW_E_IO, 0, "cannot connect to %s:%d: %s", host, port, why);
        gw_mqtt_close(c);
        return NULL;
    }
    c->connected = true;
    if (pthread_create(&c->th, NULL, net_thread, c) != 0) {
        gw_fail(err, GW_E_IO, 0, "cannot start the MQTT network thread");
        gw_mqtt_close(c);
        return NULL;
    }
    c->th_running = true;
    return c;
}

void gw_mqtt_close(gw_mqtt *c) {
    if (!c) return;
    pthread_mutex_lock(&c->mu);
    __atomic_store_n(&c->closing, true, __ATOMIC_RELEASE);
    if (c->connected && c->th_running) {
        gw_mqtt_build_empty(&c->out, GW_MQTT_DISCONNECT);
        gw_mqtt_wake(c);
    }
    c->connected = false;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    if (c->th_running) pthread_join(c->th, NULL);
    if (c->io) gw_mqtt_io_close(c->io);
    for (int i = 0; i < 2; i++)
        if (c->wake[i] >= 0) close(c->wake[i]);
    gw_mqtt_clear_flights(c);
    gw_sb_free(&c->out);
    free(c->rx2);
    free(c->rb);
    pthread_mutex_destroy(&c->mu);
    pthread_cond_destroy(&c->cv);
    free(c);
}

bool gw_mqtt_v5(const gw_mqtt *c) { return c->v5; }
