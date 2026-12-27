/* The "cip" connector kind: Allen-Bradley Logix (ControlLogix, CompactLogix, Micro800) and
 * other CIP controllers with symbolic tags (Omron NJ/NX) over EtherNet/IP, own implementation.
 *
 * Addresses are tag names (gw_cip.h). Requests are unconnected explicit messages
 * (SendRRData), wrapped in Unconnected Send when a route path is configured. CIP has no
 * subscriptions here: routes and the cip-to-opcua bridge poll. A read of several addresses is
 * packed into Multiple Service Packets that fit max_packet; a value too large for one reply is
 * completed with Read Tag Fragmented; one failing service makes only its own value bad.
 *
 * Writes use the type the controller reported for the address (learnt from a read, read
 * once if needed); a bit of an integer is written with Read-Modify-Write. Structures are
 * decoded with the controller's templates; the tag list (browse) and the templates are read
 * when first needed and kept for the connection.
 *
 * The connector is synchronous, like fins: each request waits for its reply (matched by the
 * sender context; a late reply is dropped). Timeouts degrade the connector and, after
 * reconnect_after_timeouts in a row, end the connection; a session the controller closed is
 * opened again once and the request repeated. The identity status is read every
 * status_interval_ms: a major fault, or a Logix controller in PROGRAM mode, degrades the
 * connector and makes values uncertain. */
#define _GNU_SOURCE
#include <ctype.h>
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

#include "gw_cip.h"
#include "gw_conn.h"
#include "gw_util.h"

