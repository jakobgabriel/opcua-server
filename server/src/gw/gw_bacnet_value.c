/* BACnet tags and values (ASHRAE 135, clause 20.2): the tag reader, value decoding to JSON and
 * the encoders for requests (gw_bacnet.h). Every length is checked against the bytes left. */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bacnet.h"
#include "gw_util.h"

#define MAX_DEPTH 8

bool bn_tag_read(const uint8_t *p, size_t n, bn_tag *t) {
    memset(t, 0, sizeof *t);
    if (n < 1) return false;
    size_t h = 1;
    t->num = p[0] >> 4;
    t->ctx = p[0] & 0x08;
    t->lvt = p[0] & 0x07;
    if (t->num == 15) { /* extended tag number */
        if (n < 2) return false;
        t->num = p[1];
        h = 2;
    }
    if (t->ctx && t->lvt == 6) t->open = true;
    else if (t->ctx && t->lvt == 7) t->close = true;
    else if (!t->ctx && t->num == 1) t->len = 0; /* application boolean: the value is in lvt */
    else if (t->lvt < 5) t->len = t->lvt;
    else if (t->lvt == 5) {
        if (n < h + 1) return false;
        uint8_t l = p[h++];
        if (l < 254) t->len = l;
        else if (l == 254) {
            if (n < h + 2) return false;
            t->len = (uint32_t)p[h] << 8 | p[h + 1];
            h += 2;
        } else {
            if (n < h + 4) return false;
            t->len = (uint32_t)p[h] << 24 | (uint32_t)p[h + 1] << 16 | (uint32_t)p[h + 2] << 8 | p[h + 3];
            h += 4;
        }
    } else return false; /* lvt 6 or 7 on an application tag */
    t->hdr = h;
    return t->len <= n - h;
}

bool bn_constructed(const uint8_t *p, size_t n, uint8_t num, size_t *inner, size_t *total) {
    size_t pos = 0;
    int depth = 0;
    while (pos < n) {
        bn_tag t;
        if (!bn_tag_read(p + pos, n - pos, &t)) return false;
        if (t.open) {
            if (++depth > MAX_DEPTH) return false;
        } else if (t.close) {
            if (depth == 0) {
                if (t.num != num) return false;
                *inner = pos;
                *total = pos + t.hdr;
                return true;
            }
            depth--;
        }
        pos += t.hdr + t.len;
    }
    return false;
}

bool bn_read_unsigned(const uint8_t *p, uint32_t len, uint64_t *v) {
    if (len < 1 || len > 8) return false;
    uint64_t x = 0;
    for (uint32_t i = 0; i < len; i++) x = x << 8 | p[i];
    *v = x;
    return true;
}

static char *hex(const uint8_t *p, size_t n) {
    char *s = malloc(2 * n + 1);
    for (size_t i = 0; i < n; i++) sprintf(s + 2 * i, "%02x", p[i]);
    s[2 * n] = 0;
    return s;
}

/* a character string's bytes (after the character set byte) as UTF-8 */
static char *utf8(uint8_t charset, const uint8_t *p, size_t n, char **why) {
    if (charset == 0) { /* UTF-8 (formerly ANSI X3.4) */
        char *s = malloc(n + 1);
        memcpy(s, p, n);
        s[n] = 0;
        return s;
    }
    if (charset != 4 && charset != 5) {
        *why = gw_printf("the device sends a character set the gateway does not convert (%u)", charset);
        return NULL;
    }
    if (charset == 4 && n % 2) {
        *why = strdup("a UCS-2 string with an odd number of bytes");
        return NULL;
    }
    char *s = malloc(3 * n + 1), *o = s;
    for (size_t i = 0; i < n; i += charset == 4 ? 2 : 1) {
        unsigned c = charset == 4 ? (unsigned)p[i] << 8 | p[i + 1] : p[i];
        if (c < 0x80) *o++ = (char)c;
        else if (c < 0x800) *o++ = (char)(0xC0 | c >> 6), *o++ = (char)(0x80 | (c & 0x3F));
        else *o++ = (char)(0xE0 | c >> 12), *o++ = (char)(0x80 | ((c >> 6) & 0x3F)), *o++ = (char)(0x80 | (c & 0x3F));
    }
    *o = 0;
    return s;
}

