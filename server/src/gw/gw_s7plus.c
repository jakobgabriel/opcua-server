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
#include "gw_s7plus_int.h"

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

uint32_t s7pi_le32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
uint16_t s7pi_le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* ================================================================ PValues */

/* Append to out unless that passes max; NULL out only checks. */
static bool emit(s7p_buf *out, size_t max, const void *p, size_t n) {
    if (!out) return true;
    if (n > max || out->n > max - n) return false;
    s7p_put(out, p, n);
    return !out->err;
}

void s7pi_be_bytes(uint8_t *b, uint64_t v, int n) {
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
    case S7P_DT_ULINT: s7pi_be_bytes(b, s7p_get_vlq64(r), 8); return !r->err && emit(out, max, b, 8);
    case S7P_DT_LINT:
    case S7P_DT_TIMESPAN: s7pi_be_bytes(b, (uint64_t)s7p_get_svlq64(r), 8); return !r->err && emit(out, max, b, 8);
    case S7P_DT_DINT: s7pi_be_bytes(b, (uint32_t)s7p_get_svlq32(r), 4); return !r->err && emit(out, max, b, 4);
    case S7P_DT_UDINT:
    case S7P_DT_AID: s7pi_be_bytes(b, s7p_get_vlq32(r), 4); return !r->err && emit(out, max, b, 4);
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
