/* S7CommPlus transport and session (see gw_s7plus_conn.h).
 *
 * The plaintext the session exchanges is a stream of S7CommPlus frames. Without
 * TLS it is the data of the COTP DT frames; with TLS those carry TLS records and
 * the stream is what OpenSSL decrypts from them (memory BIOs: the TPKT and COTP
 * headers stay in clear, as on the PLC). s7p_unframe cuts replies off that stream,
 * so it does not matter how the PLC splits them over TPDUs or records.
 *
 * A reply that does not come within timeout_ms breaks the connection: the stream
 * position is unknown after that, and a late reply would be taken for the next one. */
#define _GNU_SOURCE
#include "gw_s7plus_conn.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "gw_util.h"

#define CLIENT_NAME "opcua-gateway" /* how the session introduces itself to the PLC */
#define S7_CIPHERS                                                                                                     \
    "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES256-GCM-SHA384:AES128-GCM-SHA256:AES256-GCM-SHA384:AES128-SHA256:"       \
    "AES256-SHA256"

struct s7p_conn {
    int fd;
    int timeout_ms;
    gw_conn_ctx *x;
    char *where;
    SSL_CTX *ctx;
    SSL *ssl;
    BIO *rbio, *wbio; /* owned by ssl */
    s7p_buf in;       /* received plaintext not yet taken as a reply */
    s7p_buf pdu;      /* the last reply */
    int version;      /* frame version of the session */
    int reply_version; /* of the last reply */
    uint32_t session;
    uint16_t seq;
    bool with_iid;
    uint32_t iid_read, iid_write;
    char device[128];
};

static void logf_(s7p_conn *c, gw_log_level l, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void logf_(s7p_conn *c, gw_log_level l, const char *fmt, ...) {
    if (!c->x) return;
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    gw_conn_log(c->x, l, "%s", b);
}

static const char *ssl_err(char *b, size_t n) {
    unsigned long e = ERR_get_error();
    if (!e) return "TLS failure";
    ERR_error_string_n(e, b, n);
    ERR_clear_error();
    return b;
}

/* ------------------------------------------------------------------ sockets */

static int remaining(int64_t deadline) {
    int64_t r = deadline - gw_mono_ms();
    return r < 0 ? 0 : r > 60000 ? 60000 : (int)r;
}

static bool io_fail(gw_err *err, const char *what) { return gw_fail(err, GW_E_IO, 0, "%s", what); }

static bool send_all(s7p_conn *c, const uint8_t *p, size_t n, int64_t deadline, gw_err *err) {
    while (n) {
        ssize_t k = send(c->fd, p, n, MSG_NOSIGNAL);
        if (k > 0) {
            p += k;
            n -= (size_t)k;
            continue;
        }
        if (k < 0 && errno == EINTR) continue;
        if (k < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pf = {.fd = c->fd, .events = POLLOUT};
            int t = remaining(deadline);
            if (!t || poll(&pf, 1, t) <= 0) return io_fail(err, "the PLC did not take the request in time");
            continue;
        }
        return gw_fail(err, GW_E_IO, 0, "sending to the PLC failed: %s", k < 0 ? strerror(errno) : "closed");
    }
    return true;
}

static bool recv_all(s7p_conn *c, uint8_t *p, size_t n, int64_t deadline, gw_err *err) {
    while (n) {
        ssize_t k = recv(c->fd, p, n, 0);
        if (k > 0) {
            p += k;
            n -= (size_t)k;
            continue;
        }
        if (k == 0) return io_fail(err, "the PLC closed the connection");
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            struct pollfd pf = {.fd = c->fd, .events = POLLIN};
            int t = remaining(deadline);
            if (!t) return io_fail(err, "the PLC did not answer in time");
            int r = poll(&pf, 1, t);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) return io_fail(err, "the PLC did not answer in time");
            continue;
        }
        return gw_fail(err, GW_E_IO, 0, "receiving from the PLC failed: %s", strerror(errno));
    }
    return true;
}

