/* S7CommPlus codec (see gw_s7plus.h). Ported from the protocol as the s7commplus
 * Python package (MIT) documents and implements it; no I/O. */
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

/* ================================================================== bytes */

static bool grow(s7p_buf *b, size_t add) {
    if (b->err) return false;
    if (add > SIZE_MAX / 2 - b->n) return !(b->err = true);
    if (b->n + add <= b->cap) return true;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < b->n + add) cap *= 2;
    uint8_t *p = realloc(b->p, cap);
    if (!p) return !(b->err = true);
    b->p = p;
    b->cap = cap;
    return true;
}

void s7p_put(s7p_buf *b, const void *data, size_t n) {
    if (!n || !grow(b, n)) return;
    memcpy(b->p + b->n, data, n);
    b->n += n;
}
void s7p_u8(s7p_buf *b, uint8_t v) { s7p_put(b, &v, 1); }
void s7p_u16(s7p_buf *b, uint16_t v) { s7p_put(b, (uint8_t[]){(uint8_t)(v >> 8), (uint8_t)v}, 2); }
void s7p_u32(s7p_buf *b, uint32_t v) {
    s7p_put(b, (uint8_t[]){(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v}, 4);
}
void s7p_vlq32(s7p_buf *b, uint32_t v) {
    uint8_t t[9];
    s7p_put(b, t, (size_t)s7p_vlq32_enc(v, t));
}
void s7p_svlq32(s7p_buf *b, int32_t v) {
    uint8_t t[9];
    s7p_put(b, t, (size_t)s7p_svlq32_enc(v, t));
}
void s7p_vlq64(s7p_buf *b, uint64_t v) {
    uint8_t t[9];
    s7p_put(b, t, (size_t)s7p_vlq64_enc(v, t));
}
void s7p_svlq64(s7p_buf *b, int64_t v) {
    uint8_t t[9];
    s7p_put(b, t, (size_t)s7p_svlq64_enc(v, t));
}
void s7p_buf_free(s7p_buf *b) {
    free(b->p);
    *b = (s7p_buf){0};
}

/* ==================================================================== VLQ */

int s7p_vlq32_enc(uint32_t v, uint8_t *out) {
    int n = 1;
    while (n < 5 && (v >> (7 * n))) n++;
    for (int i = 0; i < n; i++) {
        uint8_t g = (uint8_t)((v >> (7 * (n - 1 - i))) & 0x7F);
        out[i] = i < n - 1 ? (uint8_t)(g | 0x80) : g;
    }
    return n;
}

/* Arithmetic shift right of a signed value, without relying on how >> treats negatives. */
static int64_t sar(int64_t v, int k) { return v >= 0 ? v >> k : ~(~v >> k); }

/* Signed: the shortest encoding whose first group holds the sign in bit 0x40. The
 * groups are taken from the two's-complement value, the length from its magnitude
 * (~v for negatives), as the PLC does. A 64-bit value too large for 8 groups keeps
 * its low byte whole at the end, and an 8-byte result gets a sign-only group in front. */
static int svlq_enc(int64_t v, uint8_t *out, int max_len) {
    uint8_t b[9];
    int64_t a = v >= 0 ? v : ~v;
    bool special = max_len == 9 && a > 0x007FFFFFFFFFFFFFll;
    b[0] = (uint8_t)((uint64_t)v & (special ? 0xFF : 0x7F));
    int len = 1;
    for (int i = 1; i < max_len; i++) {
        if (a < 0x40) break;
        int k = i == 1 && special ? 8 : 7;
        len++;
        a >>= k;
        v = sar(v, k);
        b[i] = (uint8_t)(((uint64_t)v & 0x7F) | 0x80);
    }
    if (special && len == 8) b[len++] = v >= 0 ? 0x80 : 0xFF;
    for (int i = 0; i < len; i++) out[i] = b[len - 1 - i];
    return len;
}

int s7p_svlq32_enc(int32_t v, uint8_t *out) { return svlq_enc(v, out, 5); }

int s7p_vlq64_enc(uint64_t v, uint8_t *out) {
    if (v <= 0x00FFFFFFFFFFFFFFull) { /* plain groups, at most 8 */
        int n = 1;
        while (n < 8 && (v >> (7 * n))) n++;
        for (int i = 0; i < n; i++) {
            uint8_t g = (uint8_t)((v >> (7 * (n - 1 - i))) & 0x7F);
            out[i] = i < n - 1 ? (uint8_t)(g | 0x80) : g;
        }
        return n;
    }
    /* 8 groups of the high 56 bits, all with the continuation bit, then the low byte whole */
    uint64_t h = v >> 8;
    for (int i = 0; i < 8; i++) out[i] = (uint8_t)(((h >> (7 * (7 - i))) & 0x7F) | 0x80);
    out[8] = (uint8_t)v;
    return 9;
}

int s7p_svlq64_enc(int64_t v, uint8_t *out) { return svlq_enc(v, out, 9); }

size_t s7p_vlq32_dec(const uint8_t *p, size_t n, uint32_t *v) {
    uint64_t x = 0;
    for (size_t i = 0; i < 5; i++) {
        if (i >= n) return 0;
        x = x << 7 | (p[i] & 0x7F);
        if (!(p[i] & 0x80)) {
            if (x > 0xFFFFFFFFu) return 0;
            *v = (uint32_t)x;
            return i + 1;
        }
    }
    return 0; /* the fifth byte still says "more" */
}

size_t s7p_svlq32_dec(const uint8_t *p, size_t n, int32_t *v) {
    int64_t x = 0;
    for (size_t i = 0; i < 5; i++) {
        if (i >= n) return 0;
        uint8_t o = p[i];
        if (i == 0 && (o & 0x40)) {
            o &= 0xBF;
            x = -64;
        } else {
            x *= 128;
        }
        x += o & 0x7F;
        if (!(o & 0x80)) {
            if (x < INT32_MIN || x > INT32_MAX) return 0;
            *v = (int32_t)x;
            return i + 1;
        }
    }
    return 0;
}

size_t s7p_vlq64_dec(const uint8_t *p, size_t n, uint64_t *v) {
    uint64_t x = 0;
    size_t i = 0;
    for (; i < 8; i++) {
        if (i >= n) return 0;
        x = x << 7 | (p[i] & 0x7F);
        if (!(p[i] & 0x80)) {
            *v = x;
            return i + 1;
        }
    }
    if (i >= n) return 0;
    *v = x << 8 | p[i];
    return i + 1;
}

size_t s7p_svlq64_dec(const uint8_t *p, size_t n, int64_t *v) {
    /* bounded: a sign and 6 bits, 7 more groups of 7, then 8 bits: always within int64 */
    int64_t x = 0;
    size_t i = 0;
    for (; i < 8; i++) {
        if (i >= n) return 0;
        uint8_t o = p[i];
        if (i == 0 && (o & 0x40)) {
            o &= 0xBF;
            x = -64;
        } else {
            x *= 128;
        }
        x += o & 0x7F;
        if (!(o & 0x80)) {
            *v = x;
            return i + 1;
        }
    }
    if (i >= n) return 0;
    *v = x * 256 + p[i];
    return i + 1;
}

/* ================================================================= reader */

static bool need(s7p_rd *r, size_t k) {
    if (r->err || r->n - r->off < k) return !(r->err = true);
    return true;
}
uint8_t s7p_get_u8(s7p_rd *r) { return need(r, 1) ? r->p[r->off++] : 0; }
uint16_t s7p_get_u16(s7p_rd *r) {
    if (!need(r, 2)) return 0;
    uint16_t v = (uint16_t)(r->p[r->off] << 8 | r->p[r->off + 1]);
    r->off += 2;
    return v;
}
uint32_t s7p_get_u32(s7p_rd *r) {
    if (!need(r, 4)) return 0;
    const uint8_t *p = r->p + r->off;
    r->off += 4;
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
#define GETV(T, fn)                                                                                                    \
    T v = 0;                                                                                                           \
    if (r->err) return 0;                                                                                              \
    size_t k = fn(r->p + r->off, r->n - r->off, &v);                                                                   \
    if (!k) return (T)(r->err = true, 0);                                                                              \
    r->off += k;                                                                                                       \
    return v;
uint32_t s7p_get_vlq32(s7p_rd *r) { GETV(uint32_t, s7p_vlq32_dec) }
int32_t s7p_get_svlq32(s7p_rd *r) { GETV(int32_t, s7p_svlq32_dec) }
uint64_t s7p_get_vlq64(s7p_rd *r) { GETV(uint64_t, s7p_vlq64_dec) }
int64_t s7p_get_svlq64(s7p_rd *r) { GETV(int64_t, s7p_svlq64_dec) }
const uint8_t *s7p_get_bytes(s7p_rd *r, size_t n) {
    if (!need(r, n)) return NULL;
    const uint8_t *p = r->p + r->off;
    r->off += n;
    return p;
}

static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* ================================================================ PValues */

/* Append to out unless that passes max; NULL out only checks. */
static bool emit(s7p_buf *out, size_t max, const void *p, size_t n) {
    if (!out) return true;
    if (n > max || out->n > max - n) return false;
    s7p_put(out, p, n);
    return !out->err;
}

static void be_bytes(uint8_t *b, uint64_t v, int n) {
    for (int i = 0; i < n; i++) b[i] = (uint8_t)(v >> (8 * (n - 1 - i)));
}

/* Bytes of a fixed-size element, 0 for one coded as a VLQ. */
static int fixed_size(uint8_t dt) {
    switch (dt) {
    case S7P_DT_BOOL:
    case S7P_DT_USINT:
    case S7P_DT_BYTE:
    case S7P_DT_SINT: return 1;
    case S7P_DT_UINT:
    case S7P_DT_WORD:
    case S7P_DT_INT: return 2;
    case S7P_DT_REAL:
    case S7P_DT_DWORD:
    case S7P_DT_RID: return 4;
    case S7P_DT_LREAL:
    case S7P_DT_TIMESTAMP:
    case S7P_DT_LWORD: return 8;
    default: return 0;
    }
}

/* One VLQ-coded number of dt, packed to its width. */
static bool vlq_value(s7p_rd *r, uint8_t dt, s7p_buf *out, size_t max) {
    uint8_t b[8];
    switch (dt) {
    case S7P_DT_ULINT: be_bytes(b, s7p_get_vlq64(r), 8); return !r->err && emit(out, max, b, 8);
    case S7P_DT_LINT:
    case S7P_DT_TIMESPAN: be_bytes(b, (uint64_t)s7p_get_svlq64(r), 8); return !r->err && emit(out, max, b, 8);
    case S7P_DT_DINT: be_bytes(b, (uint32_t)s7p_get_svlq32(r), 4); return !r->err && emit(out, max, b, 4);
    case S7P_DT_UDINT:
    case S7P_DT_AID: be_bytes(b, s7p_get_vlq32(r), 4); return !r->err && emit(out, max, b, 4);
    default: return false;
    }
}

/* A BLOB after its header: root id, (type-safe header), length, data. */
static bool blob(s7p_rd *r, s7p_buf *out, size_t max) {
    uint32_t root = s7p_get_vlq32(r);
    if (root > 1) {
        s7p_get_bytes(r, 8);
        uint32_t fl = s7p_get_vlq32(r);
        if (!r->err && fl != 0x02 && fl != 0x03 && fl != 0x83) return false;
    }
    uint32_t len = s7p_get_vlq32(r);
    const uint8_t *d = s7p_get_bytes(r, len);
    return d && emit(out, max, d, len);
}

static bool pvalue(s7p_rd *r, s7p_buf *out, size_t max, int depth, uint8_t *pflags, uint8_t *pdt) {
    if (depth > S7P_MAX_DEPTH) return false;
    uint8_t flags = s7p_get_u8(r), dt = s7p_get_u8(r);
    if (r->err) return false;
    if (pflags) *pflags = flags;
    if (pdt) *pdt = dt;
    int kind = flags & 0x70;
    if (kind == 0x40) { /* sparse: key, element ... key 0; only BLOB and WSTRING elements are known */
        if (dt != S7P_DT_BLOB && dt != S7P_DT_WSTRING) return false;
        for (;;) {
            uint32_t key = s7p_get_vlq32(r);
            if (r->err) return false;
            if (!key) return true;
            if (dt == S7P_DT_BLOB) {
                if (!blob(r, out, max)) return false;
            } else {
                uint32_t len = s7p_get_vlq32(r);
                const uint8_t *d = s7p_get_bytes(r, len);
                if (!d || !emit(out, max, d, len)) return false;
            }
        }
    }
    if (kind == 0x10 || kind == 0x20) {
        uint32_t count = s7p_get_vlq32(r);
        if (r->err) return false;
        /* every element takes at least one byte: a count beyond what is left is a lie */
        if (count > s7p_left(r)) return false;
        if (dt == S7P_DT_BLOB) {
            for (uint32_t i = 0; i < count; i++)
                if (!blob(r, out, max)) return false;
            return true;
        }
        int sz = fixed_size(dt);
        if (sz) {
            if ((size_t)count > s7p_left(r) / (size_t)sz) return false;
            const uint8_t *d = s7p_get_bytes(r, (size_t)count * (size_t)sz);
            return d && emit(out, max, d, (size_t)count * (size_t)sz);
        }
        uint8_t vdt = dt == S7P_DT_ULINT || dt == S7P_DT_LINT || dt == S7P_DT_TIMESPAN || dt == S7P_DT_DINT ? dt : S7P_DT_UDINT;
        for (uint32_t i = 0; i < count; i++)
            if (!vlq_value(r, vdt, out, max)) return false;
        return true;
    }
    if (kind) return false; /* more than one array kind */
    int sz = fixed_size(dt);
    if (sz) {
        const uint8_t *d = s7p_get_bytes(r, (size_t)sz);
        return d && emit(out, max, d, (size_t)sz);
    }
    switch (dt) {
    case S7P_DT_NULL: return true;
    case S7P_DT_UDINT:
    case S7P_DT_AID:
    case S7P_DT_DINT:
    case S7P_DT_ULINT:
    case S7P_DT_LINT:
    case S7P_DT_TIMESPAN: return vlq_value(r, dt, out, max);
    case S7P_DT_BLOB: return blob(r, out, max);
    case S7P_DT_WSTRING:
    case S7P_DT_S7STRING: {
        uint32_t len = s7p_get_vlq32(r);
        const uint8_t *d = s7p_get_bytes(r, len);
        return d && emit(out, max, d, len);
    }
    case S7P_DT_STRUCT: {
        uint32_t id = s7p_get_u32(r);
        if (r->err) return false;
        if ((id > 0x90000000u && id < 0x9FFFFFFFu) || (id > 0x02000000u && id < 0x02FFFFFFu)) {
            /* packed: interface timestamp, transport flags, count (twice with flag 0x400), the bytes */
            s7p_get_bytes(r, 8);
            uint32_t fl = s7p_get_vlq32(r), count = s7p_get_vlq32(r);
            if (fl & 0x400) count = s7p_get_vlq32(r);
            const uint8_t *d = s7p_get_bytes(r, count);
            return d && emit(out, max, d, count);
        }
        for (;;) {
            uint32_t key = s7p_get_vlq32(r);
            if (r->err) return false;
            if (!key) return true;
            if (!pvalue(r, out, max, depth + 1, NULL, NULL)) return false;
        }
    }
    default: return false; /* VARIANT and unknown types: their size is unknown */
    }
}

bool s7p_pvalue_raw(s7p_rd *r, s7p_buf *out, size_t max, uint8_t *flags, uint8_t *dtype) {
    return pvalue(r, out, max, 0, flags, dtype) && !r->err && !(out && out->err);
}

bool s7p_pvalue_typed(s7p_buf *out, uint8_t dt, const uint8_t *raw, size_t n) {
    uint64_t u = 0;
    for (size_t i = 0; i < n && i < 8; i++) u = u << 8 | raw[i];
    int sz = fixed_size(dt);
    s7p_u8(out, 0);
    s7p_u8(out, dt);
    switch (dt) {
    case S7P_DT_UDINT:
    case S7P_DT_AID:
        if (n != 4) return false;
        s7p_vlq32(out, (uint32_t)u);
        return true;
    case S7P_DT_DINT:
        if (n != 4) return false;
        s7p_svlq32(out, (int32_t)(uint32_t)u);
        return true;
    case S7P_DT_ULINT:
        if (n != 8) return false;
        s7p_vlq64(out, u);
        return true;
    case S7P_DT_LINT:
    case S7P_DT_TIMESPAN:
        if (n != 8) return false;
        s7p_svlq64(out, (int64_t)u);
        return true;
    case S7P_DT_WSTRING:
    case S7P_DT_S7STRING:
        if (n > 0xFFFFFFFFu) return false;
        s7p_vlq32(out, (uint32_t)n);
        s7p_put(out, raw, n);
        return true;
    default:
        if (!sz || (size_t)sz != n) return false;
        s7p_put(out, raw, n);
        return true;
    }
}

bool s7p_pvalue_array(s7p_buf *out, uint8_t dt, const uint8_t *raw, size_t n) {
    int sz = fixed_size(dt);
    if (!sz || n % (size_t)sz || n / (size_t)sz > 0xFFFFFFFFu) return false;
    s7p_u8(out, 0x10);
    s7p_u8(out, dt);
    s7p_vlq32(out, (uint32_t)(n / (size_t)sz));
    s7p_put(out, raw, n);
    return true;
}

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

/* ============================================================== responses */

s7p_rv s7p_return_value(uint64_t raw) {
    s7p_rv r = {.raw = raw};
    r.failed = raw >> 63;
    r.generic = (int)(raw >> 40 & 0x7F);
    r.source = (int)(raw >> 32 & 0xFF);
    r.code = r.source ? (int32_t)(uint32_t)raw : (int32_t)(int16_t)(uint16_t)raw;
    return r;
}

const char *s7p_rv_text(s7p_rv rv, char *buf, size_t n) {
    static const struct {
        int code;
        const char *name;
    } CODES[] = {
        {-520, "SERVICE_TLS_ONLY"},  {-270, "NOT_OMS"},          {-118, "SESSION_DELEGITIMATED"},
        {-113, "TOO_MANY_SESSIONS"}, {-100, "ACCESS_DENIED"},    {-12, "OBJECT_NOT_FOUND"},
        {19, "EXECUTED_WITH_PARTIAL_ERROR"}, {22, "SESSION_DELEGITIMATED"},
    };
    if (!rv.source)
        for (size_t i = 0; i < sizeof CODES / sizeof CODES[0]; i++)
            if (CODES[i].code == rv.code) {
                snprintf(buf, n, "%s (%d, 0x%016llX)", CODES[i].name, rv.code, (unsigned long long)rv.raw);
                return buf;
            }
    snprintf(buf, n, "error %d from source %d (0x%016llX)", rv.code, rv.source, (unsigned long long)rv.raw);
    return buf;
}

bool s7p_parse_create_object(const uint8_t *p, size_t n, s7p_created *out, const char **why) {
    *out = (s7p_created){0};
    s7p_rd r = s7p_rd_init(p, n);
    out->return_value = s7p_get_vlq64(&r);
    uint8_t count = s7p_get_u8(&r);
    for (uint8_t i = 0; i < count; i++) {
        uint32_t id = s7p_get_vlq32(&r);
        if (!i) out->session = id;
    }
    if (r.err) return *why = "the CreateObject reply is cut short", false;
    if (!count) return *why = "the PLC created no session", false;
    /* scan the object tree for the session attributes */
    while (s7p_left(&r)) {
        uint8_t tag = s7p_get_u8(&r);
        if (tag == 0xA3) {
            uint32_t id = s7p_get_vlq32(&r);
            if (r.err || s7p_left(&r) < 2) break;
            size_t start = r.off;
            uint8_t flags = r.p[r.off], dt = r.p[r.off + 1];
            if (id == 233 && dt == S7P_DT_WSTRING && !(flags & 0x70)) {
                r.off += 2;
                uint32_t len = s7p_get_vlq32(&r);
                const uint8_t *s = s7p_get_bytes(&r, len);
                if (!s) break;
                if (len == 19 && s[2] == ':') out->fingerprint = true; /* "FF:HHHHHHHHHHHHHHHH" */
                continue;
            }
            if (id == 303 && (flags & 0x10) && dt == S7P_DT_USINT) out->challenge = true;
            s7p_rd t = r;
            if (!s7p_pvalue_raw(&t, NULL, SIZE_MAX, NULL, NULL)) {
                r.off = start + 2; /* an unknown value: scan on byte by byte, as the reference does */
                continue;
            }
            r = t;
            if (id == 306 && !out->ssv) {
                out->nssv = r.off - start;
                out->ssv = malloc(out->nssv);
                if (!out->ssv) return *why = "out of memory", false;
                memcpy(out->ssv, p + start, out->nssv);
            }
        } else if (tag == 0xA1) {
            s7p_get_u32(&r);
            for (int i = 0; i < 3; i++) s7p_get_vlq32(&r);
            if (r.err) break;
        }
    }
    return true;
}

void s7p_created_free(s7p_created *c) {
    free(c->ssv);
    c->ssv = NULL;
}

bool s7p_paom(const uint8_t *ssv, size_t n, char *out, size_t cap) {
    static const uint8_t needle[] = {0x82, 0x3F}; /* VLQ 319 */
    for (size_t i = 0; i + 4 <= n; i++) {
        if (ssv[i] != needle[0] || ssv[i + 1] != needle[1] || ssv[i + 3] != S7P_DT_WSTRING) continue;
        uint32_t len;
        size_t k = s7p_vlq32_dec(ssv + i + 4, n - i - 4, &len);
        if (!k || len > n - i - 4 - k || len >= cap) continue;
        memcpy(out, ssv + i + 4 + k, len);
        out[len] = 0;
        if (memchr(out, 0, len) || strchr(out, '\n')) continue;
        return true;
    }
    return false;
}

/* "[17]\s*(\d{3})": the last model number in the order number field. */
static int series_of(const char *field, size_t n) {
    int series = -1;
    for (size_t i = 0; i < n; i++) {
        if (field[i] != '1' && field[i] != '7') continue;
        size_t j = i + 1;
        while (j < n && isspace((unsigned char)field[j])) j++;
        if (j + 3 <= n && isdigit((unsigned char)field[j]) && isdigit((unsigned char)field[j + 1]) &&
            isdigit((unsigned char)field[j + 2]))
            series = field[j] - '0';
    }
    return series;
}

int s7p_legit_mode_of(const char *paom) {
    const char *f1 = strchr(paom, ';');
    const char *last = strrchr(paom, ';');
    if (!f1 || last == f1) return -1;
    const char *f2 = strchr(f1 + 1, ';');
    /* firmware: [VS]major.minor, 1-2 and 1-4 digits, the whole last field */
    const char *fw = last + 1;
    if (*fw != 'V' && *fw != 'v' && *fw != 'S' && *fw != 's') return -1;
    int major = 0, minor = 0, nd = 0, nm = 0;
    const char *q = fw + 1;
    while (isdigit((unsigned char)*q) && nd < 3) major = major * 10 + (*q++ - '0'), nd++;
    if (nd < 1 || nd > 2 || *q++ != '.') return -1;
    while (isdigit((unsigned char)*q) && nm < 5) minor = minor * 10 + (*q++ - '0'), nm++;
    if (nm < 1 || nm > 4 || *q) return -1;
    int firmware = major * 100 + minor;
    size_t flen = (size_t)(f2 - f1 - 1);
    const char *field = f1 + 1;
    int series;
    if (flen >= 4 && !strncasecmp(field, "6FC5", 4)) {
        size_t j = 4;
        while (j < flen && isspace((unsigned char)field[j])) j++;
        series = j + 3 <= flen && field[j] == '5' && isdigit((unsigned char)field[j + 1]) && isdigit((unsigned char)field[j + 2])
                     ? 5
                     : series_of(field, flen);
    } else {
        series = series_of(field, flen);
    }
    if (series < 0) return -1;
    if (series == 5) return firmware < 209 ? S7P_LEGIT_NONE : firmware < 301 ? S7P_LEGIT_LEGACY : S7P_LEGIT_NEW;
    if (series == 2) {
        if (strcasestr(paom, "50-0XB0")) return S7P_LEGIT_NEW; /* S7-1200 G2 */
        return firmware < 403 ? S7P_LEGIT_NONE : firmware < 407 ? S7P_LEGIT_LEGACY : S7P_LEGIT_NEW;
    }
    if (series == 6) return firmware < 2109 ? S7P_LEGIT_NONE : S7P_LEGIT_LEGACY;
    return S7P_LEGIT_NONE;
}

static bool parse_items(s7p_rd *r, s7p_result *res, size_t nitems, const char **why) {
    while (s7p_left(r)) {
        uint32_t nr = s7p_get_vlq32(r);
        if (r->err) return *why = "a value list item is cut short", false;
        if (!nr) break;
        if (nr > nitems || res[nr - 1].ok) return *why = "the reply names an item twice or one not asked for", false;
        res[nr - 1].raw.n = 0;
        if (!s7p_pvalue_raw(r, &res[nr - 1].raw, 1u << 20, NULL, NULL)) return *why = "malformed value", false;
        res[nr - 1].ok = true;
    }
    while (s7p_left(r)) {
        uint32_t nr = s7p_get_vlq32(r);
        if (r->err) return *why = "an error list item is cut short", false;
        if (!nr) break;
        uint64_t e = s7p_get_vlq64(r);
        if (r->err) return *why = "an error list item is cut short", false;
        /* an empty value next to an error is how a PLC answers a missing data block */
        if (nr > nitems || res[nr - 1].error || (res[nr - 1].ok && res[nr - 1].raw.n))
            return *why = "the reply names an item twice or one not asked for", false;
        res[nr - 1].error = e ? e : 1;
        res[nr - 1].ok = false;
    }
    for (size_t i = 0; i < nitems; i++)
        if (!res[i].ok && !res[i].error) return *why = "the reply does not answer every item", false;
    return true;
}

static void reset_results(s7p_result *res, size_t n) {
    for (size_t i = 0; i < n; i++) {
        res[i].ok = false;
        res[i].error = 0;
        res[i].raw.n = 0;
    }
}

int s7p_parse_get_multi(const uint8_t *p, size_t n, s7p_result *res, size_t nitems, uint64_t *rv, const char **why) {
    reset_results(res, nitems);
    *rv = 0;
    /* an S7-1200 wraps a single BOOL or USINT as [value 00 | 00 04 00 00 00 00] */
    static const uint8_t SUFFIX[] = {0x00, 0x04, 0x00, 0x00, 0x00, 0x00};
    if (nitems == 1 && n == 8 && !memcmp(p + 2, SUFFIX, 6) && p[1] == 0) {
        s7p_put(&res[0].raw, p, 1);
        res[0].ok = true;
        return 0;
    }
    s7p_rd r = s7p_rd_init(p, n);
    *rv = s7p_get_vlq64(&r);
    if (r.err) return *why = "the reply is cut short", -2;
    if (!*rv) return parse_items(&r, res, nitems, why) ? 0 : -2;
    /* a failed ReturnValue with per-item answers that name a failed item is a partial result */
    const char *ignored;
    if (!parse_items(&r, res, nitems, &ignored)) {
        reset_results(res, nitems);
        return -1;
    }
    for (size_t i = 0; i < nitems; i++)
        if (res[i].error) return 0;
    reset_results(res, nitems);
    return -1;
}

int s7p_parse_set_multi(const uint8_t *p, size_t n, uint64_t *errors, size_t nitems, uint64_t *rv, const char **why) {
    memset(errors, 0, nitems * sizeof *errors);
    s7p_rd r = s7p_rd_init(p, n);
    *rv = s7p_get_vlq64(&r);
    if (r.err) return *why = "the reply is cut short", -2;
    s7p_rv d = s7p_return_value(*rv);
    if (*rv && (d.source || d.code != 19)) return -1; /* anything but "executed with partial error" */
    bool any = false;
    while (s7p_left(&r)) {
        uint32_t nr = s7p_get_vlq32(&r);
        if (!nr) break;
        uint64_t e = s7p_get_vlq64(&r);
        if (r.err) return *rv ? -1 : (*why = "an error list item is cut short", -2);
        if (nr > nitems || errors[nr - 1]) return *rv ? -1 : (*why = "the reply names an item twice or one not asked for", -2);
        errors[nr - 1] = e ? e : 1;
        any = true;
    }
    if (r.err) return *rv ? -1 : (*why = "the reply is cut short", -2);
    if (*rv && !any) return -1;
    return 0;
}

/* The PValue after the ReturnValue, where some firmware puts a 0 byte first. */
static bool gvs_value(s7p_rd *r, bool (*ok)(uint8_t, uint8_t)) {
    if (s7p_get_vlq64(r) != 0 || r->err) return false;
    if (s7p_left(r) >= 2 && ok(r->p[r->off], r->p[r->off + 1])) return true;
    if (s7p_left(r) && r->p[r->off] == 0) r->off++;
    return s7p_left(r) >= 2 && ok(r->p[r->off], r->p[r->off + 1]);
}
static bool is_udint(uint8_t f, uint8_t d) { return d == S7P_DT_UDINT && !(f & 0x70); }
static bool is_bytes(uint8_t f, uint8_t d) { return d == S7P_DT_BLOB || (d == S7P_DT_USINT && (f & 0x10)); }

bool s7p_parse_protection_level(const uint8_t *p, size_t n, uint32_t *level) {
    s7p_rd r = s7p_rd_init(p, n);
    if (!gvs_value(&r, is_udint)) return false;
    r.off += 2;
    *level = s7p_get_vlq32(&r);
    return !r.err;
}

bool s7p_parse_gvs_bytes(const uint8_t *p, size_t n, s7p_buf *out) {
    s7p_rd r = s7p_rd_init(p, n);
    if (!gvs_value(&r, is_bytes)) return false;
    return s7p_pvalue_raw(&r, out, 4096, NULL, NULL);
}

/* ============================================================= the program */

static char *latin1_utf8(const uint8_t *s, size_t n) {
    gw_sb sb = {0};
    for (size_t i = 0; i < n; i++) {
        if (s[i] < 0x80) gw_sb_addc(&sb, (char)s[i]);
        else {
            gw_sb_addc(&sb, (char)(0xC0 | s[i] >> 6));
            gw_sb_addc(&sb, (char)(0x80 | (s[i] & 0x3F)));
        }
    }
    return gw_sb_take(&sb);
}

/* A name as the PLC sends it in a WString: UTF-16 when it holds a 0 byte, else one byte per character. */
static char *wname(const uint8_t *s, size_t n) {
    while (n >= 2 && memchr(s, 0, n) && !s[n - 1] && !s[n - 2]) n -= 2;
    if (!memchr(s, 0, n)) return latin1_utf8(s, n);
    size_t units = n / 2;
    if (units > S7_MAX_WSTRING) units = S7_MAX_WSTRING;
    uint8_t *b = malloc(4 + 2 * units);
    if (!b) return NULL;
    b[0] = b[2] = (uint8_t)(units >> 8);
    b[1] = b[3] = (uint8_t)units;
    memcpy(b + 4, s, 2 * units);
    s7_addr a = {.area = S7_DB, .db = 1, .type = S7_WSTRING, .len = (int)units};
    cJSON *j = s7_decode(&a, b);
    free(b);
    char *out = j && cJSON_IsString(j) ? strdup(j->valuestring) : NULL;
    cJSON_Delete(j);
    return out;
}

bool s7p_parse_program(const uint8_t *p, size_t n, s7p_db **dbs, size_t *ndbs, const char **why) {
    *dbs = NULL;
    *ndbs = 0;
    s7p_rd r = s7p_rd_init(p, n);
    uint64_t rv = s7p_get_vlq64(&r);
    if (r.err) return *why = "the reply is cut short", false;
    if (rv) return *why = "the PLC refused to list its program", false;
    struct {
        uint32_t rid, cls;
        char *name;
    } stack[S7P_MAX_DEPTH];
    int depth = 0;
    size_t cap = 0;
    bool ok = true;
    while (s7p_left(&r) && ok) {
        uint8_t tag = s7p_get_u8(&r);
        if (tag == 0xA1) {
            uint32_t rid = s7p_get_u32(&r), cls = s7p_get_vlq32(&r);
            s7p_get_vlq32(&r);
            s7p_get_vlq32(&r);
            if (r.err) break;
            if (depth == S7P_MAX_DEPTH) {
                *why = "the object tree nests too deep";
                ok = false;
                break;
            }
            stack[depth].rid = rid, stack[depth].cls = cls, stack[depth].name = NULL;
            depth++;
        } else if (tag == 0xA2) {
            if (!depth) continue;
            depth--;
            uint32_t rid = stack[depth].rid;
            if (stack[depth].cls == S7P_DB_CLASS && rid >> 16 == S7P_DB_AREA >> 16 && (rid & 0xFFFF)) {
                if (*ndbs == cap) {
                    if (cap >= 65536) {
                        free(stack[depth].name);
                        continue;
                    }
                    cap = cap ? cap * 2 : 16;
                    s7p_db *d = realloc(*dbs, cap * sizeof *d);
                    if (!d) {
                        free(stack[depth].name);
                        *why = "out of memory";
                        ok = false;
                        break;
                    }
                    *dbs = d;
                }
                char *name = stack[depth].name ? stack[depth].name : gw_printf("DB%u", rid & 0xFFFF);
                (*dbs)[(*ndbs)++] = (s7p_db){.rid = rid, .name = name};
            } else {
                free(stack[depth].name);
            }
        } else if (tag == 0xA3) {
            uint32_t id = s7p_get_vlq32(&r);
            s7p_buf v = {0};
            uint8_t dt = 0;
            /* the walk stops at the first value it cannot decode: the list is what came before */
            if (!s7p_pvalue_raw(&r, &v, 1u << 16, NULL, &dt)) {
                s7p_buf_free(&v);
                break;
            }
            if (id == 233 && depth && dt == S7P_DT_WSTRING && !stack[depth - 1].name) {
                stack[depth - 1].name = wname(v.p ? v.p : (const uint8_t *)"", v.n);
                if (stack[depth - 1].name && !*stack[depth - 1].name) gw_free_ptr(&stack[depth - 1].name);
            }
            s7p_buf_free(&v);
        }
    }
    while (depth > 0) free(stack[--depth].name);
    if (!ok) {
        s7p_dbs_free(*dbs, *ndbs);
        *dbs = NULL;
        *ndbs = 0;
    }
    return ok;
}

void s7p_dbs_free(s7p_db *dbs, size_t n) {
    for (size_t i = 0; i < n; i++) free(dbs[i].name);
    free(dbs);
}

/* ============================================================= type info */

typedef struct {
    s7p_types *types;
    bool found; /* the container was seen: only its children are types */
} tctx;

/* Offset info: the layout selected by bits 12..15 of the attribute flags (little endian). */
static bool offset_info(s7p_rd *r, int type, s7p_member *m) {
    static const uint8_t SIZE[16] = {104, 4, 12, 20, 68, 32, 48, 96, 4, 12, 20, 68, 32, 48, 96, 40};
    const uint8_t *d = s7p_get_bytes(r, SIZE[type]);
    if (!d) return false;
    switch (type) {
    case 1:
    case 8:
        m->offset = le16(type == 8 ? d : d + 2); /* the legacy form has the two swapped */
        return true;
    case 2:
    case 9:
        m->slen = type == 2 ? le16(d + 2) : le16(d); /* in a struct the u16 fields come swapped */
        m->offset = le32(d + 4);
        return true;
    case 3:
    case 10:
    case 4:
    case 11:
    case 6:
    case 13:
    case 7:
    case 14:
        m->slen = le16(d);
        m->offset = le32(d + 4);
        m->lower[0] = (int32_t)le32(d + 12);
        m->count[0] = le32(d + 16);
        m->total = m->count[0];
        m->ndims = 1;
        if (type == 4 || type == 11 || type == 7 || type == 14) {
            m->mdim = true;
            m->ndims = 0;
            for (int i = 0; i < 6; i++) {
                m->lower[i] = (int32_t)le32(d + 20 + 4 * i);
                m->count[i] = le32(d + 44 + 4 * i);
                if (m->count[i]) m->ndims = i + 1;
            }
            if (!m->ndims) m->ndims = 1, m->count[0] = 0; /* an empty array */
        }
        if (type == 6 || type == 13) m->has_rel = true, m->relation = le32(d + 28);
        if (type == 7 || type == 14) m->has_rel = true, m->relation = le32(d + 76);
        return true;
    case 5:
    case 12:
    case 15:
        m->offset = le32(d + 4);
        m->has_rel = true;
        m->relation = le32(d + 12);
        return true;
    case 0: /* an FB array: taken as a struct, as the reference does */
        m->offset = le32(d + 4);
        m->has_rel = true;
        m->relation = le32(d + 12);
        return true;
    }
    return false;
}

static bool vartypes(s7p_rd *r, s7p_member **ms, size_t *n, size_t *cap) {
    bool first = true;
    for (;;) {
        uint16_t blen = s7p_get_u16(r);
        if (r->err) return false;
        if (!blen) return true;
        if (blen > s7p_left(r)) return false;
        size_t end = r->off + blen;
        if (first) {
            s7p_get_bytes(r, 4); /* FirstId */
            first = false;
        }
        do {
            const uint8_t *h = s7p_get_bytes(r, 12);
            if (!h) return false;
            s7p_member m = {.lid = le32(h), .crc = le32(h + 4), .sdt = h[8]};
            uint16_t af = (uint16_t)(h[9] << 8 | h[10]);
            m.bit = (uint8_t)(m.sdt == S7P_SDT_BBOOL ? h[11] & 7 : af & 7);
            if (!offset_info(r, af >> 12 & 0xF, &m)) return false;
            if (ms) {
                if (*n == *cap) {
                    size_t nc = *cap ? *cap * 2 : 16;
                    s7p_member *g = realloc(*ms, nc * sizeof *g);
                    if (!g) return false;
                    *ms = g;
                    *cap = nc;
                }
                (*ms)[(*n)++] = m;
            }
        } while (r->off < end);
    }
}

/* Copy of a name with invalid UTF-8 replaced, so it can go into JSON. */
static char *clean_utf8(const uint8_t *s, size_t n) {
    char *o = malloc(n + 1);
    if (!o) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < n;) {
        uint8_t c = s[i];
        int len = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 && c >= 0xC2 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 && c <= 0xF4 ? 4 : 0;
        bool ok = len && i + (size_t)len <= n && c;
        for (int j = 1; ok && j < len; j++) ok = (s[i + (size_t)j] & 0xC0) == 0x80;
        if (ok) {
            memcpy(o + k, s + i, (size_t)len);
            k += (size_t)len;
            i += (size_t)len;
        } else {
            o[k++] = '?';
            i++;
        }
    }
    o[k] = 0;
    return o;
}

static bool varnames(s7p_rd *r, char ***names, size_t *n, size_t *cap) {
    for (;;) {
        uint16_t blen = s7p_get_u16(r);
        if (r->err) return false;
        if (!blen) return true;
        if (blen > s7p_left(r)) return false;
        size_t end = r->off + blen;
        while (r->off < end) {
            uint8_t len = s7p_get_u8(r);
            const uint8_t *s = s7p_get_bytes(r, len);
            s7p_get_u8(r);
            if (r->err) return false;
            if (names) {
                if (*n == *cap) {
                    size_t nc = *cap ? *cap * 2 : 16;
                    char **g = realloc(*names, nc * sizeof *g);
                    if (!g) return false;
                    *names = g;
                    *cap = nc;
                }
                if (!((*names)[*n] = clean_utf8(s, len))) return false;
                (*n)++;
            }
        }
    }
}

static void type_free(s7p_type *t) {
    for (size_t i = 0; i < t->n; i++) free(t->m[i].name);
    free(t->m);
    *t = (s7p_type){0};
}

static bool add_type(s7p_types *ts, s7p_type *t) {
    if (ts->n % 64 == 0) {
        s7p_type *g = realloc(ts->t, (ts->n + 64) * sizeof *g);
        if (!g) return false;
        ts->t = g;
    }
    ts->t[ts->n++] = *t;
    return true;
}

static bool parse_obj(s7p_rd *r, int depth, tctx *c, s7p_type *fill) {
    if (depth > S7P_MAX_DEPTH) return false;
    s7p_get_u8(r); /* 0xA1 */
    uint32_t rid = s7p_get_u32(r), cls = s7p_get_vlq32(r);
    s7p_get_vlq32(r);
    s7p_get_vlq32(r);
    if (r->err) return false;
    bool container = cls == 534 && !c->found;
    if (container) c->found = true;
    s7p_member *ms = NULL;
    char **names = NULL;
    size_t nm = 0, cm = 0, nn = 0, cn = 0;
    bool ok = true;
    if (fill) fill->rid = rid;
    while (ok && s7p_left(r)) {
        uint8_t tag = r->p[r->off];
        if (tag == 0xA1) {
            if (container) {
                s7p_type t = {0};
                ok = parse_obj(r, depth + 1, c, &t) && add_type(c->types, &t);
                if (!ok) type_free(&t);
            } else {
                ok = parse_obj(r, depth + 1, c, NULL);
            }
            continue;
        }
        r->off++;
        if (tag == 0xA2) break;
        if (tag == 0xA3) {
            uint32_t id = s7p_get_vlq32(r);
            s7p_buf v = {0};
            ok = s7p_pvalue_raw(r, &v, 1u << 16, NULL, NULL);
            if (ok && fill && id == 1502) { /* TComSize: big endian */
                uint32_t u = 0;
                for (size_t i = 0; i < v.n && i < 4; i++) u = u << 8 | v.p[i];
                fill->tcom_size = u;
            }
            s7p_buf_free(&v);
        } else if (tag == 0xAB) {
            ok = vartypes(r, fill ? &ms : NULL, &nm, &cm);
        } else if (tag == 0xAC) {
            ok = varnames(r, fill ? &names : NULL, &nn, &cn);
        }
        /* any other byte: skipped, as the reference does */
    }
    if (fill && ok) {
        for (size_t i = 0; i < nm; i++) {
            ms[i].name = i < nn ? names[i] : strdup("");
            if (!ms[i].name) ok = false;
        }
        for (size_t i = nm; i < nn; i++) free(names[i]);
        fill->m = ms;
        fill->n = nm;
        if (!ok) type_free(fill);
    } else {
        for (size_t i = 0; i < nn; i++) free(names[i]);
        free(ms);
    }
    free(names);
    return ok && !r->err;
}

static int cmp_type(const void *a, const void *b) {
    uint32_t x = ((const s7p_type *)a)->rid, y = ((const s7p_type *)b)->rid;
    return x < y ? -1 : x > y;
}

bool s7p_parse_types(const uint8_t *p, size_t n, s7p_types *out, const char **why) {
    *out = (s7p_types){0};
    s7p_rd r = s7p_rd_init(p, n);
    uint32_t rv = s7p_get_vlq32(&r);
    if (r.err) return *why = "the reply is cut short", false;
    if (rv) return *why = "the PLC refused to list the types", false;
    while (s7p_left(&r) && r.p[r.off] != 0xA1) r.off++;
    tctx c = {.types = out};
    while (s7p_left(&r) && r.p[r.off] == 0xA1)
        if (!parse_obj(&r, 0, &c, NULL)) {
            s7p_types_free(out);
            return *why = "malformed type information", false;
        }
    if (out->n) qsort(out->t, out->n, sizeof *out->t, cmp_type);
    return true;
}

void s7p_types_free(s7p_types *t) {
    for (size_t i = 0; i < t->n; i++) type_free(&t->t[i]);
    free(t->t);
    *t = (s7p_types){0};
}

const s7p_type *s7p_type_find(const s7p_types *t, uint32_t rid) {
    s7p_type key = {.rid = rid};
    return t->n ? bsearch(&key, t->t, t->n, sizeof *t->t, cmp_type) : NULL;
}

/* ============================================================ symbol names */

void s7p_path_free(s7p_path *p) {
    for (size_t i = 0; i < p->n; i++) free(p->p[i].name);
    free(p->p);
    *p = (s7p_path){0};
}

static bool path_fail(s7p_path *out, char **why, char *msg) {
    s7p_path_free(out);
    *why = msg;
    return false;
}

bool s7p_path_parse(const char *s, s7p_path *out, char **why) {
    *out = (s7p_path){0};
    const char *p = s;
    size_t cap = 0;
    for (;;) {
        s7p_part part = {0};
        if (*p == '[') {
            if (!out->n) return path_fail(out, why, strdup("a symbol starts with a data block name"));
            p++;
            for (;;) {
                while (*p == ' ') p++;
                char *end;
                long v = strtol(p, &end, 10);
                if (end == p || v < INT32_MIN || v > INT32_MAX) return path_fail(out, why, strdup("expected an integer index"));
                if (part.nidx == 6) return path_fail(out, why, strdup("an array has at most 6 dimensions"));
                part.idx[part.nidx++] = (int32_t)v;
                p = end;
                while (*p == ' ') p++;
                if (*p == ',') {
                    p++;
                    continue;
                }
                if (*p != ']') return path_fail(out, why, strdup("expected ']'"));
                p++;
                break;
            }
        } else {
            gw_sb sb = {0};
            if (*p == '"') {
                for (p++;; p++) {
                    if (!*p) {
                        gw_sb_free(&sb);
                        return path_fail(out, why, strdup("unterminated quote"));
                    }
                    if (*p == '"') {
                        if (p[1] != '"') break;
                        p++;
                    }
                    gw_sb_addc(&sb, *p);
                }
                p++;
            } else {
                while (*p && *p != '.' && *p != '[' && *p != ']' && *p != '"') gw_sb_addc(&sb, *p++);
            }
            part.name = gw_sb_take(&sb);
            if (!*part.name) {
                free(part.name);
                return path_fail(out, why, strdup("empty name"));
            }
        }
        if (out->n == 64) {
            free(part.name);
            return path_fail(out, why, strdup("the symbol nests too deep"));
        }
        if (out->n == cap) {
            cap = cap ? cap * 2 : 8;
            s7p_part *g = realloc(out->p, cap * sizeof *g);
            if (!g) {
                free(part.name);
                return path_fail(out, why, strdup("out of memory"));
            }
            out->p = g;
        }
        out->p[out->n++] = part;
        if (!*p) return true;
        if (*p == '.') {
            p++;
            if (!*p || *p == '.' || *p == '[') return path_fail(out, why, strdup("expected a name after '.'"));
        } else if (*p != '[') {
            return path_fail(out, why, gw_printf("unexpected '%c'", *p));
        }
    }
}

char *s7p_path_format(const s7p_path *p, size_t nparts) {
    gw_sb sb = {0};
    for (size_t i = 0; i < nparts && i < p->n; i++) {
        const s7p_part *q = &p->p[i];
        if (!q->name) {
            gw_sb_addc(&sb, '[');
            for (int k = 0; k < q->nidx; k++) gw_sb_addf(&sb, k ? ",%d" : "%d", q->idx[k]);
            gw_sb_addc(&sb, ']');
            continue;
        }
        if (i) gw_sb_addc(&sb, '.');
        bool quote = !i || strpbrk(q->name, ".[]\" ");
        if (quote) gw_sb_addc(&sb, '"');
        for (const char *c = q->name; *c; c++) {
            if (*c == '"') gw_sb_addc(&sb, '"');
            gw_sb_addc(&sb, *c);
        }
        if (quote) gw_sb_addc(&sb, '"');
    }
    return gw_sb_take(&sb);
}

int64_t s7p_element_id(const s7p_member *m, const int32_t *idx, int nidx, const char **why) {
    if (!m->ndims) return *why = "not an array", -1;
    if (nidx != m->ndims) return *why = "wrong number of indices for the array", -1;
    if (!m->mdim) {
        int64_t e = (int64_t)idx[0] - m->lower[0];
        if (e < 0 || e >= (int64_t)m->count[0]) return *why = "index out of the array bounds", -1;
        return e;
    }
    /* Stored dimensions run the other way round: [0] is the last declared one and
     * varies fastest. A Bool array pads each row of that dimension to whole bytes. */
    int64_t lin = 0, stride = 1;
    for (int k = 0; k < m->ndims; k++) {
        int64_t x = (int64_t)idx[m->ndims - 1 - k] - m->lower[k];
        if (x < 0 || x >= (int64_t)m->count[k]) return *why = "index out of the array bounds", -1;
        lin += x * stride;
        stride *= m->count[k];
        if (stride > 0xFFFFFFFFll) return *why = "the array is too large", -1;
    }
    if (lin >= (int64_t)m->total) return *why = "index out of the array bounds", -1;
    bool bits = !m->has_rel && (m->sdt == S7P_SDT_BOOL || m->sdt == S7P_SDT_BBOOL);
    if (bits && m->count[0] % 8) {
        int64_t row = ((int64_t)m->count[0] + 7) / 8 * 8;
        int64_t x0 = lin % m->count[0];
        lin = x0 + row * (lin / m->count[0]);
        if (lin > 0xFFFFFFFFll) return *why = "the array is too large", -1;
    }
    return lin;
}

static const s7p_member *find_member(const s7p_type *t, const char *name) {
    for (size_t i = 0; i < t->n; i++)
        if (!strcmp(t->m[i].name, name)) return &t->m[i];
    /* TIA Portal names are not case-sensitive */
    for (size_t i = 0; i < t->n; i++)
        if (!strcasecmp(t->m[i].name, name)) return &t->m[i];
    return NULL;
}

bool s7p_resolve(const s7p_types *types, uint32_t db_rid, const s7p_type *db_type, const s7p_path *path, s7p_sym *out,
                 char **why) {
    *out = (s7p_sym){.kind = S7P_SYM_STRUCT, .area = db_rid, .type = db_type};
    enum { AT_STRUCT, AT_ARRAY, AT_LEAF } at = AT_STRUCT;
    const s7p_type *cur = db_type;
    const s7p_member *m = NULL;
    for (size_t i = 1; i < path->n; i++) {
        const s7p_part *q = &path->p[i];
        char *here = s7p_path_format(path, i);
        if (out->nlids + 2 > sizeof out->lids / sizeof out->lids[0]) {
            free(here);
            return *why = strdup("the symbol nests too deep"), false;
        }
        if (q->name) {
            if (at != AT_STRUCT) {
                *why = gw_printf("%s has no members", here);
                free(here);
                return false;
            }
            if (!cur) {
                *why = gw_printf("the PLC did not describe the type of %s", here);
                free(here);
                return false;
            }
            m = find_member(cur, q->name);
            if (!m) {
                *why = gw_printf("%s has no member \"%s\"", here, q->name);
                free(here);
                return false;
            }
            out->lids[out->nlids++] = m->lid;
            out->crc = m->crc;
            out->element = false;
            if (m->ndims) at = AT_ARRAY;
            else if (m->has_rel) at = AT_STRUCT, cur = s7p_type_find(types, m->relation);
            else at = AT_LEAF;
        } else {
            if (at != AT_ARRAY) {
                *why = gw_printf("%s is not an array", here);
                free(here);
                return false;
            }
            const char *w = NULL;
            int64_t id = s7p_element_id(m, q->idx, q->nidx, &w);
            if (id < 0) {
                *why = gw_printf("%s: %s", here, w);
                free(here);
                return false;
            }
            out->lids[out->nlids++] = (uint32_t)id;
            out->element = true;
            if (m->has_rel) {
                out->lids[out->nlids++] = 1; /* a struct element: its members follow */
                at = AT_STRUCT;
                cur = s7p_type_find(types, m->relation);
            } else {
                at = AT_LEAF;
            }
        }
        free(here);
    }
    out->m = m;
    out->type = at == AT_STRUCT ? cur : NULL;
    out->kind = at == AT_LEAF ? S7P_SYM_LEAF : at == AT_ARRAY ? S7P_SYM_ARRAY : S7P_SYM_STRUCT;
    return true;
}

/* ================================================================= values */

enum { W_SCALAR, W_USINT, W_BYTES, W_WORDS };
static const struct {
    int sdt;
    const char *name, *dt;
    int s7;        /* s7_type, or -1 for one decoded here */
    uint8_t wire;  /* PValue type of a write */
    int how;       /* W_SCALAR typed scalar, W_USINT the byte as USINT, W_BYTES/W_WORDS a USINT/UINT array */
} SDT[] = {
    {S7P_SDT_BOOL, "Bool", "bool", S7_BOOL, S7P_DT_BOOL, W_SCALAR},
    {S7P_SDT_BBOOL, "BBool", "bool", S7_BOOL, S7P_DT_BOOL, W_SCALAR},
    {S7P_SDT_BYTE, "Byte", "uint8", S7_BYTE, S7P_DT_BYTE, W_SCALAR},
    {S7P_SDT_CHAR, "Char", "string", S7_CHAR, S7P_DT_USINT, W_USINT},
    {S7P_SDT_WORD, "Word", "uint16", S7_WORD, S7P_DT_WORD, W_SCALAR},
    {S7P_SDT_INT, "Int", "int16", S7_INT, S7P_DT_INT, W_SCALAR},
    {S7P_SDT_DWORD, "DWord", "uint32", S7_DWORD, S7P_DT_DWORD, W_SCALAR},
    {S7P_SDT_DINT, "DInt", "int32", S7_DINT, S7P_DT_DINT, W_SCALAR},
    {S7P_SDT_REAL, "Real", "float", S7_REAL, S7P_DT_REAL, W_SCALAR},
    {S7P_SDT_DATE, "Date", "datetime", S7_DATE, S7P_DT_UINT, W_SCALAR},
    {S7P_SDT_TOD, "Time_Of_Day", "uint32", S7_TOD, S7P_DT_UDINT, W_SCALAR},
    {S7P_SDT_TIME, "Time", "int32", S7_TIME, S7P_DT_DINT, W_SCALAR},
    {S7P_SDT_S5TIME, "S5Time", "uint32", S7_S5TIME, S7P_DT_WORD, W_SCALAR},
    {S7P_SDT_DT, "Date_And_Time", "datetime", S7_DT, S7P_DT_USINT, W_BYTES},
    {S7P_SDT_STRING, "String", "string", S7_STRING, S7P_DT_USINT, W_BYTES},
    {S7P_SDT_LREAL, "LReal", "double", S7_LREAL, S7P_DT_LREAL, W_SCALAR},
    {S7P_SDT_ULINT, "ULInt", "uint64", S7_ULINT, S7P_DT_ULINT, W_SCALAR},
    {S7P_SDT_LINT, "LInt", "int64", S7_LINT, S7P_DT_LINT, W_SCALAR},
    {S7P_SDT_LWORD, "LWord", "uint64", S7_LWORD, S7P_DT_LWORD, W_SCALAR},
    {S7P_SDT_USINT, "USInt", "uint8", S7_USINT, S7P_DT_USINT, W_SCALAR},
    {S7P_SDT_UINT, "UInt", "uint16", S7_UINT, S7P_DT_UINT, W_SCALAR},
    {S7P_SDT_UDINT, "UDInt", "uint32", S7_UDINT, S7P_DT_UDINT, W_SCALAR},
    {S7P_SDT_SINT, "SInt", "int8", S7_SINT, S7P_DT_SINT, W_SCALAR},
    {S7P_SDT_WCHAR, "WChar", "string", -1, S7P_DT_UINT, W_SCALAR},
    {S7P_SDT_WSTRING, "WString", "string", S7_WSTRING, S7P_DT_UINT, W_WORDS},
    {S7P_SDT_LTIME, "LTime", "int64", -1, S7P_DT_TIMESPAN, W_SCALAR},
    {S7P_SDT_LTOD, "LTime_Of_Day", "uint64", -1, S7P_DT_ULINT, W_SCALAR},
    {S7P_SDT_LDT, "LDT", "datetime", -1, S7P_DT_TIMESTAMP, W_SCALAR},
    {S7P_SDT_DTL, "DTL", "datetime", S7_DTL, 0, W_SCALAR},
};
#define NSDT (sizeof SDT / sizeof SDT[0])

static int sdt_index(int sdt) {
    for (size_t i = 0; i < NSDT; i++)
        if (SDT[i].sdt == sdt) return (int)i;
    return -1;
}

const char *s7p_sdt_name(int sdt) {
    int i = sdt_index(sdt);
    if (i >= 0) return SDT[i].name;
    return sdt == S7P_SDT_STRUCT ? "Struct" : sdt == S7P_SDT_ARRAY ? "Array" : NULL;
}

const char *s7p_sdt_datatype(int sdt) {
    int i = sdt_index(sdt);
    return i >= 0 ? SDT[i].dt : NULL;
}

static uint64_t be64(const uint8_t *b, size_t n) {
    uint64_t u = 0;
    for (size_t i = 0; i < n; i++) u = u << 8 | b[i];
    return u;
}

cJSON *s7p_decode_value(int sdt, const uint8_t *raw, size_t n, const char **why) {
    int i = sdt_index(sdt);
    if (i < 0 || sdt == S7P_SDT_DTL) return *why = "the connector does not convert this PLC type", NULL;
    static const uint8_t zero[1];
    if (!raw) raw = zero;
    if (SDT[i].s7 < 0) {
        switch (sdt) {
        case S7P_SDT_WCHAR: {
            if (n != 2) break;
            uint16_t c = (uint16_t)(raw[0] << 8 | raw[1]);
            if (c >= 0xD800 && c <= 0xDFFF) return *why = "the PLC holds half a UTF-16 character", NULL;
            uint8_t b[6] = {0, 1, 0, 1, raw[0], raw[1]};
            s7_addr a = {.area = S7_DB, .db = 1, .type = S7_WSTRING, .len = 1};
            return s7_decode(&a, b);
        }
        case S7P_SDT_LTIME:
            if (n != 8) break;
            return cJSON_CreateNumber((double)(int64_t)be64(raw, 8));
        case S7P_SDT_LTOD: {
            if (n != 8) break;
            uint64_t ns = be64(raw, 8);
            if (ns >= 86400000000000ull) return *why = "the PLC holds a time of day past midnight", NULL;
            return cJSON_CreateNumber((double)ns);
        }
        case S7P_SDT_LDT: {
            if (n != 8) break;
            int64_t ns = (int64_t)be64(raw, 8);
            if (ns < 0) return *why = "the PLC holds a time before 1970", NULL;
            char b[32];
            return cJSON_CreateString(gw_ts_format(ns / 1000000, b));
        }
        }
        return *why = "the PLC sent a value of the wrong size", NULL;
    }
    s7_addr a = {.area = S7_DB, .db = 1, .type = (s7_type)SDT[i].s7};
    if (a.type == S7_STRING) {
        /* [max][length][characters]: a value cut short is not a string */
        if (n < 2 || raw[0] > S7_MAX_STRING || raw[1] > raw[0] || (size_t)raw[1] + 2 > n)
            return *why = "the PLC sent a malformed STRING", NULL;
        a.len = raw[1];
    } else if (a.type == S7_WSTRING) {
        if (n < 4) return *why = "the PLC sent a malformed WSTRING", NULL;
        size_t max = (size_t)raw[0] << 8 | raw[1], len = (size_t)raw[2] << 8 | raw[3];
        if (max > S7_MAX_WSTRING || len > max || 4 + 2 * len > n) return *why = "the PLC sent a malformed WSTRING", NULL;
        a.len = (int)len;
    } else if ((size_t)s7_size(&a) != n) {
        return *why = "the PLC sent a value of the wrong size", NULL;
    }
    cJSON *j = s7_decode(&a, raw);
    if (!j) *why = "the PLC holds a value the type cannot represent";
    return j;
}

/* s7_encode, with its message about a byte address turned into one about the symbol. */
static bool encode_s7(const s7_addr *a, const char *type, const cJSON *value, uint8_t *buf, gw_err *err) {
    gw_err e = {0};
    if (s7_encode(a, value, buf, &e)) return true;
    const char *m = e.message ? strstr(e.message, ": ") : NULL;
    gw_fail(err, "invalid_request", 422, "cannot write %s: %s", type, m ? m + 2 : "invalid value");
    gw_err_clear(&e);
    return false;
}

static bool integral(const cJSON *v, double lo, double hi, double *out) {
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || v->valuedouble != floor(v->valuedouble) ||
        v->valuedouble < lo || v->valuedouble > hi)
        return false;
    *out = v->valuedouble;
    return true;
}

