/* The connection of the "melsec" connector kind: TCP or UDP, MC protocol binary 3E or 4E frames.
 *
 * Requests are synchronous. 4E frames carry a serial number, so a late answer to a request that
 * timed out is recognised and dropped. 3E frames do not: over TCP a timeout leaves the stream out
 * of step, so the connection is opened again before the next request; over UDP datagrams that
 * arrived late are dropped before each request. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "gw_kind_melsec.h"
#include "gw_util.h"

void mcc_update_state(mcc *f) {
    const char *why = f->timeouts     ? "requests to the PLC time out"
                      : f->mode == 2 ? "the PLC is in STOP"
                      : f->mode == 3 ? "the PLC is in PAUSE"
                                     : NULL;
    if (!why == !f->degraded_for && (!why || !strcmp(why, f->degraded_for))) return;
    free(f->degraded_for);
    f->degraded_for = why ? strdup(why) : NULL;
    gw_conn_degraded(f->x, why);
}

static int open_socket(mcc *f, char **why) {
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = f->udp ? SOCK_DGRAM : SOCK_STREAM}, *ai = NULL;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", f->port);
    int rc = getaddrinfo(f->host, ps, &hints, &ai);
    if (rc) {
        *why = gw_printf("cannot resolve %s: %s", f->host, gai_strerror(rc));
        return -1;
    }
    int fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        *why = gw_printf("socket: %s", strerror(errno));
        freeaddrinfo(ai);
        return -1;
    }
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
    if (rc != 0 && errno != EINPROGRESS) {
        *why = gw_printf("cannot connect to %s: %s", f->where, strerror(errno));
        close(fd);
        freeaddrinfo(ai);
        return -1;
    }
    if (rc != 0) {
        struct pollfd pfd = {.fd = fd, .events = POLLOUT};
        int pr = poll(&pfd, 1, f->timeout_ms);
        int soerr = 0;
        socklen_t sl = sizeof soerr;
        if (pr <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) || soerr) {
            *why = gw_printf("cannot connect to %s: %s", f->where, pr == 0 ? "timeout" : strerror(soerr ? soerr : errno));
            close(fd);
            freeaddrinfo(ai);
            return -1;
        }
    }
    freeaddrinfo(ai);
    if (!f->udp) {
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    }
    return fd;
}

bool mcc_open(mcc *f, gw_err *err) {
    char *why = NULL;
    if (f->fd >= 0) close(f->fd);
    f->fd = open_socket(f, &why);
    f->stale = false;
    if (f->fd < 0) {
        gw_fail(err, GW_E_IO, 0, "%s", why);
        free(why);
        return false;
    }
    return true;
}

static int send_all(mcc *f, const uint8_t *b, size_t n) {
    int64_t deadline = gw_mono_ms() + f->timeout_ms;
    while (n) {
        ssize_t w = send(f->fd, b, n, MSG_NOSIGNAL);
        if (w > 0) {
            b += w;
            n -= (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int left = (int)(deadline - gw_mono_ms());
            struct pollfd pfd = {.fd = f->fd, .events = POLLOUT};
            if (left <= 0 || poll(&pfd, 1, left) <= 0) return EPIPE; /* a stuck send: the link is gone */
            continue;
        }
        return errno ? errno : EPIPE;
    }
    return 0;
}

static int wait_readable(mcc *f, int64_t deadline) {
    for (;;) {
        int left = (int)(deadline - gw_mono_ms());
        if (left <= 0) return ETIMEDOUT;
        struct pollfd pfd = {.fd = f->fd, .events = POLLIN};
        int pr = poll(&pfd, 1, left);
        if (pr > 0) return 0;
        if (pr == 0) return ETIMEDOUT;
        if (errno != EINTR) return errno;
    }
}

/* Exactly n bytes of the TCP stream. started: bytes of this frame were already read, so a
 * timeout leaves the stream out of step and ends the connection. */
static int recv_exact(mcc *f, uint8_t *b, size_t n, int64_t deadline, bool started) {
    while (n) {
        int e = wait_readable(f, deadline);
        if (e == ETIMEDOUT && started) return EPROTO;
        if (e) return e;
        ssize_t r = recv(f->fd, b, n, 0);
        if (r == 0) return ECONNRESET;
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return errno;
        }
        b += r;
        n -= (size_t)r;
        started = true;
    }
    return 0;
}

