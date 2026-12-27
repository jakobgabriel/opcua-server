/* The connection of the "pccc" connector kind: EtherNet/IP over TCP to an SLC 500 or MicroLogix.
 *
 * A session is registered (RegisterSession) and, unless connected is false, a CIP class 3
 * connection to the Message Router is opened (Forward Open); PCCC commands then go in
 * SendUnitData with a sequence count, else unconnected in SendRRData. Requests are
 * synchronous. Every reply is read whole, so the stream stays in step: an unconnected reply
 * must carry the request's sender context and a connected one its sequence count, and a late
 * reply to a request that timed out is dropped. The PCCC transaction number must match too. */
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

#include "gw_kind_pccc.h"
#include "gw_util.h"

#define VENDOR 0xFFFE /* the requestor's vendor ID: none assigned */

const char *pcc_doubt(pcc *f, char *buf, size_t n) {
    if (f->s1 < 0) return NULL;
    if (pc_major_fault((uint16_t)f->s1)) return "the processor is faulted (major error halted)";
    if (pc_mode_running((uint16_t)f->s1)) return NULL;
    char m[32];
    snprintf(buf, n, "the processor is in %s", pc_mode_name((uint16_t)f->s1, m, sizeof m));
    return buf;
}

void pcc_update_state(pcc *f) {
    char buf[80];
    const char *why = f->timeouts ? "requests to the processor time out" : pcc_doubt(f, buf, sizeof buf);
    if (!why == !f->degraded_for && (!why || !strcmp(why, f->degraded_for))) return;
    free(f->degraded_for);
    f->degraded_for = why ? strdup(why) : NULL;
    gw_conn_degraded(f->x, why);
}

static int open_socket(pcc *f, char **why) {
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *ai = NULL;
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
    freeaddrinfo(ai);
    if (rc != 0 && errno != EINPROGRESS) {
        *why = gw_printf("cannot connect to %s: %s", f->where, strerror(errno));
        close(fd);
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
            return -1;
        }
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    return fd;
}

static int send_all(pcc *f, const uint8_t *b, size_t n) {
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
            if (left <= 0 || poll(&pfd, 1, left) <= 0) return EPIPE;
            continue;
        }
        return errno ? errno : EPIPE;
    }
    return 0;
}

