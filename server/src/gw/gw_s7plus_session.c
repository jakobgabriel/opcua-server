/* S7CommPlus session (gw_s7plus_conn.h): create the session, legitimate with the password,
 * connect (with TLS first where the PLC offers it) and close. */
#define _GNU_SOURCE
#include "gw_s7plus_conn.h"

#include <openssl/err.h>
#include <openssl/ssl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gw_util.h"
#include "gw_s7plus_conn_int.h"

/* ------------------------------------------------------------ the session */

static bool create_session(s7p_conn *c, bool tls, gw_err *err) {
    s7p_buf p = {0}, r = {0};
    s7p_build_create_object(&p, CLIENT_NAME);
    uint16_t fn = 0;
    bool ok = s7pc_exchange(c, S7P_V1, S7P_FN_CREATE_OBJECT, 288, &p, false, &r, &fn, 0, err);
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
        if (s7pc_exchange(c, S7P_V2, S7P_FN_SET_MULTI, c->session, &sp, false, &sr, &fn, 0, err)) {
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
        s7pc_logf_(c, GW_LOG_INFO, "the PLC grants full access without the password");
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
    s7pc_logf_(c, GW_LOG_INFO, "legitimated: protection level %lld -> %lld", (long long)before, (long long)after);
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
    if (!s7pc_tcp_connect(c, o->host, o->port, deadline, err) || !s7pc_cotp_connect(c, deadline, err)) goto fail;
    if (tls) {
        *stage = 1;
        s7p_buf p = {0}, r = {0};
        s7p_build_init_ssl(&p);
        uint16_t fn;
        bool ok = s7pc_exchange(c, S7P_V1, S7P_FN_INIT_SSL, 0, &p, false, &r, &fn, 0, err);
        s7p_buf_free(&p);
        s7p_buf_free(&r);
        if (!ok || !s7pc_tls_start(c, gw_mono_ms() + o->timeout_ms, err)) goto fail;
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
    s7pc_logf_(&tmp, GW_LOG_INFO, "no TLS (%s); connecting without it", err->message ? err->message : "?");
    gw_err_clear(err);
    return connect_once(o, false, &stage, err);
}

bool s7p_conn_tls(const s7p_conn *c) { return c->ssl != NULL; }
int s7p_conn_version(const s7p_conn *c) { return c->version; }
const char *s7p_conn_device(const s7p_conn *c) { return c->device; }
