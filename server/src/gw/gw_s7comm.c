/* S7comm client (gw_s7comm.h): TCP, TPKT and COTP framing, the ISO connection and the
 * negotiation of PDU size and parallel jobs. */
#define _GNU_SOURCE
#include "gw_s7comm.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "gw_s7comm_int.h"

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

uint16_t s7ci_be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
void s7ci_put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

uint16_t s7ci_next_ref(s7cli *c) {
    if (++c->ref == 0) c->ref = 1;
    return c->ref;
}

/* ------------------------------------------------------------------ socket */

static int wait_fd(int fd, short ev, int64_t deadline) {
    for (;;) {
        int64_t left = deadline - now_ms();
        if (left <= 0) return S7C_E_TIMEOUT;
        struct pollfd p = {.fd = fd, .events = ev};
        int r = poll(&p, 1, (int)left);
        if (r > 0) return 0;
        if (r == 0) return S7C_E_TIMEOUT;
        if (errno != EINTR) return S7C_E_IO;
    }
}

static int recv_all(int fd, uint8_t *buf, size_t n, int64_t deadline) {
    for (size_t got = 0; got < n;) {
        int rc = wait_fd(fd, POLLIN, deadline);
        if (rc) return rc;
        ssize_t r = recv(fd, buf + got, n - got, 0);
        if (r == 0) return S7C_E_IO;
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return S7C_E_IO;
        }
        got += (size_t)r;
    }
    return 0;
}

static int send_all(int fd, const uint8_t *buf, size_t n, int64_t deadline) {
    for (size_t sent = 0; sent < n;) {
        ssize_t r = send(fd, buf + sent, n - sent, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                int rc = wait_fd(fd, POLLOUT, deadline);
                if (rc) return rc;
                continue;
            }
            return S7C_E_IO;
        }
        sent += (size_t)r;
    }
    return 0;
}

/* One TPKT; body is the COTP TPDU. The body may be at most cap bytes. */
static int recv_tpkt(s7cli *c, uint8_t *body, size_t cap, size_t *len, int64_t deadline) {
    uint8_t h[4];
    int rc = recv_all(c->fd, h, 4, deadline);
    if (rc) return rc;
    size_t n = s7ci_be16(h + 2);
    if (h[0] != 3 || n < 7 || n - 4 > cap) return S7C_E_PROTO;
    *len = n - 4;
    return recv_all(c->fd, body, n - 4, deadline);
}

int s7c_parse_cotp_dt(const uint8_t *tpdu, size_t len, const uint8_t **s7, size_t *s7len, bool *eot) {
    if (len < 3) return S7C_E_PROTO;
    size_t li = tpdu[0];
    if (li < 2 || li + 1 > len || tpdu[1] != 0xF0) return S7C_E_PROTO;
    *eot = tpdu[2] & 0x80;
    *s7 = tpdu + li + 1;
    *s7len = len - li - 1;
    return 0;
}

/* The next S7 PDU, reassembled from COTP data units, into c->rx. */
int s7ci_recv_pdu(s7cli *c, size_t *len) {
    int64_t deadline = now_ms() + c->timeout_ms;
    size_t have = 0;
    uint8_t tpdu[1024 + 64];
    for (int frag = 0; frag < MAX_FRAGMENTS; frag++) {
        size_t n;
        int rc = recv_tpkt(c, tpdu, sizeof tpdu, &n, deadline);
        if (rc) return rc;
        const uint8_t *s7;
        size_t s7len;
        bool eot;
        if (s7c_parse_cotp_dt(tpdu, n, &s7, &s7len, &eot)) return S7C_E_PROTO;
        if (have + s7len > c->rx_cap) return S7C_E_PROTO; /* more than the PDU size we agreed on */
        memcpy(c->rx + have, s7, s7len);
        have += s7len;
        if (eot) {
            *len = have;
            return 0;
        }
    }
    return S7C_E_PROTO;
}

