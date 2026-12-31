/* Conversions and operators. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "js_int.h"

bool js_truthy(js_val v) {
    switch (v.tag) {
    case JS_BOOL: return v.u.b;
    case JS_NUMBER: return v.u.n != 0 && !isnan(v.u.n);
    case JS_STRING: return v.u.s->len > 0;
    case JS_OBJECT: return true;
    default: return false;
    }
}

const char *js_typeof(js_val v) {
    switch (v.tag) {
    case JS_NULL: return "object";
    case JS_BOOL: return "boolean";
    case JS_NUMBER: return "number";
    case JS_STRING: return "string";
    case JS_OBJECT: return js_callable(v) ? "function" : "object";
    default: return "undefined";
    }
}

static bool space(char c) { return c == ' ' || (c >= '\t' && c <= '\r'); }

double js_str_num(js *J, js_str *s) {
    const char *p = js_flat(J, s), *end = p + s->len;
    while (p < end && space(*p)) p++;
    while (end > p && space(end[-1])) end--;
    if (p == end) return 0;
    if (end - p > 2 && p[0] == '0' && ((p[1] | 0x20) == 'x' || (p[1] | 0x20) == 'b' || (p[1] | 0x20) == 'o')) {
        int base = (p[1] | 0x20) == 'x' ? 16 : (p[1] | 0x20) == 'b' ? 2 : 8;
        double v = 0;
        for (p += 2; p < end; p++) {
            int d = *p >= '0' && *p <= '9' ? *p - '0' : (*p | 0x20) >= 'a' && (*p | 0x20) <= 'f' ? (*p | 0x20) - 'a' + 10 : 99;
            if (d >= base) return NAN;
            v = v * base + d;
        }
        return v;
    }
    const char *q = p + (*p == '-' || *p == '+');
    if (end - q == 8 && !memcmp(q, "Infinity", 8)) return *p == '-' ? -INFINITY : INFINITY;
    for (const char *c = p; c < end; c++) /* strtod also takes hex, inf and nan */
        if (!((*c >= '0' && *c <= '9') || *c == '.' || *c == '+' || *c == '-' || *c == 'e' || *c == 'E')) return NAN;
    char *stop;
    js_charge(J, (size_t)(end - p) / 16);
    double v = strtod(p, &stop);
    return stop == end ? v : NAN;
}

/* An object as a primitive: a date as its time, anything else as text */
static js_val primitive(js *J, js_val v, bool number) {
    if (v.tag != JS_OBJECT) return v;
    if (number && v.u.o->cls == JS_DATE) return js_number(v.u.o->u.time);
    return js_vs(js_to_str(J, v));
}

double js_to_num(js *J, js_val v) {
    switch (v.tag) {
    case JS_NUMBER: return v.u.n;
    case JS_BOOL: return v.u.b;
    case JS_NULL: return 0;
    case JS_STRING: return js_str_num(J, v.u.s);
    case JS_OBJECT: v = primitive(J, v, true); return v.tag == JS_NUMBER ? v.u.n : js_str_num(J, v.u.s);
    default: return NAN;
    }
}

double js_to_int(js *J, js_val v) {
    double d = js_to_num(J, v);
    return isnan(d) ? 0 : trunc(d);
}

static uint32_t wrap32(double d) {
    if (!isfinite(d)) return 0;
    d = fmod(trunc(d), 4294967296.0);
    return (uint32_t)(d < 0 ? d + 4294967296.0 : d);
}

int32_t js_to_i32(js *J, js_val v) {
    uint32_t u = wrap32(js_to_num(J, v));
    return u < 0x80000000u ? (int32_t)u : (int32_t)(u - 0x80000000u) + INT32_MIN;
}

