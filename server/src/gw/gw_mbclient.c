/* Modbus client (gw_mbclient.h): the connection, Modbus TCP with pipelined transactions and
 * Modbus RTU with frame timing. The serial port setup is in gw_mbclient_serial.c, the PDU codec
 * in gw_mbclient_pdu.c. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "gw_mbclient_int.h"

#define PENDING 0x2FF /* a request's result until it has one */
#define RX_CAP 4096 /* > MBCL_MAX_IN_FLIGHT replies of at most 260 bytes */
#define AUTO_STEP 8     /* auto: good batches before going up a level */
#define AUTO_RETRY 1024 /* auto: good batches at the ceiling before trying above it again */

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static void sleep_us(int64_t us) {
    if (us <= 0) return;
    struct timespec ts = {(time_t)(us / 1000000), (long)(us % 1000000) * 1000};
    while (nanosleep(&ts, &ts) && errno == EINTR) {
    }
}

static mbcli *new_client(int fd, const mbcl_opts *o) {
    mbcli *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->fd = fd;
    c->rtu = o->rtu;
    c->timeout_us = (int64_t)(o->timeout_ms > 0 ? o->timeout_ms : 1000) * 1000;
    c->byte_timeout_us = (int64_t)(o->byte_timeout_ms > 0 ? o->byte_timeout_ms : 500) * 1000;
    c->delay_us = (int64_t)(o->request_delay_ms > 0 ? o->request_delay_ms : 0) * 1000;
    c->broadcast_us = (int64_t)(o->broadcast_delay_ms > 0 ? o->broadcast_delay_ms : 100) * 1000;
    int inflight = o->max_in_flight < 1 ? 1 : o->max_in_flight > MBCL_MAX_IN_FLIGHT ? MBCL_MAX_IN_FLIGHT : o->max_in_flight;
    c->max_in_flight = c->delay_us ? 1 : inflight;
    c->auto_in_flight = o->auto_in_flight && !o->rtu && c->max_in_flight > 1;
    c->ceiling = o->auto_ceiling > 0 && o->auto_ceiling < c->max_in_flight ? o->auto_ceiling : c->max_in_flight;
    c->in_flight = c->auto_in_flight ? 1 : c->max_in_flight;
    c->rts = o->rtu ? o->rts : 0;
    c->rts_delay_us = o->rts_delay_us > 0 ? o->rts_delay_us : 0;
    c->trace = o->trace;
    c->trace_ctx = o->trace_ctx;
    c->silence_us = mbcl_silence_us(o);
    c->quickack = !c->rtu && c->max_in_flight > 1;
    c->rx = malloc(RX_CAP);
    if (!c->rx) {
        free(c);
        return NULL;
    }
    return c;
}

mbcli *mbcl_on_fd(int fd, const mbcl_opts *o) {
    mbcli *c = new_client(fd, o);
    if (!c) close(fd);
    return c;
}

void mbcl_close(mbcli *c) {
    if (!c) return;
    if (c->fd >= 0) close(c->fd);
    free(c->rx);
    free(c);
}

static int tcp_connect(const mbcl_opts *o, char *why, size_t n) {
    char port[16];
    snprintf(port, sizeof port, "%d", o->port > 0 ? o->port : 502);
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *res = NULL;
    int g = getaddrinfo(o->host ? o->host : "", port, &hints, &res);
    if (g) {
        snprintf(why, n, "cannot resolve %s: %s", o->host ? o->host : "", gai_strerror(g));
        return -1;
    }
    int fd = -1, err = ECONNREFUSED;
    int ms = o->timeout_ms > 0 ? o->timeout_ms : 1000;
    for (struct addrinfo *a = res; a && fd < 0; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) {
            err = errno;
            continue;
        }
        if (connect(fd, a->ai_addr, a->ai_addrlen) != 0) {
            err = errno;
            if (err == EINPROGRESS) {
                struct pollfd p = {fd, POLLOUT, 0};
                int r = poll(&p, 1, ms);
                socklen_t l = sizeof err;
                if (r <= 0) err = r == 0 ? ETIMEDOUT : errno;
                else if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &l) != 0) err = errno;
            }
            if (err) {
                close(fd);
                fd = -1;
            }
        }
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(why, n, "%s", strerror(err));
        return -1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    return fd;
}

mbcli *mbcl_connect(const mbcl_opts *o, char *why, size_t n) {
    int fd = o->rtu ? mbcl_serial_open(o, why, n) : tcp_connect(o, why, n);
    if (fd < 0) return NULL;
    mbcli *c = new_client(fd, o);
    if (!c) {
        close(fd);
        snprintf(why, n, "out of memory");
    } else if (c->rts) {
        int bit = TIOCM_RTS;
        ioctl(fd, c->rts > 0 ? TIOCMBIC : TIOCMBIS, &bit); /* not sending: driver off */
    }
    return c;
}