static char *part(unsigned v, unsigned unspecified, int width) {
    return v == unspecified ? strdup("*") : gw_printf("%0*u", width, v);
}

/* one application-tagged value */
static cJSON *primitive(const bn_tag *t, const uint8_t *c, const bn_addr *a, char **why) {
    uint64_t u;
    switch (t->num) {
    case 0:
        if (t->len) break;
        return cJSON_CreateNull();
    case 1:
        if (t->lvt > 1) break;
        return cJSON_CreateBool(t->lvt);
    case 2:
        if (!bn_read_unsigned(c, t->len, &u)) break;
        return cJSON_CreateNumber((double)u);
    case 3: {
        if (!bn_read_unsigned(c, t->len, &u)) break;
        unsigned bits = 8 * t->len;
        int64_t s = bits < 64 && (u >> (bits - 1)) ? (int64_t)(u | ~((UINT64_C(1) << bits) - 1)) : (int64_t)u;
        return cJSON_CreateNumber((double)s);
    }
    case 4: {
        if (t->len != 4) break;
        uint32_t b = (uint32_t)c[0] << 24 | (uint32_t)c[1] << 16 | (uint32_t)c[2] << 8 | c[3];
        float f;
        memcpy(&f, &b, 4);
        if (!isfinite(f)) {
            *why = strdup("the device reports a value that is not a number (NaN or infinity)");
            return NULL;
        }
        return cJSON_CreateNumber(f);
    }
    case 5: {
        if (t->len != 8) break;
        uint64_t b;
        bn_read_unsigned(c, 8, &b);
        double d;
        memcpy(&d, &b, 8);
        if (!isfinite(d)) {
            *why = strdup("the device reports a value that is not a number (NaN or infinity)");
            return NULL;
        }
        return cJSON_CreateNumber(d);
    }
    case 6: {
        char *s = hex(c, t->len);
        cJSON *j = cJSON_CreateString(s);
        free(s);
        return j;
    }
    case 7: {
        if (t->len < 1) break;
        char *s = utf8(c[0], c + 1, t->len - 1, why);
        if (!s) return NULL;
        cJSON *j = cJSON_CreateString(s);
        free(s);
        return j;
    }
    case 8: {
        if (t->len < 1 || c[0] > 7 || (t->len == 1 && c[0])) break;
        size_t bits = (t->len - 1) * 8 - c[0];
        cJSON *arr = cJSON_CreateArray();
        for (size_t i = 0; i < bits; i++) cJSON_AddItemToArray(arr, cJSON_CreateBool(c[1 + i / 8] & (0x80 >> (i % 8))));
        return arr;
    }
    case 9:
        if (!bn_read_unsigned(c, t->len, &u)) break;
        if (a && a->property == BN_PROP_PRESENT_VALUE && bn_is_binary(a->type) && u <= 1) return cJSON_CreateBool(u);
        return cJSON_CreateNumber((double)u);
    case 10: {
        if (t->len != 4) break;
        char *y = c[0] == 255 ? strdup("*") : gw_printf("%u", 1900u + c[0]), *m = part(c[1], 255, 2),
             *d = part(c[2], 255, 2), *s = gw_printf("%s-%s-%s", y, m, d);
        cJSON *j = cJSON_CreateString(s);
        free(y), free(m), free(d), free(s);
        return j;
    }
    case 11: {
        if (t->len != 4) break;
        char *h = part(c[0], 255, 2), *m = part(c[1], 255, 2), *sec = part(c[2], 255, 2), *cs = part(c[3], 255, 2),
             *s = gw_printf("%s:%s:%s.%s", h, m, sec, cs);
        cJSON *j = cJSON_CreateString(s);
        free(h), free(m), free(sec), free(cs), free(s);
        return j;
    }
    case 12: {
        if (t->len != 4) break;
        uint32_t v = (uint32_t)c[0] << 24 | (uint32_t)c[1] << 16 | (uint32_t)c[2] << 8 | c[3];
        char *s = bn_object_text((uint16_t)(v >> 22), v & 0x3FFFFF);
        cJSON *j = cJSON_CreateString(s);
        free(s);
        return j;
    }
    default:
        *why = gw_printf("the device sent a reserved application tag (%u)", t->num);
        return NULL;
    }
    *why = gw_printf("the device sent a malformed value (application tag %u, %u bytes)", t->num, t->len);
    return NULL;
}