static bool tcp_connect(s7p_conn *c, const char *host, int port, int64_t deadline, gw_err *err) {
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *res = NULL;
    char ps[16];
    snprintf(ps, sizeof ps, "%d", port);
    int rc = getaddrinfo(host, ps, &hints, &res);
    if (rc) return gw_fail(err, GW_E_IO, 0, "cannot resolve %s: %s", host, gai_strerror(rc));
    int last = ECONNREFUSED;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        int fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, a->ai_protocol);
        if (fd < 0) {
            last = errno;
            continue;
        }
        if (connect(fd, a->ai_addr, a->ai_addrlen) && errno != EINPROGRESS) {
            last = errno;
            close(fd);
            continue;
        }
        struct pollfd pf = {.fd = fd, .events = POLLOUT};
        int t = remaining(deadline), soerr = 0;
        socklen_t sl = sizeof soerr;
        if (!t || poll(&pf, 1, t) <= 0) {
            last = ETIMEDOUT;
            close(fd);
            continue;
        }
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
        if (soerr) {
            last = soerr;
            close(fd);
            continue;
        }
        /* request/response with whole PDUs: Nagle only adds latency; keepalive finds a dead
         * peer in about 90 s instead of hours */
        int one = 1, idle = 60, intvl = 10, cnt = 3;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof intvl);
        setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof cnt);
        c->fd = fd;
        freeaddrinfo(res);
        return true;
    }
    freeaddrinfo(res);
    return gw_fail(err, GW_E_IO, 0, "cannot connect to %s: %s", c->where, strerror(last));
}

/* --------------------------------------------------------------- TPKT / COTP */

static bool send_tpkt(s7p_conn *c, const uint8_t *cotp, size_t hn, const uint8_t *data, size_t n, int64_t deadline,
                      gw_err *err) {
    size_t len = 4 + hn + n;
    if (len > 0xFFFF) return gw_fail(err, GW_E_IO, 0, "a request is too large for one TPKT");
    uint8_t h[4] = {3, 0, (uint8_t)(len >> 8), (uint8_t)len};
    return send_all(c, h, 4, deadline, err) && send_all(c, cotp, hn, deadline, err) &&
           (!n || send_all(c, data, n, deadline, err));
}

/* Data in COTP DT frames, split to stay well inside a TPKT. */
static bool send_dt(s7p_conn *c, const uint8_t *data, size_t n, int64_t deadline, gw_err *err) {
    do {
        size_t k = n > 16384 ? 16384 : n;
        uint8_t dt[3] = {2, 0xF0, (uint8_t)(k == n ? 0x80 : 0x00)};
        if (!send_tpkt(c, dt, 3, data, k, deadline, err)) return false;
        data += k;
        n -= k;
    } while (n);
    return true;
}

/* One TPDU; returns its COTP type and the data of a DT in out. */
static int recv_tpdu(s7p_conn *c, s7p_buf *out, int64_t deadline, gw_err *err) {
    uint8_t h[4];
    if (!recv_all(c, h, 4, deadline, err)) return -1;
    size_t len = (size_t)h[2] << 8 | h[3];
    if (h[0] != 3 || len < 7) return gw_fail(err, GW_E_IO, 0, "the PLC sent a malformed TPKT"), -1;
    uint8_t buf[65536];
    if (!recv_all(c, buf, len - 4, deadline, err)) return -1;
    size_t n = len - 4;
    uint8_t li = buf[0], type = buf[1];
    if ((size_t)li + 1 > n) return gw_fail(err, GW_E_IO, 0, "the PLC sent a malformed COTP header"), -1;
    if (type == 0xF0) {
        if (li != 2 || (buf[2] & 0x7F)) return gw_fail(err, GW_E_IO, 0, "the PLC sent an invalid COTP data frame"), -1;
        out->n = 0;
        s7p_put(out, buf + 3, n - 3);
        if (out->err) return gw_fail(err, GW_E_IO, 0, "out of memory"), -1;
    }
    return type;
}

static bool cotp_connect(s7p_conn *c, int64_t deadline, gw_err *err) {
    static const uint8_t TSAP[] = "SIMATIC-ROOT-HMI";
    uint8_t cr[64];
    size_t k = 0;
    cr[k++] = 0; /* length, below */
    cr[k++] = 0xE0;
    cr[k++] = 0, cr[k++] = 0;    /* destination reference */
    cr[k++] = 0, cr[k++] = 1;    /* source reference */
    cr[k++] = 0;                 /* class 0 */
    cr[k++] = 0xC1, cr[k++] = 2, cr[k++] = 0x06, cr[k++] = 0x00; /* calling TSAP */
    cr[k++] = 0xC2, cr[k++] = 16;
    memcpy(cr + k, TSAP, 16);
    k += 16;
    cr[k++] = 0xC0, cr[k++] = 1, cr[k++] = 0x0A; /* TPDU size 1024 */
    cr[0] = (uint8_t)(k - 1);
    if (!send_tpkt(c, cr, k, NULL, 0, deadline, err)) return false;
    s7p_buf ignored = {0};
    int t = recv_tpdu(c, &ignored, deadline, err);
    s7p_buf_free(&ignored);
    if (t < 0) return false;
    if (t != 0xD0)
        return gw_fail(err, GW_E_IO, 0, "%s refused the ISO connection (COTP 0x%02X): is it an S7-1200/1500?", c->where, t);
    return true;
}