/* The shortest digits that read back as n, laid out the way JavaScript does */
js_str *js_num_str(js *J, double n) {
    char b[64], out[64];
    if (isnan(n)) return js_intern(J, "NaN", 3);
    if (isinf(n)) return n > 0 ? js_intern(J, "Infinity", 8) : js_intern(J, "-Infinity", 9);
    if (n == 0) return js_intern(J, "0", 1);
    if (n == trunc(n) && fabs(n) < 1e15) return js_str_new(J, b, (size_t)snprintf(b, sizeof b, "%lld", (long long)n));
    int prec = fabs(n) < 2.3e-308 ? 0 : 14; /* most values need no more than 15 digits; the tiniest have fewer */
    snprintf(b, sizeof b, "%.*e", prec, n);
    if (strtod(b, NULL) != n)
        for (prec++; prec <= 16; prec++) {
            snprintf(b, sizeof b, "%.*e", prec, n);
            if (strtod(b, NULL) == n) break;
        }
    const char *p = b;
    char digits[24], *o = out;
    size_t k = 0;
    if (*p == '-') *o++ = '-', p++;
    for (; *p && *p != 'e'; p++)
        if (*p >= '0' && *p <= '9') digits[k++] = *p;
    int e = atoi(p + 1) + 1; /* the point stands after e digits */
    while (k > 1 && digits[k - 1] == '0') k--;
    int nd = (int)k;
    if (e > 21 || e < -5) {
        *o++ = digits[0];
        if (nd > 1) *o++ = '.', memcpy(o, digits + 1, k - 1), o += k - 1;
        o += snprintf(o, 8, "e%+d", e - 1);
    } else if (e <= 0) {
        *o++ = '0', *o++ = '.';
        for (int i = e; i < 0; i++) *o++ = '0';
        memcpy(o, digits, k), o += k;
    } else {
        for (int i = 0; i < nd || i < e; i++) {
            if (i == e) *o++ = '.';
            *o++ = i < nd ? digits[i] : '0';
        }
    }
    return js_str_new(J, out, (size_t)(o - out));
}

static js_str *obj_str(js *J, js_val v) {
    js_obj *o = v.u.o;
    js_buf b = {0};
    js_stack(J);
    switch (o->cls) {
    case JS_ARRAY:
        for (size_t i = 0; i < o->u.arr.n; i++) {
            if (i) js_buf_puts(J, &b, ",");
            js_val x = o->u.arr.v[i];
            if (x.tag == JS_UNDEFINED || x.tag == JS_NULL) continue;
            js_str *s = js_to_str(J, x);
            js_buf_add(J, &b, js_flat(J, s), s->len);
        }
        return js_buf_str(J, &b);
    case JS_ERROR: {
        js_str *name = js_to_str(J, js_get(J, v, "name")), *msg = js_to_str(J, js_get(J, v, "message"));
        return js_concat(J, js_concat(J, name, js_intern(J, ": ", 2)), msg);
    }
    case JS_DATE: return isnan(o->u.time) ? js_intern(J, "Invalid Date", 12) : js_date_iso(J, v, 0, NULL).u.s;
    case JS_CLOSURE:
    case JS_NATIVE: {
        js_str *name = js_to_str(J, js_get(J, v, "name"));
        return js_concat(J, js_concat(J, js_intern(J, "function ", 9), name), js_intern(J, "() { ... }", 10));
    }
    default: return js_intern(J, "[object Object]", 15);
    }
}

js_str *js_to_str(js *J, js_val v) {
    switch (v.tag) {
    case JS_STRING: return v.u.s;
    case JS_NUMBER: return js_num_str(J, v.u.n);
    case JS_BOOL: return v.u.b ? js_intern(J, "true", 4) : js_intern(J, "false", 5);
    case JS_NULL: return js_intern(J, "null", 4);
    case JS_OBJECT: return obj_str(J, v);
    default: return js_intern(J, "undefined", 9);
    }
}

bool js_strict_eq(js *J, js_val a, js_val b) {
    if (a.tag != b.tag) return false;
    switch (a.tag) {
    case JS_BOOL: return a.u.b == b.u.b;
    case JS_NUMBER: return a.u.n == b.u.n;
    case JS_STRING: return js_str_eq(J, a.u.s, b.u.s);
    case JS_OBJECT: return a.u.o == b.u.o;
    default: return true;
    }
}

static bool loose_eq(js *J, js_val a, js_val b) {
    bool na = a.tag == JS_UNDEFINED || a.tag == JS_NULL, nb = b.tag == JS_UNDEFINED || b.tag == JS_NULL;
    if (na || nb) return na && nb;
    if (a.tag == b.tag) return js_strict_eq(J, a, b);
    a = primitive(J, a, false);
    b = primitive(J, b, false);
    if (a.tag == JS_STRING && b.tag == JS_STRING) return js_str_eq(J, a.u.s, b.u.s);
    return js_to_num(J, a) == js_to_num(J, b);
}