int s7ci_send_pdu(s7cli *c, const uint8_t *s7, size_t len) {
    uint8_t buf[7 + 2048];
    if (len > sizeof buf - 7) return S7C_E_PROTO;
    buf[0] = 3, buf[1] = 0;
    s7ci_put16(buf + 2, (unsigned)(len + 7));
    buf[4] = 2, buf[5] = 0xF0, buf[6] = 0x80;
    memcpy(buf + 7, s7, len);
    return send_all(c->fd, buf, len + 7, now_ms() + c->timeout_ms);
}

/* The reference of a reply; -1 when it is no S7 PDU. */
int s7ci_reply_ref(const uint8_t *s7, size_t len) { return len >= HDR_JOB && s7[0] == 0x32 ? s7ci_be16(s7 + 4) : -1; }

/* Send one request and wait for the reply with its reference (late replies are dropped). */
int s7ci_transact(s7cli *c, const uint8_t *req, size_t len, size_t *rlen) {
    int rc = s7ci_send_pdu(c, req, len);
    if (rc) return rc;
    uint16_t ref = s7ci_be16(req + 4);
    for (int i = 0; i < 64; i++) {
        if ((rc = s7ci_recv_pdu(c, rlen))) return rc;
        int r = s7ci_reply_ref(c->rx, *rlen);
        if (r < 0) return S7C_E_PROTO;
        if (r == ref) return 0;
    }
    return S7C_E_PROTO;
}

/* --------------------------------------------------------------- connect */

uint16_t s7c_tsap(int conn_type, int rack, int slot) {
    return (uint16_t)((conn_type & 0xFF) << 8 | ((rack & 7) * 0x20 + (slot & 0x1F)));
}

static int tcp_connect(const char *host, int port, int timeout_ms, char *why, size_t wl) {
    struct addrinfo hints = {.ai_socktype = SOCK_STREAM}, *res = NULL;
    char ps[8];
    snprintf(ps, sizeof ps, "%d", port);
    int g = getaddrinfo(host, ps, &hints, &res);
    if (g) {
        snprintf(why, wl, "cannot resolve %s: %s", host, gai_strerror(g));
        return -1;
    }
    int fd = -1, err = 0;
    int64_t deadline = now_ms() + timeout_ms;
    for (struct addrinfo *a = res; a && fd < 0; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, a->ai_protocol);
        if (fd < 0) continue;
        int r = connect(fd, a->ai_addr, a->ai_addrlen);
        if (r < 0 && errno == EINPROGRESS) {
            if (wait_fd(fd, POLLOUT, deadline)) err = ETIMEDOUT;
            else {
                socklen_t sl = sizeof err;
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &sl);
            }
        } else if (r < 0) {
            err = errno;
        }
        if (err) {
            close(fd);
            fd = -1;
        }
    }
    freeaddrinfo(res);
    if (fd < 0) {
        snprintf(why, wl, "%s", err == ETIMEDOUT ? "no answer in time" : strerror(err ? err : ECONNREFUSED));
        return -1;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    return fd;
}

int s7c_parse_setup(const uint8_t *s7, size_t len, uint16_t ref, int *pdu, int *jobs) {
    if (len < HDR_ACK || s7[0] != 0x32 || s7[1] != 3 || s7ci_be16(s7 + 4) != ref) return S7C_E_PROTO;
    size_t plen = s7ci_be16(s7 + 6), dlen = s7ci_be16(s7 + 8);
    if (s7[10] || s7[11] || plen < 8 || HDR_ACK + plen + dlen > len) return S7C_E_PROTO;
    const uint8_t *p = s7 + HDR_ACK;
    if (p[0] != 0xF0) return S7C_E_PROTO;
    int calling = s7ci_be16(p + 2), called = s7ci_be16(p + 4);
    int j = calling < called ? calling : called;
    *jobs = j < 1 ? 1 : j > MAX_JOBS ? MAX_JOBS : j;
    *pdu = s7ci_be16(p + 6);
    return 0;
}