/* ------------------------------------------------------------- the stream */

/* Pending TLS output into COTP DT frames. */
static bool tls_flush(s7p_conn *c, int64_t deadline, gw_err *err) {
    uint8_t b[16384];
    int n;
    while ((n = BIO_read(c->wbio, b, sizeof b)) > 0)
        if (!send_dt(c, b, (size_t)n, deadline, err)) return false;
    return true;
}

static bool send_frame(s7p_conn *c, const s7p_buf *f, int64_t deadline, gw_err *err) {
    if (f->err) return gw_fail(err, GW_E_IO, 0, "out of memory building a request");
    if (!c->ssl) return send_dt(c, f->p, f->n, deadline, err);
    int k = SSL_write(c->ssl, f->p, (int)f->n);
    char eb[160];
    if (k != (int)f->n) return gw_fail(err, GW_E_IO, 0, "TLS: %s", ssl_err(eb, sizeof eb));
    return tls_flush(c, deadline, err);
}

/* Read one TPDU and add its plaintext to the stream. */
static bool fill(s7p_conn *c, int64_t deadline, gw_err *err) {
    s7p_buf d = {0};
    int t = recv_tpdu(c, &d, deadline, err);
    bool ok = false;
    if (t < 0) goto done;
    if (t != 0xF0) {
        gw_fail(err, GW_E_IO, 0, t == 0x80 ? "the PLC disconnected (COTP DR)" : "the PLC sent COTP 0x%02X", t);
        goto done;
    }
    if (!c->ssl) {
        s7p_put(&c->in, d.p, d.n);
    } else {
        if (d.n && BIO_write(c->rbio, d.p, (int)d.n) != (int)d.n) {
            gw_fail(err, GW_E_IO, 0, "out of memory");
            goto done;
        }
        uint8_t b[16384];
        for (;;) {
            int k = SSL_read(c->ssl, b, sizeof b);
            if (k > 0) {
                s7p_put(&c->in, b, (size_t)k);
                continue;
            }
            int e = SSL_get_error(c->ssl, k);
            if (e == SSL_ERROR_WANT_READ) break;
            char eb[160];
            gw_fail(err, GW_E_IO, 0, e == SSL_ERROR_ZERO_RETURN ? "the PLC closed the TLS session" : "TLS: %s",
                    ssl_err(eb, sizeof eb));
            goto done;
        }
        /* a renegotiation or alert may want to send */
        if (!tls_flush(c, deadline, err)) goto done;
    }
    if (c->in.err) {
        gw_fail(err, GW_E_IO, 0, "out of memory");
        goto done;
    }
    ok = true;
done:
    s7p_buf_free(&d);
    return ok;
}

static void consume(s7p_buf *b, size_t n) {
    memmove(b->p, b->p + n, b->n - n);
    b->n -= n;
}

/* The next reply frame (all its fragments) into c->pdu; SystemEvents are checked and skipped. */
static bool recv_pdu(s7p_conn *c, int *version, int64_t deadline, gw_err *err) {
    int events = 0;
    for (;;) {
        size_t used = 0;
        const char *why = NULL;
        s7p_unframe_rc rc = s7p_unframe(c->in.p, c->in.n, &used, version, &c->pdu, &why);
        if (rc == S7P_BAD) return gw_fail(err, GW_E_IO, 0, "the PLC sent a malformed frame: %s", why);
        if (rc == S7P_NEED_MORE) {
            if (!fill(c, deadline, err)) return false;
            continue;
        }
        if (rc == S7P_EVENT) {
            int64_t rv = 0;
            int ev = s7p_system_event(c->pdu.p, c->pdu.n, &rv);
            consume(&c->in, used);
            if (ev > 0) return gw_fail(err, GW_E_IO, 0, "the PLC ended the session (SystemEvent %lld)", (long long)rv);
            if (ev < 0) return gw_fail(err, GW_E_IO, 0, "the PLC sent a malformed SystemEvent");
            if (++events > 16) return gw_fail(err, GW_E_IO, 0, "the PLC sent too many SystemEvents");
            continue;
        }
        consume(&c->in, used);
        return true;
    }
}