static bool less(js *J, js_val a, js_val b, bool or_equal) {
    a = primitive(J, a, true);
    b = primitive(J, b, true);
    if (a.tag == JS_STRING && b.tag == JS_STRING) {
        int c = js_str_cmp(J, a.u.s, b.u.s);
        return or_equal ? c <= 0 : c < 0;
    }
    double x = js_to_num(J, a), y = js_to_num(J, b);
    return or_equal ? x <= y : x < y;
}

static bool instance_of(js *J, js_val v, js_val ctor) {
    if (!js_callable(ctor)) js_throw(J, "TypeError", "the right side of instanceof is not a function");
    if (v.tag != JS_OBJECT || ctor.u.o->cls != JS_NATIVE) return false;
    const char *name = ctor.u.o->u.nat.name;
    if (!strcmp(name, "Object")) return true;
    if (!strcmp(name, "Array")) return v.u.o->cls == JS_ARRAY;
    if (!strcmp(name, "Date")) return v.u.o->cls == JS_DATE;
    if (v.u.o->cls != JS_ERROR) return false;
    return !strcmp(name, "Error") || !strcmp(name, js_cstr(J, js_get(J, v, "name"), NULL));
}

js_val js_binary(js *J, uint32_t op, js_val a, js_val b) {
    if (a.tag == JS_NUMBER && b.tag == JS_NUMBER) {
        double x = a.u.n, y = b.u.n;
        switch (op) {
        case P1('+'): return js_number(x + y);
        case P1('-'): return js_number(x - y);
        case P1('*'): return js_number(x * y);
        case P1('/'): return js_number(x / y);
        case P1('<'): return js_bool(x < y);
        case P1('>'): return js_bool(x > y);
        case P2('<', '='): return js_bool(x <= y);
        case P2('>', '='): return js_bool(x >= y);
        case P3('=', '=', '='): return js_bool(x == y);
        case P3('!', '=', '='): return js_bool(x != y);
        default: break;
        }
    }
    switch (op) {
    case P1('+'):
        a = primitive(J, a, false);
        b = primitive(J, b, false);
        if (a.tag == JS_STRING || b.tag == JS_STRING) return js_vs(js_concat(J, js_to_str(J, a), js_to_str(J, b)));
        return js_number(js_to_num(J, a) + js_to_num(J, b));
    case P1('-'): return js_number(js_to_num(J, a) - js_to_num(J, b));
    case P1('*'): return js_number(js_to_num(J, a) * js_to_num(J, b));
    case P1('/'): return js_number(js_to_num(J, a) / js_to_num(J, b));
    case P1('%'): return js_number(fmod(js_to_num(J, a), js_to_num(J, b)));
    case P2('*', '*'): return js_number(pow(js_to_num(J, a), js_to_num(J, b)));
    case P1('&'): return js_number(js_to_i32(J, a) & js_to_i32(J, b));
    case P1('|'): return js_number(js_to_i32(J, a) | js_to_i32(J, b));
    case P1('^'): return js_number(js_to_i32(J, a) ^ js_to_i32(J, b));
    case P2('<', '<'): return js_number((int32_t)((uint32_t)js_to_i32(J, a) << (js_to_i32(J, b) & 31)));
    case P2('>', '>'): return js_number(js_to_i32(J, a) >> (js_to_i32(J, b) & 31));
    case P3('>', '>', '>'): return js_number((uint32_t)js_to_i32(J, a) >> (js_to_i32(J, b) & 31));
    case P1('<'): return js_bool(less(J, a, b, false));
    case P1('>'): return js_bool(less(J, b, a, false));
    case P2('<', '='): return js_bool(less(J, a, b, true));
    case P2('>', '='): return js_bool(less(J, b, a, true));
    case P2('=', '='): return js_bool(loose_eq(J, a, b));
    case P2('!', '='): return js_bool(!loose_eq(J, a, b));
    case P3('=', '=', '='): return js_bool(js_strict_eq(J, a, b));
    case P3('!', '=', '='): return js_bool(!js_strict_eq(J, a, b));
    case K_INSTANCEOF << 24: return js_bool(instance_of(J, a, b));
    case K_IN << 24:
        if (b.tag != JS_OBJECT) js_throw(J, "TypeError", "the right side of in is not an object");
        if (js_is(b, JS_ARRAY)) {
            double d = js_to_num(J, a);
            return js_bool(d >= 0 && d < (double)b.u.o->u.arr.n && d == trunc(d));
        }
        return js_bool(js_prop_find(J, b.u.o, js_to_str(J, a)) != NULL);
    default: js_throw(J, "SyntaxError", "an operator is not supported");
    }
}