#define CLASS_IDENTITY 0x01
#define CLASS_SYMBOL 0x6B
#define CLASS_TEMPLATE 0x6C
#define MAX_TAGS 200000
#define MAX_TEMPLATES 4096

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
    uint8_t route[64];
    size_t rl;
    char *why = NULL;
    if (!cip_parse_route(gw_json_str(config, "path", "1,0"), route, sizeof route, &rl, &why)) {
        add_err(errs, "/path", why);
        free(why);
    }
    return errs;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    (void)config;
    (void)role;
    cip_addr a;
    char *why = NULL;
    if (!cip_parse_address(address, &a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    return true;
}

/* --------------------------------------------------------------- instance */

typedef struct {
    uint16_t type, handle; /* the type the controller reported (handle: structures) */
    size_t size;           /* bytes of the last reply's data */
} seen;

typedef struct {
    char *name;   /* full: "Speed", "Program:Main.Count" */
    uint16_t type;
    uint32_t dims[3];
} tag;

typedef struct {
    gw_conn_ctx *x;
    cJSON *config;
    char *host, *where, *degraded_for;
    uint32_t session;
    uint64_t context;
    int port, fd, timeout_ms, max_packet;
    uint8_t route[64];
    size_t rlen, ntpl, ntags;
    int timeouts, reconnect_after, status_interval_ms;
    int64_t status_at, reopened_at;
    bool status_unsupported, starting, lost, tags_loaded;
    uint16_t vendor;
    int program;   /* 1 PROGRAM, 0 RUN, -1 unknown */
    bool fault;    /* major fault */
    gw_map *seen;  /* address -> seen */
    cip_template **tpl; /* pointers: a template stays where it is while others are loaded */
    tag *tags;
    gw_map *tag_index; /* lower-case name -> index + 1 */
    uint8_t rx[CIP_ENCAP_HDR + CIP_MAX_FRAME];
} cipc;

static void free_tags(cipc *c) {
    for (size_t i = 0; i < c->ntags; i++) free(c->tags[i].name);
    free(c->tags);
    c->tags = NULL;
    c->ntags = 0;
    if (c->tag_index) gw_map_free(c->tag_index);
    c->tag_index = NULL;
    c->tags_loaded = false;
}

static void stop(void *p) {
    cipc *c = p;
    if (c->fd >= 0) {
        if (c->session) { /* UnRegisterSession: no reply */
            uint8_t b[CIP_ENCAP_HDR];
            size_t n = cip_encap_build(b, sizeof b, CIP_UNREGISTER_SESSION, c->session, 0, NULL, 0);
            if (send(c->fd, b, n, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) { /* best effort */
            }
        }
        close(c->fd);
    }
    if (c->seen) {
        size_t it = 0;
        const char *k;
        void *v;
        while (gw_map_next(c->seen, &it, &k, &v)) free(v);
        gw_map_free(c->seen);
    }
    for (size_t i = 0; i < c->ntpl; i++) {
        cip_template_free(c->tpl[i]);
        free(c->tpl[i]);
    }
    free(c->tpl);
    free_tags(c);
    cJSON_Delete(c->config);
    free(c->host);
    free(c->where);
    free(c->degraded_for);
    free(c);
}

static const char *doubt_reason(cipc *c) {
    return c->fault ? "the controller has a major fault" : c->program == 1 ? "the controller is in PROGRAM mode" : NULL;
}

static void update_state(cipc *c) {
    const char *why = c->timeouts ? "requests to the controller time out" : doubt_reason(c);
    if (!why == !c->degraded_for && (!why || !strcmp(why, c->degraded_for))) return;
    free(c->degraded_for);
    c->degraded_for = why ? strdup(why) : NULL;
    gw_conn_degraded(c->x, why);
}

/* ---- socket I/O. Results: 0, ETIMEDOUT, or another errno (the connection is unusable). */

static int open_socket(cipc *c, char **why) {
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *ai = NULL;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", c->port);
    int rc = getaddrinfo(c->host, ps, &hints, &ai);
    if (rc) {
        *why = gw_printf("cannot resolve %s: %s", c->host, gai_strerror(rc));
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
        *why = gw_printf("cannot connect to %s: %s", c->where, strerror(errno));
        close(fd);
        freeaddrinfo(ai);
        return -1;
    }
    if (rc != 0) {
        struct pollfd pfd = {.fd = fd, .events = POLLOUT};
        int pr = poll(&pfd, 1, c->timeout_ms);
        int soerr = 0;
        socklen_t sl = sizeof soerr;
        if (pr <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) || soerr) {
            *why = gw_printf("cannot connect to %s: %s", c->where, pr == 0 ? "timeout" : strerror(soerr ? soerr : errno));
            close(fd);
            freeaddrinfo(ai);
            return -1;
        }
    }
    freeaddrinfo(ai);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    return fd;
}

static int send_all(cipc *c, const uint8_t *b, size_t n) {
    int64_t deadline = gw_mono_ms() + c->timeout_ms;
    while (n) {
        ssize_t w = send(c->fd, b, n, MSG_NOSIGNAL);
        if (w > 0) {
            b += w;
            n -= (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int left = (int)(deadline - gw_mono_ms());
            struct pollfd pfd = {.fd = c->fd, .events = POLLOUT};
            if (left <= 0 || poll(&pfd, 1, left) <= 0) return EPIPE;
            continue;
        }
        return errno ? errno : EPIPE;
    }
    return 0;
}

static int wait_readable(cipc *c, int64_t deadline) {
    for (;;) {
        int left = (int)(deadline - gw_mono_ms());
        if (left <= 0) return ETIMEDOUT;
        struct pollfd pfd = {.fd = c->fd, .events = POLLIN};
        int pr = poll(&pfd, 1, left);
        if (pr > 0) return 0;
        if (pr == 0) return ETIMEDOUT;
        if (errno != EINTR) return errno;
    }
}

/* Exactly n bytes. started: part of this message was read, so a timeout ends the connection. */
static int recv_exact(cipc *c, uint8_t *b, size_t n, int64_t deadline, bool started) {
    while (n) {
        int e = wait_readable(c, deadline);
        if (e == ETIMEDOUT && started) return EPROTO;
        if (e) return e;
        ssize_t r = recv(c->fd, b, n, 0);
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

/* One encapsulation message into c->rx. */
static int recv_encap(cipc *c, int64_t deadline, cip_encap *h, char **why) {
    int e = recv_exact(c, c->rx, CIP_ENCAP_HDR, deadline, false);
    if (e) return e;
    const char *bad = cip_encap_parse(c->rx, h);
    if (bad) {
        *why = strdup(bad);
        return EPROTO;
    }
    e = recv_exact(c, c->rx + CIP_ENCAP_HDR, h->length, deadline, true);
    if (e == EPROTO) *why = strdup("the controller stopped in the middle of a reply");
    return e;
}

/* Send a CIP request and wait for its reply; rep points into c->rx. */
static int exchange(cipc *c, const uint8_t *req, size_t len, cip_reply *rep, char **why) {
    *why = NULL;
    static __thread uint8_t wrapped[CIP_MAX_PACKET + 600], rr[CIP_MAX_PACKET + 640], tx[CIP_ENCAP_HDR + CIP_MAX_PACKET + 640];
    const uint8_t *msg = req;
    size_t mlen = len;
    if (c->rlen) {
        mlen = cip_unconnected_send(wrapped, sizeof wrapped, req, len, c->route, c->rlen);
        msg = wrapped;
    }
    size_t rn = mlen ? cip_rr_build(rr, sizeof rr, 0, msg, mlen) : 0;
    uint64_t ctx = ++c->context;
    size_t n = rn ? cip_encap_build(tx, sizeof tx, CIP_SEND_RR_DATA, c->session, ctx, rr, rn) : 0;
    if (!n) {
        *why = strdup("the request is too large");
        return EMSGSIZE;
    }
    int e = send_all(c, tx, n);
    if (e) return e;
    int64_t deadline = gw_mono_ms() + c->timeout_ms;
    for (;;) {
        cip_encap h;
        e = recv_encap(c, deadline, &h, why);
        if (e) return e;
        if (h.context != ctx) continue; /* late, for a request that timed out */
        if (h.status) {
            *why = gw_printf("the controller refused the request: %s (encapsulation status 0x%X)",
                             cip_encap_status_text(h.status), (unsigned)h.status);
            return h.status == 0x64 ? ECONNRESET : EPROTO;
        }
        if (h.command != CIP_SEND_RR_DATA) {
            *why = gw_printf("an unexpected EtherNet/IP command 0x%04X in reply", h.command);
            return EPROTO;
        }
        const uint8_t *m;
        size_t ml;
        const char *bad = cip_rr_parse(c->rx + CIP_ENCAP_HDR, h.length, &m, &ml);
        if (bad || !cip_parse_reply(m, ml, rep)) {
            *why = strdup(bad ? bad : "a malformed CIP reply");
            return EPROTO;
        }
        return 0;
    }
}

static void lose(cipc *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void lose(cipc *c, const char *fmt, ...) {
    if (c->lost) return;
    c->lost = true;
    if (c->starting) return;
    va_list ap;
    va_start(ap, fmt);
    char *why = NULL;
    if (vasprintf(&why, fmt, ap) < 0) why = NULL;
    va_end(ap);
    gw_conn_lost(c->x, "%s", why ? why : "connection lost");
    free(why);
}

static bool account(cipc *c, int e) {
    if (e != ETIMEDOUT) {
        if (c->timeouts) {
            c->timeouts = 0;
            update_state(c);
        }
        return true;
    }
    c->timeouts++;
    if (c->reconnect_after && c->timeouts >= c->reconnect_after) {
        lose(c, "%d requests in a row timed out", c->timeouts);
        return false;
    }
    update_state(c);
    return true;
}

static bool open_session(cipc *c, gw_err *err);

/* A session the controller closed is opened again once (at most every 5 s) and the request
 * repeated: reads and tag writes can be repeated without harm. */
static bool reopen(cipc *c, int e, const char *why) {
    if (c->starting || e == EPROTO || e == EMSGSIZE || gw_mono_ms() - c->reopened_at < 5000) return false;
    c->reopened_at = gw_mono_ms();
    close(c->fd);
    c->fd = -1;
    c->session = 0;
    gw_err err = {0};
    bool ok = open_session(c, &err);
    gw_conn_log(c->x, ok ? GW_LOG_INFO : GW_LOG_WARN, "the EtherNet/IP session broke (%s); %s%s", why ? why : strerror(e),
                ok ? "reconnected" : "reconnecting failed: ", ok ? "" : err.message ? err.message : "");
    gw_err_clear(&err);
    return ok;
}

/* 0 with *rep, ETIMEDOUT (accounted), or ECONNABORTED (the connection was given up). */
static int request(cipc *c, const uint8_t *req, size_t len, cip_reply *rep) {
    if (c->lost) return ECONNABORTED;
    char *why = NULL;
    int e = exchange(c, req, len, rep, &why);
    if (e && e != ETIMEDOUT && reopen(c, e, why)) {
        free(why);
        why = NULL;
        e = exchange(c, req, len, rep, &why);
    }
    if (e == EMSGSIZE) {
        free(why);
        return EMSGSIZE;
    }
    if (!e || e == ETIMEDOUT) {
        free(why);
        return account(c, e) ? e : ECONNABORTED;
    }
    lose(c, "%s", why ? why : strerror(e));
    free(why);
    return ECONNABORTED;
}

/* A service on a class/instance[/attribute]. */
static int class_request(cipc *c, uint8_t service, uint16_t cls, uint32_t inst, int attr, const uint8_t *data,
                         size_t dlen, cip_reply *rep) {
    uint8_t path[12], req[64 + 512];
    size_t pl = cip_logical_path(path, cls, inst, attr);
    size_t n = cip_request(req, sizeof req, service, path, pl, data, dlen);
    if (!n) return EMSGSIZE;
    return request(c, req, n, rep);
}

/* false: no answer; a controller that does not report it counts as answered. */
static bool read_status(cipc *c, bool now) {
    if (c->status_unsupported) return true;
    if (!now && (c->status_interval_ms <= 0 || (c->status_at && gw_mono_ms() - c->status_at < c->status_interval_ms))) return true;
    c->status_at = gw_mono_ms();
    cip_reply rep;
    if (class_request(c, CIP_GET_ATTRIBUTE_SINGLE, CLASS_IDENTITY, 1, 5, NULL, 0, &rep)) return false;
    if (rep.status || rep.len < 2) {
        gw_conn_log(c->x, GW_LOG_INFO, "the controller does not report its status (%s); taken as running",
                    rep.status ? cip_status_text(rep.status, rep.ext) : "no data");
        c->status_unsupported = true;
        c->program = -1;
        c->fault = false;
    } else {
        uint16_t st = (uint16_t)(rep.data[0] | rep.data[1] << 8);
        int program = cip_logix_program(c->vendor, st);
        bool fault = cip_major_fault(st);
        if (program >= 0 && program != c->program)
            gw_conn_log(c->x, GW_LOG_INFO, "the controller is in %s mode", program ? "PROGRAM" : "RUN");
        if (fault && !c->fault) gw_conn_log(c->x, GW_LOG_WARN, "the controller has a major fault (status %04X)", st);
        if (program != c->program || fault != c->fault) gw_conn_addresses_changed(c->x);
        c->program = program;
        c->fault = fault;
    }
    update_state(c);
    return true;
}

static int plc_state(void *p) {
    cipc *c = p;
    return !read_status(c, true) ? -1 : (c->fault ? GW_PLC_FAULT : 0) | (c->program == 1 ? GW_PLC_PROGRAM : c->program < 0 ? GW_PLC_UNKNOWN : 0);
}

static bool register_session(cipc *c, gw_err *err) {
    uint8_t data[4] = {1, 0, 0, 0}, tx[CIP_ENCAP_HDR + 4];
    size_t n = cip_encap_build(tx, sizeof tx, CIP_REGISTER_SESSION, 0, 0, data, sizeof data);
    int e = send_all(c, tx, n);
    cip_encap h;
    char *why = NULL;
    if (!e) e = recv_encap(c, gw_mono_ms() + c->timeout_ms, &h, &why);
    if (e) {
        gw_fail(err, GW_E_IO, 0, "EtherNet/IP RegisterSession with %s: %s", c->where,
                why ? why : e == ETIMEDOUT ? "no answer" : strerror(e));
        free(why);
        return false;
    }
    if (h.command != CIP_REGISTER_SESSION || h.status || !h.session) {
        gw_fail(err, GW_E_IO, 0, "EtherNet/IP RegisterSession with %s: %s (status 0x%X)", c->where,
                h.command != CIP_REGISTER_SESSION ? "unexpected reply" : cip_encap_status_text(h.status), (unsigned)h.status);
        return false;
    }
    c->session = h.session;
    return true;
}

static bool open_session(cipc *c, gw_err *err) {
    char *why = NULL;
    c->fd = open_socket(c, &why);
    if (c->fd < 0) {
        gw_fail(err, GW_E_IO, 0, "%s", why);
        free(why);
        return false;
    }
    return register_session(c, err);
}

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    cipc *c = calloc(1, sizeof *c);
    c->x = x;
    c->fd = -1;
    c->starting = true;
    c->program = -1;
    c->config = cJSON_Duplicate(config, true);
    c->host = strdup(gw_json_str(config, "host", ""));
    c->port = (int)gw_json_num(config, "port", 44818);
    c->where = gw_printf("%s:%d", c->host, c->port);
    c->timeout_ms = (int)gw_json_num(config, "timeout_ms", 2000);
    c->max_packet = (int)gw_json_num(config, "max_packet", 500);
    if (c->max_packet < 100) c->max_packet = 100;
    if (c->max_packet > CIP_MAX_PACKET) c->max_packet = CIP_MAX_PACKET;
    c->reconnect_after = (int)gw_json_num(config, "reconnect_after_timeouts", 3);
    c->status_interval_ms = (int)gw_json_num(config, "status_interval_ms", 5000);
    c->context = (uint64_t)gw_mono_ms() << 16;
    c->seen = gw_map_new();
    char *why = NULL;
    if (!cip_parse_route(gw_json_str(config, "path", "1,0"), c->route, sizeof c->route, &c->rlen, &why)) {
        gw_fail(err, GW_E_PERMANENT, 0, "%s", why);
        free(why);
        stop(c);
        return NULL;
    }
    /* the built-in STRING is known without the controller's templates */
    c->tpl = calloc(1, sizeof *c->tpl);
    c->tpl[0] = calloc(1, sizeof **c->tpl);
    cip_template_string(c->tpl[0]);
    c->ntpl = 1;
    if (!open_session(c, err)) {
        stop(c);
        return NULL;
    }
    /* the controller's identity, through the route */
    cip_reply rep;
    int e = class_request(c, CIP_GET_ATTRIBUTES_ALL, CLASS_IDENTITY, 1, -1, NULL, 0, &rep);
    if (e) {
        gw_fail(err, GW_E_IO, 0, "%s: %s", c->where,
                e == ETIMEDOUT ? "the controller did not answer (check the path)" : "the connection was lost");
        stop(c);
        return NULL;
    }
    if (rep.status) {
        gw_fail(err, GW_E_IO, 0, "%s: reading the controller's identity: %s", c->where, cip_status_text(rep.status, rep.ext));
        stop(c);
        return NULL;
    }
    cip_identity id;
    if (cip_identity_parse(rep.data, rep.len, &id)) {
        c->vendor = id.vendor;
        gw_conn_log(x, GW_LOG_INFO, "connected to %s (%s %u.%u%s%s)", c->where, *id.name ? id.name : "controller",
                    id.major, id.minor, c->rlen ? ", path " : "", c->rlen ? gw_json_str(config, "path", "1,0") : "");
    } else {
        gw_conn_log(x, GW_LOG_INFO, "connected to %s", c->where);
    }
    read_status(c, false);
    if (c->lost) {
        gw_fail(err, GW_E_IO, 0, "%s: the controller stopped answering", c->where);
        stop(c);
        return NULL;
    }
    c->starting = false;
    return c;
}

/* ------------------------------------------------------------------ templates and tags */

static cip_template *find_tpl(cipc *c, bool by_handle, uint16_t key) {
    for (size_t i = 0; i < c->ntpl; i++)
        if (by_handle ? c->tpl[i]->handle == key : (c->tpl[i]->instance == key && key)) return c->tpl[i];
    return NULL;
}

/* Reads template `instance` (attributes, then Read Template). NULL when the controller refuses. */
static cip_template *load_tpl_at(cipc *c, uint16_t instance, int depth) {
    cip_template *have = find_tpl(c, false, instance);
    if (have) return have;
    if (c->ntpl >= MAX_TEMPLATES || c->lost || depth > CIP_MAX_DEPTH) return NULL;
    uint8_t attrs[] = {4, 0, 4, 0, 5, 0, 2, 0, 1, 0};
    cip_reply rep;
    if (class_request(c, CIP_GET_ATTRIBUTE_LIST, CLASS_TEMPLATE, instance, -1, attrs, sizeof attrs, &rep) || rep.status)
        return NULL;
    cip_template t;
    memset(&t, 0, sizeof t);
    t.instance = instance;
    if (!cip_template_attrs(rep.data, rep.len, &t)) {
        gw_conn_log(c->x, GW_LOG_WARN, "template %u: malformed attributes", instance);
        return NULL;
    }
    size_t total = t.def_words * 4 > 21 ? t.def_words * 4 - 21 : 0;
    uint8_t *buf = malloc(total + 1);
    size_t got = 0;
    for (int guard = 0; guard < 1000; guard++) {
        uint8_t q[6];
        uint32_t off = (uint32_t)got;
        size_t want = total > got ? total - got : 1;
        if (want > 0xFFFF) want = 0xFFFF;
        q[0] = (uint8_t)off, q[1] = (uint8_t)(off >> 8), q[2] = (uint8_t)(off >> 16), q[3] = (uint8_t)(off >> 24);
        q[4] = (uint8_t)want, q[5] = (uint8_t)(want >> 8);
        if (class_request(c, CIP_READ_TEMPLATE, CLASS_TEMPLATE, instance, -1, q, sizeof q, &rep) ||
            (rep.status != CIP_OK && rep.status != CIP_PARTIAL) || rep.len > total - got) {
            free(buf);
            return NULL;
        }
        memcpy(buf + got, rep.data, rep.len);
        got += rep.len;
        if (rep.status == CIP_OK || !rep.len) break;
    }
    const char *why = NULL;
    bool ok = cip_template_parse(buf, got, &t, &why);
    free(buf);
    if (!ok) {
        gw_conn_log(c->x, GW_LOG_WARN, "template %u: %s", instance, why);
        cip_template_free(&t);
        return NULL;
    }
    cip_template *keep = malloc(sizeof *keep);
    *keep = t;
    c->tpl = realloc(c->tpl, (c->ntpl + 1) * sizeof *c->tpl);
    c->tpl[c->ntpl++] = keep;
    /* the templates of nested structures too: a read of a member structure answers with its
     * handle only, which names no template instance */
    for (int i = 0; i < keep->nmembers && !c->lost; i++)
        if (keep->members[i].type & 0x8000) load_tpl_at(c, keep->members[i].type & 0x0FFF, depth + 1);
    return keep;
}

static cip_template *load_tpl(cipc *c, uint16_t instance) { return load_tpl_at(c, instance, 0); }

typedef struct {
    cipc *c;
    const char *prefix; /* "Program:Main." or "" */
} tag_ctx;

static void add_tag(void *p, const cip_symbol *s) {
    tag_ctx *t = p;
    cipc *c = t->c;
    if (c->ntags >= MAX_TAGS || !cip_symbol_user(s)) return;
    char *name = gw_printf("%s%s", t->prefix, s->name);
    char *key = strdup(name);
    for (char *q = key; *q; q++) *q = (char)tolower((unsigned char)*q);
    if (gw_map_has(c->tag_index, key)) {
        free(key);
        free(name);
        return;
    }
    if (!(c->ntags & (c->ntags - 1)) || !c->ntags)
        c->tags = realloc(c->tags, (c->ntags ? c->ntags * 2 : 64) * sizeof *c->tags);
    c->tags[c->ntags] = (tag){.name = name, .type = s->type, .dims = {s->dims[0], s->dims[1], s->dims[2]}};
    c->ntags++;
    gw_map_set(c->tag_index, key, (void *)(uintptr_t)c->ntags);
    free(key);
}

/* The tag list of the controller (prefix NULL) or of one program. false when it failed. */
static bool load_scope(cipc *c, const char *program) {
    uint8_t path[300], req[400];
    tag_ctx t = {.c = c, .prefix = ""};
    char *prefix = NULL;
    size_t pre = 0;
    if (program) {
        size_t n = strlen(program);
        if (n > 200) return false;
        path[0] = 0x91;
        path[1] = (uint8_t)n;
        memcpy(path + 2, program, n);
        pre = 2 + n;
        if (n & 1) path[pre++] = 0;
        prefix = gw_printf("%s.", program);
        t.prefix = prefix;
    }
    uint8_t attrs[] = {3, 0, 1, 0, 2, 0, 8, 0};
    uint32_t start = 0;
    bool ok = true;
    for (int guard = 0; guard < 100000; guard++) {
        size_t pl = pre + cip_logical_path(path + pre, CLASS_SYMBOL, start, -1);
        size_t n = cip_request(req, sizeof req, CIP_GET_INSTANCE_ATTRIBUTE_LIST, path, pl, attrs, sizeof attrs);
        cip_reply rep;
        if (!n || request(c, req, n, &rep) || (rep.status != CIP_OK && rep.status != CIP_PARTIAL)) {
            ok = false;
            break;
        }
        uint32_t last = start;
        const char *why = NULL;
        int got = cip_symbols_parse(rep.data, rep.len, add_tag, &t, &last, &why);
        if (got < 0) {
            gw_conn_log(c->x, GW_LOG_WARN, "tag list: %s", why);
            ok = false;
            break;
        }
        if (rep.status == CIP_OK || got == 0 || last + 1 <= start || c->ntags >= MAX_TAGS) break;
        start = last + 1;
    }
    free(prefix);
    return ok;
}

static bool load_tags(cipc *c) {
    if (c->tags_loaded) return true;
    free_tags(c);
    c->tag_index = gw_map_new();
    if (!load_scope(c, NULL)) return false;
    size_t controller = c->ntags;
    for (size_t i = 0; i < controller && !c->lost; i++)
        if (!strncmp(c->tags[i].name, "Program:", 8)) load_scope(c, c->tags[i].name);
    c->tags_loaded = !c->lost;
    gw_conn_log(c->x, GW_LOG_INFO, "tag list: %zu tags", c->ntags);
    return c->tags_loaded;
}

/* The template of a structure by its handle: from the cache, else by loading the tag list
 * and the templates of its structure tags until one has that handle. */
static const cip_template *lookup(void *p, bool by_handle, uint16_t key) {
    cipc *c = p;
    cip_template *t = find_tpl(c, by_handle, key);
    if (t) return t;
    if (!by_handle) return load_tpl(c, key);
    if (!load_tags(c)) return NULL;
    for (size_t i = 0; i < c->ntags && !c->lost; i++) {
        if (!cip_symbol_struct(c->tags[i].type)) continue;
        uint16_t inst = cip_symbol_template(c->tags[i].type);
        if (find_tpl(c, false, inst)) continue;
        cip_template *got = load_tpl(c, inst);
        if (got && got->handle == key) return got;
    }
    return find_tpl(c, true, key);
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

typedef struct {
    const char *address;
    cip_addr a;
    uint8_t req[CIP_MAX_EPATH + 8];
    size_t rlen;
    size_t expect; /* expected reply bytes */
} item;

static void remember(cipc *c, const char *address, uint16_t type, uint16_t handle, size_t size) {
    seen *s = gw_map_get(c->seen, address);
    if (!s) {
        if (gw_map_count(c->seen) >= 100000) return;
        s = calloc(1, sizeof *s);
        gw_map_set(c->seen, address, s);
    }
    s->type = type;
    s->handle = handle;
    s->size = size;
}

/* Decodes the Read Tag data (a copy: decoding may read templates) into v. */
static void set_value(cipc *c, gw_value *v, const item *it, const uint8_t *data, size_t n) {
    uint8_t *copy = malloc(n ? n : 1);
    memcpy(copy, data, n);
    char *why = NULL;
    uint16_t type = 0, handle = 0;
    cJSON *j = cip_decode(copy, n, it->a.count, it->a.has_count, it->a.bit, lookup, c, &type, &handle, &why);
    if (type) remember(c, it->address, type, handle, n);
    free(copy);
    if (!j) {
        bad(v, "%s", why ? why : "the value cannot be decoded");
        free(why);
        return;
    }
    gw_value_clear(v);
    const char *doubt = doubt_reason(c);
    gw_value_init(v, j, doubt ? GW_Q_UNCERTAIN : GW_Q_GOOD);
    if (doubt) v->status_detail = strdup(doubt);
}

static void status_bad(gw_value *v, const cip_reply *r) {
    char ext[24] = "";
    if (r->ext) snprintf(ext, sizeof ext, ", extended 0x%04X", r->ext);
    bad(v, "the controller refused the read: %s (status 0x%02X%s)", cip_status_text(r->status, r->ext), r->status, ext);
    v->refused = cip_no_such_tag(r->status, r->ext);
}

/* Read Tag Fragmented until the whole value is in. 0, ETIMEDOUT, ECONNABORTED or EBADMSG (r). */
static int read_fragmented(cipc *c, const item *it, uint8_t **out, size_t *len, cip_reply *r) {
    uint8_t req[CIP_MAX_EPATH + 16], data[6];
    *out = NULL;
    *len = 0;
    size_t cap = CIP_MAX_VALUE + 4, got = 0, head = 0;
    uint8_t *buf = malloc(cap);
    for (int guard = 0; guard < 10000; guard++) {
        uint32_t off = (uint32_t)(got > head ? got - head : 0);
        data[0] = (uint8_t)it->a.count, data[1] = (uint8_t)(it->a.count >> 8);
        data[2] = (uint8_t)off, data[3] = (uint8_t)(off >> 8), data[4] = (uint8_t)(off >> 16), data[5] = (uint8_t)(off >> 24);
        size_t n = cip_request(req, sizeof req, CIP_READ_TAG_FRAGMENTED, it->a.epath, it->a.eplen, data, sizeof data);
        int e = request(c, req, n, r);
        if (e) {
            free(buf);
            return e;
        }
        if (r->status != CIP_OK && r->status != CIP_PARTIAL) {
            free(buf);
            return EBADMSG;
        }
        /* each part repeats the type (2 bytes, 4 for a structure) */
        if (r->len < 2) break;
        size_t th = (r->data[0] | r->data[1] << 8) == CIP_STRUCT ? 4 : 2;
        if (r->len < th) break;
        if (!got) {
            memcpy(buf, r->data, th);
            got = head = th;
        }
        size_t part = r->len - th;
        if (part > cap - got) {
            free(buf);
            r->status = 0x15; /* too much data */
            r->ext = 0;
            return EBADMSG;
        }
        memcpy(buf + got, r->data + th, part);
        got += part;
        if (r->status == CIP_OK || !part) {
            *out = buf;
            *len = got;
            return 0;
        }
    }
    free(buf);
    r->status = 0x13;
    r->ext = 0;
    return EBADMSG;
}

/* One item alone: Read Tag, completed with fragments when it did not fit. */
static int read_one(cipc *c, item *it, gw_value *v) {
    cip_reply r;
    int e = request(c, it->req, it->rlen, &r);
    if (e == ECONNABORTED) return e;
    if (e == ETIMEDOUT) {
        bad(v, "the controller did not answer in time");
        return 0;
    }
    if (e) {
        bad(v, "the request is too large");
        return 0;
    }
    if (r.status == CIP_PARTIAL) {
        uint8_t *buf;
        size_t len;
        e = read_fragmented(c, it, &buf, &len, &r);
        if (e == ECONNABORTED) return e;
        if (!e) {
            set_value(c, v, it, buf, len);
            free(buf);
        } else if (e == ETIMEDOUT) {
            bad(v, "the controller did not answer in time");
        } else {
            status_bad(v, &r);
        }
        return 0;
    }
    if (r.status) status_bad(v, &r);
    else set_value(c, v, it, r.data, r.len);
    return 0;
}

static size_t expect_of(cipc *c, const item *it) {
    seen *s = gw_map_get(c->seen, it->address);
    if (s) return s->size + 4;
    return it->a.count > 1 ? (size_t)it->a.count * 4 + 8 : 64;
}

static bool read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    cipc *c = p;
    item *items = calloc(n ? n : 1, sizeof *items);
    for (size_t i = 0; i < n; i++) {
        char *why = NULL;
        items[i].address = addresses[i];
        if (!cip_parse_address(addresses[i], &items[i].a, &why)) {
            gw_invalid_address(err, addresses[i], "%s", why);
            free(why);
            free(items);
            return false;
        }
        uint8_t cnt[2] = {(uint8_t)items[i].a.count, (uint8_t)(items[i].a.count >> 8)};
        items[i].rlen = cip_request(items[i].req, sizeof items[i].req, CIP_READ_TAG, items[i].a.epath, items[i].a.eplen,
                                    cnt, 2);
        items[i].expect = expect_of(c, &items[i]);
    }
    read_status(c, false);
    if (c->lost) {
        free(items);
        return gw_fail(err, GW_E_IO, 0, "the connection to the controller was lost");
    }
    bool ok = true;
    const uint8_t **reqs = calloc(n ? n : 1, sizeof *reqs);
    size_t *lens = calloc(n ? n : 1, sizeof *lens);
    cip_reply *reps = calloc(n ? n : 1, sizeof *reps);
    uint8_t *msp = malloc(CIP_MAX_PACKET + 64);
    for (size_t i = 0; i < n && ok;) {
        /* the batch [i, j): requests and expected replies within max_packet */
        size_t j = i, rq = 8, rp = 8;
        while (j < n && j - i < 200) {
            size_t q = rq + 2 + items[j].rlen, r = rp + 2 + items[j].expect;
            if (j > i && (q > (size_t)c->max_packet || r > (size_t)c->max_packet)) break;
            rq = q;
            rp = r;
            j++;
        }
        if (j - i == 1) {
            if (read_one(c, &items[i], &out[i]) == ECONNABORTED) ok = false;
            i = j;
            continue;
        }
        int k = (int)(j - i);
        for (int m = 0; m < k; m++) {
            reqs[m] = items[i + (size_t)m].req;
            lens[m] = items[i + (size_t)m].rlen;
        }
        size_t mn = cip_msp_build(msp, CIP_MAX_PACKET + 64, reqs, lens, k);
        cip_reply r;
        int e = mn ? request(c, msp, mn, &r) : EMSGSIZE;
        const char *why = NULL;
        if (e == ECONNABORTED) {
            ok = false;
        } else if (e == ETIMEDOUT) {
            for (size_t m = i; m < j; m++) bad(&out[m], "the controller did not answer in time");
        } else if (!e && cip_msp_parse(&r, reps, k, &why)) {
            /* copy the replies out of the receive buffer: later requests reuse it */
            size_t total = r.len;
            uint8_t *copy = malloc(total ? total : 1);
            memcpy(copy, r.data, total);
            for (int m = 0; m < k; m++) reps[m].data = copy + (reps[m].data - r.data);
            for (int m = 0; m < k && ok; m++) {
                item *it = &items[i + (size_t)m];
                if (reps[m].status == CIP_PARTIAL) {
                    if (read_one(c, it, &out[i + (size_t)m]) == ECONNABORTED) ok = false;
                } else if (reps[m].status) {
                    status_bad(&out[i + (size_t)m], &reps[m]);
                } else {
                    set_value(c, &out[i + (size_t)m], it, reps[m].data, reps[m].len);
                }
            }
            free(copy);
        } else {
            /* the packet failed as a whole: one by one */
            for (size_t m = i; m < j && ok; m++)
                if (read_one(c, &items[m], &out[m]) == ECONNABORTED) ok = false;
        }
        i = j;
    }
    free(msp);
    free(reps);
    free(lens);
    free(reqs);
    free(items);
    return ok || gw_fail(err, GW_E_IO, 0, "the connection to the controller was lost");
}

/* ------------------------------------------------------------------ writes */

static bool write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    (void)options;
    cipc *c = p;
    item it = {.address = address};
    char *why = NULL;
    if (!cip_parse_address(address, &it.a, &why)) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    uint8_t cnt[2] = {(uint8_t)it.a.count, (uint8_t)(it.a.count >> 8)};
    it.rlen = cip_request(it.req, sizeof it.req, CIP_READ_TAG, it.a.epath, it.a.eplen, cnt, 2);
    /* the type: as reported before, else the suffix, else read the tag once */
    uint16_t type = 0, handle = 0;
    seen *s = gw_map_get(c->seen, address);
    if (s) {
        type = s->type;
        handle = s->handle;
    } else if (it.a.type == CIP_TYPE_STRING) {
        type = CIP_STRUCT;
        handle = CIP_STRING_HANDLE;
    } else if (it.a.type) {
        type = it.a.type;
    } else {
        gw_value probe;
        gw_value_init(&probe, NULL, GW_Q_BAD);
        int e = read_one(c, &it, &probe);
        bool got = !e && probe.quality != GW_Q_BAD;
        char *detail = probe.status_detail ? strdup(probe.status_detail) : NULL;
        gw_value_clear(&probe);
        if (e == ECONNABORTED) {
            free(detail);
            return gw_fail(err, GW_E_IO, 0, "the connection to the controller was lost");
        }
        s = gw_map_get(c->seen, address);
        if (!got || !s) {
            bool r = gw_fail(err, GW_E_IO, 0, "cannot learn the type of %s: %s", address, detail ? detail : "no reply");
            free(detail);
            return r;
        }
        free(detail);
        type = s->type;
        handle = s->handle;
    }
    uint8_t req[CIP_MAX_PACKET + 64], data[CIP_MAX_PACKET];
    size_t dlen = 0, n;
    if (it.a.bit >= 0) {
        int size = cip_type_size(type);
        if (!cip_type_integer(type) || size < 1 || it.a.bit >= size * 8)
            return gw_invalid_address(err, address, "bit %d of a %s", it.a.bit, cip_type_name(type));
        bool on;
        if (cJSON_IsBool(v->value)) on = cJSON_IsTrue(v->value);
        else if (cJSON_IsNumber(v->value) && (v->value->valuedouble == 0 || v->value->valuedouble == 1))
            on = v->value->valuedouble == 1;
        else return gw_fail(err, "invalid_request", 422, "a bit is true, false, 0 or 1");
        data[0] = (uint8_t)size;
        data[1] = 0;
        for (int i = 0; i < size; i++) {
            uint8_t m = it.a.bit / 8 == i ? (uint8_t)(1u << (it.a.bit % 8)) : 0;
            data[2 + i] = on ? m : 0;                     /* OR mask */
            data[2 + size + i] = on ? 0xFF : (uint8_t)~m; /* AND mask */
        }
        dlen = 2 + 2 * (size_t)size;
        n = cip_request(req, sizeof req, CIP_READ_MODIFY_WRITE, it.a.epath, it.a.eplen, data, dlen);
    } else {
        const cip_template *tpl = type == CIP_STRUCT ? lookup(c, true, handle) : NULL;
        if (!cip_encode(type, handle, tpl, it.a.count, it.a.has_count, v->value, data,
                        (size_t)c->max_packet - it.a.eplen - 8, &dlen, err))
            return false;
        n = cip_request(req, sizeof req, CIP_WRITE_TAG, it.a.epath, it.a.eplen, data, dlen);
    }
    if (!n) return gw_fail(err, "invalid_request", 422, "the write does not fit in one request (max_packet)");
    cip_reply r;
    int e = request(c, req, n, &r);
    if (e == ECONNABORTED) return gw_fail(err, GW_E_IO, 0, "the connection to the controller was lost");
    if (e == ETIMEDOUT) return gw_fail(err, GW_E_IO, 0, "the controller did not answer the write in time");
    if (e) return gw_fail(err, "invalid_request", 422, "the write does not fit in one request");
    if (r.status) {
        if (r.status == 0xFF && r.ext == 0x2107) free(gw_map_del(c->seen, address)); /* learn the type again */
        return gw_fail(err, GW_E_IO, 0, "the controller refused the write to %s: %s (status 0x%02X)", address,
                       cip_status_text(r.status, r.ext), r.status);
    }
    return true;
}

/* ------------------------------------------------------------------ browse */

typedef struct {
    const char *filter;
    size_t offset, limit, seen, kept;
} pager;

static bool want(pager *pg, const char *name) {
    if (pg->filter && *pg->filter && !(name && strcasestr(name, pg->filter))) return false;
    bool in = pg->seen >= pg->offset && pg->kept < pg->limit;
    pg->seen++;
    if (in) pg->kept++;
    return in;
}

static const char *ua_datatype(uint16_t atomic) {
    switch (atomic) {
    case CIP_BOOL: return "bool";
    case CIP_SINT: return "int8";
    case CIP_INT: return "int16";
    case CIP_DINT: return "int32";
    case CIP_LINT: return "int64";
    case CIP_USINT: return "uint8";
    case CIP_UINT: return "uint16";
    case CIP_UDINT:
    case CIP_DWORD: return "uint32";
    case CIP_ULINT: return "uint64";
    case CIP_REAL: return "float";
    case CIP_LREAL: return "double";
    default: return NULL;
    }
}

/* An item for a tag or member: type word (symbol or member type), array length or dims. */
static void type_item(cipc *c, cJSON *items, const char *addr, const char *name, uint16_t type, uint32_t elements,
                      int ndims, const uint32_t *dims) {
    bool st = (type & 0x8000) != 0;
    const cip_template *t = st ? lookup(c, false, type & 0x0FFF) : NULL;
    bool arr = elements > 0 || ndims > 0;
    bool str = t && t->string;
    const char *cls = arr ? "Array" : (st && !str) ? "Struct" : "Variable";
    const char *dt = arr ? NULL : str ? "string" : st ? NULL : ua_datatype(type & 0xFF);
    cJSON *it = gw_browse_item(addr, name, NULL, cls, dt, arr || (st && !str));
    char tn[96];
    const char *base = st ? (t ? t->name : "STRUCT") : cip_type_name(type & 0xFF);
    if (ndims > 0) {
        int k = snprintf(tn, sizeof tn, "%s[%u", base, dims[0]);
        for (int i = 1; i < ndims && k < (int)sizeof tn; i++) k += snprintf(tn + k, sizeof tn - (size_t)k, ",%u", dims[i]);
        if (k < (int)sizeof tn) snprintf(tn + k, sizeof tn - (size_t)k, "]");
    } else if (elements > 0) {
        snprintf(tn, sizeof tn, "%s[%u]", base, elements);
    } else {
        snprintf(tn, sizeof tn, "%s", base);
    }
    cJSON_AddStringToObject(it, "type", tn);
    cJSON_AddItemToArray(items, it);
}

static const tag *find_tag(cipc *c, const char *name, size_t n) {
    char key[300];
    if (n >= sizeof key) return NULL;
    for (size_t i = 0; i < n; i++) key[i] = (char)tolower((unsigned char)name[i]);
    key[n] = 0;
    uintptr_t ix = (uintptr_t)gw_map_get(c->tag_index, key);
    return ix ? &c->tags[ix - 1] : NULL;
}

static void list_scope(cipc *c, const char *program, cJSON *items, pager *pg) {
    size_t pl = program ? strlen(program) : 0;
    for (size_t i = 0; i < c->ntags; i++) {
        const tag *t = &c->tags[i];
        const char *short_name;
        if (program) {
            if (strncasecmp(t->name, program, pl) || t->name[pl] != '.') continue;
            short_name = t->name + pl + 1;
        } else {
            if (strchr(t->name, '.')) continue; /* program tags */
            short_name = t->name;
        }
        if (!want(pg, short_name)) continue;
        if (!program && !strncmp(t->name, "Program:", 8)) {
            cJSON_AddItemToArray(items, gw_browse_item(t->name, t->name, NULL, "Folder", NULL, true));
            continue;
        }
        int nd = cip_symbol_dims(t->type);
        type_item(c, items, t->name, short_name, t->type, 0, nd, t->dims);
    }
}

/* Walks "Tag.Member[2].Sub" to its type: the type word and the array length (member arrays) or
 * the dims (tag arrays) when the walked part is an array that was not indexed. */
static bool walk(cipc *c, const char *node, uint16_t *type, uint32_t *elements, int *ndims, uint32_t dims[3], char **why) {
    const char *p = node;
    if (!strncasecmp(p, "Program:", 8)) {
        const char *dot = strchr(p + 8, '.');
        if (!dot) return false;
        p = dot + 1;
    }
    size_t n = strcspn(p, ".[");
    const tag *t = find_tag(c, node, (size_t)(p - node) + n);
    if (!t) {
        *why = gw_printf("no tag %.*s", (int)((size_t)(p - node) + n), node);
        return false;
    }
    *type = t->type;
    *ndims = cip_symbol_dims(t->type);
    memcpy(dims, t->dims, sizeof t->dims);
    *elements = 0;
    p += n;
    for (int depth = 0; *p && depth < 32; depth++) {
        if (*p == '[') {
            const char *e = strchr(p, ']');
            if (!e) break;
            *ndims = 0;
            *elements = 0;
            p = e + 1;
            continue;
        }
        if (*p != '.') break;
        p++;
        n = strcspn(p, ".[");
        if (!(*type & 0x8000)) {
            *why = gw_printf("%s has no members", node);
            return false;
        }
        const cip_template *tp = lookup(c, false, *type & 0x0FFF);
        const cip_member *m = NULL;
        for (int i = 0; tp && i < tp->nmembers; i++)
            if (strlen(tp->members[i].name) == n && !strncasecmp(tp->members[i].name, p, n)) m = &tp->members[i];
        if (!m) {
            *why = gw_printf("no member %.*s", (int)n, p);
            return false;
        }
        *type = m->type;
        *elements = m->type == CIP_BOOL ? 0 : m->info;
        *ndims = 0;
        p += n;
    }
    return true;
}

static cJSON *browse_page(void *p, const char *node, const char *filter, size_t offset, size_t limit, size_t *total,
                          gw_err *err) {
    cipc *c = p;
    if (!load_tags(c)) {
        gw_fail(err, GW_E_IO, 0, "the controller did not return its tag list");
        return NULL;
    }
    pager pg = {.filter = filter, .offset = offset, .limit = limit};
    cJSON *items = cJSON_CreateArray();
    if (!node || !*node) {
        list_scope(c, NULL, items, &pg);
        *total = pg.seen;
        return items;
    }
    if (!strncasecmp(node, "Program:", 8) && !strchr(node, '.')) {
        list_scope(c, node, items, &pg);
        *total = pg.seen;
        return items;
    }
    uint16_t type;
    uint32_t elements, dims[3];
    int nd;
    char *why = NULL;
    if (!walk(c, node, &type, &elements, &nd, dims, &why)) {
        cJSON_Delete(items);
        gw_invalid_address(err, node, "%s", why ? why : "unknown tag");
        free(why);
        return NULL;
    }
    if (elements || nd) {
        /* the elements of an array, the last index fastest */
        int k = elements ? 1 : nd;
        uint32_t d[3] = {elements ? elements : dims[0], k > 1 ? dims[1] : 1, k > 2 ? dims[2] : 1};
        uint64_t count = 1;
        for (int i = 0; i < k; i++) count *= d[i];
        uint16_t etype = type;
        for (uint64_t i = 0; i < count; i++) {
            char label[64];
            uint64_t r = i;
            uint32_t idx[3] = {0, 0, 0};
            for (int j = k - 1; j >= 0; j--) {
                idx[j] = d[j] ? (uint32_t)(r % d[j]) : 0;
                r = d[j] ? r / d[j] : 0;
            }
            if (k == 1) snprintf(label, sizeof label, "[%u]", idx[0]);
            else if (k == 2) snprintf(label, sizeof label, "[%u,%u]", idx[0], idx[1]);
            else snprintf(label, sizeof label, "[%u,%u,%u]", idx[0], idx[1], idx[2]);
            if (!want(&pg, label)) {
                if (pg.kept >= pg.limit && !(filter && *filter)) {
                    pg.seen = (size_t)count; /* the rest only counts */
                    break;
                }
                continue;
            }
            char *addr = gw_printf("%s%s", node, label);
            type_item(c, items, addr, label, etype, 0, 0, NULL);
            free(addr);
        }
    } else if (type & 0x8000) {
        const cip_template *tp = lookup(c, false, type & 0x0FFF);
        for (int i = 0; tp && i < tp->nmembers; i++) {
            const cip_member *m = &tp->members[i];
            if (m->hidden || !want(&pg, m->name)) continue;
            char *addr = gw_printf("%s.%s", node, m->name);
            type_item(c, items, addr, m->name, m->type, m->type == CIP_BOOL ? 0 : m->info, 0, NULL);
            free(addr);
        }
    }
    *total = pg.seen;
    return items;
}

static cJSON *browse(void *p, const char *node, gw_err *err) {
    size_t total = 0;
    return browse_page(p, node, NULL, 0, SIZE_MAX, &total, err);
}

const gw_conn_kind gw_kind_cip = {
    .kind = "cip", .device = true, .plc_state = plc_state,
    .offline_queue_key = "max_queue",
    .offline_queue_default = 0,
    .check_config = check_config,
    .validate_address = validate_address,
    .start = start,
    .stop = stop,
    .read = read_values,
    .write = write_value,
    .browse = browse,
    .browse_page = browse_page,
};