/* One request with explicit framing; the reply payload into reply. */
static bool exchange(s7p_conn *c, int version, uint16_t fn, uint32_t session, const s7p_buf *payload, bool iid,
                     s7p_buf *reply, uint16_t *rfn, int timeout_ms, gw_err *err) {
    uint16_t seq = c->seq++;
    bool reads = s7p_is_read_function(fn);
    int64_t id = iid && c->with_iid ? (int64_t)(reads ? c->iid_read : c->iid_write) : -1;
    s7p_buf f = {0};
    s7p_request(&f, version, fn, seq, session, s7p_request_flags(fn), payload->p, payload->n, id, s7p_integrity_tail(fn));
    if (payload->err) f.err = true;
    int64_t deadline = gw_mono_ms() + (timeout_ms > 0 ? timeout_ms : c->timeout_ms);
    bool ok = send_frame(c, &f, deadline, err);
    s7p_buf_free(&f);
    if (!ok) return false;
    if (id >= 0) {
        if (reads) c->iid_read++;
        else c->iid_write++;
    }
    for (int skipped = 0;; skipped++) {
        if (skipped > 16) return gw_fail(err, GW_E_IO, 0, "the PLC sent too many unexpected frames");
        int ver = 0;
        if (!recv_pdu(c, &ver, deadline, err)) return false;
        s7p_resp h;
        if (!s7p_resp_header(c->pdu.p, c->pdu.n, &h)) return gw_fail(err, GW_E_IO, 0, "the PLC sent a reply too short");
        c->reply_version = ver;
        /* V3 frames carry the HMAC of the legacy session-key authentication; CreateObject reports it */
        if (ver == S7P_V3 && fn != S7P_FN_CREATE_OBJECT)
            return gw_fail(err, GW_E_IO, 0, "the PLC sent a V3 frame (legacy session-key authentication), not supported");
        if (h.opcode == 0x33) continue; /* a notification: no subscriptions here, so drop it */
        if (h.seq != seq) {
            uint16_t behind = (uint16_t)(seq - h.seq);
            if (behind && behind < 0x8000) continue; /* a late reply to an earlier request */
            return gw_fail(err, GW_E_IO, 0, "the PLC answered request %u instead of %u", h.seq, seq);
        }
        if (h.opcode != 0x32 && h.opcode != 0x02)
            return gw_fail(err, GW_E_IO, 0, "the PLC sent opcode 0x%02X", h.opcode);
        if (h.function != fn && h.function != S7P_FN_ERROR)
            return gw_fail(err, GW_E_IO, 0, "the PLC answered function 0x%04X to 0x%04X", h.function, fn);
        reply->n = 0;
        s7p_put(reply, c->pdu.p + 10, c->pdu.n - 10);
        if (reply->err) return gw_fail(err, GW_E_IO, 0, "out of memory");
        if (rfn) *rfn = h.function;
        return true;
    }
}

bool s7p_call(s7p_conn *c, uint16_t fn, const s7p_buf *payload, s7p_buf *reply, uint16_t *rfn, int timeout_ms,
              gw_err *err) {
    return exchange(c, c->version, fn, c->session, payload, true, reply, rfn, timeout_ms, err);
}

/* ------------------------------------------------------------------- TLS */

