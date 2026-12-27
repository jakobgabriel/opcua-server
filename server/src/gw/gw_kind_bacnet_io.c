/* The link of the "bacnet" connector kind: BACnet/IP over UDP to one device (or to the BACnet
 * router in front of it).
 *
 * Requests are synchronous. Each confirmed request carries a new invoke ID, so a late answer to
 * a request that timed out is recognised and dropped; datagrams that arrived late are also
 * drained before each request. The socket is connected to the device's address, so datagrams
 * from anywhere else never reach the kind. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gw_kind_bacnet.h"
#include "gw_util.h"

const char *bnc_status_doubt(const bnc *f) {
    switch (f->system_status) {
    case 2: return "the device reports download-required";
    case 3: return "the device reports download-in-progress";
    case 4: return "the device reports non-operational";
    default: return NULL;
    }
}

void bnc_update_state(bnc *f) {
    const char *why = f->timeouts ? "requests to the device time out" : bnc_status_doubt(f);
    if (!why == !f->degraded_for && (!why || !strcmp(why, f->degraded_for))) return;
    free(f->degraded_for);
    f->degraded_for = why ? strdup(why) : NULL;
    gw_conn_degraded(f->x, why);
}

bool bnc_open(bnc *f, gw_err *err) {
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_DGRAM}, *ai = NULL;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", f->port);
    int rc = getaddrinfo(f->host, ps, &hints, &ai);
    if (rc) return gw_fail(err, GW_E_IO, 0, "cannot resolve %s: %s", f->host, gai_strerror(rc));
    int fd = socket(ai->ai_family, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) {
        freeaddrinfo(ai);
        return gw_fail(err, GW_E_IO, 0, "socket: %s", strerror(errno));
    }
    if (f->local_port) { /* devices that answer to port 47808 only, whatever the request came from */
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        struct sockaddr_storage ss = {0};
        socklen_t sl;
        if (ai->ai_family == AF_INET6) {
            struct sockaddr_in6 *s6 = (struct sockaddr_in6 *)&ss;
            s6->sin6_family = AF_INET6, s6->sin6_port = htons((uint16_t)f->local_port), sl = sizeof *s6;
        } else {
            struct sockaddr_in *s4 = (struct sockaddr_in *)&ss;
            s4->sin_family = AF_INET, s4->sin_port = htons((uint16_t)f->local_port), sl = sizeof *s4;
        }
        if (bind(fd, (struct sockaddr *)&ss, sl)) {
            int e = errno;
            close(fd);
            freeaddrinfo(ai);
            return gw_fail(err, GW_E_IO, 0, "cannot bind UDP port %d: %s", f->local_port, strerror(e));
        }
    }
    if (connect(fd, ai->ai_addr, ai->ai_addrlen)) {
        int e = errno;
        close(fd);
        freeaddrinfo(ai);
        return gw_fail(err, GW_E_IO, 0, "cannot address %s: %s", f->where, strerror(e));
    }
    freeaddrinfo(ai);
    if (f->fd >= 0) close(f->fd);
    f->fd = fd;
    return true;
}