bool s7p_encode_value(int sdt, int slen, const cJSON *value, s7p_buf *pv, gw_err *err) {
    int i = sdt_index(sdt);
    if (i < 0 || sdt == S7P_SDT_DTL)
        return gw_fail(err, "invalid_request", 422, "the connector cannot write this PLC type");
    if (!value) return gw_fail(err, "invalid_request", 422, "cannot write null to a %s", SDT[i].name);
    const char *name = SDT[i].name;
    uint8_t b[2 * S7_MAX_WSTRING + 8];
    size_t n = 0;
    if (SDT[i].s7 < 0) {
        double d;
        switch (sdt) {
        case S7P_SDT_WCHAR: {
            s7_addr a = {.area = S7_DB, .db = 1, .type = S7_WSTRING, .len = 1};
            if (!encode_s7(&a, name, value, b, err)) return false;
            if (b[3] != 1) return gw_fail(err, "invalid_request", 422, "cannot write WChar: expected one character");
            memmove(b, b + 4, 2);
            n = 2;
            break;
        }
        case S7P_SDT_LTIME:
            if (!integral(value, -9223372036854775808.0, 9223372036854774784.0, &d))
                return gw_fail(err, "invalid_request", 422, "cannot write LTime: expected an integer number of nanoseconds");
            be_bytes(b, (uint64_t)(int64_t)d, 8);
            n = 8;
            break;
        case S7P_SDT_LTOD:
            if (!integral(value, 0, 86399999999999.0, &d))
                return gw_fail(err, "invalid_request", 422, "cannot write LTime_Of_Day: expected nanoseconds since midnight");
            be_bytes(b, (uint64_t)d, 8);
            n = 8;
            break;
        case S7P_SDT_LDT: {
            int64_t ms;
            if (!gw_ts_parse(value, &ms) || ms < 0 || ms > 9223372036854LL)
                return gw_fail(err, "invalid_request", 422, "cannot write LDT: expected an RFC 3339 timestamp from 1970 to 2262");
            be_bytes(b, (uint64_t)ms * 1000000u, 8);
            n = 8;
            break;
        }
        }
    } else {
        s7_addr a = {.area = S7_DB, .db = 1, .type = (s7_type)SDT[i].s7};
        if (a.type == S7_STRING || a.type == S7_WSTRING) {
            /* written with the declared length: a PLC refuses a STRING[10] sent as STRING[254] */
            int max = a.type == S7_STRING ? S7_MAX_STRING : S7_MAX_WSTRING;
            if (slen < 1 || slen > max)
                return gw_fail(err, "invalid_request", 422, "cannot write %s: its declared length is unknown", name);
            a.len = slen;
        }
        if (!encode_s7(&a, name, value, b, err)) return false;
        n = (size_t)s7_size(&a);
    }
    bool ok;
    switch (SDT[i].how) {
    case W_USINT: ok = s7p_pvalue_typed(pv, S7P_DT_USINT, b, 1); break;
    case W_BYTES: ok = s7p_pvalue_array(pv, S7P_DT_USINT, b, n); break;
    case W_WORDS: ok = s7p_pvalue_array(pv, S7P_DT_UINT, b, n); break;
    default: ok = s7p_pvalue_typed(pv, SDT[i].wire, b, n); break;
    }
    if (!ok || pv->err) return gw_fail(err, "internal", 500, "cannot encode %s", name);
    return true;
}

