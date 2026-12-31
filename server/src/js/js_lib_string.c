/* String. Positions count characters, so an umlaut and an emoji are one each. */
#define _GNU_SOURCE
#include <math.h>
#include <stdlib.h>

#include "js_int.h"

#define FN(name) static js_val name(js *J, js_val self, int argc, js_val *argv)
#define UNUSED (void)self, (void)argc, (void)argv, (void)J

static js_str *me(js *J, js_val self) {
    js_str *s = js_to_str(J, self);
    js_flat(J, s);
    return s;
}
static js_str *text(js *J, int argc, js_val *argv, int i) { return me(J, js_arg(argc, argv, i)); }

/* argument i as a position in 0..n; negative: from the end; undefined: otherwise */
static size_t position(js *J, int argc, js_val *argv, int i, size_t n, size_t otherwise, bool from_end) {
    js_val v = js_arg(argc, argv, i);
    if (v.tag == JS_UNDEFINED) return otherwise;
    double d = js_to_int(J, v);
    if (d < 0) d = from_end ? d + (double)n : 0;
    return d < 0 ? 0 : d > (double)n ? n : (size_t)d;
}

/* The byte position of needle at or after from; SIZE_MAX: not there */
static size_t search(js *J, js_str *s, js_str *needle, size_t from) {
    js_flat(J, s), js_flat(J, needle);
    if (from > s->len || needle->len > s->len - from) return SIZE_MAX;
    const char *p = memmem(s->data + from, s->len - from, needle->data, needle->len);
    size_t at = p ? (size_t)(p - s->data) : SIZE_MAX;
    js_charge(J, ((p ? at : s->len) - from) / 16 + 1);
    return at;
}

static size_t count_chars(js *J, js_str *s, size_t bytes) {
    if (js_str_chars(J, s) == s->len) return bytes;
    size_t n = 0;
    for (size_t i = 0; i < bytes; i++) n += ((unsigned char)s->data[i] & 0xC0) != 0x80;
    js_charge(J, bytes / 32);
    return n;
}

FN(string_new) { UNUSED; return js_vs(argc ? js_to_str(J, argv[0]) : J->empty); }

FN(from_code) {
    UNUSED;
    js_buf b = {0};
    for (int i = 0; i < argc; i++) {
        char c[4];
        double d = js_to_int(J, argv[i]);
        js_buf_add(J, &b, c, js_utf8_put(c, d >= 0 && d <= 0x10FFFF ? (uint32_t)d : 0xFFFD));
    }
    return js_vs(js_buf_str(J, &b));
}

FN(char_at) {
    UNUSED;
    js_str *s = me(J, self);
    double d = js_to_int(J, js_arg(argc, argv, 0));
    return js_vs(d < 0 || d >= (double)js_str_chars(J, s) ? J->empty : js_str_sub(J, s, (size_t)d, (size_t)d + 1));
}

FN(at) {
    UNUSED;
    js_str *s = me(J, self);
    double d = js_to_int(J, js_arg(argc, argv, 0)), n = (double)js_str_chars(J, s);
    if (d < 0) d += n;
    return d < 0 || d >= n ? js_undefined() : js_vs(js_str_sub(J, s, (size_t)d, (size_t)d + 1));
}

FN(code_at) {
    UNUSED;
    js_str *s = me(J, self);
    double d = js_to_int(J, js_arg(argc, argv, 0));
    if (d < 0 || d >= (double)js_str_chars(J, s)) return js_number(NAN);
    size_t i = js_str_offset(J, s, (size_t)d), k;
    return js_number(js_utf8_get(s->data + i, s->len - i, &k));
}

FN(index_of) {
    UNUSED;
    js_str *s = me(J, self), *x = text(J, argc, argv, 0);
    size_t p = search(J, s, x, js_str_offset(J, s, position(J, argc, argv, 1, js_str_chars(J, s), 0, false)));
    return js_number(p == SIZE_MAX ? -1 : (double)count_chars(J, s, p));
}

FN(last_index_of) {
    UNUSED;
    js_str *s = me(J, self), *x = text(J, argc, argv, 0);
    size_t last = SIZE_MAX, p = 0;
    if (!x->len) return js_number((double)js_str_chars(J, s));
    while ((p = search(J, s, x, p)) != SIZE_MAX) last = p++;
    return js_number(last == SIZE_MAX ? -1 : (double)count_chars(J, s, last));
}

FN(includes) { UNUSED; js_str *s = me(J, self); return js_bool(search(J, s, text(J, argc, argv, 0), 0) != SIZE_MAX); }

FN(starts_with) {
    UNUSED;
    js_str *s = me(J, self), *x = text(J, argc, argv, 0);
    size_t from = js_str_offset(J, s, position(J, argc, argv, 1, js_str_chars(J, s), 0, false));
    js_charge(J, x->len / 64);
    return js_bool(x->len <= s->len - from && !memcmp(s->data + from, x->data, x->len));
}

