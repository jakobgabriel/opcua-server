/* S7CommPlus codec: frames (TPKT/COTP/S7CommPlus, integrity) and the requests the client
 * sends. */
#define _GNU_SOURCE
#include "gw_s7plus.h"

#include <ctype.h>
#include <math.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "gw_s7.h"
#include "gw_util.h"
#include "gw_s7plus_int.h"

/* ================================================================= frames */

uint8_t s7p_request_flags(uint16_t fn) {
    switch (fn) {
    case S7P_FN_DELETE_OBJECT:
    case S7P_FN_EXPLORE:
    case S7P_FN_GET_MULTI:
    case S7P_FN_GET_VAR_SUBSTREAMED:
    case S7P_FN_SET_MULTI:
    case S7P_FN_SET_VARIABLE: return 0x34;
    case S7P_FN_INIT_SSL: return 0x30;
    default: return 0x36;
    }
}

bool s7p_is_read_function(uint16_t fn) {
    return fn == S7P_FN_GET_MULTI || fn == S7P_FN_EXPLORE || fn == S7P_FN_GET_VAR_SUBSTREAMED || fn == 0x0524 ||
           fn == 0x04FC || fn == 0x0590;
}

size_t s7p_integrity_tail(uint16_t fn) { return fn == S7P_FN_EXPLORE ? 5 : 4; }

void s7p_request(s7p_buf *out, int version, uint16_t fn, uint16_t seq, uint32_t session, uint8_t flags,
                 const uint8_t *payload, size_t n, int64_t iid, size_t tail) {
    s7p_buf d = {0};
    s7p_u8(&d, 0x31);
    s7p_u16(&d, 0);
    s7p_u16(&d, fn);
    s7p_u16(&d, 0);
    s7p_u16(&d, seq);
    s7p_u32(&d, session);
    s7p_u8(&d, flags);
    if (iid >= 0) {
        /* the integrity id goes before the payload's trailing fill bytes */
        size_t at = n >= tail ? n - tail : 0;
        s7p_put(&d, payload, at);
        s7p_vlq32(&d, (uint32_t)iid);
        s7p_put(&d, payload + at, n - at);
    } else {
        s7p_put(&d, payload, n);
    }
    if (d.err || d.n > 0xFFFF) {
        out->err = true;
    } else {
        s7p_u8(out, 0x72);
        s7p_u8(out, (uint8_t)version);
        s7p_u16(out, (uint16_t)d.n);
        s7p_put(out, d.p, d.n);
        s7p_u8(out, 0x72);
        s7p_u8(out, (uint8_t)version);
        s7p_u16(out, 0);
    }
    s7p_buf_free(&d);
}

/* One pass over the stream; copies the data into out when it is not NULL. */
static s7p_unframe_rc unframe(const uint8_t *s, size_t n, size_t *used, int *version, s7p_buf *out, const char **why) {
    size_t off = 0, total = 0, frags = 0, events = 0;
    int ver = -1;
    for (;;) {
        if (n - off < 4) return S7P_NEED_MORE;
        if (s[off] != 0x72) return *why = "a frame does not start with 0x72", S7P_BAD;
        int v = s[off + 1];
        size_t len = (size_t)s[off + 2] << 8 | s[off + 3];
        if (v == S7P_SYSTEM_EVENT) {
            if (n - off - 4 < len) return S7P_NEED_MORE;
            if (!frags) { /* on its own: the caller looks at it */
                if (out) s7p_put(out, s + off + 4, len);
                *used = off + 4 + len;
                return S7P_EVENT;
            }
            /* between the fragments of a reply (seen on an S7-1200): skip it, unless fatal */
            int64_t rv;
            int ev = s7p_system_event(s + off + 4, len, &rv);
            if (ev) return *why = ev > 0 ? "the PLC reported a fatal error (SystemEvent)" : "malformed SystemEvent", S7P_BAD;
            if (++events > 16) return *why = "too many SystemEvents", S7P_BAD;
            off += 4 + len;
            continue;
        }
        if (v != S7P_V1 && v != S7P_V2 && v != S7P_V3) return *why = "unknown frame version", S7P_BAD;
        if (ver < 0) ver = v;
        else if (v != ver) return *why = "the frame version changed within a reply", S7P_BAD;
        if (!len) return *why = "a reply without data", S7P_BAD;
        if (n - off - 4 < len) return S7P_NEED_MORE;
        total += len;
        if (++frags > S7P_MAX_FRAGMENTS || total > S7P_MAX_REPLY) return *why = "the reply exceeds the size limits", S7P_BAD;
        if (out) s7p_put(out, s + off + 4, len);
        off += 4 + len;
        if (n - off < 4) return S7P_NEED_MORE;
        if (s[off] == 0x72 && s[off + 1] == ver && s[off + 2] == 0 && s[off + 3] == 0) {
            *used = off + 4;
            *version = ver;
            return S7P_PDU;
        }
    }
}