static bool tls_start(s7p_conn *c, int64_t deadline, gw_err *err) {
    char eb[160];
    c->ctx = SSL_CTX_new(TLS_client_method());
    if (!c->ctx) return gw_fail(err, GW_E_IO, 0, "TLS: %s", ssl_err(eb, sizeof eb));
    SSL_CTX_set_min_proto_version(c->ctx, TLS1_2_VERSION);
    SSL_CTX_set_cipher_list(c->ctx, S7_CIPHERS);
    if (SSL_CTX_set1_groups_list(c->ctx, "X25519") != 1) ERR_clear_error(); /* else the defaults, which offer it */
    SSL_CTX_set_options(c->ctx, SSL_OP_NO_TICKET | SSL_OP_NO_ENCRYPT_THEN_MAC | SSL_OP_NO_EXTENDED_MASTER_SECRET);
    /* PLC certificates are self-signed by the TIA project; there is nothing to verify them against */
    SSL_CTX_set_verify(c->ctx, SSL_VERIFY_NONE, NULL);
    c->ssl = SSL_new(c->ctx);
    c->rbio = BIO_new(BIO_s_mem());
    c->wbio = BIO_new(BIO_s_mem());
    if (!c->ssl || !c->rbio || !c->wbio) {
        BIO_free(c->rbio);
        BIO_free(c->wbio);
        c->rbio = c->wbio = NULL;
        return gw_fail(err, GW_E_IO, 0, "TLS: out of memory");
    }
    SSL_set_bio(c->ssl, c->rbio, c->wbio);
    SSL_set_connect_state(c->ssl);
    for (;;) {
        int r = SSL_do_handshake(c->ssl);
        if (!tls_flush(c, deadline, err)) return false;
        if (r == 1) return true;
        if (SSL_get_error(c->ssl, r) != SSL_ERROR_WANT_READ)
            return gw_fail(err, GW_E_IO, 0, "TLS handshake failed: %s", ssl_err(eb, sizeof eb));
        s7p_buf d = {0};
        int t = recv_tpdu(c, &d, deadline, err);
        if (t != 0xF0) {
            s7p_buf_free(&d);
            if (t >= 0) gw_fail(err, GW_E_IO, 0, "TLS handshake failed: the PLC sent COTP 0x%02X", t);
            return false;
        }
        bool ok = !d.n || BIO_write(c->rbio, d.p, (int)d.n) == (int)d.n;
        s7p_buf_free(&d);
        if (!ok) return gw_fail(err, GW_E_IO, 0, "TLS: out of memory");
    }
}

/* ------------------------------------------------------------ the session */

static bool create_session(s7p_conn *c, bool tls, gw_err *err) {
    s7p_buf p = {0}, r = {0};
    s7p_build_create_object(&p, CLIENT_NAME);
    uint16_t fn = 0;
    bool ok = exchange(c, S7P_V1, S7P_FN_CREATE_OBJECT, 288, &p, false, &r, &fn, 0, err);
    c->version = c->reply_version;
    s7p_buf_free(&p);
    if (!ok) {
        s7p_buf_free(&r);
        return false;
    }
    s7p_created cr;
    const char *why = NULL;
    if (fn == S7P_FN_ERROR || !s7p_parse_create_object(r.p, r.n, &cr, &why)) {
        s7p_buf_free(&r);
        return gw_fail(err, GW_E_IO, 0, "%s refused the session: %s", c->where, why ? why : "error reply");
    }
    s7p_buf_free(&r);
    char rb[96];
    s7p_rv rv = s7p_return_value(cr.return_value);
    ok = false;
    if (!tls && (cr.fingerprint || cr.challenge || c->version == S7P_V3)) {
        gw_fail(err, GW_E_PERMANENT, 0,
                "%s wants the legacy session-key authentication, which this connector does not support: use TLS (set "
                "\"tls\": true, firmware S7-1500 V2.9+/S7-1200 V4.5+) or allow access without it on the PLC",
                c->where);
    } else if (!tls && c->version != S7P_V1) {
        gw_fail(err, GW_E_PERMANENT, 0, "%s answers with protocol V%d, which needs TLS: set \"tls\" to true or \"auto\"",
                c->where, c->version);
    } else if (!cr.ssv && rv.failed) {
        gw_fail(err, GW_E_IO, 0, "%s refused the session: %s", c->where, s7p_rv_text(rv, rb, sizeof rb));
    } else if (!cr.ssv) {
        gw_fail(err, GW_E_IO, 0, "%s sent no ServerSessionVersion", c->where);
    } else {
        c->session = cr.session;
        if (!s7p_paom(cr.ssv, cr.nssv, c->device, sizeof c->device)) c->device[0] = 0;
        if (tls) c->version = S7P_V2; /* a TLS session runs V2 whatever CreateObject came as */
        /* the setup echoes the ServerSessionVersion; always a V2 frame and without integrity id */
        s7p_buf sp = {0}, sr = {0};
        s7p_build_setup(&sp, c->session, cr.ssv, cr.nssv, c->version == S7P_V1);
        if (exchange(c, S7P_V2, S7P_FN_SET_MULTI, c->session, &sp, false, &sr, &fn, 0, err)) {
            s7p_rd rd = s7p_rd_init(sr.p, sr.n);
            uint64_t v = s7p_get_vlq64(&rd);
            if (fn == S7P_FN_ERROR || rd.err || v)
                gw_fail(err, GW_E_IO, 0, "%s refused the session setup: %s", c->where,
                        s7p_rv_text(s7p_return_value(v), rb, sizeof rb));
            else
                ok = true;
        }
        s7p_buf_free(&sp);
        s7p_buf_free(&sr);
    }
    s7p_created_free(&cr);
    if (ok && tls) {
        c->with_iid = true;
        c->iid_read = c->iid_write = 0;
    }
    return ok;
}