s7cli *s7c_connect(const char *host, int port, uint16_t local_tsap, uint16_t remote_tsap, int pdu_request,
                 int timeout_ms, int *code, char *why, size_t whylen) {
    if (pdu_request < 240) pdu_request = 240;
    if (pdu_request > 960) pdu_request = 960;
    s7cli *c = calloc(1, sizeof *c);
    if (c) c->rx = malloc((size_t)pdu_request + 64);
    if (!c || !c->rx) {
        if (c) free(c);
        *code = S7C_E_NOMEM;
        snprintf(why, whylen, "out of memory");
        return NULL;
    }
    c->rx_cap = (size_t)pdu_request + 64;
    c->pdu = pdu_request;
    c->jobs = 1;
    c->timeout_ms = timeout_ms > 0 ? timeout_ms : 2000;
    c->fd = tcp_connect(host, port, c->timeout_ms, why, whylen);
    if (c->fd < 0) {
        *code = S7C_E_CONNECT;
        s7c_close(c);
        return NULL;
    }
    /* COTP connection request: TPDU size 1024, calling and called TSAP */
    uint8_t cr[] = {3,    0,    0,    22,   17,   0xE0, 0,    0,    0,    1,    0,
                    0xC0, 1,    0x0A, 0xC1, 2,    0,    0,    0xC2, 2,    0,    0};
    s7ci_put16(cr + 16, local_tsap);
    s7ci_put16(cr + 20, remote_tsap);
    int64_t deadline = now_ms() + c->timeout_ms;
    int rc = send_all(c->fd, cr, sizeof cr, deadline);
    uint8_t cc[256];
    size_t n = 0;
    if (!rc) rc = recv_tpkt(c, cc, sizeof cc, &n, deadline);
    if (!rc && (n < 2 || (cc[1] & 0xF0) != 0xD0)) rc = S7C_E_REFUSED;
    if (rc) {
        *code = rc;
        snprintf(why, whylen, "%s", rc == S7C_E_REFUSED   ? "the PLC refused the connection (check rack and slot, or the TSAPs)"
                                    : rc == S7C_E_TIMEOUT ? "no answer to the connection request in time"
                                    : rc == S7C_E_PROTO   ? "an invalid answer to the connection request"
                                                          : "the connection broke during the connection request");
        s7c_close(c);
        return NULL;
    }
    /* setup communication */
    uint8_t su[HDR_JOB + 8] = {0x32, 1, 0, 0, 0, 0, 0, 8, 0, 0, 0xF0, 0, 0, MAX_JOBS, 0, MAX_JOBS, 0, 0};
    s7ci_put16(su + 4, s7ci_next_ref(c));
    s7ci_put16(su + 16, (unsigned)pdu_request);
    size_t rlen;
    rc = s7ci_transact(c, su, sizeof su, &rlen);
    int pdu = 0, jobs = 1;
    if (!rc) rc = s7c_parse_setup(c->rx, rlen, s7ci_be16(su + 4), &pdu, &jobs);
    if (rc) {
        *code = rc;
        snprintf(why, whylen, "%s", rc == S7C_E_TIMEOUT ? "no answer to the PDU negotiation in time"
                                                        : "the PLC refused the PDU negotiation");
        s7c_close(c);
        return NULL;
    }
    c->pdu = pdu > pdu_request ? pdu_request : pdu;
    c->jobs = jobs;
    *code = 0;
    return c;
}

s7cli *s7c_on_fd(int fd, int pdu, int jobs, int timeout_ms) {
    s7cli *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->fd = fd;
    c->pdu = pdu < 240 ? 240 : pdu > 960 ? 960 : pdu;
    c->jobs = jobs < 1 ? 1 : jobs > MAX_JOBS ? MAX_JOBS : jobs;
    c->timeout_ms = timeout_ms;
    c->rx_cap = (size_t)c->pdu + 64;
    if (!(c->rx = malloc(c->rx_cap))) {
        free(c);
        return NULL;
    }
    return c;
}

void s7c_close(s7cli *c) {
    if (!c) return;
    if (c->fd >= 0) close(c->fd);
    free(c->rx);
    free(c);
}

int s7c_pdu(const s7cli *c) { return c->pdu; }
int s7c_jobs(const s7cli *c) { return c->jobs; }