int mcc_exchange(mcc *f, uint16_t cmd, uint16_t sub, const uint8_t *data, size_t dlen, mc_response *rsp, char **why) {
    *why = NULL;
    uint8_t tx[MC_HDR_4E + 6 + 8 + 512];
    uint16_t serial = ++f->serial;
    size_t n = mc_request(tx, sizeof tx, &f->r, serial, f->timer, cmd, sub, data, dlen);
    if (!n) {
        *why = strdup("the request is too large");
        return EMSGSIZE;
    }
    if (f->udp) /* drop datagrams that arrived late, after their request timed out */
        while (recv(f->fd, f->rx, sizeof f->rx, MSG_DONTWAIT) >= 0) {}
    int e = send_all(f, tx, n);
    if (e) {
        *why = gw_printf("send: %s", strerror(e));
        return e;
    }
    size_t head = f->r.frame4e ? MC_HDR_4E : MC_HDR_3E;
    int64_t deadline = gw_mono_ms() + f->timeout_ms;
    for (;;) {
        size_t len;
        if (f->udp) {
            e = wait_readable(f, deadline);
            if (e) return e;
            ssize_t r = recv(f->fd, f->rx, sizeof f->rx, 0);
            if (r < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                if (errno == ECONNREFUSED) {
                    *why = strdup("the PLC's MC protocol port is closed (ICMP port unreachable)");
                    return ECONNREFUSED;
                }
                return errno;
            }
            len = (size_t)r;
        } else {
            e = recv_exact(f, f->rx, head, deadline, false);
            if (e == ETIMEDOUT && !f->r.frame4e) f->stale = true;
            if (e) return e;
            uint16_t s;
            size_t body;
            const char *bad = mc_response_header(f->rx, f->r.frame4e, &s, &body);
            if (bad) {
                *why = strdup(bad);
                return EPROTO;
            }
            e = recv_exact(f, f->rx + head, body, deadline, true);
            if (e == EPROTO) *why = strdup("the PLC stopped in the middle of a frame");
            if (e) return e;
            len = head + body;
        }
        if (!mc_parse_response(f->rx, len, f->r.frame4e, rsp)) {
            if (f->udp) continue; /* not an MC response: ignore the datagram */
            *why = strdup("the PLC sent a frame that is not an MC protocol response");
            return EPROTO;
        }
        if (f->r.frame4e && rsp->serial != serial) continue; /* late, for a request that timed out */
        return 0;
    }
}

static void lose(mcc *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void lose(mcc *f, const char *fmt, ...) {
    if (f->lost) return;
    f->lost = true;
    if (f->starting) return;
    va_list ap;
    va_start(ap, fmt);
    char *why = NULL;
    if (vasprintf(&why, fmt, ap) < 0) why = NULL;
    va_end(ap);
    gw_conn_lost(f->x, "%s", why ? why : "connection lost");
    free(why);
}

static bool account(mcc *f, int e) {
    if (e != ETIMEDOUT) {
        if (f->timeouts) {
            f->timeouts = 0;
            mcc_update_state(f);
        }
        return true;
    }
    f->timeouts++;
    if (f->reconnect_after && f->timeouts >= f->reconnect_after) {
        lose(f, "%d requests in a row timed out", f->timeouts);
        return false;
    }
    mcc_update_state(f);
    return true;
}

/* A TCP connection the PLC closed (Ethernet modules close idle connections after their alive
 * check) is opened again once, at most every 5 s, and the request repeated: reads and writes
 * of device memory can be repeated without harm. */
static bool reopen(mcc *f, int e, const char *why) {
    if (f->udp || f->starting || e == EPROTO || gw_mono_ms() - f->reopened_at < 5000) return false;
    f->reopened_at = gw_mono_ms();
    gw_err err = {0};
    bool ok = mcc_open(f, &err);
    gw_conn_log(f->x, ok ? GW_LOG_INFO : GW_LOG_WARN, "the MC protocol connection broke (%s); %s%s",
                why ? why : strerror(e), ok ? "reconnected" : "reconnecting failed: ",
                ok ? "" : err.message ? err.message : "");
    gw_err_clear(&err);
    return ok;
}

int mcc_request(mcc *f, uint16_t cmd, uint16_t sub, const uint8_t *data, size_t dlen, mc_response *rsp) {
    if (f->lost) return ECONNABORTED;
    if (f->stale) { /* 3E over TCP after a timeout: a fresh stream, so a late answer cannot be taken for ours */
        gw_err err = {0};
        if (!mcc_open(f, &err)) {
            lose(f, "%s", err.message ? err.message : "cannot reconnect");
            gw_err_clear(&err);
            return ECONNABORTED;
        }
    }
    char *why = NULL;
    int e = mcc_exchange(f, cmd, sub, data, dlen, rsp, &why);
    if (e && e != ETIMEDOUT && reopen(f, e, why)) {
        free(why);
        why = NULL;
        e = mcc_exchange(f, cmd, sub, data, dlen, rsp, &why);
    }
    if (!e || e == ETIMEDOUT) {
        free(why);
        return account(f, e) ? e : ECONNABORTED;
    }
    lose(f, "%s", why ? why : strerror(e));
    free(why);
    return ECONNABORTED;
}
