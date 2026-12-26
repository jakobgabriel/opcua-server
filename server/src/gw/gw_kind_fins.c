/* The "fins" connector kind: Omron PLCs over FINS/TCP or FINS/UDP (own implementation).
 *
 * Addresses are "<area><word>[.<bit>][:<type>[:<order>]]" (gw_fins.h). FINS has no
 * subscriptions: routes and the fins-to-opcua bridge poll. A read of several addresses
 * is batched: they are grouped by memory area and neighbours (up to max_gap words
 * apart) are read with one Memory Area Read of at most max_words. When the PLC refuses
 * a batch, its addresses are read one by one, so one bad address does not fail the rest.
 *
 * The connector is synchronous: each request waits for its response (matched by the
 * service id; a late response to a request that timed out is dropped). An end code
 * makes the values concerned bad; timeouts degrade the connector and, after
 * reconnect_after_timeouts in a row, end the connection; a closed socket, a FINS/TCP
 * error frame or a malformed frame end it at once, and the runtime reconnects with
 * backoff. The CPU's operating mode is read every status_interval_ms: in PROGRAM mode
 * the connector is degraded and values are uncertain. */
#define _GNU_SOURCE
#include <arpa/inet.h>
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

#include "gw_conn.h"
#include "gw_fins.h"
#include "gw_util.h"

/* ------------------------------------------------------------------ config */

