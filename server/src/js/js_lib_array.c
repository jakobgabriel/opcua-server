/* Array: the functions that call nothing back; the others are in js_lib_array_fn.c. */
#include <math.h>

#include "js_int.h"

#define FN(name) static js_val name(js *J, js_val self, int argc, js_val *argv)
#define UNUSED (void)self, (void)argc, (void)argv, (void)J

static js_obj *me(js *J, js_val self) {
    if (!js_is(self, JS_ARRAY)) js_throw(J, "TypeError", "this is not an array");
    return self.u.o;
}

static js_obj *mine(js *J, js_val self) { /* to change it */
    js_obj *a = me(J, self);
    if (a->frozen) js_throw(J, "TypeError", "the array is read-only");
    return a;
}

static size_t position(js *J, int argc, js_val *argv, int i, size_t n, size_t otherwise) {
    js_val v = js_arg(argc, argv, i);
    if (v.tag == JS_UNDEFINED) return otherwise;
    double d = js_to_int(J, v);
    if (d < 0) d += (double)n;
    return d < 0 ? 0 : d > (double)n ? n : (size_t)d;
}

static js_val part(js *J, const js_obj *a, size_t from, size_t to) {
    js_val out = js_array(J);
    if (from >= to) return out;
    js_arr_resize(J, out.u.o, to - from);
    memcpy(out.u.o->u.arr.v, a->u.arr.v + from, (to - from) * sizeof(js_val));
    js_charge(J, (to - from) / 16);
    return out;
}

/* Replaces the elements from..from+gone by those of with */
static void change(js *J, js_obj *a, size_t from, size_t gone, const js_val *with, size_t n) {
    size_t old = a->u.arr.n, rest = old - from - gone;
    if (n > gone) js_arr_resize(J, a, old + n - gone);
    if (rest) memmove(a->u.arr.v + from + n, a->u.arr.v + from + gone, rest * sizeof(js_val));
    if (n) memcpy(a->u.arr.v + from, with, n * sizeof(js_val));
    a->u.arr.n = old - gone + n;
    js_charge(J, (rest + n) / 16);
}

FN(array_new) {
    UNUSED;
    js_val a = js_array(J);
    if (argc == 1 && argv[0].tag == JS_NUMBER) js_set_str(J, a, J->s_length, argv[0]);
    else for (int i = 0; i < argc; i++) js_push(J, a, argv[i]);
    return a;
}
FN(array_of) { UNUSED; js_val a = js_array(J); for (int i = 0; i < argc; i++) js_push(J, a, argv[i]); return a; }
FN(is_array) { UNUSED; return js_bool(js_is(js_arg(argc, argv, 0), JS_ARRAY)); }

FN(array_from) {
    UNUSED;
    js_val v = js_arg(argc, argv, 0), fn = js_arg(argc, argv, 1), out;
    if (js_is(v, JS_PLAIN)) { /* {length: 5} */
        out = js_array(J);
        js_set_str(J, out, J->s_length, js_number(js_to_int(J, js_get_str(J, v, J->s_length))));
        js_charge(J, out.u.o->u.arr.n / 16);
    } else {
        v = js_items(J, v);
        out = part(J, v.u.o, 0, v.u.o->u.arr.n);
    }
    for (size_t i = 0; js_callable(fn) && i < out.u.o->u.arr.n; i++) {
        js_val a[] = {out.u.o->u.arr.v[i], js_number((double)i)};
        js_val r = js_call(J, fn, js_undefined(), 2, a);
        out.u.o->u.arr.v[i] = r;
    }
    return out;
}

FN(push) {
    js_obj *a = mine(J, self);
    for (int i = 0; i < argc; i++) js_arr_push(J, a, argv[i]);
    return js_number((double)a->u.arr.n);
}
FN(pop) { UNUSED; js_obj *a = mine(J, self); return a->u.arr.n ? a->u.arr.v[--a->u.arr.n] : js_undefined(); }
FN(shift) {
    UNUSED;
    js_obj *a = mine(J, self);
    if (!a->u.arr.n) return js_undefined();
    js_val v = a->u.arr.v[0];
    change(J, a, 0, 1, NULL, 0);
    return v;
}
FN(unshift) {
    js_obj *a = mine(J, self);
    change(J, a, 0, 0, argv, (size_t)argc);
    return js_number((double)a->u.arr.n);
}

FN(slice) {
    js_obj *a = me(J, self);
    size_t n = a->u.arr.n, from = position(J, argc, argv, 0, n, 0);
    return part(J, a, from, position(J, argc, argv, 1, n, n));
}

FN(splice) {
    js_obj *a = mine(J, self);
    size_t n = a->u.arr.n, from = position(J, argc, argv, 0, n, 0);
    double d = argc > 1 ? js_to_int(J, argv[1]) : argc ? INFINITY : 0;
    size_t gone = d < 0 ? 0 : d > (double)(n - from) ? n - from : (size_t)d;
    js_val out = part(J, a, from, from + gone);
    change(J, a, from, gone, argv + 2, argc > 2 ? (size_t)argc - 2 : 0);
    return out;
}

FN(concat) {
    js_obj *a = me(J, self);
    js_val out = part(J, a, 0, a->u.arr.n);
    for (int i = 0; i < argc; i++) {
        if (js_is(argv[i], JS_ARRAY)) change(J, out.u.o, out.u.o->u.arr.n, 0, argv[i].u.o->u.arr.v, argv[i].u.o->u.arr.n);
        else js_push(J, out, argv[i]);
    }
    return out;
}