FN(ends_with) {
    UNUSED;
    js_str *s = me(J, self), *x = text(J, argc, argv, 0);
    js_charge(J, x->len / 64);
    return js_bool(x->len <= s->len && !memcmp(s->data + s->len - x->len, x->data, x->len));
}

FN(slice) {
    UNUSED;
    js_str *s = me(J, self);
    size_t n = js_str_chars(J, s), a = position(J, argc, argv, 0, n, 0, true);
    return js_vs(js_str_sub(J, s, a, position(J, argc, argv, 1, n, n, true)));
}

FN(substring) {
    UNUSED;
    js_str *s = me(J, self);
    size_t n = js_str_chars(J, s), a = position(J, argc, argv, 0, n, 0, false), b = position(J, argc, argv, 1, n, n, false);
    return js_vs(js_str_sub(J, s, a < b ? a : b, a < b ? b : a));
}

FN(split) {
    UNUSED;
    js_str *s = me(J, self);
    js_val out = js_array(J), max = js_arg(argc, argv, 1);
    double limit = max.tag == JS_UNDEFINED ? INFINITY : js_to_int(J, max);
    if (js_arg(argc, argv, 0).tag == JS_UNDEFINED) return js_push(J, out, js_vs(s)), out;
    js_str *x = text(J, argc, argv, 0);
    if (!x->len) {
        out = js_items(J, js_vs(s));
        if (limit < (double)out.u.o->u.arr.n) js_arr_resize(J, out.u.o, limit < 0 ? 0 : (size_t)limit);
        return out;
    }
    for (size_t from = 0; (double)out.u.o->u.arr.n < limit;) {
        size_t p = search(J, s, x, from), end = p == SIZE_MAX ? s->len : p;
        js_push(J, out, js_vs(js_str_new(J, s->data + from, end - from)));
        if (p == SIZE_MAX) break;
        from = p + x->len;
    }
    return out;
}

/* The bytes of a white-space character at p, 0: none */
static size_t blank(const char *p, size_t n) {
    if (n && (*p == ' ' || (*p >= '\t' && *p <= '\r'))) return 1;
    if (n > 1 && !memcmp(p, "\xC2\xA0", 2)) return 2;
    return n > 2 && (!memcmp(p, "\xEF\xBB\xBF", 3) || !memcmp(p, "\xE2\x80\xAF", 3)) ? 3 : 0;
}

static js_val trimmed(js *J, js_val self, bool start, bool end) {
    js_str *s = me(J, self);
    size_t a = 0, b = s->len, k;
    while (start && (k = blank(s->data + a, b - a))) a += k;
    while (end && b > a) {
        for (k = 1; k < b - a && ((unsigned char)s->data[b - k] & 0xC0) == 0x80; k++) {}
        if (blank(s->data + b - k, k) != k) break;
        b -= k;
    }
    return js_vs(a == 0 && b == s->len ? s : js_str_new(J, s->data + a, b - a));
}
FN(trim) { UNUSED; return trimmed(J, self, true, true); }
FN(trim_start) { UNUSED; return trimmed(J, self, true, false); }
FN(trim_end) { UNUSED; return trimmed(J, self, false, true); }

static js_str *repeated(js *J, js_str *s, double times) {
    if (!(times >= 0) || times * (double)s->len > (double)J->limits.memory) js_throw(J, "RangeError", "the string gets too long");
    js_flat(J, s);
    size_t n = (size_t)times * s->len;
    char *p = js_alloc(J, n + 1);
    js_charge(J, n / 32);
    for (size_t i = 0; s->len && i < n; i += s->len) memcpy(p + i, s->data, s->len);
    return js_str_own(J, p, n);
}
FN(repeat) { UNUSED; js_str *s = me(J, self); return js_vs(repeated(J, s, js_to_int(J, js_arg(argc, argv, 0)))); }

static js_val padded(js *J, js_val self, int argc, js_val *argv, bool start) {
    js_str *s = me(J, self), *with = js_arg(argc, argv, 1).tag == JS_UNDEFINED ? js_intern(J, " ", 1) : text(J, argc, argv, 1);
    double missing = js_to_int(J, js_arg(argc, argv, 0)) - (double)js_str_chars(J, s);
    if (missing <= 0 || !with->len) return js_vs(s);
    js_str *pad = repeated(J, with, ceil(missing / (double)js_str_chars(J, with)));
    pad = js_str_sub(J, pad, 0, (size_t)missing);
    return js_vs(start ? js_concat(J, pad, s) : js_concat(J, s, pad));
}
FN(pad_start) { return padded(J, self, argc, argv, true); }
FN(pad_end) { return padded(J, self, argc, argv, false); }

