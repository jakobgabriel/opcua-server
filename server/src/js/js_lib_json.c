/* JSON.parse and JSON.stringify, also for arguments and results. */
#include <math.h>
#include <stdlib.h>

#include "js_int.h"

#define MAX_NESTED 500

typedef struct {
    js *J;
    const char *s; /* NUL-terminated */
    size_t i, n;
    int depth;
} reader;

static _Noreturn void bad(reader *r) {
    if (r->i >= r->n) js_throw(r->J, "SyntaxError", "the JSON text ends too early");
    js_throw(r->J, "SyntaxError", "the JSON text is not valid at position %zu", r->i);
}

static void space(reader *r) {
    while (r->s[r->i] == ' ' || r->s[r->i] == '\n' || r->s[r->i] == '\t' || r->s[r->i] == '\r') r->i++;
}

static uint32_t hex4(reader *r) {
    uint32_t v = 0;
    for (int k = 0; k < 4; k++, r->i++) {
        char c = r->s[r->i];
        int d = c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1;
        if (d < 0) bad(r);
        v = v << 4 | (uint32_t)d;
    }
    return v;
}

static js_str *read_string(reader *r) {
    js_buf b = {0};
    size_t from = ++r->i;
    for (;;) {
        unsigned char c = (unsigned char)r->s[r->i];
        if (c < 0x20) bad(r);
        if (c != '"' && c != '\\') {
            r->i++;
            continue;
        }
        if (c == '"' && !b.p) return js_str_new(r->J, r->s + from, r->i++ - from);
        js_buf_add(r->J, &b, r->s + from, r->i - from);
        r->i++;
        if (c == '"') return js_buf_str(r->J, &b);
        char e = r->s[r->i], out[4];
        static const char codes[] = "\"\\/bfnrt", plain[] = "\"\\/\b\f\n\r\t";
        const char *at = e ? strchr(codes, e) : NULL;
        if (at) {
            r->i++;
            js_buf_add(r->J, &b, &plain[at - codes], 1);
        } else if (e == 'u') {
            r->i++;
            uint32_t cp = hex4(r);
            if (cp >= 0xD800 && cp < 0xDC00 && r->s[r->i] == '\\' && r->s[r->i + 1] == 'u') {
                r->i += 2;
                uint32_t low = hex4(r);
                cp = low >= 0xDC00 && low < 0xE000 ? 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00) : 0xFFFD;
            }
            js_buf_add(r->J, &b, out, js_utf8_put(out, cp));
        } else {
            bad(r);
        }
        from = r->i;
    }
}

static js_val read_number(reader *r) {
    const char *p = r->s + r->i, *q = p + (*p == '-');
    if (!(*q >= '0' && *q <= '9') || (*q == '0' && q[1] >= '0' && q[1] <= '9')) bad(r);
    while (*q >= '0' && *q <= '9') q++;
    if (*q == '.') {
        if (!(q[1] >= '0' && q[1] <= '9')) bad(r);
        for (q++; *q >= '0' && *q <= '9'; q++) {}
    }
    if (*q == 'e' || *q == 'E') {
        q += 1 + (q[1] == '+' || q[1] == '-');
        if (!(*q >= '0' && *q <= '9')) bad(r);
        while (*q >= '0' && *q <= '9') q++;
    }
    js_charge(r->J, (size_t)(q - p) / 16);
    r->i += (size_t)(q - p);
    if (q - p < 15 && *p != '-') { /* the usual case: a small whole number */
        double v = 0;
        const char *c = p;
        for (; c < q && *c >= '0' && *c <= '9'; c++) v = v * 10 + (*c - '0');
        if (c == q) return js_number(v);
    }
    return js_number(strtod(p, NULL));
}

static js_val read_value(reader *r) {
    static const struct { const char *word; size_t len; js_val v; } words[] = {
        {"true", 4, {.tag = JS_BOOL, .u.b = true}}, {"false", 5, {.tag = JS_BOOL}}, {"null", 4, {.tag = JS_NULL}}};
    js *J = r->J;
    js_charge(J, 1);
    space(r);
    char c = r->s[r->i];
    if (c == '"') return js_vs(read_string(r));
    if (c != '{' && c != '[') {
        for (size_t k = 0; k < 3; k++)
            if (!strncmp(r->s + r->i, words[k].word, words[k].len)) return r->i += words[k].len, words[k].v;
        return read_number(r);
    }
    if (++r->depth > MAX_NESTED) js_throw(J, "RangeError", "the JSON text is nested too deep");
    js_stack(J);
    char close = c == '{' ? '}' : ']';
    js_val out = c == '{' ? js_object(J) : js_array(J);
    r->i++;
    space(r);
    if (r->s[r->i] == close) return r->i++, r->depth--, out;
    for (;;) {
        js_str *key = NULL;
        if (c == '{') {
            space(r);
            if (r->s[r->i] != '"') bad(r);
            key = js_intern_str(J, read_string(r));
            space(r);
            if (r->s[r->i++] != ':') r->i--, bad(r);
        }
        js_val v = read_value(r);
        if (key) js_prop_set(J, out.u.o, key, v);
        else js_push(J, out, v);
        space(r);
        if (r->s[r->i] == close) return r->i++, r->depth--, out;
        if (r->s[r->i] != ',') bad(r);
        r->i++;
    }
}