FN(join) {
    js_obj *a = me(J, self);
    size_t len;
    js_val sep = js_arg(argc, argv, 0);
    const char *s = sep.tag == JS_UNDEFINED ? (len = 1, ",") : js_cstr(J, sep, &len);
    js_buf b = {0};
    js_stack(J);
    for (size_t i = 0; i < a->u.arr.n; i++) {
        if (i) js_buf_add(J, &b, s, len);
        js_val v = a->u.arr.v[i];
        size_t n = 0;
        const char *t = v.tag == JS_UNDEFINED || v.tag == JS_NULL ? "" : js_cstr(J, v, &n);
        js_buf_add(J, &b, t, n);
    }
    return js_vs(js_buf_str(J, &b));
}

FN(reverse) {
    UNUSED;
    js_obj *a = mine(J, self);
    for (size_t i = 0, k = a->u.arr.n; i + 1 < k; i++) {
        js_val t = a->u.arr.v[i];
        a->u.arr.v[i] = a->u.arr.v[--k];
        a->u.arr.v[k] = t;
    }
    js_charge(J, a->u.arr.n / 16);
    return self;
}

static bool same(js *J, js_val a, js_val b, bool nan) {
    JS_STEP(J);
    return js_strict_eq(J, a, b) || (nan && a.tag == JS_NUMBER && b.tag == JS_NUMBER && isnan(a.u.n) && isnan(b.u.n));
}

FN(index_of) {
    js_obj *a = me(J, self);
    for (size_t i = position(J, argc, argv, 1, a->u.arr.n, 0); i < a->u.arr.n; i++)
        if (same(J, a->u.arr.v[i], js_arg(argc, argv, 0), false)) return js_number((double)i);
    return js_number(-1);
}
FN(last_index_of) {
    js_obj *a = me(J, self);
    for (size_t i = a->u.arr.n; i--;)
        if (same(J, a->u.arr.v[i], js_arg(argc, argv, 0), false)) return js_number((double)i);
    return js_number(-1);
}
FN(includes) {
    js_obj *a = me(J, self);
    for (size_t i = position(J, argc, argv, 1, a->u.arr.n, 0); i < a->u.arr.n; i++)
        if (same(J, a->u.arr.v[i], js_arg(argc, argv, 0), true)) return js_bool(true);
    return js_bool(false);
}

FN(fill) {
    js_obj *a = mine(J, self);
    size_t n = a->u.arr.n, from = position(J, argc, argv, 1, n, 0), to = position(J, argc, argv, 2, n, n);
    for (size_t i = from; i < to; i++) a->u.arr.v[i] = js_arg(argc, argv, 0);
    js_charge(J, n / 16);
    return self;
}

FN(at) {
    js_obj *a = me(J, self);
    double d = js_to_int(J, js_arg(argc, argv, 0));
    if (d < 0) d += (double)a->u.arr.n;
    return d >= 0 && d < (double)a->u.arr.n ? a->u.arr.v[(size_t)d] : js_undefined();
}

static void flatten(js *J, js_val out, js_obj *a, double depth) {
    js_stack(J);
    for (size_t i = 0; i < a->u.arr.n; i++) {
        JS_STEP(J);
        if (depth >= 1 && js_is(a->u.arr.v[i], JS_ARRAY)) flatten(J, out, a->u.arr.v[i].u.o, depth - 1);
        else js_push(J, out, a->u.arr.v[i]);
    }
}
FN(flat) {
    js_val out = js_array(J), d = js_arg(argc, argv, 0);
    flatten(J, out, me(J, self), d.tag == JS_UNDEFINED ? 1 : js_to_int(J, d));
    return out;
}

FN(entries) { /* a list, where JavaScript has an iterator: the same in for-of and spread */
    UNUSED;
    js_obj *a = me(J, self);
    js_val out = js_array(J);
    for (size_t i = 0; i < a->u.arr.n; i++) {
        js_val p = js_array(J);
        js_push(J, p, js_number((double)i));
        js_push(J, p, a->u.arr.v[i]);
        js_push(J, out, p);
        JS_STEP(J);
    }
    return out;
}
FN(keys) {
    UNUSED;
    js_val out = js_array(J);
    size_t n = me(J, self)->u.arr.n;
    for (size_t i = 0; i < n; i++) js_push(J, out, js_number((double)i));
    js_charge(J, n);
    return out;
}
FN(values) { UNUSED; js_obj *a = me(J, self); return part(J, a, 0, a->u.arr.n); }

void js_lib_array(js *J) {
    static const js_reg proto[] = {
        {"push", push}, {"pop", pop}, {"shift", shift}, {"unshift", unshift}, {"slice", slice}, {"splice", splice},
        {"concat", concat}, {"join", join}, {"reverse", reverse}, {"indexOf", index_of}, {"lastIndexOf", last_index_of},
        {"includes", includes}, {"fill", fill}, {"at", at}, {"flat", flat}, {"entries", entries}, {"keys", keys},
        {"values", values}, {NULL, NULL}};
    static const js_reg statics[] = {{"isArray", is_array}, {"from", array_from}, {"of", array_of}, {NULL, NULL}};
    J->p_array = js_obj_new(J, JS_PLAIN);
    js_register(J, J->p_array, proto);
    js_val a = js_function(J, "Array", array_new);
    js_register(J, a.u.o, statics);
    js_set_global(J, "Array", a);
}