static js_val replaced(js *J, js_val self, int argc, js_val *argv, bool all) {
    js_str *s = me(J, self), *x = text(J, argc, argv, 0);
    js_val by = js_arg(argc, argv, 1);
    js_buf b = {0};
    size_t from = 0;
    if (!js_callable(by)) by = js_vs(me(J, by));
    for (size_t p; (p = search(J, s, x, from)) != SIZE_MAX;) {
        js_str *with = by.u.s;
        if (js_callable(by)) {
            js_val a[] = {js_vs(x), js_number((double)count_chars(J, s, p)), js_vs(s)};
            with = me(J, js_call(J, by, js_undefined(), 3, a));
        }
        js_buf_add(J, &b, s->data + from, p - from);
        js_buf_add(J, &b, with->data, with->len);
        from = p + x->len;
        if (!all) break;
        if (!x->len) { /* between all characters */
            size_t k;
            if (from >= s->len) break;
            js_utf8_get(s->data + from, s->len - from, &k);
            js_buf_add(J, &b, s->data + from, k);
            from += k;
        }
    }
    js_buf_add(J, &b, s->data + from, s->len - from);
    return js_vs(js_buf_str(J, &b));
}
FN(replace) { return replaced(J, self, argc, argv, false); }
FN(replace_all) { return replaced(J, self, argc, argv, true); }

/* ASCII, Latin-1, Greek and Cyrillic; others stay as they are */
static uint32_t to_case(uint32_t c, bool up) {
    if (up) {
        if ((c >= 'a' && c <= 'z') || (c >= 0xE0 && c <= 0xFE && c != 0xF7) || (c >= 0x3B1 && c <= 0x3C9 && c != 0x3C2) || (c >= 0x430 && c <= 0x44F))
            return c - 32;
        return c >= 0x450 && c <= 0x45F ? c - 80 : c;
    }
    if ((c >= 'A' && c <= 'Z') || (c >= 0xC0 && c <= 0xDE && c != 0xD7) || (c >= 0x391 && c <= 0x3A9) || (c >= 0x410 && c <= 0x42F))
        return c + 32;
    return c >= 0x400 && c <= 0x40F ? c + 80 : c;
}

static js_val cased(js *J, js_val self, bool up) {
    js_str *s = me(J, self);
    js_buf b = {0};
    char *p = js_alloc(J, s->len + 1);
    size_t i = 0, k;
    for (; i < s->len && (unsigned char)s->data[i] < 0x80; i++) p[i] = (char)to_case((uint32_t)s->data[i], up);
    js_charge(J, i / 32);
    if (i == s->len) return js_vs(js_str_own(J, p, i));
    js_buf_add(J, &b, p, i);
    for (; i < s->len; i += k) {
        char c[4];
        uint32_t cp = js_utf8_get(s->data + i, s->len - i, &k);
        if (up && cp == 0xDF) js_buf_puts(J, &b, "SS"); /* ß */
        else js_buf_add(J, &b, c, js_utf8_put(c, to_case(cp, up)));
    }
    return js_vs(js_buf_str(J, &b));
}
FN(upper) { UNUSED; return cased(J, self, true); }
FN(lower) { UNUSED; return cased(J, self, false); }

FN(concat) {
    js_str *s = me(J, self);
    for (int i = 0; i < argc; i++) s = js_concat(J, s, js_to_str(J, argv[i]));
    return js_vs(s);
}
FN(compare) { UNUSED; int c = js_str_cmp(J, me(J, self), text(J, argc, argv, 0)); return js_number(c < 0 ? -1 : c > 0); }

void js_lib_string(js *J) {
    static const js_reg proto[] = {
        {"charAt", char_at}, {"at", at}, {"charCodeAt", code_at}, {"codePointAt", code_at}, {"indexOf", index_of},
        {"lastIndexOf", last_index_of}, {"includes", includes}, {"startsWith", starts_with}, {"endsWith", ends_with},
        {"slice", slice}, {"substring", substring}, {"split", split}, {"trim", trim}, {"trimStart", trim_start},
        {"trimEnd", trim_end}, {"repeat", repeat}, {"padStart", pad_start}, {"padEnd", pad_end}, {"replace", replace},
        {"replaceAll", replace_all}, {"toUpperCase", upper}, {"toLowerCase", lower}, {"concat", concat},
        {"localeCompare", compare}, {NULL, NULL}};
    static const js_reg statics[] = {{"fromCharCode", from_code}, {"fromCodePoint", from_code}, {NULL, NULL}};
    J->p_string = js_obj_new(J, JS_PLAIN);
    js_register(J, J->p_string, proto);
    js_val s = js_function(J, "String", string_new);
    js_register(J, s.u.o, statics);
    js_set_global(J, "String", s);
}
