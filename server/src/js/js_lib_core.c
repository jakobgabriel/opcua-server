/* Object, Number, Boolean, Function and the errors. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "js_int.h"

#define FN(name) static js_val name(js *J, js_val self, int argc, js_val *argv)
#define UNUSED (void)self, (void)argc, (void)argv, (void)J

/* ---- Object */

FN(object_new) { UNUSED; js_val v = js_arg(argc, argv, 0); return v.tag == JS_OBJECT ? v : js_object(J); }
FN(object_keys) { UNUSED; return js_vo(js_keys(J, js_arg(argc, argv, 0))); }

static js_val listing(js *J, js_val o, bool pairs) {
    js_obj *keys = js_keys(J, o);
    js_val out = js_array(J);
    for (size_t i = 0; i < keys->u.arr.n; i++) {
        js_val v = js_get_index(J, o, keys->u.arr.v[i]);
        if (pairs) {
            js_val p = js_array(J);
            js_push(J, p, keys->u.arr.v[i]);
            js_push(J, p, v);
            v = p;
        }
        js_push(J, out, v);
    }
    return out;
}
FN(object_values) { UNUSED; return listing(J, js_arg(argc, argv, 0), false); }
FN(object_entries) { UNUSED; return listing(J, js_arg(argc, argv, 0), true); }

FN(object_assign) {
    UNUSED;
    js_val to = js_arg(argc, argv, 0);
    for (int a = 1; a < argc; a++) {
        js_obj *keys = js_keys(J, argv[a]);
        for (size_t i = 0; i < keys->u.arr.n; i++) js_set_index(J, to, keys->u.arr.v[i], js_get_index(J, argv[a], keys->u.arr.v[i]));
    }
    return to;
}

FN(object_from_entries) {
    UNUSED;
    js_val list = js_items(J, js_arg(argc, argv, 0)), out = js_object(J);
    for (size_t i = 0; i < list.u.o->u.arr.n; i++) {
        js_val k = js_get_index(J, list.u.o->u.arr.v[i], js_number(0)), v = js_get_index(J, list.u.o->u.arr.v[i], js_number(1));
        js_prop_set(J, out.u.o, js_intern_str(J, js_to_str(J, k)), v);
    }
    return out;
}

FN(object_freeze) {
    UNUSED;
    js_val v = js_arg(argc, argv, 0);
    if (v.tag == JS_OBJECT) v.u.o->frozen = true;
    return v;
}
FN(object_is_frozen) { UNUSED; js_val v = js_arg(argc, argv, 0); return js_bool(v.tag != JS_OBJECT || v.u.o->frozen); }

FN(has_own) {
    UNUSED;
    if (self.tag != JS_OBJECT) return js_bool(false);
    return js_binary(J, K_IN << 24, js_arg(argc, argv, 0), self);
}
FN(object_has_own) { UNUSED; return has_own(J, js_arg(argc, argv, 0), argc - 1, argv + 1); }
FN(to_string) { UNUSED; return js_vs(js_to_str(J, self)); }
FN(value_of) { UNUSED; return self; }

/* ---- numbers */

FN(number_new) { UNUSED; return js_number(argc ? js_to_num(J, argv[0]) : 0); }
FN(boolean_new) { UNUSED; return js_bool(js_truthy(js_arg(argc, argv, 0))); }
FN(is_nan) { UNUSED; return js_bool(isnan(js_to_num(J, js_arg(argc, argv, 0)))); }
FN(is_finite) { UNUSED; return js_bool(isfinite(js_to_num(J, js_arg(argc, argv, 0)))); }

static bool number(js_val v, double *d) { return v.tag == JS_NUMBER ? *d = v.u.n, true : false; }
FN(number_is_nan) { UNUSED; double d; return js_bool(number(js_arg(argc, argv, 0), &d) && isnan(d)); }
FN(number_is_finite) { UNUSED; double d; return js_bool(number(js_arg(argc, argv, 0), &d) && isfinite(d)); }
FN(number_is_integer) { UNUSED; double d; return js_bool(number(js_arg(argc, argv, 0), &d) && isfinite(d) && d == trunc(d)); }
FN(number_is_safe) {
    UNUSED;
    double d;
    return js_bool(number(js_arg(argc, argv, 0), &d) && isfinite(d) && d == trunc(d) && fabs(d) <= 9007199254740991.0);
}

static const char *skip(const char *s) {
    while (*s == ' ' || (*s >= '\t' && *s <= '\r')) s++;
    return s;
}