static cJSON *values(const uint8_t *p, size_t n, const bn_addr *a, int depth, char **why) {
    cJSON *arr = cJSON_CreateArray();
    size_t pos = 0;
    while (pos < n) {
        bn_tag t;
        if (!bn_tag_read(p + pos, n - pos, &t) || t.close) {
            *why = strdup("the device sent a malformed value");
            cJSON_Delete(arr);
            return NULL;
        }
        cJSON *v;
        if (t.open) { /* a constructed element: a nested array */
            size_t inner, total;
            if (depth >= MAX_DEPTH || !bn_constructed(p + pos + t.hdr, n - pos - t.hdr, t.num, &inner, &total)) {
                *why = strdup("the device sent a malformed constructed value");
                cJSON_Delete(arr);
                return NULL;
            }
            v = values(p + pos + t.hdr, inner, a, depth + 1, why);
            pos += t.hdr + total;
        } else if (t.ctx) {
            *why = gw_printf("the property holds a context-tagged value the gateway does not decode (tag %u); "
                             "read one of its primitive properties instead",
                             t.num);
            v = NULL;
        } else {
            v = primitive(&t, p + pos + t.hdr, depth ? NULL : a, why);
            pos += t.hdr + t.len;
        }
        if (!v) {
            cJSON_Delete(arr);
            return NULL;
        }
        cJSON_AddItemToArray(arr, v);
    }
    return arr;
}

cJSON *bn_decode_values(const uint8_t *p, size_t n, const bn_addr *a, char **why) {
    *why = NULL;
    cJSON *arr = values(p, n, a, 0, why);
    if (!arr) return NULL;
    int count = cJSON_GetArraySize(arr);
    bool list = a->index == BN_NO_INDEX &&
                (a->property == BN_PROP_OBJECT_LIST || a->property == 87 || a->property == 110);
    if (count == 1 && !list) {
        cJSON *one = cJSON_DetachItemFromArray(arr, 0);
        cJSON_Delete(arr);
        return one;
    }
    if (count == 0 && !list) {
        cJSON_Delete(arr);
        *why = strdup("the device sent no value");
        return NULL;
    }
    return arr;
}

/* ------------------------------------------------------------------ encoders */

void bn_put(bn_buf *w, const uint8_t *p, size_t n) {
    if (w->overflow || n > w->cap - w->len) {
        w->overflow = true;
        return;
    }
    memcpy(w->b + w->len, p, n);
    w->len += n;
}

static void put_byte(bn_buf *w, uint8_t b) { bn_put(w, &b, 1); }

static void put_tag(bn_buf *w, uint8_t num, bool ctx, uint32_t len) {
    uint8_t h[7];
    size_t n = 1;
    h[0] = (uint8_t)((num < 15 ? num : 15) << 4 | (ctx ? 0x08 : 0));
    if (num >= 15) h[n++] = num;
    if (len < 5) h[0] |= (uint8_t)len;
    else {
        h[0] |= 5;
        if (len < 254) h[n++] = (uint8_t)len;
        else h[n++] = 254, h[n++] = (uint8_t)(len >> 8), h[n++] = (uint8_t)len; /* values here stay below 64 KiB */
    }
    bn_put(w, h, n);
}

static void put_unsigned_body(bn_buf *w, uint8_t num, bool ctx, uint64_t v) {
    uint8_t b[8];
    unsigned n = 1;
    while (n < 8 && v >> (8 * n)) n++;
    for (unsigned i = 0; i < n; i++) b[i] = (uint8_t)(v >> (8 * (n - 1 - i)));
    put_tag(w, num, ctx, n);
    bn_put(w, b, n);
}

void bn_put_ctx_unsigned(bn_buf *w, uint8_t tag, uint64_t v) { put_unsigned_body(w, tag, true, v); }