s7p_unframe_rc s7p_unframe(const uint8_t *s, size_t n, size_t *used, int *version, s7p_buf *out, const char **why) {
    /* a first pass without copying: most calls find the reply incomplete */
    size_t u = 0;
    int v = 0;
    s7p_unframe_rc rc = unframe(s, n, &u, &v, NULL, why);
    if (rc != S7P_PDU && rc != S7P_EVENT) return rc;
    out->n = 0;
    rc = unframe(s, n, used, version, out, why);
    if (out->err) return *why = "out of memory", S7P_BAD;
    return rc;
}

int s7p_system_event(const uint8_t *p, size_t n, int64_t *rv) {
    if (n < 16) return -1;
    if (n == 16) return 0;
    /* a non-Struct suffix is an informational message (LOGOUT, ...) */
    if (n < 20 || ((uint32_t)p[16] << 24 | (uint32_t)p[17] << 16 | (uint32_t)p[18] << 8 | p[19]) != S7P_DT_STRUCT) return 0;
    if (n < 24) return -1;
    size_t off = 24;
    while (off + 4 <= n) {
        uint32_t id = (uint32_t)p[off] << 24 | (uint32_t)p[off + 1] << 16 | (uint32_t)p[off + 2] << 8 | p[off + 3];
        off += 4;
        if (!id) break;
        if (off + 4 > n) return -1;
        uint8_t flags = p[off + 1], dt = p[off + 3];
        off += 4;
        if (flags) return -1;
        int sz;
        switch (dt) {
        case S7P_DT_BOOL:
        case S7P_DT_USINT:
        case S7P_DT_SINT:
        case S7P_DT_BYTE: sz = 1; break;
        case S7P_DT_UINT:
        case S7P_DT_INT:
        case S7P_DT_WORD: sz = 2; break;
        case S7P_DT_UDINT:
        case S7P_DT_DINT:
        case S7P_DT_DWORD:
        case S7P_DT_REAL:
        case S7P_DT_RID:
        case S7P_DT_AID: sz = 4; break;
        case S7P_DT_ULINT:
        case S7P_DT_LINT:
        case S7P_DT_LWORD:
        case S7P_DT_LREAL:
        case S7P_DT_TIMESTAMP:
        case S7P_DT_TIMESPAN: sz = 8; break;
        default: return -1;
        }
        if (off + (size_t)sz > n) return -1;
        if (id == 40305) { /* ReturnValue */
            if (dt != S7P_DT_LINT) return -1;
            uint64_t u = 0;
            for (int i = 0; i < 8; i++) u = u << 8 | p[off + (size_t)i];
            *rv = (int64_t)u;
            return *rv < 0 ? 1 : 0;
        }
        off += (size_t)sz;
    }
    return -1; /* a data Struct without ReturnValue: the reference treats it as fatal */
}

bool s7p_resp_header(const uint8_t *p, size_t n, s7p_resp *h) {
    if (n < 10) return false;
    h->opcode = p[0];
    h->function = (uint16_t)(p[3] << 8 | p[4]);
    h->seq = (uint16_t)(p[7] << 8 | p[8]);
    return true;
}

/* =============================================================== requests */