static int wait_readable(bnc *f, int64_t deadline) {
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

/* the next datagram's APDU: 0, ETIMEDOUT, or an errno with *why */
static int receive(bnc *f, int64_t deadline, const uint8_t **apdu, size_t *alen, char **why) {
    for (;;) {
        int e = wait_readable(f, deadline);
        if (e) return e;
        ssize_t r = recv(f->fd, f->rx, sizeof f->rx, 0);
        if (r < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
            if (errno == ECONNREFUSED) {
                *why = strdup("nothing listens on the device's BACnet/IP port (ICMP port unreachable)");
                return ECONNREFUSED;
            }
            *why = gw_printf("recv: %s", strerror(errno));
            return errno;
        }
        if (bn_parse_frame(f->rx, (size_t)r, apdu, alen)) return 0;
        /* not a BACnet/IP APDU (a BVLC result, a network message, garbage): ignored */
    }
}

static int send_frame(bnc *f, const uint8_t *apdu, size_t alen, bool expect_reply, char **why) {
    uint8_t tx[BN_MAX_FRAME];
    size_t n = bn_frame(tx, sizeof tx, &f->r, expect_reply, false, apdu, alen);
    if (!n) {
        *why = strdup("the request is too large");
        return EMSGSIZE;
    }
    while (recv(f->fd, f->rx, sizeof f->rx, MSG_DONTWAIT) >= 0 || errno == ECONNREFUSED) {
    } /* drop datagrams that came late, after their request timed out */
    if (send(f->fd, tx, n, MSG_NOSIGNAL) != (ssize_t)n) {
        int e = errno ? errno : EIO;
        *why = gw_printf("send: %s", strerror(e));
        return e;
    }
    return 0;
}

int bnc_exchange(bnc *f, uint8_t service, const uint8_t *params, size_t plen, bn_apdu *ap, char **why) {
    *why = NULL;
    uint8_t apdu[BN_MAX_APDU];
    bn_buf w = {apdu, sizeof apdu, 0, false};
    uint8_t invoke = ++f->invoke;
    bn_confirmed_header(&w, invoke, service);
    bn_put(&w, params, plen);
    if (w.overflow) {
        *why = strdup("the request is too large");
        return EMSGSIZE;
    }
    int e = send_frame(f, apdu, w.len, true, why);
    if (e) return e;
    int64_t deadline = gw_mono_ms() + f->timeout_ms;
    for (;;) {
        const uint8_t *p;
        size_t n;
        e = receive(f, deadline, &p, &n, why);
        if (e) return e;
        if (!bn_parse_apdu(p, n, ap)) continue;
        if (ap->type == BN_PDU_CONFIRMED || ap->type == BN_PDU_UNCONFIRMED) continue;
        if (ap->invoke != invoke) continue; /* late, for a request that timed out */
        if ((ap->type == BN_PDU_SIMPLE_ACK || ap->type == BN_PDU_COMPLEX_ACK || ap->type == BN_PDU_ERROR) &&
            ap->service != service)
            continue;
        return 0;
    }
}

int64_t bnc_who_is(bnc *f) {
    uint8_t apdu[16];
    bn_buf w = {apdu, sizeof apdu, 0, false};
    bn_req_who_is(&w, -1);
    char *why = NULL;
    if (send_frame(f, apdu, w.len, false, &why)) {
        free(why);
        return -1;
    }
    int64_t deadline = gw_mono_ms() + f->timeout_ms;
    for (;;) {
        const uint8_t *p;
        size_t n;
        if (receive(f, deadline, &p, &n, &why)) {
            free(why);
            return -1;
        }
        uint32_t dev, max_apdu;
        uint16_t vendor;
        if (bn_parse_i_am(p, n, &dev, &max_apdu, &vendor)) {
            gw_conn_log(f->x, GW_LOG_INFO, "found device %u at %s (vendor %u, max APDU %u)", dev, f->where, vendor,
                        max_apdu);
            return dev;
        }
    }
}

static void lose(bnc *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void lose(bnc *f, const char *fmt, ...) {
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

int bnc_request(bnc *f, uint8_t service, const uint8_t *params, size_t plen, bn_apdu *ap) {
    if (f->lost) return ECONNABORTED;
    char *why = NULL;
    int e = bnc_exchange(f, service, params, plen, ap, &why);
    if (!e || e == ETIMEDOUT) {
        free(why);
        if (!e) {
            if (f->timeouts) {
                f->timeouts = 0;
                bnc_update_state(f);
            }
            return 0;
        }
        f->timeouts++;
        if (f->reconnect_after && f->timeouts >= f->reconnect_after) {
            lose(f, "%d requests in a row timed out", f->timeouts);
            return ECONNABORTED;
        }
        bnc_update_state(f);
        return ETIMEDOUT;
    }
    lose(f, "%s", why ? why : strerror(e));
    free(why);
    return ECONNABORTED;
}

cJSON *bnc_read_one(bnc *f, const bn_addr *a, int *e, char **why) {
    *why = NULL;
    f->refused = false;
    uint8_t params[32];
    bn_buf w = {params, sizeof params, 0, false};
    bn_req_read_property(&w, a);
    bn_apdu ap;
    *e = bnc_request(f, BN_SVC_READ_PROPERTY, params, w.len, &ap);
    if (*e == ETIMEDOUT) *why = strdup("the device did not answer in time");
    if (*e) return NULL;
    char buf[96];
    f->refused = ap.type == BN_PDU_ERROR && bn_no_such_property(ap.err_code);
    switch (ap.type) {
    case BN_PDU_COMPLEX_ACK:
        if (ap.segmented) {
            *why = strdup("the value is too long for one unsegmented answer");
            return NULL;
        }
        return bn_read_property_ack(&ap, a, why);
    case BN_PDU_ERROR: *why = gw_printf("the device refused the read: %s", bn_error_text(ap.err_class, ap.err_code, buf, sizeof buf)); break;
    case BN_PDU_REJECT: *why = gw_printf("the device rejected the read: %s", bn_reject_text(ap.reason)); break;
    case BN_PDU_ABORT: *why = gw_printf("the device aborted the read: %s", bn_abort_text(ap.reason)); break;
    default: *why = strdup("the device sent an unexpected answer"); break;
    }
    return NULL;
}
