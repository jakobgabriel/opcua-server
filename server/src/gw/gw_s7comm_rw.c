/* S7comm client: read var (split, packed and pipelined) and write var. */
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

int s7ci_ack(const uint8_t *s7, size_t len, uint16_t ref, const uint8_t **par, size_t *plen, const uint8_t **data,
             size_t *dlen) {
    if (len < HDR_ACK || s7[0] != 0x32 || (s7[1] != 2 && s7[1] != 3) || s7ci_be16(s7 + 4) != ref) return S7C_E_PROTO;
    *plen = s7ci_be16(s7 + 6);
    *dlen = s7ci_be16(s7 + 8);
    if (HDR_ACK + *plen + *dlen > len) return S7C_E_PROTO;
    *par = s7 + HDR_ACK;
    *data = *par + *plen;
    if (s7[10] || s7[11]) return S7C_HDR | s7[10] << 8 | s7[11];
    return 0;
}

int s7c_parse_read(const uint8_t *s7, size_t len, uint16_t ref, s7c_part *parts, size_t n) {
    const uint8_t *p, *d;
    size_t plen, dlen;
    int rc = s7ci_ack(s7, len, ref, &p, &plen, &d, &dlen);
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
        int bytes = item_bytes(d[at + 1], s7ci_be16(d + at + 2));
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
    s7ci_put16(q + 4, (unsigned)amount);
    s7ci_put16(q + 6, db);
    q[8] = area;
    q[9] = (uint8_t)(addr >> 16), q[10] = (uint8_t)(addr >> 8), q[11] = (uint8_t)addr;
}