const char *const s7p_dtl_members[8] = {"YEAR", "MONTH", "DAY", "WEEKDAY", "HOUR", "MINUTE", "SECOND", "NANOSECOND"};
static const int DTL_SIZE[8] = {2, 1, 1, 1, 1, 1, 1, 4};

cJSON *s7p_dtl_decode(const s7p_buf raw[8], const char **why) {
    uint8_t b[12];
    size_t at = 0;
    for (int i = 0; i < 8; i++) {
        if (raw[i].n != (size_t)DTL_SIZE[i]) return *why = "the PLC sent a DTL member of the wrong size", NULL;
        memcpy(b + at, raw[i].p, raw[i].n);
        at += raw[i].n;
    }
    s7_addr a = {.area = S7_DB, .db = 1, .type = S7_DTL};
    cJSON *j = s7_decode(&a, b);
    if (!j) *why = "the PLC holds a DTL that is not a valid time";
    return j;
}

bool s7p_dtl_encode(const cJSON *value, s7p_buf pv[8], gw_err *err) {
    uint8_t b[12];
    if (!value) return gw_fail(err, "invalid_request", 422, "cannot write null to a DTL");
    s7_addr a = {.area = S7_DB, .db = 1, .type = S7_DTL};
    if (!encode_s7(&a, "DTL", value, b, err)) return false;
    static const uint8_t WIRE[8] = {S7P_DT_UINT, S7P_DT_USINT, S7P_DT_USINT, S7P_DT_USINT,
                                    S7P_DT_USINT, S7P_DT_USINT, S7P_DT_USINT, S7P_DT_UDINT};
    size_t at = 0;
    for (int i = 0; i < 8; i++) {
        if (!s7p_pvalue_typed(&pv[i], WIRE[i], b + at, (size_t)DTL_SIZE[i]))
            return gw_fail(err, "internal", 500, "cannot encode DTL");
        at += (size_t)DTL_SIZE[i];
    }
    return true;
}