void s7p_object_qualifier(s7p_buf *b, bool v1, uint32_t key) {
    s7p_u32(b, 1256);                                 /* ObjectQualifier */
    s7p_vlq32(b, 1257);                               /* ParentRID = RID 0 */
    s7p_put(b, (uint8_t[]){0x00, S7P_DT_RID}, 2);
    s7p_u32(b, 0);
    s7p_vlq32(b, 1258);                               /* CompositionAID = AID 0 */
    s7p_put(b, (uint8_t[]){0x00, S7P_DT_AID}, 2);
    s7p_vlq32(b, 0);
    s7p_vlq32(b, 1259);                               /* KeyQualifier */
    s7p_put(b, (uint8_t[]){0x00, S7P_DT_UDINT}, 2);
    if (v1) {
        s7p_u32(b, key);
    } else {
        s7p_vlq32(b, key);
        s7p_u8(b, 0);
    }
}

void s7p_build_init_ssl(s7p_buf *b) { s7p_u32(b, 0); }

static void wstring_attr(s7p_buf *b, uint32_t id, const char *s) {
    size_t n = strlen(s);
    s7p_u8(b, 0xA3);
    s7p_vlq32(b, id);
    s7p_put(b, (uint8_t[]){0x00, S7P_DT_WSTRING}, 2);
    s7p_vlq32(b, (uint32_t)n);
    s7p_put(b, s, n);
}

void s7p_build_create_object(s7p_buf *b, const char *name) {
    s7p_u32(b, 285);                                  /* ObjectServerSessionContainer */
    s7p_put(b, (uint8_t[]){0x00, S7P_DT_UDINT}, 2);   /* RequestValue UDInt 0 */
    s7p_vlq32(b, 0);
    s7p_u32(b, 0);
    s7p_u8(b, 0xA1);                                  /* the NullServerSession object */
    s7p_u32(b, 211);                                  /* GetNewRIDOnServer */
    s7p_vlq32(b, 287);                                /* ClassServerSession */
    s7p_vlq32(b, 0);
    s7p_vlq32(b, 0);
    /* S7-1200 firmware before V4.5 returns its ServerSessionVersion only to a
     * client that introduces itself this fully */
    char net[160];
    snprintf(net, sizeof net, "1:::6.0::%s", name);
    wstring_attr(b, 233, name);
    wstring_attr(b, 289, net);
    wstring_attr(b, 296, name);
    wstring_attr(b, 297, "");
    wstring_attr(b, 298, name);
    s7p_u8(b, 0xA3);
    s7p_vlq32(b, 299);
    s7p_put(b, (uint8_t[]){0x00, S7P_DT_UDINT}, 2);
    s7p_vlq32(b, 1);
    s7p_u8(b, 0xA3);
    s7p_vlq32(b, 300);                                /* ServerSessionClientRID */
    s7p_put(b, (uint8_t[]){0x00, S7P_DT_RID}, 2);
    s7p_u32(b, 0x80C3C901);
    wstring_attr(b, 301, "");
    s7p_u8(b, 0xA1);                                  /* the subscription container */
    s7p_u32(b, 211);
    s7p_vlq32(b, 255);
    s7p_vlq32(b, 0);
    s7p_vlq32(b, 0);
    wstring_attr(b, 233, "SubscriptionContainer");
    s7p_u8(b, 0xA2);
    s7p_u8(b, 0xA2);
    s7p_u32(b, 0);
}

void s7p_build_setup(s7p_buf *b, uint32_t session, const uint8_t *ssv, size_t n, bool v1) {
    s7p_u32(b, session);
    s7p_vlq32(b, 1); /* items */
    s7p_vlq32(b, 1); /* addresses */
    s7p_vlq32(b, 306);
    s7p_vlq32(b, 1); /* item number */
    /* Echo the ServerSessionVersion with its device string (element 319) emptied:
     * PLCs refuse their own identity written back, as TIA Portal strips it too. */
    static const uint8_t needle[] = {0x82, 0x3F, 0x00, 0x15};
    const uint8_t *at = n >= 4 ? memmem(ssv, n, needle, 4) : NULL;
    uint32_t len = 0;
    size_t k = at ? s7p_vlq32_dec(at + 4, n - (size_t)(at + 4 - ssv), &len) : 0;
    size_t after = at ? (size_t)(at + 4 - ssv) + k : 0;
    if (at && k && len <= n - after) {
        s7p_put(b, ssv, (size_t)(at + 4 - ssv));
        s7p_u8(b, 0);
        s7p_put(b, ssv + after + len, n - after - len);
    } else {
        s7p_put(b, ssv, n);
    }
    s7p_u8(b, 0);
    s7p_object_qualifier(b, v1, 0);
    s7p_u32(b, 0);
}

