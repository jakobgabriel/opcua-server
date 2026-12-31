/* Array: the functions that call a function of the script. It may change the array meanwhile, so the length
 * and the elements are read anew every round. */
#include <math.h>

#include "js_int.h"

#define FN(name) static js_val name(js *J, js_val self, int argc, js_val *argv)

static js_obj *start(js *J, js_val self, int argc, js_val *argv) {
    if (!js_is(self, JS_ARRAY)) js_throw(J, "TypeError", "this is not an array");
    if (!js_callable(js_arg(argc, argv, 0))) js_throw(J, "TypeError", "%s is not a function", js_typeof(js_arg(argc, argv, 0)));
    return self.u.o;
}

static js_val call(js *J, js_val fn, js_obj *a, size_t i) {
    js_val x[] = {a->u.arr.v[i], js_number((double)i), js_vo(a)};
    return js_call(J, fn, js_undefined(), 3, x);
}

FN(for_each) {
    js_obj *a = start(J, self, argc, argv);
    for (size_t i = 0; i < a->u.arr.n; i++) call(J, argv[0], a, i);
    return js_undefined();
}
FN(map) {
    js_obj *a = start(J, self, argc, argv);
    js_val out = js_array(J);
    for (size_t i = 0; i < a->u.arr.n; i++) js_push(J, out, call(J, argv[0], a, i));
    return out;
}
FN(flat_map) {
    js_obj *a = start(J, self, argc, argv);
    js_val out = js_array(J);
    for (size_t i = 0; i < a->u.arr.n; i++) {
        js_val v = call(J, argv[0], a, i);
        if (!js_is(v, JS_ARRAY)) js_push(J, out, v);
        else for (size_t k = 0; k < v.u.o->u.arr.n; k++) js_push(J, out, v.u.o->u.arr.v[k]);
        js_charge(J, js_is(v, JS_ARRAY) ? v.u.o->u.arr.n : 1);
    }
    return out;
}
FN(filter) {
    js_obj *a = start(J, self, argc, argv);
    js_val out = js_array(J);
    for (size_t i = 0; i < a->u.arr.n; i++) {
        js_val v = a->u.arr.v[i];
        if (js_truthy(call(J, argv[0], a, i))) js_push(J, out, v);
    }
    return out;
}

/* The first (or last) position the function says yes to; -1: none. v: the element there */
static double seek(js *J, js_obj *a, js_val fn, bool last, js_val *v) {
    *v = js_undefined();
    for (size_t k = 0, n = a->u.arr.n; k < n; k++) {
        size_t i = last ? n - 1 - k : k;
        if (i >= a->u.arr.n) {
            if (last) continue;
            break;
        }
        js_val x = a->u.arr.v[i];
        if (js_truthy(call(J, fn, a, i))) return *v = x, (double)i;
    }
    return -1;
}
FN(find) { js_val v; seek(J, start(J, self, argc, argv), argv[0], false, &v); return v; }
FN(find_last) { js_val v; seek(J, start(J, self, argc, argv), argv[0], true, &v); return v; }
FN(find_index) { js_val v; return js_number(seek(J, start(J, self, argc, argv), argv[0], false, &v)); }
FN(find_last_index) { js_val v; return js_number(seek(J, start(J, self, argc, argv), argv[0], true, &v)); }
FN(some) { js_val v; return js_bool(seek(J, start(J, self, argc, argv), argv[0], false, &v) >= 0); }
FN(every) {
    js_obj *a = start(J, self, argc, argv);
    for (size_t i = 0; i < a->u.arr.n; i++)
        if (!js_truthy(call(J, argv[0], a, i))) return js_bool(false);
    return js_bool(true);
}

static js_val reduced(js *J, js_val self, int argc, js_val *argv, bool right) {
    js_obj *a = start(J, self, argc, argv);
    size_t n = a->u.arr.n, k = 0;
    js_val acc = js_arg(argc, argv, 1);
    if (argc < 2) {
        if (!n) js_throw(J, "TypeError", "reduce of an empty array needs a start value");
        acc = a->u.arr.v[right ? n - 1 : 0];
        k = 1;
    }
    for (; k < n; k++) {
        size_t i = right ? n - 1 - k : k;
        if (i >= a->u.arr.n) continue;
        js_val x[] = {acc, a->u.arr.v[i], js_number((double)i), js_vo(a)};
        acc = js_call(J, argv[0], js_undefined(), 4, x);
    }
    return acc;
}
FN(reduce) { return reduced(J, self, argc, argv, false); }
FN(reduce_right) { return reduced(J, self, argc, argv, true); }

/* ---- sort: a stable merge sort */

static bool after(js *J, js_val fn, js_val a, js_val b) {
    JS_STEP(J);
    if (a.tag == JS_UNDEFINED || b.tag == JS_UNDEFINED) return a.tag == JS_UNDEFINED && b.tag != JS_UNDEFINED;
    if (!js_callable(fn)) return js_str_cmp(J, js_to_str(J, a), js_to_str(J, b)) > 0;
    js_val x[] = {a, b};
    return js_to_num(J, js_call(J, fn, js_undefined(), 2, x)) > 0;
}

static js_val *sorted(js *J, js_val fn, const js_obj *a) { /* a copy: the function may change the array */
    size_t n = a->u.arr.n;
    js_val *v = js_grow(J, a->u.arr.v, n * sizeof *v, (n + 1) * sizeof *v), *tmp = js_alloc(J, (n + 1) * sizeof *v);
    for (size_t w = 1; w < n; w *= 2) {
        for (size_t lo = 0; lo < n; lo += 2 * w) {
            size_t mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n, i = lo, k = mid;
            for (size_t o = lo; o < hi; o++) tmp[o] = i < mid && (k >= hi || !after(J, fn, v[i], v[k])) ? v[i++] : v[k++];
        }
        js_val *t = v;
        v = tmp, tmp = t;
        js_charge(J, n / 16);
    }
    return v;
}

static js_obj *sortable(js *J, js_val self, int argc, js_val *argv) {
    js_val fn = js_arg(argc, argv, 0);
    if (!js_is(self, JS_ARRAY)) js_throw(J, "TypeError", "this is not an array");
    if (fn.tag != JS_UNDEFINED && !js_callable(fn)) js_throw(J, "TypeError", "sort takes a function");
    return self.u.o;
}
FN(sort) {
    js_obj *a = sortable(J, self, argc, argv);
    if (a->frozen) js_throw(J, "TypeError", "the array is read-only");
    size_t n = a->u.arr.n;
    js_val *v = sorted(J, js_arg(argc, argv, 0), a);
    if (n > a->u.arr.n) js_arr_resize(J, a, n);
    if (n) memcpy(a->u.arr.v, v, n * sizeof *v);
    return self;
}
FN(to_sorted) {
    js_obj *a = sortable(J, self, argc, argv), *out = js_obj_new(J, JS_ARRAY);
    out->u.arr.n = out->u.arr.cap = a->u.arr.n;
    out->u.arr.v = sorted(J, js_arg(argc, argv, 0), a);
    return js_vo(out);
}

void js_lib_array_fn(js *J) {
    static const js_reg proto[] = {
        {"forEach", for_each}, {"map", map}, {"flatMap", flat_map}, {"filter", filter}, {"find", find},
        {"findLast", find_last}, {"findIndex", find_index}, {"findLastIndex", find_last_index}, {"some", some},
        {"every", every}, {"reduce", reduce}, {"reduceRight", reduce_right}, {"sort", sort}, {"toSorted", to_sorted},
        {NULL, NULL}};
    js_register(J, J->p_array, proto);
}