static bool gvs(s7p_conn *c, uint32_t address, s7p_buf *reply, gw_err *err) {
    s7p_buf p = {0};
    s7p_build_gvs(&p, c->session, address);
    uint16_t fn;
    bool ok = s7p_call(c, S7P_FN_GET_VAR_SUBSTREAMED, &p, reply, &fn, 0, err);
    s7p_buf_free(&p);
    if (ok && fn == S7P_FN_ERROR) reply->n = 0;
    return ok;
}

/* The protection level, or -1 when the PLC does not report it; false when the connection broke. */
static bool protection_level(s7p_conn *c, int64_t *level, gw_err *err) {
    s7p_buf r = {0};
    bool ok = gvs(c, 1842, &r, err);
    uint32_t l;
    *level = ok && r.n && s7p_parse_protection_level(r.p, r.n, &l) ? (int64_t)l : -1;
    s7p_buf_free(&r);
    return ok;
}

static bool legitimate(s7p_conn *c, const char *password, gw_err *err) {
    int64_t before;
    if (!protection_level(c, &before, err)) return false;
    if (before < 0)
        return gw_fail(err, GW_E_PERMANENT, 0, "%s does not report a protection level, so the password cannot be checked",
                       c->where);
    if (before <= 1) {
        logf_(c, GW_LOG_INFO, "the PLC grants full access without the password");
        return true;
    }
    int mode = s7p_legit_mode_of(c->device);
    if (mode < 0 || mode == S7P_LEGIT_NONE)
        return gw_fail(err, GW_E_PERMANENT, 0, "%s (\"%s\") has no password legitimation this connector knows", c->where,
                       c->device);
    s7p_buf ch = {0}, r = {0}, v = {0}, p = {0};
    bool ok = false;
    uint16_t fn = 0;
    if (!gvs(c, 303, &r, err)) goto done;
    if (!r.n || !s7p_parse_gvs_bytes(r.p, r.n, &ch) || ch.n < 20) {
        gw_fail(err, GW_E_IO, 0, "%s sent no legitimation challenge", c->where);
        goto done;
    }
    uint32_t address;
    if (mode == S7P_LEGIT_LEGACY) {
        uint8_t resp[20];
        s7p_legit_legacy(password, ch.p, ch.n, resp);
        s7p_pvalue_array(&v, S7P_DT_USINT, resp, 20);
        address = 304; /* ServerSessionResponse */
    } else {
        uint8_t oms[32];
        if (SSL_version(c->ssl) != TLS1_3_VERSION ||
            SSL_export_keying_material(c->ssl, oms, sizeof oms, "EXPERIMENTAL_OMS", 16, NULL, 0, 0) != 1) {
            gw_fail(err, GW_E_PERMANENT, 0, "%s: the password exchange of this firmware needs TLS 1.3", c->where);
            goto done;
        }
        s7p_buf enc = {0};
        if (!s7p_legit_new(password, ch.p, ch.n, oms, &enc)) {
            s7p_buf_free(&enc);
            gw_fail(err, GW_E_IO, 0, "cannot encrypt the legitimation");
            goto done;
        }
        s7p_put(&v, (uint8_t[]){0x00, S7P_DT_BLOB, 0x00}, 3);
        s7p_vlq32(&v, (uint32_t)enc.n);
        s7p_put(&v, enc.p, enc.n);
        s7p_buf_free(&enc);
        address = 1846; /* Legitimate */
    }
    s7p_build_set_variable(&p, c->session, address, v.p, v.n);
    if (!s7p_call(c, S7P_FN_SET_VARIABLE, &p, &r, &fn, 0, err)) goto done;
    if (fn == S7P_FN_ERROR || !r.n) {
        gw_fail(err, GW_E_PERMANENT, 0, "%s refused the legitimation", c->where);
        goto done;
    }
    s7p_rd rd = s7p_rd_init(r.p, r.n);
    s7p_rv rv = s7p_return_value(s7p_get_vlq64(&rd));
    char rb[96];
    if (rv.code == 22 || rv.code == -118 || (rv.source == 24 && rv.generic == 3)) {
        gw_fail(err, GW_E_PERMANENT, 0, "%s refused the password", c->where);
        goto done;
    }
    if (rd.err || (rv.raw & 0x8000)) {
        gw_fail(err, GW_E_PERMANENT, 0, "%s refused the legitimation: %s", c->where, s7p_rv_text(rv, rb, sizeof rb));
        goto done;
    }
    int64_t after;
    if (!protection_level(c, &after, err)) goto done;
    if (after < 0 || after >= before) {
        gw_fail(err, GW_E_PERMANENT, 0, "%s refused the password (protection level stays %lld)", c->where,
                (long long)before);
        goto done;
    }
    logf_(c, GW_LOG_INFO, "legitimated: protection level %lld -> %lld", (long long)before, (long long)after);
    ok = true;
done:
    s7p_buf_free(&ch);
    s7p_buf_free(&r);
    s7p_buf_free(&v);
    s7p_buf_free(&p);
    return ok;
}

