/* Protobuf wire format; see gw_sp_pb.h. */
#include "gw_sp_pb.h"

#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- reading */

static bool varint_max(gw_pb_rd *r, uint64_t *v, int max) {
    uint64_t x = 0;
    for (int i = 0; i < max; i++) {
        if (r->p >= r->end) return false;
        uint8_t b = *r->p++;
        /* a 10th byte's bits past 64 are dropped, as protobuf does */
        x |= (uint64_t)(b & 0x7f) << (7 * i);
        if (!(b & 0x80)) {
            *v = x;
            return true;
        }
    }
    return false;
}

bool gw_pb_varint(gw_pb_rd *r, uint64_t *v) { return varint_max(r, v, 10); }

static bool fixed(gw_pb_rd *r, size_t n, uint64_t *v) {
    if ((size_t)(r->end - r->p) < n) return false;
    uint64_t x = 0;
    for (size_t i = 0; i < n; i++) x |= (uint64_t)r->p[i] << (8 * i);
    r->p += n;
    *v = x;
    return true;
}

int gw_pb_next(gw_pb_rd *r, gw_pb_field *f) {
    if (r->p >= r->end) return 0;
    uint64_t key;
    if (!varint_max(r, &key, 5)) return -1; /* a key is a 32-bit varint: at most 5 bytes */
    if (key >> 3 == 0 || key > 0xffffffffu) return -1;
    f->field = (uint32_t)(key >> 3);
    f->wt = (int)(key & 7);
    f->data = NULL;
    f->len = 0;
    f->v = 0;
    switch (f->wt) {
    case GW_PB_VARINT: return gw_pb_varint(r, &f->v) ? 1 : -1;
    case GW_PB_FIXED64: return fixed(r, 8, &f->v) ? 1 : -1;
    case GW_PB_FIXED32: return fixed(r, 4, &f->v) ? 1 : -1;
    case GW_PB_LEN: {
        uint64_t n;
        if (!gw_pb_varint(r, &n) || n > (uint64_t)(r->end - r->p)) return -1;
        f->data = r->p;
        f->len = (size_t)n;
        r->p += n;
        return 1;
    }
    default: return -1; /* groups (3, 4) and the unassigned 6, 7 */
    }
}

long gw_pb_count(const void *data, size_t len, uint32_t field, bool packed) {
    gw_pb_rd r = gw_pb_reader(data, len);
    gw_pb_field f;
    long n = 0;
    int rc;
    while ((rc = gw_pb_next(&r, &f)) > 0) {
        if (f.field != field) continue;
        if (f.wt == GW_PB_LEN && packed) {
            for (size_t i = 0; i < f.len; i++) n += !(f.data[i] & 0x80);
        } else {
            n++;
        }
    }
    return rc < 0 ? -1 : n;
}

/* ---------------------------------------------------------------- writing */

static bool reserve(gw_pb_wr *w, size_t extra) {
    if (w->oom) return false;
    if (w->cap - w->n >= extra) return true;
    size_t cap = w->cap ? w->cap : 256;
    while (cap - w->n < extra) {
        if (cap > SIZE_MAX / 2) {
            w->oom = true;
            return false;
        }
        cap *= 2;
    }
    uint8_t *b = realloc(w->b, cap);
    if (!b) {
        w->oom = true;
        return false;
    }
    w->b = b;
    w->cap = cap;
    return true;
}

static size_t varint_len(uint64_t v) {
    size_t n = 1;
    while (v >= 0x80) v >>= 7, n++;
    return n;
}

static void raw_varint(gw_pb_wr *w, uint64_t v) {
    if (!reserve(w, 10)) return;
    while (v >= 0x80) {
        w->b[w->n++] = (uint8_t)(v | 0x80);
        v >>= 7;
    }
    w->b[w->n++] = (uint8_t)v;
}

static void key(gw_pb_wr *w, uint32_t field, int wt) { raw_varint(w, (uint64_t)field << 3 | (uint64_t)wt); }

static void raw_fixed(gw_pb_wr *w, uint64_t v, size_t n) {
    if (!reserve(w, n)) return;
    for (size_t i = 0; i < n; i++) w->b[w->n++] = (uint8_t)(v >> (8 * i));
}

void gw_pb_put_varint(gw_pb_wr *w, uint32_t field, uint64_t v) {
    key(w, field, GW_PB_VARINT);
    raw_varint(w, v);
}

void gw_pb_put_fixed32(gw_pb_wr *w, uint32_t field, uint32_t v) {
    key(w, field, GW_PB_FIXED32);
    raw_fixed(w, v, 4);
}

void gw_pb_put_fixed64(gw_pb_wr *w, uint32_t field, uint64_t v) {
    key(w, field, GW_PB_FIXED64);
    raw_fixed(w, v, 8);
}

void gw_pb_put_bytes(gw_pb_wr *w, uint32_t field, const void *data, size_t len) {
    key(w, field, GW_PB_LEN);
    raw_varint(w, len);
    if (!len || !reserve(w, len)) return;
    memcpy(w->b + w->n, data, len);
    w->n += len;
}

void gw_pb_put_str(gw_pb_wr *w, uint32_t field, const char *s) { gw_pb_put_bytes(w, field, s, s ? strlen(s) : 0); }

size_t gw_pb_begin(gw_pb_wr *w, uint32_t field) {
    key(w, field, GW_PB_LEN);
    return w->n;
}

/* The length goes in front of the body written since begin: move the body up by its size. */
void gw_pb_end(gw_pb_wr *w, size_t mark) {
    if (w->oom) return;
    size_t len = w->n - mark, k = varint_len(len);
    if (!reserve(w, k)) return;
    memmove(w->b + mark + k, w->b + mark, len);
    size_t at = mark;
    uint64_t v = len;
    while (v >= 0x80) {
        w->b[at++] = (uint8_t)(v | 0x80);
        v >>= 7;
    }
    w->b[at] = (uint8_t)v;
    w->n += k;
}

void gw_pb_wr_free(gw_pb_wr *w) {
    free(w->b);
    memset(w, 0, sizeof *w);
}
