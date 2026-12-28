/* The connection of the "saia" connector kind: Ether-S-Bus over UDP, one request at a time.
 *
 * A reply carries the sequence number of its request, so a late one cannot be taken for another's
 * answer: it is dropped. A datagram can get lost, so a request without an answer is sent again with
 * the same number; the caller says how often (never, for writes). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "gw_kind_saia.h"
#include "gw_util.h"

bool sbc_stopped(const sbc *f) { return f->status == 'S' || f->status == 'H'; }

void sbc_update_state(sbc *f) {
    const char *why = f->timeouts         ? "requests to the PLC time out"
                      : f->status == 'S' ? "the PLC's CPU is in STOP"
                      : f->status == 'H' ? "the PLC's CPU is in HALT"
                                         : NULL;
    if (gw_str_eq(why, f->degraded_for) || (!why && !f->degraded_for)) return;
    free(f->degraded_for);
    f->degraded_for = why ? strdup(why) : NULL;
    gw_conn_degraded(f->x, why);
}

bool sbc_open(sbc *f, gw_err *err) {
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM}, *ai = NULL;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", f->port);
    int rc = getaddrinfo(f->host, ps, &hints, &ai);
    if (rc) return gw_fail(err, GW_E_IO, 0, "cannot resolve %s: %s", f->host, gai_strerror(rc));
    f->fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, 0);
    /* connected: datagrams from others do not arrive, and a closed port shows as ECONNREFUSED */
    bool ok = f->fd >= 0 && !connect(f->fd, ai->ai_addr, ai->ai_addrlen);
    int e = errno;
    freeaddrinfo(ai);
    if (!ok) return gw_fail(err, GW_E_IO, 0, "cannot connect to %s: %s", f->where, strerror(e));
    fcntl(f->fd, F_SETFL, fcntl(f->fd, F_GETFL) | O_NONBLOCK);
    return true;
}

uint16_t sbc_next(sbc *f) { return f->seq = f->seq == 65535 ? 1 : (uint16_t)(f->seq + 1); }

/* The reply to f->seq within timeout_ms: 0, ETIMEDOUT or an errno. Anything else is dropped. */
static int await_reply(sbc *f, sb_result *res, sb_reply *r) {
    int64_t deadline = gw_mono_ms() + f->timeout_ms;
    for (;;) {
        int left = (int)(deadline - gw_mono_ms());
        if (left <= 0) return ETIMEDOUT;
        struct pollfd pfd = {.fd = f->fd, .events = POLLIN};
        int pr = poll(&pfd, 1, left);
        if (pr == 0) return ETIMEDOUT;
        if (pr < 0 && errno != EINTR) return errno;
        if (pr < 0) continue;
        /* MSG_TRUNC: the real length, so that a longer datagram does not pass as a whole one */
        ssize_t n = recv(f->fd, f->rx, sizeof f->rx, MSG_TRUNC);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (n < 0) return errno;
        if ((size_t)n > sizeof f->rx) continue;
        *res = sb_parse_reply(f->rx, (size_t)n, f->seq, r);
        if (*res == SB_DATA || *res == SB_ACK) return 0;
    }
}

static int lose(sbc *f, char *why, char **out) {
    f->lost = true;
    if (f->starting) *out = why;
    else {
        gw_conn_lost(f->x, "%s", why ? why : "connection lost");
        free(why);
    }
    return ECONNABORTED;
}

int sbc_exchange(sbc *f, size_t n, int again, sb_result *res, sb_reply *r, char **why) {
    char *ignored = NULL;
    if (!why) why = &ignored;
    *why = NULL;
    if (f->lost) return ECONNABORTED;
    int e = ETIMEDOUT;
    for (int i = 0; e == ETIMEDOUT && i <= again; i++) {
        ssize_t w = send(f->fd, f->tx, n, MSG_NOSIGNAL);
        /* no buffer for it: like a lost datagram */
        if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR && errno != ENOBUFS) e = errno;
        else e = await_reply(f, res, r);
    }
    if (e && e != ETIMEDOUT)
        return lose(f, e == ECONNREFUSED ? strdup("the PLC's Ether-S-Bus port is closed (ICMP port unreachable)") : gw_printf("%s", strerror(e)), why);
    f->timeouts = e ? f->timeouts + 1 : 0;
    if (f->reconnect_after && f->timeouts >= f->reconnect_after) return lose(f, gw_printf("%d requests in a row timed out", f->timeouts), why);
    sbc_update_state(f);
    return e;
}