void s7p_close(s7p_conn *c) {
    if (!c) return;
    if (c->ssl) SSL_free(c->ssl);
    if (c->ctx) SSL_CTX_free(c->ctx);
    if (c->fd >= 0) close(c->fd);
    s7p_buf_free(&c->in);
    s7p_buf_free(&c->pdu);
    free(c->where);
    free(c);
}

/* stage: 0 transport, 1 TLS (InitSSL and handshake), 2 session */
static s7p_conn *connect_once(const s7p_conn_opts *o, bool tls, int *stage, gw_err *err) {
    s7p_conn *c = calloc(1, sizeof *c);
    if (!c) return gw_fail(err, GW_E_IO, 0, "out of memory"), NULL;
    c->fd = -1;
    c->x = o->x;
    c->timeout_ms = o->timeout_ms;
    c->version = S7P_V1;
    c->where = gw_printf("%s:%d", o->host, o->port);
    int64_t deadline = gw_mono_ms() + o->timeout_ms;
    *stage = 0;
    if (!tcp_connect(c, o->host, o->port, deadline, err) || !cotp_connect(c, deadline, err)) goto fail;
    if (tls) {
        *stage = 1;
        s7p_buf p = {0}, r = {0};
        s7p_build_init_ssl(&p);
        uint16_t fn;
        bool ok = exchange(c, S7P_V1, S7P_FN_INIT_SSL, 0, &p, false, &r, &fn, 0, err);
        s7p_buf_free(&p);
        s7p_buf_free(&r);
        if (!ok || !tls_start(c, gw_mono_ms() + o->timeout_ms, err)) goto fail;
    }
    *stage = 2;
    if (!create_session(c, tls, err)) goto fail;
    if (o->password && *o->password && !legitimate(c, o->password, err)) goto fail;
    return c;
fail:
    s7p_close(c);
    return NULL;
}

s7p_conn *s7p_connect(const s7p_conn_opts *o, gw_err *err) {
    int stage = 0;
    bool pw = o->password && *o->password;
    if (o->tls == S7P_TLS_OFF) return connect_once(o, false, &stage, err);
    s7p_conn *c = connect_once(o, true, &stage, err);
    if (c || o->tls == S7P_TLS_ON || pw || stage != 1) return c;
    /* auto: a PLC without TLS drops the connection at InitSSL or the ClientHello. Without a
     * password nothing is lost by going on in clear; with one, never fall back. */
    s7p_conn tmp = {.x = o->x};
    logf_(&tmp, GW_LOG_INFO, "no TLS (%s); connecting without it", err->message ? err->message : "?");
    gw_err_clear(err);
    return connect_once(o, false, &stage, err);
}

bool s7p_conn_tls(const s7p_conn *c) { return c->ssl != NULL; }
int s7p_conn_version(const s7p_conn *c) { return c->version; }
const char *s7p_conn_device(const s7p_conn *c) { return c->device; }