static void add_err(cJSON *errs, const char *pointer, const char *msg) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer);
    cJSON_AddStringToObject(e, "message", msg);
    cJSON_AddItemToArray(errs, e);
}

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    if (!*gw_json_str(config, "host", "")) add_err(errs, "/host", "host is required");
    return errs;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    fins_addr a;
    char *why = NULL;
    if (!fins_parse_address(address, gw_json_str(config, "byte_order", "cdab"), &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    if (role == GW_ADDR_TARGET && !fins_writable(&a))
        return gw_invalid_address(err, address, "%s is read-only; write to CIO, W, H, A, D or E",
                                  fins_area_name(a.area));
    return true;
}

/* --------------------------------------------------------------- instance */

typedef struct {
    gw_conn_ctx *x;
    cJSON *config;
    char *where, *host;
    char *degraded_for; /* the reason reported, or NULL */
    const char *order;
    fins_route r;
    uint8_t sid;
    int fd, port, timeout_ms, max_words, max_gap;
    int timeouts, reconnect_after, status_interval_ms;
    int64_t status_at, reopened_at; /* monotonic ms of the last status read and transparent reconnect */
    bool udp, status_unsupported;
    bool starting; /* in start(): failures are returned, not reported as a lost connection */
    bool lost;     /* the connection was given up; nothing more is sent */
    int mode;           /* the CPU's mode: 0 PROGRAM, 2 MONITOR, 4 RUN, -1 unknown */
    int fatal;          /* the CPU's fatal error flags (0: none) */
    uint8_t rx[FINS_TCP_HDR + FINS_MAX_FRAME];
} finsc;

static void stop(void *p) {
    finsc *f = p;
    if (f->fd >= 0) close(f->fd);
    cJSON_Delete(f->config);
    free(f->where);
    free(f->host);
    free(f->degraded_for);
    free(f);
}

/* Report degraded for the first reason that holds (timeouts, then PROGRAM mode), or running. */
static void update_state(finsc *f) {
    const char *why = f->timeouts ? "requests to the PLC time out"
                      : f->fatal    ? "the PLC reports a fatal error"
                      : f->mode == 0 ? "the PLC is in PROGRAM mode"
                                     : NULL;
    if (!why == !f->degraded_for && (!why || !strcmp(why, f->degraded_for))) return;
    free(f->degraded_for);
    f->degraded_for = why ? strdup(why) : NULL;
    gw_conn_degraded(f->x, why);
}

/* ---- socket I/O. Results: 0, ETIMEDOUT (nothing arrived in time), or another errno: the
 * connection is unusable (f->why-style message in *why). */

static int open_socket(finsc *f, const char *host, int port, char **why) {
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = f->udp ? SOCK_DGRAM : SOCK_STREAM}, *ai = NULL;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", port);
    int rc = getaddrinfo(host, ps, &hints, &ai);
    if (rc) {
        *why = gw_printf("cannot resolve %s: %s", host, gai_strerror(rc));
        return -1;
    }
    int fd = socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        *why = gw_printf("socket: %s", strerror(errno));
        freeaddrinfo(ai);
        return -1;
    }
    int fl = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
    if (rc != 0 && errno != EINPROGRESS) {
        *why = gw_printf("cannot connect to %s:%d: %s", host, port, strerror(errno));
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
            *why = gw_printf("cannot connect to %s:%d: %s", host, port,
                             pr == 0 ? "timeout" : strerror(soerr ? soerr : errno));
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

static int send_all(finsc *f, const uint8_t *b, size_t n) {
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

/* Wait until fd is readable or deadline passes. */
static int wait_readable(finsc *f, int64_t deadline) {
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

/* Read exactly n bytes of a TCP stream. started: bytes of this frame were already read, so a
 * timeout leaves the stream out of step and ends the connection. */
static int recv_exact(finsc *f, uint8_t *b, size_t n, int64_t deadline, bool started) {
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

/* One FINS/TCP frame: its command and error code, and the body in f->rx. */
static int tcp_recv(finsc *f, int64_t deadline, uint32_t *command, uint32_t *error, size_t *len, char **why) {
    int e = recv_exact(f, f->rx, FINS_TCP_HDR, deadline, false);
    if (e) return e;
    const char *bad = fins_tcp_header(f->rx, command, error, len);
    if (bad) {
        *why = strdup(bad);
        return EPROTO;
    }
    e = recv_exact(f, f->rx + FINS_TCP_HDR, *len, deadline, true);
    if (e == EPROTO) *why = strdup("the PLC stopped in the middle of a frame");
    return e;
}

/* Send a command and wait for its response; *rsp points into f->rx. */
static int exchange(finsc *f, uint16_t cmd, const uint8_t *params, size_t plen, fins_response *rsp, char **why) {
    *why = NULL;
    uint8_t frame[FINS_TCP_HDR + FINS_MAX_FRAME], tx[FINS_TCP_HDR + FINS_MAX_FRAME];
    uint8_t sid = ++f->sid;
    size_t n = fins_command(frame, sizeof frame, &f->r, sid, cmd, params, plen);
    if (!n) {
        *why = strdup("the request is too large");
        return EMSGSIZE;
    }
    const uint8_t *out = frame;
    if (f->udp) /* drop datagrams that arrived late, after their request timed out */
        while (recv(f->fd, f->rx, sizeof f->rx, MSG_DONTWAIT) >= 0) {}
    if (!f->udp) {
        n = fins_tcp_frame(tx, sizeof tx, FINS_TCP_FRAME, 0, frame, n);
        out = tx;
    }
    int e = send_all(f, out, n);
    if (e) {
        *why = gw_printf("send: %s", strerror(e));
        return e;
    }
    int64_t deadline = gw_mono_ms() + f->timeout_ms;
    for (;;) {
        const uint8_t *body;
        size_t len;
        if (f->udp) {
            e = wait_readable(f, deadline);
            if (e) return e;
            ssize_t r = recv(f->fd, f->rx, sizeof f->rx, 0);
            if (r < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                if (errno == ECONNREFUSED) {
                    *why = strdup("the PLC's FINS port is closed (ICMP port unreachable)");
                    return ECONNREFUSED;
                }
                return errno;
            }
            body = f->rx;
            len = (size_t)r;
        } else {
            uint32_t command, error;
            e = tcp_recv(f, deadline, &command, &error, &len, why);
            if (e) return e;
            if (command == FINS_TCP_ERROR || error) {
                *why = gw_printf("the PLC closed the FINS/TCP session: %s", fins_tcp_error_text(error));
                return ECONNRESET;
            }
            if (command != FINS_TCP_FRAME) {
                *why = gw_printf("unexpected FINS/TCP command %u", (unsigned)command);
                return EPROTO;
            }
            body = f->rx + FINS_TCP_HDR;
        }
        if (!fins_parse_response(body, len, rsp)) {
            if (f->udp) continue; /* not a FINS response: ignore the datagram */
            *why = strdup("the PLC sent a frame that is not a FINS response");
            return EPROTO;
        }
        if (rsp->sid != sid) continue; /* late, for a request that timed out */
        if (f->udp && f->r.da1 && rsp->sa1 != f->r.da1) continue; /* from another node */
        if (rsp->cmd != cmd) {
            *why = gw_printf("the PLC answered command %04X with %04X", cmd, rsp->cmd);
            return EPROTO;
        }
        return 0;
    }
}

static void lose(finsc *f, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void lose(finsc *f, const char *fmt, ...) {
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

/* Count a request's outcome: a timeout degrades, reconnect_after of them in a row give up
 * (returns false and reports the connection lost); anything else clears the count. */
static bool account(finsc *f, int e) {
    if (e != ETIMEDOUT) {
        if (f->timeouts) {
            f->timeouts = 0;
            update_state(f);
        }
        return true;
    }
    f->timeouts++;
    if (f->reconnect_after && f->timeouts >= f->reconnect_after) {
        lose(f, "%d requests in a row timed out", f->timeouts);
        return false;
    }
    update_state(f);
    return true;
}

static bool open_session(finsc *f, gw_err *err);

/* A TCP connection the PLC closed (Ethernet units close idle FINS/TCP connections) is opened
 * again once, at most every 5 s, and the request repeated: reads and memory writes can be
 * repeated without harm. */
static bool reopen(finsc *f, int e, const char *why) {
    if (f->udp || f->starting || e == EPROTO || gw_mono_ms() - f->reopened_at < 5000) return false;
    f->reopened_at = gw_mono_ms();
    close(f->fd);
    f->fd = -1;
    gw_err err = {0};
    bool ok = open_session(f, &err);
    gw_conn_log(f->x, ok ? GW_LOG_INFO : GW_LOG_WARN, "the FINS/TCP connection broke (%s); %s%s", why ? why : strerror(e),
                ok ? "reconnected" : "reconnecting failed: ", ok ? "" : err.message ? err.message : "");
    gw_err_clear(&err);
    return ok;
}

/* A request: 0 with *rsp, ETIMEDOUT (accounted), or a failure that ended the connection
 * (ECONNABORTED; gw_conn_lost was called). */
static int request(finsc *f, uint16_t cmd, const uint8_t *params, size_t plen, fins_response *rsp) {
    if (f->lost) return ECONNABORTED;
    char *why = NULL;
    int e = exchange(f, cmd, params, plen, rsp, &why);
    if (e && e != ETIMEDOUT && reopen(f, e, why)) {
        free(why);
        why = NULL;
        e = exchange(f, cmd, params, plen, rsp, &why);
    }
    if (!e || e == ETIMEDOUT) {
        free(why);
        return account(f, e) ? e : ECONNABORTED;
    }
    lose(f, "%s", why ? why : strerror(e));
    free(why);
    return ECONNABORTED;
}

/* false: no answer; a controller that does not report it counts as answered. */
static bool read_status(finsc *f, bool now) {
    if (f->status_unsupported) return true;
    if (!now && (f->status_interval_ms <= 0 || (f->status_at && gw_mono_ms() - f->status_at < f->status_interval_ms))) return true;
    f->status_at = gw_mono_ms();
    fins_response rsp;
    if (request(f, FINS_CPU_STATUS, NULL, 0, &rsp)) return false;
    if (rsp.end) {
        gw_conn_log(f->x, GW_LOG_INFO, "the PLC does not report its mode (%s); taken as running", fins_end_text(rsp.end));
        f->status_unsupported = true;
        f->mode = -1;
    } else {
        int mode = fins_cpu_mode(&rsp), fatal = fins_cpu_fatal(&rsp);
        if (mode != f->mode && mode >= 0) gw_conn_log(f->x, GW_LOG_INFO, "the PLC is in %s mode", fins_mode_name(mode));
        if (fatal > 0 && fatal != f->fatal)
            gw_conn_log(f->x, GW_LOG_WARN, "the PLC reports a fatal error (flags %04X)", (unsigned)fatal);
        f->mode = mode;
        f->fatal = fatal > 0 ? fatal : 0;
    }
    update_state(f);
    return true;
}

static int plc_state(void *p) {
    finsc *f = p;
    return !read_status(f, true) ? -1 : (f->fatal ? GW_PLC_FAULT : 0) | (f->mode == 0 ? GW_PLC_PROGRAM : f->mode < 0 ? GW_PLC_UNKNOWN : 0);
}

/* The FINS/TCP node address handshake. */
static bool tcp_handshake(finsc *f, int src_node, gw_err *err) {
    uint8_t body[4] = {0, 0, 0, (uint8_t)src_node}, tx[FINS_TCP_HDR + 4];
    size_t n = fins_tcp_frame(tx, sizeof tx, FINS_TCP_NODE_REQ, 0, body, sizeof body);
    int e = send_all(f, tx, n);
    uint32_t command = 0, error = 0;
    size_t len = 0;
    char *why = NULL;
    if (!e) e = tcp_recv(f, gw_mono_ms() + f->timeout_ms, &command, &error, &len, &why);
    if (e) {
        gw_fail(err, GW_E_IO, 0, "FINS/TCP handshake with %s: %s", f->where,
                why ? why : e == ETIMEDOUT ? "no answer" : strerror(e));
        free(why);
        return false;
    }
    if (command == FINS_TCP_ERROR || error) {
        gw_fail(err, GW_E_IO, 0, "FINS/TCP handshake with %s: %s (0x%02X)", f->where, fins_tcp_error_text(error),
                (unsigned)error);
        return false;
    }
    if (command != FINS_TCP_NODE_RESP || len < 8) {
        gw_fail(err, GW_E_IO, 0, "FINS/TCP handshake with %s: unexpected answer (command %u, %zu bytes)", f->where,
                (unsigned)command, len);
        return false;
    }
    const uint8_t *b = f->rx + FINS_TCP_HDR;
    f->r.sa1 = b[3];
    if (!cJSON_IsNumber(cJSON_GetObjectItem(f->config, "dest_node"))) f->r.da1 = b[7];
    return true;
}

/* The last octet of an IPv4 address of the socket (local or peer). */
static int last_octet(int fd, bool local) {
    struct sockaddr_in sa;
    socklen_t sl = sizeof sa;
    if ((local ? getsockname(fd, (struct sockaddr *)&sa, &sl) : getpeername(fd, (struct sockaddr *)&sa, &sl)) ||
        sa.sin_family != AF_INET)
        return -1;
    return (int)(ntohl(sa.sin_addr.s_addr) & 0xFF);
}

/* The socket and, for TCP, the node handshake; for UDP the node addresses. */
static bool open_session(finsc *f, gw_err *err) {
    char *why = NULL;
    f->fd = open_socket(f, f->host, f->port, &why);
    if (f->fd < 0) {
        gw_fail(err, GW_E_IO, 0, "%s", why);
        free(why);
        return false;
    }
    if (f->udp) {
        const cJSON *sn = cJSON_GetObjectItem(f->config, "src_node");
        int local = last_octet(f->fd, true), peer = last_octet(f->fd, false);
        f->r.sa1 = (uint8_t)(cJSON_IsNumber(sn) ? sn->valueint : local > 0 && local < 255 ? local : 1);
        if (!cJSON_IsNumber(cJSON_GetObjectItem(f->config, "dest_node")))
            f->r.da1 = (uint8_t)(peer > 0 && peer < 255 ? peer : 0);
        return true;
    }
    return tcp_handshake(f, (int)gw_json_num(f->config, "src_node", 0), err);
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    finsc *f = calloc(1, sizeof *f);
    f->x = x;
    f->fd = -1;
    f->starting = true;
    f->mode = -1;
    f->config = cJSON_Duplicate(config, true);
    f->order = gw_json_str(f->config, "byte_order", "cdab");
    f->udp = !strcmp(gw_json_str(config, "transport", "tcp"), "udp");
    f->timeout_ms = (int)gw_json_num(config, "timeout_ms", 1000);
    f->max_words = (int)gw_json_num(config, "max_words", 500);
    if (f->max_words < 1) f->max_words = 1;
    if (f->max_words > FINS_MAX_WORDS) f->max_words = FINS_MAX_WORDS;
    f->max_gap = (int)gw_json_num(config, "max_gap", 0);
    if (f->max_gap < 0) f->max_gap = 0;
    f->reconnect_after = (int)gw_json_num(config, "reconnect_after_timeouts", 3);
    f->status_interval_ms = (int)gw_json_num(config, "status_interval_ms", 5000);
    f->sid = (uint8_t)(gw_mono_ms() & 0xFF);
    f->host = strdup(gw_json_str(config, "host", ""));
    f->port = (int)gw_json_num(config, "port", 9600);
    f->where = gw_printf("%s:%d", f->host, f->port);
    f->r.dna = (uint8_t)gw_json_num(config, "dest_network", 0);
    f->r.da1 = (uint8_t)gw_json_num(config, "dest_node", 0);
    f->r.da2 = (uint8_t)gw_json_num(config, "dest_unit", 0);
    f->r.sna = (uint8_t)gw_json_num(config, "src_network", 0);
    f->r.sa2 = (uint8_t)gw_json_num(config, "src_unit", 0);
    char *why = NULL;
    if (!open_session(f, err)) {
        stop(f);
        return NULL;
    }
    /* the first request: the CPU model. No answer means the PLC does not take our node addresses. */
    fins_response rsp;
    int e = exchange(f, FINS_CPU_DATA, NULL, 0, &rsp, &why);
    if (e) {
        if (e == ETIMEDOUT)
            gw_fail(err, GW_E_IO, 0,
                    "no FINS answer from %s (node %u to node %u)%s", f->where, f->r.sa1, f->r.da1,
                    f->udp ? "; check dest_node and src_node: older Ethernet units answer only to the IP address of "
                             "the source node"
                           : "");
        else gw_fail(err, GW_E_IO, 0, "%s: %s", f->where, why ? why : strerror(e));
        free(why);
        stop(f);
        return NULL;
    }
    char model[21] = "", version[21] = "";
    if (!rsp.end) fins_cpu_data(&rsp, model, version);
    gw_conn_log(x, GW_LOG_INFO, "connected to %s (FINS/%s, node %u to node %u)%s%s%s%s", f->where,
                f->udp ? "UDP" : "TCP", f->r.sa1, f->r.da1, *model ? ", CPU " : "", model, *version ? " version " : "",
                version);
    read_status(f, false);
    if (f->lost) {
        gw_fail(err, GW_E_IO, 0, "%s: the PLC stopped answering", f->where);
        stop(f);
        return NULL;
    }
    f->starting = false;
    return f;
}

/* ------------------------------------------------------------------ reads */

static void bad(gw_value *v, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void bad(gw_value *v, const char *fmt, ...) {
    gw_value_clear(v);
    gw_value_init(v, NULL, GW_Q_BAD);
    va_list ap;
    va_start(ap, fmt);
    if (vasprintf(&v->status_detail, fmt, ap) < 0) v->status_detail = NULL;
    va_end(ap);
}

static void set_value(finsc *f, gw_value *v, const fins_addr *a, const uint8_t *data) {
    char *why = NULL;
    cJSON *j = fins_decode(a, data, &why);
    if (!j) {
        bad(v, "%s", why);
        free(why);
        return;
    }
    gw_value_clear(v);
    bool doubt = f->mode == 0 || f->fatal;
    gw_value_init(v, j, doubt ? GW_Q_UNCERTAIN : GW_Q_GOOD);
    if (doubt) v->status_detail = strdup(f->fatal ? "the PLC reports a fatal error" : "the PLC is in PROGRAM mode");
}

typedef struct {
    size_t index;
    fins_addr a;
    uint8_t code;
    int start; /* protocol word (or flag) address */
    int count;
} item;

static int cmp_item(const void *pa, const void *pb) {
    const item *a = pa, *b = pb;
    if (a->code != b->code) return (int)a->code - (int)b->code;
    return a->start - b->start;
}

/* One Memory Area Read of count items from start. 0 with the data in *rsp, ETIMEDOUT,
 * ECONNABORTED, or EBADMSG when the PLC answered with an end code (in rsp->end) or with
 * the wrong number of bytes. */
static int read_run(finsc *f, uint8_t code, int start, int count, fins_response *rsp) {
    uint8_t p[6];
    fins_read_params(p, code, (uint16_t)start, 0, (uint16_t)count);
    int e = request(f, FINS_MEM_READ, p, sizeof p, rsp);
    if (e) return e;
    if (rsp->end) return EBADMSG;
    if (rsp->len != (size_t)count * (size_t)fins_unit_size(code)) {
        rsp->end = 0xFFFF;
        return EBADMSG;
    }
    return 0;
}

static const char *run_error(const fins_response *rsp, int e, char *buf, size_t n) {
    if (e == ETIMEDOUT) return "the PLC did not answer in time";
    if (rsp->end == 0xFFFF) return "the PLC answered with the wrong number of bytes";
    snprintf(buf, n, "the PLC refused the read: %s (end code %04X)", fins_end_text(rsp->end), rsp->end);
    return buf;
}

static bool read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    finsc *f = p;
    item *items = calloc(n ? n : 1, sizeof *items);
    for (size_t i = 0; i < n; i++) {
        char *why = NULL;
        items[i].index = i;
        if (!fins_parse_address(addresses[i], f->order, &items[i].a, &why)) {
            gw_invalid_address(err, addresses[i], "%s", why);
            free(why);
            free(items);
            return false;
        }
        items[i].code = fins_read_code(&items[i].a);
        items[i].start = fins_read_word(&items[i].a);
        items[i].count = fins_count(&items[i].a);
    }
    read_status(f, false);
    if (f->lost) {
        free(items);
        return gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost");
    }
    qsort(items, n, sizeof *items, cmp_item);
    bool ok = true;
    char msg[160];
    for (size_t i = 0; i < n && ok;) {
        /* the run [i, j) */
        int start = items[i].start, end = start + items[i].count; /* exclusive */
        size_t j = i + 1;
        for (; j < n; j++) {
            int s = items[j].start, e = s + items[j].count;
            if (items[j].code != items[i].code || s > end + f->max_gap || (e > end ? e : end) - start > f->max_words)
                break;
            if (e > end) end = e;
        }
        if (end - start > f->max_words) { /* one value larger than a request may carry */
            for (size_t k = i; k < j; k++) bad(&out[items[k].index], "the value is larger than max_words");
            i = j;
            continue;
        }
        fins_response rsp;
        int us = fins_unit_size(items[i].code);
        int e = read_run(f, items[i].code, start, end - start, &rsp);
        if (!e) {
            for (size_t k = i; k < j; k++)
                set_value(f, &out[items[k].index], &items[k].a, rsp.data + (size_t)(items[k].start - start) * us);
        } else if (e == ECONNABORTED) {
            ok = gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost");
        } else if (e == EBADMSG && j - i > 1) {
            /* the PLC refused the run: read the addresses one by one */
            for (size_t k = i; k < j && ok; k++) {
                gw_value *v = &out[items[k].index];
                int e1 = read_run(f, items[k].code, items[k].start, items[k].count, &rsp);
                if (!e1) set_value(f, v, &items[k].a, rsp.data);
                else if (e1 == ECONNABORTED) ok = gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost");
                else bad(v, "%s", run_error(&rsp, e1, msg, sizeof msg));
            }
        } else {
            const char *why = run_error(&rsp, e, msg, sizeof msg);
            for (size_t k = i; k < j; k++) bad(&out[items[k].index], "%s", why);
        }
        i = j;
    }
    free(items);
    return ok;
}

static bool write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    (void)options;
    finsc *f = p;
    fins_addr a;
    char *why = NULL;
    if (!fins_parse_address(address, f->order, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    if (!fins_writable(&a)) return gw_invalid_address(err, address, "%s is read-only", fins_area_name(a.area));
    fins_write w;
    if (!fins_encode(&a, v->value, &w, err)) return false;
    uint8_t params[6 + sizeof w.data];
    size_t plen = fins_write_params(params, sizeof params, &w);
    fins_response rsp;
    int e = request(f, FINS_MEM_WRITE, params, plen, &rsp);
    if (e == ECONNABORTED) return gw_fail(err, GW_E_IO, 0, "the connection to the PLC was lost");
    if (e == ETIMEDOUT) return gw_fail(err, GW_E_IO, 0, "the PLC did not answer the write in time");
    if (rsp.end)
        return gw_fail(err, GW_E_IO, 0, "the PLC refused the write to %s: %s (end code %04X)", address,
                       fins_end_text(rsp.end), rsp.end);
    return true;
}

const gw_conn_kind gw_kind_fins = {
    .kind = "fins", .device = true, .plc_state = plc_state,
    .offline_queue_key = "max_queue",
    .offline_queue_default = 0,
    .check_config = check_config,
    .validate_address = validate_address,
    .start = start,
    .stop = stop,
    .read = read_values,
    .write = write_value,
};
