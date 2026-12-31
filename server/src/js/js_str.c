/* Strings: UTF-8, joined lazily. A position counts characters (code points). */
#include <stdlib.h>

#include "js_int.h"

#define MAX_DEPTH 512

size_t js_utf8_put(char *o, uint32_t c) {
    if (c < 0x80) return o[0] = (char)c, 1;
    if (c < 0x800) return o[0] = (char)(0xC0 | c >> 6), o[1] = (char)(0x80 | (c & 63)), 2;
    if (c < 0x10000) {
        if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
        return o[0] = (char)(0xE0 | c >> 12), o[1] = (char)(0x80 | (c >> 6 & 63)), o[2] = (char)(0x80 | (c & 63)), 3;
    }
    if (c > 0x10FFFF) return js_utf8_put(o, 0xFFFD);
    o[0] = (char)(0xF0 | c >> 18), o[1] = (char)(0x80 | (c >> 12 & 63));
    return o[2] = (char)(0x80 | (c >> 6 & 63)), o[3] = (char)(0x80 | (c & 63)), 4;
}

/* The character at s, or 0xFFFFFFFF for bytes that are none (then *len is 1) */
static uint32_t decode(const char *s, size_t n, size_t *len) {
    const unsigned char *u = (const unsigned char *)s;
    size_t k = u[0] < 0x80 ? 1 : u[0] >= 0xC2 && u[0] < 0xE0 ? 2 : (u[0] & 0xF0) == 0xE0 ? 3 : u[0] >= 0xF0 && u[0] < 0xF5 ? 4 : 0;
    *len = 1;
    if (!k || k > n) return 0xFFFFFFFF;
    if (k == 1) return u[0];
    uint32_t c = u[0] & (0x7Fu >> k);
    for (size_t i = 1; i < k; i++) {
        if ((u[i] & 0xC0) != 0x80) return 0xFFFFFFFF;
        c = c << 6 | (u[i] & 63);
    }
    if ((k == 3 && (c < 0x800 || (c >= 0xD800 && c < 0xE000))) || (k == 4 && (c < 0x10000 || c > 0x10FFFF))) return 0xFFFFFFFF;
    *len = k;
    return c;
}

uint32_t js_utf8_get(const char *s, size_t n, size_t *len) {
    uint32_t c = decode(s, n, len);
    return c == 0xFFFFFFFF ? 0xFFFD : c;
}

js_str *js_str_own(js *J, char *s, size_t n) {
    js_str *r = js_alloc(J, sizeof *r);
    r->data = s;
    r->len = n;
    return r;
}

js_str *js_str_new(js *J, const char *s, size_t n) {
    char *p = js_alloc(J, n + 1);
    if (n) memcpy(p, s, n);
    js_charge(J, n / 64);
    return js_str_own(J, p, n);
}

js_val js_string(js *J, const char *s, size_t n) {
    size_t i = 0, k;
    while (i < n && decode(s + i, n - i, &k) != 0xFFFFFFFF) i += k;
    js_charge(J, n / 32);
    if (i == n) return js_vs(js_str_new(J, s, n));
    js_buf b = {0};
    js_buf_add(J, &b, s, i);
    while (i < n) {
        char c[4];
        size_t m = js_utf8_put(c, js_utf8_get(s + i, n - i, &k));
        js_buf_add(J, &b, c, m);
        i += k;
    }
    return js_vs(js_buf_str(J, &b));
}

js_str *js_concat(js *J, js_str *a, js_str *b) {
    if (!a->len) return b;
    if (!b->len) return a;
    size_t n = a->len + b->len;
    if (n > J->limits.memory) js_throw(J, "RangeError", "the string gets too long");
    if (n < 48) {
        char *p = js_alloc(J, n + 1);
        memcpy(p, js_flat(J, a), a->len);
        memcpy(p + a->len, js_flat(J, b), b->len);
        return js_str_own(J, p, n);
    }
    if (a->depth >= MAX_DEPTH) js_flat(J, a);
    if (b->depth >= MAX_DEPTH) js_flat(J, b);
    js_str *r = js_alloc(J, sizeof *r);
    r->left = a;
    r->right = b;
    r->len = n;
    r->depth = 1 + (a->depth > b->depth ? a->depth : b->depth);
    return r;
}