/* ---- I/O */

static int send_all(mbcli *c, const uint8_t *p, size_t n) {
    int64_t deadline = now_us() + c->timeout_us;
    while (n) {
        ssize_t w = c->rtu ? write(c->fd, p, n) : send(c->fd, p, n, MSG_NOSIGNAL);
        if (w > 0) {
            p += w;
            n -= (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return -errno;
        int64_t left = deadline - now_us();
        if (left <= 0) return -ETIMEDOUT;
        struct pollfd pf = {c->fd, POLLOUT, 0};
        if (poll(&pf, 1, (int)((left + 999) / 1000)) < 0 && errno != EINTR) return -errno;
    }
    return 0;
}

/* Make at least want bytes of the current frame (from rx_off) available. The first byte must
 * come by first_deadline, every further one within the byte timeout.
 * 0; MBCL_E_TIMEOUT when nothing of the frame came; MBCL_E_BADDATA when it stopped part way;
 * -errno when the connection failed or closed. */
static int fill(mbcli *c, size_t want, int64_t first_deadline) {
    if (want > RX_CAP) return MBCL_E_BADDATA;
    if (c->rx_off && c->rx_off + want > RX_CAP) { /* make room: move the frame to the front */
        memmove(c->rx, c->rx + c->rx_off, c->rx_n - c->rx_off);
        c->rx_n -= c->rx_off;
        c->rx_off = 0;
    }
    while (c->rx_n - c->rx_off < want) {
        bool started = c->rx_n > c->rx_off;
        int64_t deadline = started ? now_us() + c->byte_timeout_us : first_deadline;
        for (;;) {
            int64_t left = deadline - now_us();
            if (left <= 0) return started ? MBCL_E_BADDATA : MBCL_E_TIMEOUT;
            struct pollfd pf = {c->fd, POLLIN, 0};
            int r = poll(&pf, 1, (int)((left + 999) / 1000));
            if (r < 0 && errno == EINTR) continue;
            if (r < 0) return -errno;
            if (r > 0) break;
        }
        ssize_t got = c->rtu ? read(c->fd, c->rx + c->rx_n, RX_CAP - c->rx_n) : recv(c->fd, c->rx + c->rx_n, RX_CAP - c->rx_n, 0);
        if (got == 0) return -ECONNRESET;
        if (got < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -errno;
        }
        c->rx_n += (size_t)got;
        if (c->quickack) { /* ack at once: a device with Nagle on holds its next reply for our ack */
            int one = 1;
            setsockopt(c->fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof one);
        }
    }
    return 0;
}

static void consume(mbcli *c, size_t n) {
    c->rx_off += n;
    if (c->rx_off >= c->rx_n) c->rx_off = c->rx_n = 0;
}

/* ---- Modbus TCP */

typedef struct {
    size_t req;
    uint16_t tid;
    int64_t deadline;
} slot;

static int tcp_send(mbcli *c, mbcl_req *r, slot *s) {
    uint8_t adu[7 + MBCL_MAX_PDU];
    size_t n = mbcl_pdu_build(r, adu + 7);
    if (!n) return MBCL_E_REQUEST;
    uint16_t tid = ++c->tid;
    adu[0] = (uint8_t)(tid >> 8);
    adu[1] = (uint8_t)tid;
    adu[2] = adu[3] = 0;
    adu[4] = (uint8_t)((n + 1) >> 8);
    adu[5] = (uint8_t)(n + 1);
    adu[6] = r->unit;
    if (c->trace) c->trace(c->trace_ctx, true, adu, 7 + n);
    int rc = send_all(c, adu, 7 + n);
    s->tid = tid;
    s->deadline = now_us() + c->timeout_us;
    return rc;
}

static int run_tcp(mbcli *c, mbcl_req *r, size_t n) {
    slot fly[MBCL_MAX_IN_FLIGHT];
    size_t nfly = 0, next = 0;
    while (next < n || nfly) {
        while (nfly < (size_t)c->in_flight && next < n) {
            if (c->delay_us) sleep_us(c->delay_us);
            fly[nfly].req = next;
            int rc = tcp_send(c, &r[next], &fly[nfly]);
            if (rc < 0) return rc;
            if (rc) r[next].result = rc;
            else nfly++;
            next++;
        }
        if (!nfly) break;
        int64_t first = fly[0].deadline; /* sent first: the earliest */
        uint8_t unit;
        uint16_t tid;
        int rc = fill(c, 7, first);
        int len = rc ? -1 : mbcl_mbap_parse(c->rx + c->rx_off, &tid, &unit);
        if (!rc && len < 0) return -EPROTO; /* the stream is out of step: start over */
        if (!rc) rc = fill(c, 7 + (size_t)len, first);
        if (rc == MBCL_E_TIMEOUT) { /* every request past its deadline has timed out */
            int64_t t = now_us();
            size_t k = 0;
            for (size_t i = 0; i < nfly; i++) {
                if (fly[i].deadline <= t) r[fly[i].req].result = MBCL_E_TIMEOUT;
                else fly[k++] = fly[i];
            }
            nfly = k;
            continue;
        }
        if (rc) return rc == MBCL_E_BADDATA ? -EPROTO : rc; /* cut off part way: out of step */
        const uint8_t *pdu = c->rx + c->rx_off + 7;
        if (c->trace) c->trace(c->trace_ctx, false, c->rx + c->rx_off, 7 + (size_t)len);
        size_t i = 0;
        while (i < nfly && fly[i].tid != tid) i++;
        if (i < nfly) { /* else a late reply to a request that timed out: dropped */
            mbcl_req *q = &r[fly[i].req];
            q->result = mbcl_pdu_parse(q, pdu, (size_t)len);
            memmove(&fly[i], &fly[i + 1], (nfly - i - 1) * sizeof *fly);
            nfly--;
        }
        consume(c, 7 + (size_t)len);
    }
    return 0;
}

/* ---- Modbus RTU */

/* Drop whatever is still arriving: wait until the line has been quiet for a while. */
static void rtu_drain(mbcli *c) {
    int64_t quiet = c->silence_us > 20000 ? c->silence_us : 20000, end = now_us() + 500000;
    uint8_t junk[256];
    for (;;) {
        int64_t left = end - now_us();
        if (left <= 0) break;
        struct pollfd pf = {c->fd, POLLIN, 0};
        int ms = (int)((quiet < left ? quiet : left) + 999) / 1000;
        if (poll(&pf, 1, ms) <= 0) break;
        if (read(c->fd, junk, sizeof junk) <= 0) break;
    }
    tcflush(c->fd, TCIFLUSH); /* fails harmlessly on what is not a tty */
    c->rx_off = c->rx_n = 0;
}

/* RS-485 by hand: RTS switches the driver on for the frame and off once it has left the UART. */
static int rtu_send(mbcli *c, const uint8_t *p, size_t n) {
    if (!c->rts) return send_all(c, p, n);
    int bit = TIOCM_RTS;
    ioctl(c->fd, c->rts > 0 ? TIOCMBIS : TIOCMBIC, &bit);
    sleep_us(c->rts_delay_us);
    int rc = send_all(c, p, n);
    tcdrain(c->fd);
    sleep_us(c->rts_delay_us);
    ioctl(c->fd, c->rts > 0 ? TIOCMBIC : TIOCMBIS, &bit);
    return rc;
}

/* Functions with a reply that nobody can send for all units at once */
static bool asks(uint8_t fc) {
    return fc <= MBCL_FC_READ_IR || fc == MBCL_FC_REPORT_ID || fc == MBCL_FC_READ_WRITE || fc == MBCL_FC_MEI;
}

static int rtu_one(mbcli *c, mbcl_req *r) {
    uint8_t adu[1 + MBCL_MAX_PDU + 2];
    size_t n = mbcl_pdu_build(r, adu + 1);
    bool broadcast = r->unit == 0;
    if (!n || (broadcast && asks(r->fc)) || !mbcl_rtu_len_known(r->fc)) return r->result = MBCL_E_REQUEST, 0;
    adu[0] = r->unit;
    uint16_t crc = mbcl_crc16(adu, 1 + n);
    adu[1 + n] = (uint8_t)crc;
    adu[2 + n] = (uint8_t)(crc >> 8);
    if (c->delay_us) sleep_us(c->delay_us);
    sleep_us(c->last_io + c->silence_us - now_us()); /* the silence that ends the previous frame */
    tcflush(c->fd, TCIFLUSH);
    c->rx_off = c->rx_n = 0;
    if (c->trace) c->trace(c->trace_ctx, true, adu, 3 + n);
    int rc = rtu_send(c, adu, 3 + n);
    if (rc) return rc;
    c->last_io = now_us();
    if (broadcast) { /* nobody answers: give the devices their turnaround */
        sleep_us(c->broadcast_us);
        c->last_io = now_us();
        return r->result = 0, 0;
    }
    int64_t first = now_us() + c->timeout_us;
    int len = 0;
    rc = fill(c, 2, first);
    while (!rc && !(len = mbcl_rtu_frame_len(r->fc, c->rx, c->rx_n))) rc = fill(c, c->rx_n + 1, first);
    if (!rc && len < 0) rc = MBCL_E_BADDATA;
    if (!rc) rc = fill(c, (size_t)len, first);
    if (!rc && c->trace) c->trace(c->trace_ctx, false, c->rx, (size_t)len);
    if (!rc && c->rx[0] != r->unit) rc = MBCL_E_BADDATA;
    if (!rc && mbcl_crc16(c->rx, (size_t)len - 2) != (uint16_t)(c->rx[len - 2] | c->rx[len - 1] << 8)) rc = MBCL_E_CRC;
    if (!rc) rc = mbcl_pdu_parse(r, c->rx + 1, (size_t)len - 3);
    if (rc < 0) return rc;
    if (rc == MBCL_E_BADDATA || rc == MBCL_E_CRC || (rc == MBCL_E_TIMEOUT && c->rx_n)) rtu_drain(c);
    c->last_io = now_us();
    c->rx_off = c->rx_n = 0;
    return r->result = rc, 0;
}

/* Auto in flight. A device that copes with requests in flight answers each in turn; one that
 * does not times out, cuts replies off or answers out of step. So: start at one, double the
 * level after AUTO_STEP good batches that wanted more, and on trouble above one go back to one
 * with the ceiling at half the level that failed. Trouble at one is the device's or the
 * network's, not the level's. */
static void auto_adapt(mbcli *c, const mbcl_req *r, size_t n, int rc) {
    bool trouble = rc == -EPROTO;
    for (size_t i = 0; i < n && !trouble; i++)
        trouble = r[i].result == MBCL_E_TIMEOUT || r[i].result == MBCL_E_BADDATA;
    if (trouble) {
        if (c->in_flight > 1) c->ceiling = c->in_flight / 2;
        c->in_flight = 1;
        c->clean = 0;
        return;
    }
    if (rc < 0 || n <= (size_t)c->in_flight) return; /* the batch did not need more */
    if (++c->clean < (c->in_flight < c->ceiling ? AUTO_STEP : AUTO_RETRY)) return;
    c->clean = 0;
    if (c->in_flight >= c->ceiling) { /* long fine at the ceiling: it may have been bad luck */
        if (c->ceiling >= c->max_in_flight) return;
        c->ceiling = c->ceiling * 2 < c->max_in_flight ? c->ceiling * 2 : c->max_in_flight;
    }
    c->in_flight = c->in_flight * 2 < c->ceiling ? c->in_flight * 2 : c->ceiling;
}

void mbcl_in_flight(const mbcli *c, int *level, int *ceiling) {
    if (level) *level = c->in_flight;
    if (ceiling) *ceiling = c->ceiling;
}

int mbcl_run(mbcli *c, mbcl_req *r, size_t n) {
    for (size_t i = 0; i < n; i++) r[i].result = PENDING;
    int rc = 0;
    if (c->rtu) {
        for (size_t i = 0; i < n && !rc; i++) rc = rtu_one(c, &r[i]);
    } else {
        rc = run_tcp(c, r, n);
    }
    for (size_t i = 0; i < n; i++) /* not answered: they share the connection's fate */
        if (r[i].result == PENDING) r[i].result = rc < 0 ? rc : MBCL_E_TIMEOUT;
    if (c->auto_in_flight) auto_adapt(c, r, n, rc);
    return rc;
}

int mbcl_read_device_id(mbcli *c, uint8_t unit, int category, mbcl_device_id *out) {
    if (category < 1 || category > 3) return MBCL_E_REQUEST;
    out->n = 0;
    out->conformity = 0;
    uint8_t next = 0, reply[MBCL_MAX_PDU];
    for (int round = 0; round < 256; round++) {
        uint8_t ask[3] = {0x0E, (uint8_t)category, next};
        mbcl_req q = {.unit = unit, .fc = MBCL_FC_MEI, .data = ask, .data_len = 3, .out = reply, .out_cap = sizeof reply};
        int rc = mbcl_run(c, &q, 1);
        if (rc) return rc;
        if (q.result) return q.result;
        bool more;
        uint8_t at = next;
        rc = mbcl_parse_device_id(reply, q.out_len, out, &more, &next);
        if (rc || !more) return rc;
        if (next <= at) return MBCL_E_BADDATA; /* "more" that does not move on */
    }
    return MBCL_E_BADDATA;
}