/* Exactly n bytes; started: part of this frame was read, so a timeout leaves the stream out of step. */
static int recv_exact(pcc *f, uint8_t *b, size_t n, int64_t deadline, bool started) {
    while (n) {
        int left = (int)(deadline - gw_mono_ms());
        struct pollfd pfd = {.fd = f->fd, .events = POLLIN};
        int pr = left > 0 ? poll(&pfd, 1, left) : 0;
        if (pr == 0) return started ? EPROTO : ETIMEDOUT;
        if (pr < 0) {
            if (errno == EINTR) continue;
            return errno;
        }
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

/* Send one encapsulation and read replies until the one for it: 0 with *body and *blen. */
static int encap_exchange(pcc *f, uint16_t cmd, const uint8_t *data, size_t len, uint64_t ctx,
                          bool (*mine)(pcc *, const uint8_t *, size_t, void *), void *arg, const uint8_t **body,
                          size_t *blen, char **why) {
    uint8_t tx[PC_ENCAP_HDR + 600];
    size_t n = pc_encap_build(tx, sizeof tx, cmd, f->session, ctx, data, len);
    if (!n) {
        *why = strdup("the request is too large");
        return EMSGSIZE;
    }
    int e = send_all(f, tx, n);
    if (e) {
        *why = gw_printf("send: %s", strerror(e));
        return e;
    }
    int64_t deadline = gw_mono_ms() + f->timeout_ms;
    for (;;) {
        e = recv_exact(f, f->rx, PC_ENCAP_HDR, deadline, false);
        if (e) return e;
        pc_encap h;
        const char *bad = pc_encap_parse(f->rx, &h);
        if (bad) {
            *why = strdup(bad);
            return EPROTO;
        }
        e = recv_exact(f, f->rx + PC_ENCAP_HDR, h.length, deadline, true);
        if (e == EPROTO) *why = strdup("the controller stopped in the middle of a frame");
        if (e) return e;
        if (h.command != cmd) {
            *why = gw_printf("the controller answered with encapsulation command %04X to %04X", h.command, cmd);
            return EPROTO;
        }
        if (h.status) {
            *why = gw_printf("%s (encapsulation status %04X)", pc_encap_status_text(h.status), h.status);
            return EPROTO;
        }
        if (cmd != PC_ENC_REGISTER && h.session != f->session) {
            *why = strdup("the reply is for another session");
            return EPROTO;
        }
        if (cmd == PC_ENC_RR_DATA && h.context != ctx) continue; /* late, for a request that timed out */
        if (mine && !mine(f, f->rx + PC_ENCAP_HDR, h.length, arg)) continue;
        if (cmd == PC_ENC_REGISTER) f->session = h.session;
        *body = f->rx + PC_ENCAP_HDR;
        *blen = h.length;
        return 0;
    }
}

typedef struct {
    uint16_t seq;
    const uint8_t *msg;
    size_t len;
    const char *bad;
} unit_arg;

static bool my_unit(pcc *f, const uint8_t *b, size_t n, void *p) {
    unit_arg *u = p;
    uint32_t id;
    uint16_t seq;
    u->bad = pc_unit_parse(b, n, &id, &seq, &u->msg, &u->len);
    if (u->bad) return true;
    if (id != f->conn.to_id) {
        u->bad = "the reply is for another connection";
        return true;
    }
    return seq == u->seq; /* else late, for a request that timed out */
}

int pcc_exchange(pcc *f, bool conn, const uint8_t *msg, size_t len, const uint8_t **rsp, size_t *rlen, char **why) {
    *why = NULL;
    uint8_t cpf[600];
    const uint8_t *body;
    size_t blen;
    if (conn && f->connected && f->open) {
        unit_arg u = {.seq = ++f->seq};
        size_t n = pc_unit_build(cpf, sizeof cpf, f->conn.ot_id, u.seq, msg, len);
        if (!n) {
            *why = strdup("the request is too large");
            return EMSGSIZE;
        }
        int e = encap_exchange(f, PC_ENC_UNIT_DATA, cpf, n, 0, my_unit, &u, &body, &blen, why);
        if (e) return e;
        if (u.bad) {
            *why = strdup(u.bad);
            return EPROTO;
        }
        *rsp = u.msg;
        *rlen = u.len;
        return 0;
    }
    size_t n = pc_rr_build(cpf, sizeof cpf, msg, len);
    if (!n) {
        *why = strdup("the request is too large");
        return EMSGSIZE;
    }
    int e = encap_exchange(f, PC_ENC_RR_DATA, cpf, n, ++f->context, NULL, NULL, &body, &blen, why);
    if (e) return e;
    const char *bad = pc_rr_parse(body, blen, rsp, rlen);
    if (bad) {
        *why = strdup(bad);
        return EPROTO;
    }
    return 0;
}

static bool connect_fail(pcc *f, gw_err *err, char *why) {
    gw_fail(err, GW_E_IO, 0, "%s: %s", f->where, why ? why : "no answer");
    free(why);
    close(f->fd);
    f->fd = -1;
    return false;
}

bool pcc_open(pcc *f, gw_err *err) {
    char *why = NULL;
    if (f->fd >= 0) close(f->fd);
    f->open = false;
    f->session = 0;
    f->fd = open_socket(f, &why);
    if (f->fd < 0) {
        gw_fail(err, GW_E_IO, 0, "%s", why);
        free(why);
        return false;
    }
    static const uint8_t reg[] = {1, 0, 0, 0};
    const uint8_t *body;
    size_t blen;
    int e = encap_exchange(f, PC_ENC_REGISTER, reg, sizeof reg, ++f->context, NULL, NULL, &body, &blen, &why);
    if (e) return connect_fail(f, err, e == ETIMEDOUT ? strdup("no EtherNet/IP answer to RegisterSession") : why);
    if (!f->connected) return true;
    f->conn.to_id = (uint32_t)gw_mono_ms() ^ 0x5A000000u ^ f->requestor;
    f->conn.serial++;
    f->conn.vendor = VENDOR;
    f->conn.orig_serial = f->requestor;
    uint8_t req[64];
    size_t n = pc_forward_open(req, sizeof req, &f->conn, (uint32_t)f->rpi_ms * 1000u, 504);
    const uint8_t *rsp;
    size_t rlen;
    e = pcc_exchange(f, false, req, n, &rsp, &rlen, &why);
    if (e) return connect_fail(f, err, e == ETIMEDOUT ? strdup("no answer to Forward Open") : why);
    char buf[160];
    const char *bad = pc_forward_open_reply(rsp, rlen, &f->conn, buf, sizeof buf);
    if (bad) return connect_fail(f, err, gw_printf("%s; set connected to false for unconnected messages", bad));
    f->open = true;
    return true;
}

void pcc_close(pcc *f) {
    if (f->fd < 0) return;
    if (!f->lost) {
        int saved = f->timeout_ms;
        f->timeout_ms = saved < 300 ? saved : 300;
        char *why = NULL;
        const uint8_t *rsp;
        size_t rlen;
        if (f->open) {
            uint8_t req[64];
            size_t n = pc_forward_close(req, sizeof req, &f->conn);
            pcc_exchange(f, false, req, n, &rsp, &rlen, &why);
            free(why);
            why = NULL;
        }
        uint8_t tx[PC_ENCAP_HDR];
        size_t n = pc_encap_build(tx, sizeof tx, PC_ENC_UNREGISTER, f->session, 0, NULL, 0);
        send_all(f, tx, n);
        f->timeout_ms = saved;
    }
    close(f->fd);
    f->fd = -1;
    f->open = false;
}

static void lose(pcc *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void lose(pcc *f, const char *fmt, ...) {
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

static bool account(pcc *f, int e) {
    if (e != ETIMEDOUT) {
        if (f->timeouts) {
            f->timeouts = 0;
            pcc_update_state(f);
        }
        return true;
    }
    f->timeouts++;
    if (f->reconnect_after && f->timeouts >= f->reconnect_after) {
        lose(f, "%d requests in a row timed out", f->timeouts);
        return false;
    }
    pcc_update_state(f);
    return true;
}

/* A connection the controller closed (it restarted, or dropped an idle connection) is opened
 * again once, at most every 5 s, and the command repeated: typed reads and writes of data
 * files can be repeated without harm. */
static bool reopen(pcc *f, int e, const char *why) {
    if (f->starting || e == EPROTO || gw_mono_ms() - f->reopened_at < 5000) return false;
    f->reopened_at = gw_mono_ms();
    gw_err err = {0};
    bool ok = pcc_open(f, &err);
    gw_conn_log(f->x, ok ? GW_LOG_INFO : GW_LOG_WARN, "the EtherNet/IP connection broke (%s); %s%s",
                why ? why : strerror(e), ok ? "reconnected" : "reconnecting failed: ",
                ok ? "" : err.message ? err.message : "");
    gw_err_clear(&err);
    return ok;
}

int pcc_pccc(pcc *f, uint8_t fnc, const uint8_t *data, size_t len, pc_reply *out) {
    if (f->lost) return ECONNABORTED;
    uint8_t msg[32 + PC_MAX_BYTES + 8];
    uint16_t tns = ++f->tns;
    size_t n = pc_execute(msg, sizeof msg, VENDOR, f->requestor, tns, fnc, data, len);
    if (!n) {
        lose(f, "a PCCC command did not fit its buffer");
        return ECONNABORTED;
    }
    const uint8_t *rsp;
    size_t rlen;
    char *why = NULL;
    int e = pcc_exchange(f, true, msg, n, &rsp, &rlen, &why);
    if (e && e != ETIMEDOUT && reopen(f, e, why)) {
        free(why);
        why = NULL;
        e = pcc_exchange(f, true, msg, n, &rsp, &rlen, &why);
    }
    if (e == ETIMEDOUT) {
        free(why);
        return account(f, e) ? e : ECONNABORTED;
    }
    if (!e) {
        const char *bad = pc_parse_execute_reply(rsp, rlen, out);
        if (!bad && !out->cip_status && out->tns != tns) bad = "the PCCC reply carries another transaction number";
        if (!bad) {
            free(why);
            account(f, 0);
            return 0;
        }
        free(why);
        why = strdup(bad);
    }
    lose(f, "%s", why ? why : strerror(e));
    free(why);
    return ECONNABORTED;
}
