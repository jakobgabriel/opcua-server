/* The connection of the "panasonic" connector kind: MEWTOCOL-COM over TCP or UDP. A command is one
 * line that ends in CR, and so is its reply.
 *
 * Commands are synchronous, and a reply names the command but not the address, so a late reply
 * cannot be told from the one waited for. After a timeout, or when something unexpected came, the
 * next command therefore goes out on a new socket: a late reply goes to the old one, over TCP and
 * over UDP. */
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

#include "gw_kind_panasonic.h"
#include "gw_util.h"

void mwc_update_state(mwc *f) {
    char *why = f->timeouts ? strdup("commands to the PLC time out")
                : !f->mode  ? strdup("the PLC is in PROG")
                : f->error  ? gw_printf("the PLC reports self-diagnostic error %u", f->error)
                            : NULL;
    if (gw_str_eq(why, f->degraded_for) || (!why && !f->degraded_for)) {
        free(why);
        return;
    }
    free(f->degraded_for);
    f->degraded_for = why;
    gw_conn_degraded(f->x, why);
}

static int open_socket(mwc *f, char **why) {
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

bool mwc_open(mwc *f, gw_err *err) {
    char *why = NULL;
    if (f->fd >= 0) close(f->fd);
    f->fd = open_socket(f, &why);
    f->stale = false;
    f->rxn = 0;
    if (f->fd < 0) {
        gw_fail(err, GW_E_IO, 0, "%s", why);
        free(why);
        return false;
    }
    return true;
}

static int send_all(mwc *f, const char *b, size_t n) {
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

static int wait_readable(mwc *f, int64_t deadline) {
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

static bool line_end(char c) { return c == '\r' || c == '\n'; }

/* A whole line at the start of f->rx, after the end of the one before. */
static bool take_line(mwc *f, size_t *len) {
    size_t from = 0;
    while (from < f->rxn && line_end(f->rx[from])) from++;
    memmove(f->rx, f->rx + from, f->rxn -= from);
    for (size_t i = 0; i < f->rxn; i++)
        if (line_end(f->rx[i])) {
            *len = i;
            return true;
        }
    return false;
}

/* Bytes that came without a command: the rest of the last line's end is fine. */
static bool out_of_step(mwc *f) {
    char b[256];
    ssize_t n = recv(f->fd, b, sizeof b, MSG_DONTWAIT);
    for (ssize_t i = 0; i < n; i++)
        if (!line_end(b[i])) return true;
    return false;
}

int mwc_exchange(mwc *f, const char *cmd, mw_result *res, mw_reply *r, char **why) {
    *why = NULL;
    f->rxn = 0;
    char frame[MW_MAX_LINE + 1];
    size_t n = mw_frame(frame, sizeof frame, f->ext, f->station, cmd), len;
    int e = send_all(f, frame, n);
    if (e) {
        *why = gw_printf("send: %s", strerror(e));
        return e;
    }
    int64_t deadline = gw_mono_ms() + f->timeout_ms;
    for (;;) {
        e = wait_readable(f, deadline);
        if (e == ETIMEDOUT) f->stale = true;
        if (e) return e;
        ssize_t got = recv(f->fd, f->rx + f->rxn, sizeof f->rx - f->rxn, 0);
        if (got < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            if (errno == ECONNREFUSED) *why = strdup("the PLC's MEWTOCOL-COM port is closed (ICMP port unreachable)");
            return errno;
        }
        if (!got && !f->udp) return ECONNRESET;
        f->rxn += (size_t)got;
        if (take_line(f, &len)) {
            *res = mw_parse_reply(f->rx, len, f->station, cmd, r);
            if (*res == MW_INVALID) f->stale = true; /* perhaps the answer to something else */
            return 0;
        }
        if (f->rxn == sizeof f->rx) {
            *why = strdup("the PLC sent a line that does not end");
            return EPROTO;
        }
        if (f->udp) f->rxn = 0; /* not a line: ignore the datagram */
    }
}

static void lose(mwc *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void lose(mwc *f, const char *fmt, ...) {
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

static bool account(mwc *f, int e) {
    if (e != ETIMEDOUT) {
        if (f->timeouts) {
            f->timeouts = 0;
            mwc_update_state(f);
        }
        return true;
    }
    f->timeouts++;
    if (f->reconnect_after && f->timeouts >= f->reconnect_after) {
        lose(f, "%d requests in a row timed out", f->timeouts);
        return false;
    }
    mwc_update_state(f);
    return true;
}

/* A TCP connection the PLC closed (it does so with idle ones) is opened again once, at most every
 * 5 s, and the command repeated: reading and writing devices twice does no harm. */
static bool reopen(mwc *f, int e, const char *why) {
    if (f->udp || f->starting || e == EPROTO || gw_mono_ms() - f->reopened_at < 5000) return false;
    f->reopened_at = gw_mono_ms();
    gw_err err = {0};
    bool ok = mwc_open(f, &err);
    gw_conn_log(f->x, ok ? GW_LOG_INFO : GW_LOG_WARN, "the MEWTOCOL-COM connection broke (%s); %s%s", why ? why : strerror(e),
                ok ? "reconnected" : "reconnecting failed: ", ok ? "" : err.message ? err.message : "");
    gw_err_clear(&err);
    return ok;
}

int mwc_request(mwc *f, const char *cmd, mw_result *res, mw_reply *r) {
    if (f->lost) return ECONNABORTED;
    if (f->stale || out_of_step(f)) {
        gw_err err = {0};
        if (!mwc_open(f, &err)) {
            lose(f, "%s", err.message ? err.message : "cannot reconnect");
            gw_err_clear(&err);
            return ECONNABORTED;
        }
    }
    char *why = NULL;
    int e = mwc_exchange(f, cmd, res, r, &why);
    if (e && e != ETIMEDOUT && reopen(f, e, why)) {
        free(why);
        e = mwc_exchange(f, cmd, res, r, &why);
    }
    if (!e || e == ETIMEDOUT) {
        free(why);
        return account(f, e) ? e : ECONNABORTED;
    }
    lose(f, "%s", why ? why : strerror(e));
    free(why);
    return ECONNABORTED;
}