static int send_read(s7cli *c, request *r, const part_req *pr) {
    uint8_t req[HDR_JOB + 2 + 12 * S7C_MAX_ITEMS];
    size_t plen = 2 + 12 * r->n;
    r->ref = s7ci_next_ref(c);
    req[0] = 0x32, req[1] = 1, req[2] = 0, req[3] = 0;
    s7ci_put16(req + 4, r->ref);
    s7ci_put16(req + 6, (unsigned)plen);
    s7ci_put16(req + 8, 0);
    req[10] = 0x04, req[11] = (uint8_t)r->n;
    for (size_t k = 0; k < r->n; k++) {
        const part_req *q = &pr[r->first + k];
        put_item(req + 12 + 12 * k, q->wl, q->amount, q->db, q->area, q->addr);
    }
    return s7ci_send_pdu(c, req, HDR_JOB + plen);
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
        if ((rc = s7ci_recv_pdu(c, &len))) break;
        int ref = s7ci_reply_ref(c->rx, len);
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

int s7c_parse_write_items(const uint8_t *s7, size_t len, uint16_t ref, int *results, size_t n) {
    const uint8_t *p, *d;
    size_t plen, dlen;
    int rc = s7ci_ack(s7, len, ref, &p, &plen, &d, &dlen);
    if (rc < 0) return rc;
    for (size_t i = 0; i < n; i++) results[i] = rc;
    if (rc) return 0;
    if (plen < 2 || p[0] != 0x05 || p[1] != n || dlen < n) return S7C_E_PROTO;
    for (size_t i = 0; i < n; i++) results[i] = d[i] == 0xFF ? 0 : S7C_ITEM | d[i];
    return 0;
}

int s7c_parse_write(const uint8_t *s7, size_t len, uint16_t ref, size_t n) {
    int res[S7C_MAX_ITEMS];
    if (n > S7C_MAX_ITEMS) return S7C_E_PROTO;
    int rc = s7c_parse_write_items(s7, len, ref, res, n);
    for (size_t i = 0; !rc && i < n; i++)
        if (res[i]) return res[i];
    return rc;
}

/* The address of k units from off, and their data item (header and bytes) at d: its length. */
static int write_addr(const s7c_item *it, int off) {
    return it->wordlen == S7C_WL_BYTE ? (it->start + off) * 8 : it->start + off;
}

static size_t put_wdata(uint8_t *d, const s7c_item *it, int off, int k) {
    int ub = unit_bytes(it->wordlen), bytes = k * ub;
    d[0] = 0;
    if (it->wordlen == S7C_WL_BIT) d[1] = 0x03, s7ci_put16(d + 2, 1);
    else if (it->wordlen == S7C_WL_BYTE) d[1] = 0x04, s7ci_put16(d + 2, (unsigned)bytes * 8);
    else d[1] = 0x09, s7ci_put16(d + 2, (unsigned)bytes);
    memcpy(d + 4, it->data + (size_t)off * (size_t)ub, (size_t)bytes);
    return 4 + (size_t)bytes;
}

/* One write request: k units from off. */
static int send_write(s7cli *c, const s7c_item *it, int off, int k, uint16_t *ref) {
    uint8_t req[HDR_JOB + 14 + 4 + 1024];
    if (k * unit_bytes(it->wordlen) > 1024) return S7C_E_PROTO;
    *ref = s7ci_next_ref(c);
    req[0] = 0x32, req[1] = 1, req[2] = 0, req[3] = 0;
    s7ci_put16(req + 4, *ref);
    s7ci_put16(req + 6, 14);
    req[10] = 0x05, req[11] = 1;
    put_item(req + 12, it->wordlen, k, it->db, it->area, write_addr(it, off));
    size_t dl = put_wdata(req + HDR_JOB + 14, it, off, k);
    s7ci_put16(req + 8, (unsigned)dl);
    return s7ci_send_pdu(c, req, HDR_JOB + 14 + dl);
}

/* A write larger than a PDU goes out in parts, pipelined like reads: up to c->jobs in flight,
 * replies matched by PDU reference. After a part fails no further part is sent; the parts in
 * flight are still answered, and the first failure is returned. */
int s7c_write(s7cli *c, const s7c_item *it) {
    int per = it->wordlen == S7C_WL_BYTE ? c->pdu - HDR_JOB - 14 - 4 : 1;
    int total = it->wordlen == S7C_WL_BIT ? 1 : it->amount;
    uint16_t refs[MAX_JOBS];
    size_t inflight = 0;
    int off = 0, first = 0, rc = 0;
    while (off < total || inflight) {
        while (!first && inflight < (size_t)c->jobs && inflight < MAX_JOBS && off < total) {
            int k = total - off < per ? total - off : per;
            if ((rc = send_write(c, it, off, k, &refs[inflight]))) return rc;
            inflight++;
            off += k;
        }
        if (!inflight) break;
        size_t len;
        if ((rc = s7ci_recv_pdu(c, &len))) return rc;
        int ref = s7ci_reply_ref(c->rx, len);
        if (ref < 0) return S7C_E_PROTO;
        for (size_t i = 0; i < inflight; i++) {
            if (refs[i] != ref) continue;
            rc = s7c_parse_write(c->rx, len, refs[i], 1);
            if (rc < 0) return rc;
            if (rc && !first) first = rc;
            refs[i] = refs[--inflight];
            break;
        } /* no part with this reference: a late reply, dropped */
    }
    return first;
}

/* ------------------------------------------------------ write several items */

static size_t item_bytes_w(const s7c_item *it) {
    return it->wordlen == S7C_WL_BIT ? 1 : (size_t)it->amount * (size_t)unit_bytes(it->wordlen);
}

typedef struct {
    size_t first, n; /* into ord */
    uint16_t ref;
    bool done;
} wreq;

static int send_multi(s7cli *c, const s7c_item *items, const size_t *ord, wreq *r) {
    uint8_t req[HDR_JOB + 2048];
    size_t plen = 2 + 12 * r->n, dl = 0;
    r->ref = s7ci_next_ref(c);
    req[0] = 0x32, req[1] = 1, req[2] = 0, req[3] = 0;
    s7ci_put16(req + 4, r->ref);
    req[10] = 0x05, req[11] = (uint8_t)r->n;
    for (size_t j = 0; j < r->n; j++) {
        const s7c_item *it = &items[ord[r->first + j]];
        int k = it->wordlen == S7C_WL_BIT ? 1 : it->amount;
        put_item(req + HDR_JOB + 2 + 12 * j, it->wordlen, k, it->db, it->area, write_addr(it, 0));
        dl += put_wdata(req + HDR_JOB + plen + dl, it, 0, k);
        if (j + 1 < r->n && dl % 2) req[HDR_JOB + plen + dl++] = 0; /* fill byte between items */
    }
    s7ci_put16(req + 6, (unsigned)plen);
    s7ci_put16(req + 8, (unsigned)dl);
    return s7ci_send_pdu(c, req, HDR_JOB + plen + dl);
}

int s7c_write_multi(s7cli *c, s7c_item *items, size_t n) {
    size_t room = (size_t)c->pdu - HDR_JOB, nord = 0, nr = 0;
    size_t *ord = calloc(n ? n : 1, sizeof *ord);
    wreq *rq = calloc(n ? n : 1, sizeof *rq);
    if (!ord || !rq) return free(ord), free(rq), S7C_E_NOMEM;
    /* pack the items that fit one request alone; consecutive ones share a request */
    size_t used = 0;
    for (size_t i = 0; i < n; i++) {
        items[i].result = 0;
        size_t need = 12 + 4 + item_bytes_w(&items[i]) + 1;
        if (2 + need > room) continue; /* written on its own, in parts */
        if (!nr || rq[nr - 1].n == S7C_MAX_ITEMS || used + need > room) rq[nr++] = (wreq){.first = nord}, used = 2;
        rq[nr - 1].n++;
        used += need;
        ord[nord++] = i;
    }
    int rc = 0;
    size_t sent = 0, inflight = 0;
    while (!rc && (sent < nr || inflight)) {
        while (!rc && sent < nr && inflight < (size_t)c->jobs) rc = send_multi(c, items, ord, &rq[sent++]), inflight++;
        if (rc) break;
        size_t len;
        if ((rc = s7ci_recv_pdu(c, &len))) break;
        int ref = s7ci_reply_ref(c->rx, len);
        if (ref < 0) {
            rc = S7C_E_PROTO;
            break;
        }
        for (size_t k = 0; k < sent; k++) {
            if (rq[k].done || rq[k].ref != ref) continue;
            int res[S7C_MAX_ITEMS];
            rc = s7c_parse_write_items(c->rx, len, rq[k].ref, res, rq[k].n);
            for (size_t j = 0; !rc && j < rq[k].n; j++) items[ord[rq[k].first + j]].result = res[j];
            rq[k].done = true;
            inflight--;
            break;
        } /* no request with this reference: a late reply, dropped */
    }
    /* the items too large for one request */
    for (size_t i = 0, o = 0; !rc && i < n; i++) {
        if (o < nord && ord[o] == i) {
            o++;
            continue;
        }
        int r = s7c_write(c, &items[i]);
        if (r < 0) rc = r;
        else items[i].result = r;
    }
    free(ord), free(rq);
    return rc;
}

int s7c_exchange(s7cli *c, const uint8_t *req, size_t len, uint8_t *out, size_t cap, size_t *olen) {
    uint8_t b[2048];
    if (len < HDR_JOB || len > sizeof b || req[0] != 0x32) return S7C_E_PROTO;
    memcpy(b, req, len);
    s7ci_put16(b + 4, s7ci_next_ref(c));
    size_t rlen;
    int rc = s7ci_transact(c, b, len, &rlen);
    if (rc) return rc;
    if (rlen > cap) return S7C_E_ROOM;
    memcpy(out, c->rx, rlen);
    *olen = rlen;
    return 0;
}