js_val js_json_parse(js *J, const char *s, size_t len) {
    js_val text = js_string(J, s, len);
    reader r = {.J = J, .s = js_flat(J, text.u.s), .n = text.u.s->len};
    js_val v = read_value(&r);
    space(&r);
    if (r.i != r.n) bad(&r);
    return v;
}

/* ---- writing */

typedef struct {
    js *J;
    js_buf b;
    char indent[11];
    int depth;
} writer;

static void quote(writer *w, js_str *s) {
    const char *p = js_flat(w->J, s);
    size_t from = 0;
    js_buf_add(w->J, &w->b, "\"", 1);
    for (size_t i = 0; i < s->len; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c >= 0x20 && c != '"' && c != '\\') continue;
        js_buf_add(w->J, &w->b, p + from, i - from);
        from = i + 1;
        static const char codes[] = "\"\\bfnrt", plain[] = "\"\\\b\f\n\r\t";
        const char *at = c ? strchr(plain, c) : NULL;
        char out[7] = {'\\', at ? codes[at - plain] : 'u', '0', '0', "0123456789abcdef"[c >> 4], "0123456789abcdef"[c & 15], 0};
        js_buf_add(w->J, &w->b, out, at ? 2 : 6);
    }
    js_buf_add(w->J, &w->b, p + from, s->len - from);
    js_buf_add(w->J, &w->b, "\"", 1);
}

static void line(writer *w) {
    if (!w->indent[0]) return;
    js_buf_puts(w->J, &w->b, "\n");
    for (int i = 0; i < w->depth; i++) js_buf_puts(w->J, &w->b, w->indent);
}

static bool has_text(js_val v) { return v.tag != JS_UNDEFINED && !js_callable(v); }

static void write_value(writer *w, js_val v) {
    js *J = w->J;
    js_charge(J, 1);
    if (js_is(v, JS_DATE)) v = isnan(v.u.o->u.time) ? js_null() : js_date_iso(J, v, 0, NULL);
    if (!has_text(v) || (v.tag == JS_NUMBER && !isfinite(v.u.n))) v = js_null();
    if (v.tag == JS_STRING) {
        quote(w, v.u.s);
        return;
    }
    if (v.tag != JS_OBJECT) {
        js_str *s = js_to_str(J, v);
        js_buf_add(J, &w->b, js_flat(J, s), s->len);
        return;
    }
    if (++w->depth > MAX_NESTED) js_throw(J, "TypeError", "the value is nested too deep for JSON, or contains itself");
    js_stack(J);
    js_obj *o = v.u.o;
    bool any = false;
    if (o->cls == JS_ARRAY) {
        js_buf_puts(J, &w->b, "[");
        for (size_t i = 0; i < o->u.arr.n; i++) {
            if (any) js_buf_puts(J, &w->b, ",");
            any = true;
            line(w);
            write_value(w, o->u.arr.v[i]);
        }
    } else {
        js_buf_puts(J, &w->b, "{");
        for (uint32_t i = 0; i < o->nprops; i++) {
            if (!has_text(o->props[i].v)) continue;
            if (any) js_buf_puts(J, &w->b, ",");
            any = true;
            line(w);
            quote(w, o->props[i].key);
            js_buf_puts(J, &w->b, w->indent[0] ? ": " : ":");
            write_value(w, o->props[i].v);
        }
    }
    w->depth--;
    if (any) line(w);
    js_buf_puts(J, &w->b, o->cls == JS_ARRAY ? "]" : "}");
}

const char *js_json_text(js *J, js_val v, size_t *len) {
    if (!has_text(v)) return NULL;
    writer w = {.J = J};
    write_value(&w, v);
    js_str *s = js_buf_str(J, &w.b);
    if (len) *len = s->len;
    return s->data;
}

static js_val json_parse(js *J, js_val self, int argc, js_val *argv) {
    (void)self;
    size_t n;
    const char *s = js_cstr(J, js_arg(argc, argv, 0), &n);
    return js_json_parse(J, s, n);
}

static js_val json_stringify(js *J, js_val self, int argc, js_val *argv) {
    (void)self;
    js_val v = js_arg(argc, argv, 0), space_arg = js_arg(argc, argv, 2);
    if (js_arg(argc, argv, 1).tag == JS_OBJECT) js_throw(J, "TypeError", "JSON.stringify takes no replacer here");
    if (!has_text(v)) return js_undefined();
    writer w = {.J = J};
    if (space_arg.tag == JS_NUMBER) {
        double n = js_to_int(J, space_arg);
        memset(w.indent, ' ', n < 0 ? 0 : n > 10 ? 10 : (size_t)n);
    } else if (space_arg.tag == JS_STRING) {
        js_str *s = js_str_sub(J, space_arg.u.s, 0, 10);
        if (js_flat(J, s) && s->len <= 10) memcpy(w.indent, s->data, s->len);
    }
    write_value(&w, v);
    return js_vs(js_buf_str(J, &w.b));
}

void js_lib_json(js *J) {
    static const js_reg fns[] = {{"parse", json_parse}, {"stringify", json_stringify}, {NULL, NULL}};
    js_val o = js_object(J);
    js_register(J, o.u.o, fns);
    o.u.o->frozen = true;
    js_set_global(J, "JSON", o);
}