FN(parse_float) {
    UNUSED;
    const char *s = skip(js_cstr(J, js_arg(argc, argv, 0), NULL)), *p = s;
    char buf[400];
    size_t n = 0;
    if (*p == '-' || *p == '+') p++;
    if (!strncmp(p, "Infinity", 8)) return js_number(*s == '-' ? -INFINITY : INFINITY);
    if (!((*p >= '0' && *p <= '9') || *p == '.')) return js_number(NAN);
    for (p = s; n + 1 < sizeof buf && ((*p >= '0' && *p <= '9') || strchr("+-.eE", *p ? *p : 'x')); p++) buf[n++] = *p;
    buf[n] = 0;
    char *end;
    double v = strtod(buf, &end);
    return js_number(end == buf ? NAN : v);
}

FN(parse_int) {
    UNUSED;
    size_t len;
    const char *all = js_cstr(J, js_arg(argc, argv, 0), &len), *s = skip(all);
    int base = js_to_i32(J, js_arg(argc, argv, 1));
    bool minus = *s == '-', any = false;
    js_charge(J, len / 8);
    if (*s == '-' || *s == '+') s++;
    if ((!base || base == 16) && s[0] == '0' && (s[1] | 0x20) == 'x') base = 16, s += 2;
    if (!base) base = 10;
    if (base < 2 || base > 36) return js_number(NAN);
    double v = 0;
    for (;; s++, any = true) {
        int c = *s | 0x20, d = *s >= '0' && *s <= '9' ? *s - '0' : c >= 'a' && c <= 'z' ? c - 'a' + 10 : 99;
        if (d >= base) break;
        v = v * base + d;
    }
    return js_number(!any ? NAN : minus ? -v : v);
}

static double number_self(js *J, js_val self) {
    if (self.tag != JS_NUMBER) js_throw(J, "TypeError", "this is not a number");
    return self.u.n;
}

static int digits(js *J, js_val v, int from, int to) {
    double d = js_to_int(J, v);
    if (!(d >= from && d <= to)) js_throw(J, "RangeError", "the number of digits is not between %d and %d", from, to);
    return (int)d;
}

FN(to_fixed) {
    UNUSED;
    double x = number_self(J, self);
    int f = digits(J, js_arg(argc, argv, 0), 0, 100);
    char b[256];
    if (!isfinite(x) || fabs(x) >= 1e21) return js_vs(js_num_str(J, x));
    /* a tie goes away from zero here, and to the even digit in C */
    int n = snprintf(b, sizeof b, "%.*f", f + 26, x);
    const char *rest = b + n - 26;
    if (rest[0] == '5' && strspn(rest + 1, "0") == 25) x = nextafter(x, x > 0 ? INFINITY : -INFINITY);
    n = snprintf(b, sizeof b, "%.*f", f, x);
    const char *s = b[0] == '-' && strspn(b + 1, "0.") == (size_t)n - 1 && x == 0 ? b + 1 : b;
    return js_string(J, s, strlen(s));
}

FN(to_precision) {
    UNUSED;
    double x = number_self(J, self);
    if (js_arg(argc, argv, 0).tag == JS_UNDEFINED || !isfinite(x)) return js_vs(js_num_str(J, x));
    int p = digits(J, argv[0], 1, 100), e;
    char b[256];
    snprintf(b, sizeof b, "%.*e", p - 1, x);
    char *ep = strchr(b, 'e');
    e = atoi(ep + 1);
    if (e >= -6 && e < p) snprintf(b, sizeof b, "%.*f", p - 1 - e, x);
    else snprintf(ep, sizeof b - (size_t)(ep - b), "e%+d", e);
    return js_string(J, b, strlen(b));
}

FN(number_to_string) {
    UNUSED;
    double x = number_self(J, self);
    int base = js_arg(argc, argv, 0).tag == JS_UNDEFINED ? 10 : js_to_i32(J, argv[0]);
    if (base < 2 || base > 36) js_throw(J, "RangeError", "the base is not between 2 and 36");
    if (base == 10 || !isfinite(x)) return js_vs(js_num_str(J, x));
    char b[1200];
    size_t at = 1100, end = at;
    double whole = trunc(fabs(x)), part = fabs(x) - whole;
    do {
        b[--at] = "0123456789abcdefghijklmnopqrstuvwxyz"[(int)fmod(whole, base)];
        whole = trunc(whole / base);
    } while (whole > 0 && at > 1);
    if (x < 0) b[--at] = '-';
    if (part > 0) b[end++] = '.';
    for (int i = 0; part > 0 && i < 52; i++) {
        part *= base;
        b[end++] = "0123456789abcdefghijklmnopqrstuvwxyz"[(int)part];
        part -= trunc(part);
    }
    js_charge(J, 200);
    return js_string(J, b + at, end - at);
}

/* ---- functions and errors */