js_val js_join(js *J, const char *a, size_t na, const char *b, size_t nb) {
    return js_vs(js_concat(J, js_str_new(J, a, na), js_str_new(J, b, nb)));
}

const char *js_flat(js *J, js_str *s) {
    if (s->data) return s->data;
    char *p = js_alloc(J, s->len + 1);
    js_charge(J, s->len / 64);
    js_str *todo[MAX_DEPTH + 2];
    size_t n = 0, at = s->len;
    todo[n++] = s;
    while (n) { /* from the right end to the left */
        js_str *x = todo[--n];
        while (!x->data) {
            JS_STEP(J);
            todo[n++] = x->left;
            x = x->right;
        }
        at -= x->len;
        memcpy(p + at, x->data, x->len);
    }
    s->data = p;
    s->left = s->right = NULL;
    s->depth = 0;
    return p;
}

uint32_t js_str_hash(js *J, js_str *s) {
    if (s->hash) return s->hash;
    const char *p = js_flat(J, s);
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < s->len; i++) h = (h ^ (unsigned char)p[i]) * 16777619u;
    js_charge(J, s->len / 32);
    return s->hash = h ? h : 1;
}

bool js_str_eq(js *J, js_str *a, js_str *b) {
    if (a == b) return true;
    if (a->len != b->len || (a->interned && b->interned)) return false;
    js_charge(J, a->len / 64);
    return !memcmp(js_flat(J, a), js_flat(J, b), a->len);
}

int js_str_cmp(js *J, js_str *a, js_str *b) {
    size_t n = a->len < b->len ? a->len : b->len;
    js_charge(J, n / 64);
    int c = memcmp(js_flat(J, a), js_flat(J, b), n);
    return c ? c : a->len < b->len ? -1 : a->len > b->len;
}

js_str *js_intern_str(js *J, js_str *s) {
    if (s->interned) return s;
    uint32_t h = js_str_hash(J, s);
    js_str **slot = &J->intern[h % JS_INTERN];
    for (js_str *x = *slot; x; x = x->chain) {
        JS_STEP(J);
        if (x->hash == h && x->len == s->len && !memcmp(x->data, s->data, s->len)) return x;
    }
    s->interned = true;
    s->chain = *slot;
    return *slot = s;
}

js_str *js_intern(js *J, const char *s, size_t n) { return js_intern_str(J, js_str_new(J, s, n)); }

size_t js_str_chars(js *J, js_str *s) {
    if (s->chars) return s->chars - 1;
    const char *p = js_flat(J, s);
    size_t c = 0;
    for (size_t i = 0; i < s->len; i++) c += ((unsigned char)p[i] & 0xC0) != 0x80;
    js_charge(J, s->len / 32);
    s->chars = c + 1;
    return c;
}

size_t js_str_offset(js *J, js_str *s, size_t ch) {
    size_t chars = js_str_chars(J, s);
    if (ch >= chars) return s->len;
    if (chars == s->len) return ch;
    size_t i = 0;
    js_charge(J, ch / 16);
    for (; ch; ch--) do i++; while (((unsigned char)s->data[i] & 0xC0) == 0x80);
    return i;
}

js_str *js_str_sub(js *J, js_str *s, size_t from, size_t to) {
    if (from >= to) return J->empty;
    size_t a = js_str_offset(J, s, from), b = js_str_offset(J, s, to);
    if (!a && b == s->len) return s;
    return js_str_new(J, js_flat(J, s) + a, b - a);
}

const char *js_cstr(js *J, js_val v, size_t *len) {
    js_str *s = js_to_str(J, v);
    if (len) *len = s->len;
    return js_flat(J, s);
}

void js_buf_add(js *J, js_buf *b, const char *s, size_t n) {
    if (b->cap - b->n < n + 1) {
        size_t cap = b->cap ? b->cap * 2 : 64;
        while (cap - b->n < n + 1) cap *= 2;
        b->p = js_grow(J, b->p, b->n, cap);
        b->cap = cap;
    }
    if (n) memcpy(b->p + b->n, s, n);
    b->n += n;
    js_charge(J, 1 + n / 64);
}

void js_buf_puts(js *J, js_buf *b, const char *s) { js_buf_add(J, b, s, strlen(s)); }

js_str *js_buf_str(js *J, js_buf *b) {
    if (!b->p) return J->empty;
    b->p[b->n] = 0;
    return js_str_own(J, b->p, b->n);
}
