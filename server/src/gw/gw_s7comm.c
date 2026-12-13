/* S7comm client (see gw_s7comm.h). */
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

#define MAX_JOBS 8      /* parallel jobs we ask for and use at most */
#define MAX_FRAGMENTS 64 /* continuation requests of one user-data function */
#define HDR_JOB 10       /* S7 header of a job or user-data request */
#define HDR_ACK 12       /* S7 header of an acknowledgement (with error class and code) */

struct s7cli {
    int fd;
    int pdu, jobs, timeout_ms;
    uint16_t ref;
    uint8_t *rx;  /* reassembled S7 PDU */
    size_t rx_cap;
};

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static void put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static uint16_t next_ref(s7cli *c) {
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
    size_t n = be16(h + 2);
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
static int recv_pdu(s7cli *c, size_t *len) {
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

static int send_pdu(s7cli *c, const uint8_t *s7, size_t len) {
    uint8_t buf[7 + 2048];
    if (len > sizeof buf - 7) return S7C_E_PROTO;
    buf[0] = 3, buf[1] = 0;
    put16(buf + 2, (unsigned)(len + 7));
    buf[4] = 2, buf[5] = 0xF0, buf[6] = 0x80;
    memcpy(buf + 7, s7, len);
    return send_all(c->fd, buf, len + 7, now_ms() + c->timeout_ms);
}

/* The reference of a reply; -1 when it is no S7 PDU. */
static int reply_ref(const uint8_t *s7, size_t len) { return len >= HDR_JOB && s7[0] == 0x32 ? be16(s7 + 4) : -1; }

/* Send one request and wait for the reply with its reference (late replies are dropped). */
static int transact(s7cli *c, const uint8_t *req, size_t len, size_t *rlen) {
    int rc = send_pdu(c, req, len);
    if (rc) return rc;
    uint16_t ref = be16(req + 4);
    for (int i = 0; i < 64; i++) {
        if ((rc = recv_pdu(c, rlen))) return rc;
        int r = reply_ref(c->rx, *rlen);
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
    if (len < HDR_ACK || s7[0] != 0x32 || s7[1] != 3 || be16(s7 + 4) != ref) return S7C_E_PROTO;
    size_t plen = be16(s7 + 6), dlen = be16(s7 + 8);
    if (s7[10] || s7[11] || plen < 8 || HDR_ACK + plen + dlen > len) return S7C_E_PROTO;
    const uint8_t *p = s7 + HDR_ACK;
    if (p[0] != 0xF0) return S7C_E_PROTO;
    int calling = be16(p + 2), called = be16(p + 4);
    int j = calling < called ? calling : called;
    *jobs = j < 1 ? 1 : j > MAX_JOBS ? MAX_JOBS : j;
    *pdu = be16(p + 6);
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
    put16(cr + 16, local_tsap);
    put16(cr + 20, remote_tsap);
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
    put16(su + 4, next_ref(c));
    put16(su + 16, (unsigned)pdu_request);
    size_t rlen;
    rc = transact(c, su, sizeof su, &rlen);
    int pdu = 0, jobs = 1;
    if (!rc) rc = s7c_parse_setup(c->rx, rlen, be16(su + 4), &pdu, &jobs);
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

/* --------------------------------------------------------------- read var */

/* Bytes of a reply item with transport size ts and length field len; -1 when invalid. */
static int item_bytes(uint8_t ts, unsigned len) {
    switch (ts) {
    case 0x03: /* bit */
    case 0x07: /* real */
    case 0x09: /* octet string */
        return (int)len;
    case 0x04: /* byte/word/dword: length in bits */
    case 0x05: /* integer */
    case 0x06: /* dinteger */
        return len % 8 ? -1 : (int)(len / 8);
    default: return -1;
    }
}

static int ack_header(const uint8_t *s7, size_t len, uint16_t ref, const uint8_t **par, size_t *plen,
                      const uint8_t **data, size_t *dlen) {
    if (len < HDR_ACK || s7[0] != 0x32 || (s7[1] != 2 && s7[1] != 3) || be16(s7 + 4) != ref) return S7C_E_PROTO;
    *plen = be16(s7 + 6);
    *dlen = be16(s7 + 8);
    if (HDR_ACK + *plen + *dlen > len) return S7C_E_PROTO;
    *par = s7 + HDR_ACK;
    *data = *par + *plen;
    if (s7[10] || s7[11]) return S7C_HDR | s7[10] << 8 | s7[11];
    return 0;
}

int s7c_parse_read(const uint8_t *s7, size_t len, uint16_t ref, s7c_part *parts, size_t n) {
    const uint8_t *p, *d;
    size_t plen, dlen;
    int rc = ack_header(s7, len, ref, &p, &plen, &d, &dlen);
    if (rc < 0) return rc;
    if (rc > 0) {
        for (size_t i = 0; i < n; i++) parts[i].result = rc;
        return 0;
    }
    if (plen < 2 || p[0] != 0x04 || p[1] != n) return S7C_E_PROTO;
    size_t at = 0;
    for (size_t i = 0; i < n; i++) {
        bool last = i + 1 == n;
        if (at >= dlen) return S7C_E_PROTO;
        uint8_t ret = d[at];
        if (ret != 0xFF) { /* refused item: return code, transport size 0, length 0 */
            parts[i].result = S7C_ITEM | ret;
            if (dlen - at >= 4) at += 4;
            else if (last) at = dlen;
            else return S7C_E_PROTO;
            continue;
        }
        if (dlen - at < 4) return S7C_E_PROTO;
        int bytes = item_bytes(d[at + 1], be16(d + at + 2));
        if (bytes < 0 || bytes != parts[i].bytes || (size_t)bytes > dlen - at - 4) return S7C_E_PROTO;
        if (parts[i].bit && d[at + 1] != 0x03) return S7C_E_PROTO;
        memcpy(parts[i].data, d + at + 4, (size_t)bytes);
        parts[i].result = 0;
        at += 4 + (size_t)bytes;
        if (!last && bytes % 2) {
            if (at >= dlen) return S7C_E_PROTO;
            at++; /* fill byte */
        }
    }
    return 0;
}

typedef struct {
    uint8_t area, wl;
    uint16_t db;
    int addr, amount;
    size_t item;
} part_req;

typedef struct {
    size_t first, n; /* parts [first, first + n) */
    uint16_t ref;
    bool done;
} request;

static void put_item(uint8_t *q, uint8_t wl, int amount, uint16_t db, uint8_t area, int addr) {
    q[0] = 0x12, q[1] = 0x0A, q[2] = 0x10, q[3] = wl;
    put16(q + 4, (unsigned)amount);
    put16(q + 6, db);
    q[8] = area;
    q[9] = (uint8_t)(addr >> 16), q[10] = (uint8_t)(addr >> 8), q[11] = (uint8_t)addr;
}

static int send_read(s7cli *c, request *r, const part_req *pr) {
    uint8_t req[HDR_JOB + 2 + 12 * S7C_MAX_ITEMS];
    size_t plen = 2 + 12 * r->n;
    r->ref = next_ref(c);
    req[0] = 0x32, req[1] = 1, req[2] = 0, req[3] = 0;
    put16(req + 4, r->ref);
    put16(req + 6, (unsigned)plen);
    put16(req + 8, 0);
    req[10] = 0x04, req[11] = (uint8_t)r->n;
    for (size_t k = 0; k < r->n; k++) {
        const part_req *q = &pr[r->first + k];
        put_item(req + 12 + 12 * k, q->wl, q->amount, q->db, q->area, q->addr);
    }
    return send_pdu(c, req, HDR_JOB + plen);
}

static int unit_bytes(uint8_t wl) { return wl == S7C_WL_TIMER || wl == S7C_WL_COUNTER ? 2 : 1; }

int s7c_read(s7cli *c, s7c_item *items, size_t n) {
    /* parts: each fits one reply item */
    size_t cap = 0, np = 0;
    for (size_t i = 0; i < n; i++) {
        int ub = unit_bytes(items[i].wordlen), per = (c->pdu - 18) / ub;
        items[i].result = 0;
        cap += items[i].wordlen == S7C_WL_BIT ? 1 : (size_t)(items[i].amount + per - 1) / (size_t)per;
    }
    part_req *pr = calloc(cap ? cap : 1, sizeof *pr);
    s7c_part *pp = calloc(cap ? cap : 1, sizeof *pp);
    request *rq = calloc(cap ? cap : 1, sizeof *rq);
    if (!pr || !pp || !rq) {
        free(pr), free(pp), free(rq);
        return S7C_E_NOMEM;
    }
    for (size_t i = 0; i < n; i++) {
        s7c_item *it = &items[i];
        int ub = unit_bytes(it->wordlen), per = (c->pdu - 18) / ub;
        if (it->wordlen == S7C_WL_BIT) {
            pr[np] = (part_req){it->area, it->wordlen, it->db, it->start, 1, i};
            pp[np++] = (s7c_part){.data = it->data, .bytes = 1, .bit = true};
            continue;
        }
        for (int off = 0; off < it->amount; off += per) {
            int k = it->amount - off < per ? it->amount - off : per;
            int addr = it->wordlen == S7C_WL_BYTE ? (it->start + off) * 8 : it->start + off;
            pr[np] = (part_req){it->area, it->wordlen, it->db, addr, k, i};
            pp[np++] = (s7c_part){.data = it->data + (size_t)off * (size_t)ub, .bytes = k * ub};
        }
    }
    /* requests: as many parts as request and reply hold */
    size_t nr = 0;
    for (size_t i = 0; i < np;) {
        size_t j = i;
        int req = HDR_JOB + 2, resp = HDR_ACK + 2;
        for (; j < np && j - i < S7C_MAX_ITEMS; j++) {
            int b = pp[j].bytes + 4 + (pp[j].bytes & 1);
            if (j > i && (req + 12 > c->pdu || resp + b > c->pdu)) break;
            req += 12;
            resp += b;
        }
        rq[nr++] = (request){.first = i, .n = j - i};
        i = j;
    }
    /* pipelined: up to c->jobs requests in flight */
    int rc = 0;
    size_t next = 0, done = 0, inflight = 0;
    while (done < nr && !rc) {
        while (!rc && inflight < (size_t)c->jobs && next < nr) {
            rc = send_read(c, &rq[next++], pr);
            inflight++;
        }
        if (rc) break;
        size_t len;
        if ((rc = recv_pdu(c, &len))) break;
        int ref = reply_ref(c->rx, len);
        if (ref < 0) {
            rc = S7C_E_PROTO;
            break;
        }
        for (size_t k = 0; k < next; k++) {
            if (rq[k].done || rq[k].ref != ref) continue;
            rc = s7c_parse_read(c->rx, len, rq[k].ref, pp + rq[k].first, rq[k].n);
            rq[k].done = true;
            done++;
            inflight--;
            break;
        } /* no request with this reference: a late reply, dropped */
    }
    if (!rc)
        for (size_t k = 0; k < np; k++)
            if (pp[k].result && !items[pr[k].item].result) items[pr[k].item].result = pp[k].result;
    free(pr), free(pp), free(rq);
    return rc;
}

/* -------------------------------------------------------------- write var */

int s7c_parse_write(const uint8_t *s7, size_t len, uint16_t ref, size_t n) {
    const uint8_t *p, *d;
    size_t plen, dlen;
    int rc = ack_header(s7, len, ref, &p, &plen, &d, &dlen);
    if (rc) return rc;
    if (plen < 2 || p[0] != 0x05 || p[1] != n || dlen < n) return S7C_E_PROTO;
    for (size_t i = 0; i < n; i++)
        if (d[i] != 0xFF) return S7C_ITEM | d[i];
    return 0;
}

int s7c_write(s7cli *c, const s7c_item *it) {
    int ub = unit_bytes(it->wordlen);
    int per = it->wordlen == S7C_WL_BYTE ? c->pdu - HDR_JOB - 14 - 4 : 1;
    int total = it->wordlen == S7C_WL_BIT ? 1 : it->amount;
    for (int off = 0; off < total; off += per) {
        int k = total - off < per ? total - off : per, bytes = k * ub;
        uint8_t req[HDR_JOB + 14 + 4 + 1024];
        if (bytes > 1024) return S7C_E_PROTO;
        uint16_t ref = next_ref(c);
        req[0] = 0x32, req[1] = 1, req[2] = 0, req[3] = 0;
        put16(req + 4, ref);
        put16(req + 6, 14);
        put16(req + 8, (unsigned)(4 + bytes));
        req[10] = 0x05, req[11] = 1;
        int addr = it->wordlen == S7C_WL_BYTE ? (it->start + off) * 8 : it->start + off;
        put_item(req + 12, it->wordlen, k, it->db, it->area, addr);
        uint8_t *d = req + HDR_JOB + 14;
        d[0] = 0;
        if (it->wordlen == S7C_WL_BIT) d[1] = 0x03, put16(d + 2, 1);
        else if (it->wordlen == S7C_WL_BYTE) d[1] = 0x04, put16(d + 2, (unsigned)bytes * 8);
        else d[1] = 0x09, put16(d + 2, (unsigned)bytes);
        memcpy(d + 4, it->data + (size_t)off * (size_t)ub, (size_t)bytes);
        size_t rlen;
        int rc = transact(c, req, HDR_JOB + 14 + 4 + (size_t)bytes, &rlen);
        if (!rc) rc = s7c_parse_write(c->rx, rlen, ref, 1);
        if (rc) return rc;
    }
    return 0;
}

/* -------------------------------------------------------------- user data */

int s7c_parse_userdata(const uint8_t *s7, size_t len, uint16_t ref, uint8_t group, uint8_t sub, const uint8_t **payload,
                       size_t *plen_out, bool *more, uint8_t *seq) {
    if (len < HDR_JOB || s7[0] != 0x32 || s7[1] != 7 || be16(s7 + 4) != ref) return S7C_E_PROTO;
    size_t plen = be16(s7 + 6), dlen = be16(s7 + 8);
    if (HDR_JOB + plen + dlen > len || plen < 12) return S7C_E_PROTO;
    const uint8_t *p = s7 + HDR_JOB, *d = p + plen;
    if (p[0] != 0 || p[1] != 1 || p[2] != 0x12 || p[3] < 8 || p[5] != (0x80 | group) || p[6] != sub) return S7C_E_PROTO;
    *seq = p[7];
    *more = p[9] != 0;
    unsigned err = be16(p + 10);
    if (err) return S7C_HDR | (int)err;
    if (dlen < 4) return S7C_E_PROTO;
    if (d[0] != 0xFF) return S7C_ITEM | d[0];
    size_t n = be16(d + 2);
    if (n > dlen - 4) return S7C_E_PROTO;
    *payload = d + 4;
    *plen_out = n;
    return 0;
}

/* A user-data function with its continuations; the payloads, concatenated, into out. */
static int userdata(s7cli *c, uint8_t group, uint8_t sub, const uint8_t *arg, size_t alen, uint8_t *out, size_t cap,
                    size_t *len) {
    uint8_t req[HDR_JOB + 12 + 4 + 32];
    if (alen > 32) return S7C_E_PROTO;
    *len = 0;
    uint8_t seq = 0;
    for (int frag = 0; frag < MAX_FRAGMENTS; frag++) {
        uint16_t ref = next_ref(c);
        size_t plen, dlen;
        req[0] = 0x32, req[1] = 7, req[2] = 0, req[3] = 0;
        put16(req + 4, ref);
        uint8_t *p = req + HDR_JOB;
        if (!frag) {
            plen = 8, dlen = 4 + alen;
            memcpy(p, (uint8_t[]){0, 1, 0x12, 4, 0x11, (uint8_t)(0x40 | group), sub, 0}, 8);
            p[8] = 0xFF, p[9] = 0x09;
            put16(p + 10, (unsigned)alen);
            memcpy(p + 12, arg, alen);
        } else {
            plen = 12, dlen = 4;
            memcpy(p, (uint8_t[]){0, 1, 0x12, 8, 0x12, (uint8_t)(0x40 | group), sub, seq, 0, 0, 0, 0}, 12);
            memcpy(p + 12, (uint8_t[]){0x0A, 0, 0, 0}, 4);
        }
        put16(req + 6, (unsigned)plen);
        put16(req + 8, (unsigned)dlen);
        size_t rlen;
        int rc = transact(c, req, HDR_JOB + plen + dlen, &rlen);
        const uint8_t *pl;
        size_t n;
        bool more;
        if (!rc) rc = s7c_parse_userdata(c->rx, rlen, ref, group, sub, &pl, &n, &more, &seq);
        if (rc) return rc;
        if (*len + n > cap) return S7C_E_PROTO;
        memcpy(out + *len, pl, n);
        *len += n;
        if (!more) return 0;
    }
    return S7C_E_PROTO;
}

int s7c_szl(s7cli *c, uint16_t id, uint16_t index, uint8_t *out, size_t cap, size_t *len) {
    uint8_t a[4];
    put16(a, id);
    put16(a + 2, index);
    return userdata(c, 4, 1, a, 4, out, cap, len);
}

int s7c_parse_cpu_state(const uint8_t *szl, size_t len) {
    if (len < 12) return S7C_CPU_UNKNOWN;
    uint8_t mode = szl[8 + 3];
    return mode == 0x08 ? S7C_CPU_RUN : mode == 0x03 || mode == 0x04 ? S7C_CPU_STOP : S7C_CPU_UNKNOWN;
}

int s7c_cpu_state(s7cli *c, int *state) {
    uint8_t b[256];
    size_t n;
    int rc = s7c_szl(c, 0x0424, 0, b, sizeof b, &n);
    *state = rc ? S7C_CPU_UNKNOWN : s7c_parse_cpu_state(b, n);
    return rc;
}

static void copy_text(char *dst, size_t cap, const uint8_t *src, size_t n) {
    if (n > cap - 1) n = cap - 1;
    size_t k = 0;
    for (; k < n && src[k]; k++) dst[k] = src[k] >= 0x20 && src[k] < 0x7F ? (char)src[k] : ' ';
    dst[k] = 0;
}

void s7c_parse_cpu_info(const uint8_t *s1c, size_t l1c, const uint8_t *s11, size_t l11, s7c_cpu_info *info) {
    memset(info, 0, sizeof *info);
    info->fw[0] = info->fw[1] = info->fw[2] = -1;
    /* SZL 0x001C: records of entry length, each a WORD index and a name */
    if (s1c && l1c >= 8) {
        size_t el = be16(s1c + 4), cnt = be16(s1c + 6);
        for (size_t i = 0; el >= 4 && i < cnt && 8 + (i + 1) * el <= l1c; i++) {
            const uint8_t *r = s1c + 8 + i * el;
            switch (be16(r)) {
            case 1: copy_text(info->as_name, sizeof info->as_name, r + 2, el - 2); break;
            case 2: copy_text(info->module_name, sizeof info->module_name, r + 2, el - 2); break;
            case 5: copy_text(info->serial_number, sizeof info->serial_number, r + 2, el - 2); break;
            case 7: copy_text(info->module_type, sizeof info->module_type, r + 2, el - 2); break;
            }
        }
    }
    /* SZL 0x0011: the first record holds the order code; the last three bytes are the firmware */
    if (s11 && l11 >= 8) {
        size_t el = be16(s11 + 4), cnt = be16(s11 + 6);
        if (el >= 22 && cnt >= 1 && 8 + el <= l11) copy_text(info->order_code, sizeof info->order_code, s11 + 10, 20);
        if (cnt >= 1 && el >= 3 && 8 + cnt * el <= l11) {
            const uint8_t *e = s11 + 8 + cnt * el;
            info->fw[0] = e[-3], info->fw[1] = e[-2], info->fw[2] = e[-1];
        }
    }
}

int s7c_get_cpu_info(s7cli *c, s7c_cpu_info *info) {
    uint8_t a[1024], b[1024];
    size_t na = 0, nb = 0;
    int ra = s7c_szl(c, 0x001C, 0, a, sizeof a, &na);
    if (ra < 0) return ra;
    int rb = s7c_szl(c, 0x0011, 0, b, sizeof b, &nb);
    if (rb < 0) return rb;
    s7c_parse_cpu_info(ra ? NULL : a, na, rb ? NULL : b, nb, info);
    return ra && rb ? ra : 0;
}

int s7c_list_dbs(s7cli *c, uint16_t *list, size_t cap, size_t *count) {
    size_t blen = cap * 4 + 4;
    uint8_t *b = malloc(blen);
    if (!b) return S7C_E_NOMEM;
    size_t n;
    int rc = userdata(c, 3, 2, (const uint8_t[]){0x30, 0x41}, 2, b, blen, &n);
    *count = 0;
    if (!rc)
        for (size_t i = 0; i + 4 <= n && *count < cap; i += 4) list[(*count)++] = be16(b + i);
    free(b);
    return rc;
}

int s7c_db_size(s7cli *c, int db, int *mc7_size) {
    if (db < 0 || db > 99999) return S7C_R_RANGE;
    uint8_t a[8] = {0x30, 0x41};
    char digits[6];
    snprintf(digits, sizeof digits, "%05d", db);
    memcpy(a + 2, digits, 5);
    a[7] = 0x41;
    uint8_t b[512];
    size_t n;
    int rc = userdata(c, 3, 3, a, sizeof a, b, sizeof b, &n);
    if (rc) return rc;
    if (n < 42) return S7C_E_PROTO;
    *mc7_size = be16(b + 40);
    return 0;
}

int s7c_password(s7cli *c, const char *password) {
    uint8_t pw[8];
    size_t n = strnlen(password, 8);
    memset(pw, ' ', sizeof pw);
    memcpy(pw, password, n);
    pw[0] ^= 0x55;
    pw[1] ^= 0x55;
    for (int i = 2; i < 8; i++) pw[i] = (uint8_t)(pw[i] ^ 0x55 ^ pw[i - 2]);
    uint8_t b[64];
    size_t len;
    int rc = userdata(c, 5, 1, pw, sizeof pw, b, sizeof b, &len);
    return rc == S7C_R_MISSING ? 0 : rc; /* the answer carries no data */
}

/* ------------------------------------------------------------------ text */

const char *s7c_strerror(int code, char *buf, size_t len) {
    switch (code) {
    case 0: return "ok";
    case S7C_E_TIMEOUT: return "the PLC did not answer in time";
    case S7C_E_IO: return "the connection to the PLC broke";
    case S7C_E_PROTO: return "the PLC sent an invalid answer";
    case S7C_E_CONNECT: return "cannot connect";
    case S7C_E_REFUSED: return "the PLC refused the connection (check rack and slot, or the TSAPs)";
    case S7C_E_NOMEM: return "out of memory";
    case S7C_R_HW_FAULT: return "hardware fault in the PLC";
    case S7C_R_ACCESS: return "access to the object is not allowed";
    case S7C_R_RANGE: return "the address is outside the area or data block";
    case S7C_R_TYPE: return "the data type is not supported";
    case S7C_R_SIZE: return "the data type or size does not match";
    case S7C_R_MISSING: return "the PLC does not have this object";
    }
    if (code & S7C_HDR)
        snprintf(buf, len, "the PLC refused the request (error class 0x%02x, code 0x%02x)", (code >> 8) & 0xFF,
                 code & 0xFF);
    else if (code & S7C_ITEM)
        snprintf(buf, len, "the PLC refused the item (return code 0x%02x)", code & 0xFF);
    else
        snprintf(buf, len, "S7 error %d", code);
    return buf;
}