FN(function_call) { UNUSED; return js_call(J, self, js_arg(argc, argv, 0), argc > 1 ? argc - 1 : 0, argv + 1); }
FN(function_apply) {
    UNUSED;
    js_val list = js_arg(argc, argv, 1);
    if (list.tag == JS_UNDEFINED || list.tag == JS_NULL) return js_call(J, self, js_arg(argc, argv, 0), 0, NULL);
    list = js_items(J, list);
    if (list.u.o->u.arr.n > 100000) js_throw(J, "RangeError", "too many arguments");
    js_val *copy = js_grow(J, NULL, 0, (list.u.o->u.arr.n + 1) * sizeof *copy); /* the list may change meanwhile */
    if (list.u.o->u.arr.n) memcpy(copy, list.u.o->u.arr.v, list.u.o->u.arr.n * sizeof *copy);
    return js_call(J, self, js_arg(argc, argv, 0), (int)list.u.o->u.arr.n, copy);
}

static js_val error_new(js *J, const char *type, int argc, js_val *argv) {
    js_val m = js_arg(argc, argv, 0);
    js_val e = js_error_new(J, type, js_vs(m.tag == JS_UNDEFINED ? J->empty : js_to_str(J, m)));
    if (js_is(js_arg(argc, argv, 1), JS_PLAIN) && js_prop_find(J, argv[1].u.o, js_intern(J, "cause", 5)))
        js_set(J, e, "cause", js_get(J, argv[1], "cause"));
    return e;
}
FN(error_plain) { UNUSED; return error_new(J, "Error", argc, argv); }
FN(error_type) { UNUSED; return error_new(J, "TypeError", argc, argv); }
FN(error_range) { UNUSED; return error_new(J, "RangeError", argc, argv); }
FN(error_syntax) { UNUSED; return error_new(J, "SyntaxError", argc, argv); }
FN(error_reference) { UNUSED; return error_new(J, "ReferenceError", argc, argv); }

static js_obj *global_fn(js *J, const char *name, js_native fn) {
    js_val f = js_function(J, name, fn);
    js_set_global(J, name, f);
    return f.u.o;
}

void js_lib_core(js *J) {
    static const js_reg globals[] = {
        {"parseInt", parse_int}, {"parseFloat", parse_float}, {"isNaN", is_nan}, {"isFinite", is_finite},
        {"Boolean", boolean_new}, {"Error", error_plain}, {"TypeError", error_type}, {"RangeError", error_range},
        {"SyntaxError", error_syntax}, {"ReferenceError", error_reference}, {NULL, NULL}};
    static const js_reg object[] = {
        {"keys", object_keys}, {"values", object_values}, {"entries", object_entries}, {"assign", object_assign},
        {"fromEntries", object_from_entries}, {"freeze", object_freeze}, {"isFrozen", object_is_frozen},
        {"hasOwn", object_has_own}, {NULL, NULL}};
    static const js_reg object_p[] = {
        {"hasOwnProperty", has_own}, {"toString", to_string}, {"valueOf", value_of}, {NULL, NULL}};
    static const js_reg number_s[] = {
        {"isInteger", number_is_integer}, {"isSafeInteger", number_is_safe}, {"isFinite", number_is_finite},
        {"isNaN", number_is_nan}, {"parseInt", parse_int}, {"parseFloat", parse_float}, {NULL, NULL}};
    static const js_reg number_p[] = {
        {"toFixed", to_fixed}, {"toPrecision", to_precision}, {"toString", number_to_string}, {NULL, NULL}};
    static const js_reg function_p[] = {{"call", function_call}, {"apply", function_apply}, {NULL, NULL}};

    J->p_object = js_obj_new(J, JS_PLAIN);
    J->p_number = js_obj_new(J, JS_PLAIN);
    J->p_function = js_obj_new(J, JS_PLAIN);
    js_register(J, J->p_object, object_p);
    js_register(J, J->p_number, number_p);
    js_register(J, J->p_function, function_p);
    js_register(J, J->globals, globals);
    js_register(J, global_fn(J, "Object", object_new), object);
    js_obj *n = global_fn(J, "Number", number_new);
    js_register(J, n, number_s);
    js_set(J, js_vo(n), "MAX_SAFE_INTEGER", js_number(9007199254740991.0));
    js_set(J, js_vo(n), "MIN_SAFE_INTEGER", js_number(-9007199254740991.0));
    js_set(J, js_vo(n), "MAX_VALUE", js_number(1.7976931348623157e308));
    js_set(J, js_vo(n), "MIN_VALUE", js_number(4.9406564584124654e-324));
    js_set(J, js_vo(n), "EPSILON", js_number(2.220446049250313e-16));
    js_set_global(J, "undefined", js_undefined());
    js_set_global(J, "NaN", js_number(NAN));
    js_set_global(J, "Infinity", js_number(INFINITY));
}