/* =========================================================== legitimation */

static bool digest(const EVP_MD *md, const void *p, size_t n, uint8_t *out) {
    unsigned len = 0;
    return EVP_Digest(p, n, out, &len, md, NULL) == 1;
}

bool s7p_legit_legacy(const char *password, const uint8_t *challenge, size_t n, uint8_t out[20]) {
    if (n < 20 || !digest(EVP_sha1(), password, strlen(password), out)) return false;
    for (int i = 0; i < 20; i++) out[i] ^= challenge[i];
    return true;
}

bool s7p_legit_new(const char *password, const uint8_t *challenge, size_t n, const uint8_t oms[32], s7p_buf *out) {
    if (n < 16) return false;
    uint8_t sha[20], key[32];
    if (!digest(EVP_sha1(), password, strlen(password), sha) || !digest(EVP_sha256(), oms, 32, key)) return false;
    /* the credentials struct: type 1 (password hash only), an empty user name, the SHA-1 of the password */
    s7p_buf pt = {0};
    s7p_put(&pt, (uint8_t[]){0x00, S7P_DT_STRUCT}, 2);
    s7p_u32(&pt, 40400);
    s7p_vlq32(&pt, 40401);
    s7p_put(&pt, (uint8_t[]){0x00, S7P_DT_UDINT}, 2);
    s7p_vlq32(&pt, 1);
    s7p_vlq32(&pt, 40402);
    s7p_put(&pt, (uint8_t[]){0x00, S7P_DT_BLOB, 0x00}, 3);
    s7p_vlq32(&pt, 0);
    s7p_vlq32(&pt, 40403);
    s7p_put(&pt, (uint8_t[]){0x00, S7P_DT_BLOB, 0x00}, 3);
    s7p_vlq32(&pt, 20);
    s7p_put(&pt, sha, 20);
    s7p_u8(&pt, 0);
    bool ok = false;
    EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
    uint8_t ct[256];
    int l1 = 0, l2 = 0;
    if (c && !pt.err && pt.n < sizeof ct - 16 && EVP_EncryptInit_ex(c, EVP_aes_256_cbc(), NULL, key, challenge) == 1 &&
        EVP_EncryptUpdate(c, ct, &l1, pt.p, (int)pt.n) == 1 && EVP_EncryptFinal_ex(c, ct + l1, &l2) == 1) {
        s7p_put(out, ct, (size_t)(l1 + l2));
        ok = !out->err;
    }
    EVP_CIPHER_CTX_free(c);
    s7p_buf_free(&pt);
    return ok;
}
