/* The connection of the "unitronics" connector kind: PCOM over TCP, one request at a time.
 *
 * A reply carries the id of its request, so a late one cannot be taken for another's answer: it is
 * dropped. What a PLC does with a request for an operand it does not have is not documented in what
 * this was written from; it may not answer at all. So after a timeout the connector asks for the
 * PLC's identification: when that is answered, and the reply to the first request has not come even
 * by then, the PLC is alive and leaves that request unanswered (ENOMSG). */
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
#include <sys/socket.h>
#include <unistd.h>

#include "gw_kind_unitronics.h"
#include "gw_util.h"

/* poll() until events or the deadline: 0, ETIMEDOUT or an errno. */
static int wait_for(int fd, short events, int64_t deadline) {
    for (;;) {
        int left = (int)(deadline - gw_mono_ms());
        if (left <= 0) return ETIMEDOUT;
        struct pollfd pfd = {.fd = fd, .events = events};
        int pr = poll(&pfd, 1, left);
        if (pr > 0) return 0;
        if (pr < 0 && errno != EINTR) return errno;
    }
}

static int connect_to(unc *f, const struct addrinfo *ai) {
    if (!connect(f->fd, ai->ai_addr, ai->ai_addrlen)) return 0;
    if (errno != EINPROGRESS) return errno;
    int e = wait_for(f->fd, POLLOUT, gw_mono_ms() + f->timeout_ms), soerr = 0;
    socklen_t sl = sizeof soerr;
    if (!e && getsockopt(f->fd, SOL_SOCKET, SO_ERROR, &soerr, &sl)) e = errno;
    return e ? e : soerr;
}

bool unc_open(unc *f, gw_err *err) {
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *ai = NULL;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", f->port);
    if (f->fd >= 0) close(f->fd);
    f->fd = -1;
    f->rxn = f->taken = 0;
    int rc = getaddrinfo(f->host, ps, &hints, &ai);
    if (rc) return gw_fail(err, GW_E_IO, 0, "cannot resolve %s: %s", f->host, gai_strerror(rc));
    f->fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    int e = f->fd < 0 ? errno : connect_to(f, ai), one = 1;
    freeaddrinfo(ai);
    if (e) return gw_fail(err, GW_E_IO, 0, "cannot connect to %s: %s", f->where, e == ETIMEDOUT ? "timeout" : strerror(e));
    setsockopt(f->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(f->fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    return true;
}

uint16_t unc_next(unc *f) { return f->id = f->id == 65535 ? 1 : (uint16_t)(f->id + 1); }

static int send_all(unc *f, size_t n) {
    int64_t deadline = gw_mono_ms() + f->timeout_ms;
    for (size_t at = 0; at < n;) {
        ssize_t w = send(f->fd, f->tx + at, n - at, MSG_NOSIGNAL);
        if (w >= 0) at += (size_t)w;
        else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (wait_for(f->fd, POLLOUT, deadline)) return EPIPE; /* a stuck send: the link is gone */
        } else if (errno != EINTR) return errno;
    }
    return 0;
}

/* One whole message into f->rx: 0 with *n, or an error. What is no PCOM message is EPROTO: where the
 * next one begins cannot be told. */
static int receive(unc *f, int64_t deadline, size_t *n) {
    size_t want = UN_HEAD;
    memmove(f->rx, f->rx + *n, f->rxn -= *n); /* the message before this one */
    *n = 0;
    for (;;) {
        if (f->rxn >= UN_HEAD) {
            int len = un_payload_len(f->rx);
            if (len < 0) return EPROTO;
            want = UN_HEAD + (size_t)len;
        }
        if (f->rxn >= want) {
            *n = want;
            return 0;
        }
        int e = wait_for(f->fd, POLLIN, deadline);
        if (e) return e;
        ssize_t got = recv(f->fd, f->rx + f->rxn, sizeof f->rx - f->rxn, 0);
        if (got > 0) f->rxn += (size_t)got;
        else if (!got) return ECONNRESET;
        else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return errno;
    }
}

/* late_id: *late is set when the reply to that message comes in between. */
static int exchange(unc *f, size_t n, bool *ok, un_reply *r, uint16_t late_id, bool *late) {
    int e = send_all(f, n);
    int64_t deadline = gw_mono_ms() + f->timeout_ms;
    for (size_t got = f->taken; !e;) {
        e = receive(f, deadline, &got);
        f->taken = got;
        if (e) break;
        uint16_t id = un_message_id(f->rx);
        if (id == un_message_id(f->tx)) {
            *ok = un_parse_reply(f->rx, got, f->tx, r);
            return 0;
        }
        if (late && id == late_id) *late = true;
    }
    return e;
}

int unc_exchange(unc *f, size_t n, bool *ok, un_reply *r) { return exchange(f, n, ok, r, 0, NULL); }

static void set_degraded(unc *f, bool on) {
    if (on != f->degraded) gw_conn_degraded(f->x, on ? "requests to the PLC time out" : NULL);
    f->degraded = on;
}

static int lose(unc *f, const char *why) {
    f->lost = true;
    gw_conn_lost(f->x, "%s", why);
    return ECONNABORTED;
}

static const char *why_of(int e) { return e == EPROTO ? "the PLC sent something that is no PCOM message" : strerror(e); }

/* A connection the PLC closed is opened again once, at most every 5 s. */
static bool reopen(unc *f, int e) {
    if (e == EPROTO || (f->reopened_at && gw_mono_ms() - f->reopened_at < 5000)) return false;
    f->reopened_at = gw_mono_ms();
    gw_err err = {0};
    bool ok = unc_open(f, &err);
    gw_conn_log(f->x, ok ? GW_LOG_INFO : GW_LOG_WARN, "the PCOM connection broke (%s); %s%s", strerror(e), ok ? "reconnected" : "reconnecting failed: ",
                ok ? "" : err.message ? err.message : "");
    gw_err_clear(&err);
    return ok;
}

/* 0, or why the connection cannot take a request (the PLC closed it while it was idle). */
static int closed(unc *f) {
    uint8_t b;
    ssize_t n = recv(f->fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
    return n == 0 ? ECONNRESET : n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR ? errno : 0;
}

int unc_request(unc *f, size_t n, bool repeat, bool *ok, un_reply *r) {
    if (f->lost) return ECONNABORTED;
    int e = closed(f);
    if (e && !reopen(f, e)) return lose(f, why_of(e));
    e = exchange(f, n, ok, r, 0, NULL);
    if (e && e != ETIMEDOUT && repeat && reopen(f, e)) e = exchange(f, n, ok, r, 0, NULL);
    if (e && e != ETIMEDOUT) return lose(f, why_of(e));
    if (e) {
        uint16_t id = f->id;
        bool late = false, alive = false;
        int p = exchange(f, un_id_request(f->tx, unc_next(f), f->unit), &alive, r, id, &late);
        if (p && p != ETIMEDOUT) return lose(f, why_of(p));
        if (!p && alive && !late) e = ENOMSG;
    }
    f->timeouts = e == ETIMEDOUT ? f->timeouts + 1 : 0;
    if (f->reconnect_after && f->timeouts >= f->reconnect_after) {
        char why[64];
        snprintf(why, sizeof why, "%d requests in a row timed out", f->timeouts);
        return lose(f, why);
    }
    set_degraded(f, f->timeouts > 0);
    return e;
}