size_t s7p_item_size(const s7p_item *it) {
    uint8_t t[9];
    size_t n = (size_t)s7p_vlq32_enc(it->crc, t) + (size_t)s7p_vlq32_enc(it->area, t) +
               (size_t)s7p_vlq32_enc((uint32_t)it->nlids + 1, t) + 2;
    for (size_t i = 0; i < it->nlids; i++) n += (size_t)s7p_vlq32_enc(it->lids[i], t);
    return n;
}

static void items(s7p_buf *b, const s7p_item *it, size_t n) {
    s7p_u32(b, 0);
    s7p_vlq32(b, (uint32_t)n);
    uint32_t fields = 0;
    for (size_t i = 0; i < n; i++) fields += 4 + (uint32_t)it[i].nlids;
    s7p_vlq32(b, fields);
    for (size_t i = 0; i < n; i++) {
        s7p_vlq32(b, it[i].crc);
        s7p_vlq32(b, it[i].area);
        s7p_vlq32(b, (uint32_t)it[i].nlids + 1);
        /* the value as the program sees it: DB_ValueActual for data blocks, else ControllerArea_ValueActual */
        s7p_vlq32(b, it[i].area >= S7P_DB_AREA ? 2550 : 3736);
        for (size_t j = 0; j < it[i].nlids; j++) s7p_vlq32(b, it[i].lids[j]);
    }
}

void s7p_build_get_multi(s7p_buf *b, const s7p_item *it, size_t n, bool v1) {
    items(b, it, n);
    s7p_object_qualifier(b, v1, 0);
    s7p_u32(b, 0);
}

void s7p_build_set_multi(s7p_buf *b, const s7p_item *it, const s7p_buf *values, size_t n, bool v1) {
    items(b, it, n);
    for (size_t i = 0; i < n; i++) {
        s7p_vlq32(b, (uint32_t)i + 1);
        s7p_put(b, values[i].p, values[i].n);
    }
    s7p_u8(b, 0);
    s7p_object_qualifier(b, v1, 0);
    s7p_u32(b, 0);
}

void s7p_build_explore(s7p_buf *b, uint32_t id, const uint32_t *attrs, size_t nattrs) {
    s7p_u32(b, id);
    s7p_vlq32(b, 0);                              /* ExploreRequestId */
    s7p_put(b, (uint8_t[]){1, 1, 0, 0}, 4);       /* children recursive, (1), parents, no filters */
    s7p_vlq32(b, (uint32_t)nattrs);
    for (size_t i = 0; i < nattrs; i++) s7p_vlq32(b, attrs[i]);
    s7p_u32(b, 0);
    s7p_u8(b, 0);
}

void s7p_build_gvs(s7p_buf *b, uint32_t session, uint32_t address) {
    s7p_u32(b, session);
    s7p_put(b, (uint8_t[]){0x20, S7P_DT_UDINT, 0x01}, 3); /* a one-element address array */
    s7p_vlq32(b, address);
    s7p_object_qualifier(b, false, 0);
    s7p_u16(b, 1);
    s7p_u32(b, 0);
}

void s7p_build_set_variable(s7p_buf *b, uint32_t session, uint32_t address, const uint8_t *value, size_t n) {
    s7p_u32(b, session);
    s7p_vlq32(b, 1);
    s7p_vlq32(b, address);
    s7p_put(b, value, n);
    s7p_object_qualifier(b, false, 0);
    s7p_u8(b, 0);
    s7p_u32(b, 0);
}