void bn_put_ctx_object(bn_buf *w, uint8_t tag, uint16_t type, uint32_t instance) {
    uint32_t v = (uint32_t)(type & 0x3FF) << 22 | (instance & 0x3FFFFF);
    uint8_t b[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
    put_tag(w, tag, true, 4);
    bn_put(w, b, 4);
}

void bn_put_open(bn_buf *w, uint8_t tag) { put_byte(w, (uint8_t)(tag << 4 | 0x0E)); }
void bn_put_close(bn_buf *w, uint8_t tag) { put_byte(w, (uint8_t)(tag << 4 | 0x0F)); }

static bool integral(const cJSON *v, double lo, double hi, double *out) {
    if (!cJSON_IsNumber(v)) return false;
    double d = v->valuedouble;
    if (d != floor(d) || d < lo || d > hi) return false;
    *out = d;
    return true;
}

bool bn_encode_value(bn_buf *w, const bn_addr *a, const cJSON *v, char **why) {
    *why = NULL;
    bn_wtype wt = bn_write_type(a);
    if (wt == BN_W_NONE) {
        *why = strdup(bn_why_readonly(a));
        return false;
    }
    if (!v || cJSON_IsNull(v)) {
        if (a->property != BN_PROP_PRESENT_VALUE) {
            *why = strdup("null (relinquish) is written to present-value only");
            return false;
        }
        put_byte(w, 0x00);
        return true;
    }
    double d;
    switch (wt) {
    case BN_W_REAL: {
        if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) || fabs(v->valuedouble) > 3.4028234663852886e38) {
            *why = strdup("expects a number in the range of a single precision float");
            return false;
        }
        float f = (float)v->valuedouble;
        uint32_t b;
        memcpy(&b, &f, 4);
        uint8_t o[5] = {0x44, (uint8_t)(b >> 24), (uint8_t)(b >> 16), (uint8_t)(b >> 8), (uint8_t)b};
        bn_put(w, o, 5);
        return true;
    }
    case BN_W_BOOL_ENUM:
        if (cJSON_IsBool(v)) d = cJSON_IsTrue(v);
        else if (!integral(v, 0, 1, &d)) {
            *why = strdup("expects true or false (active or inactive)");
            return false;
        }
        put_unsigned_body(w, 9, false, (uint64_t)d);
        return true;
    case BN_W_UNSIGNED:
        if (!integral(v, bn_is_multistate(a->type) ? 1 : 0, 4294967295.0, &d)) {
            *why = strdup(bn_is_multistate(a->type) ? "expects a state number from 1"
                                                    : "expects an unsigned integer");
            return false;
        }
        put_unsigned_body(w, 2, false, (uint64_t)d);
        return true;
    case BN_W_SIGNED: {
        if (!integral(v, -2147483648.0, 2147483647.0, &d)) {
            *why = strdup("expects a 32-bit signed integer");
            return false;
        }
        int32_t s = (int32_t)d;
        uint8_t b[4] = {(uint8_t)((uint32_t)s >> 24), (uint8_t)((uint32_t)s >> 16), (uint8_t)((uint32_t)s >> 8),
                        (uint8_t)s};
        put_tag(w, 3, false, 4);
        bn_put(w, b, 4);
        return true;
    }
    case BN_W_BOOL:
        if (!cJSON_IsBool(v)) {
            *why = strdup("expects true or false");
            return false;
        }
        put_byte(w, cJSON_IsTrue(v) ? 0x11 : 0x10);
        return true;
    case BN_W_STRING: {
        if (!cJSON_IsString(v)) {
            *why = strdup("expects a string");
            return false;
        }
        size_t n = strlen(v->valuestring);
        if (n > 1000) {
            *why = strdup("the string is longer than 1000 bytes");
            return false;
        }
        put_tag(w, 7, false, (uint32_t)n + 1);
        put_byte(w, 0); /* UTF-8 */
        bn_put(w, (const uint8_t *)v->valuestring, n);
        return true;
    }
    default: break;
    }
    *why = strdup(bn_why_readonly(a));
    return false;
}
