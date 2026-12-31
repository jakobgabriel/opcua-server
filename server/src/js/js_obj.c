/* Objects, arrays, and what a property access means on each kind of value. There are no prototype chains a
 * script could change: methods come from fixed tables. */
#include <math.h>
#include <stdio.h>

#include "js_int.h"

#define INDEX_FROM 12 /* properties, from which on they are found by hash */

js_val js_undefined(void) { return (js_val){.tag = JS_UNDEFINED}; }
js_val js_null(void) { return (js_val){.tag = JS_NULL}; }
js_val js_bool(bool b) { return (js_val){.tag = JS_BOOL, .u.b = b}; }
js_val js_number(double n) { return (js_val){.tag = JS_NUMBER, .u.n = n}; }
js_val js_arg(int argc, const js_val *argv, int i) { return i < argc ? argv[i] : js_undefined(); }
js_val js_object(js *J) { return js_vo(js_obj_new(J, JS_PLAIN)); }
js_val js_array(js *J) { return js_vo(js_obj_new(J, JS_ARRAY)); }
bool js_is(js_val v, js_class cls) { return v.tag == JS_OBJECT && v.u.o->cls == cls; }
bool js_callable(js_val v) { return js_is(v, JS_CLOSURE) || js_is(v, JS_NATIVE); }

js_obj *js_obj_new(js *J, js_class cls) {
    js_obj *o = js_alloc(J, sizeof *o);
    o->cls = cls;
    return o;
}

js_val js_function(js *J, const char *name, js_native fn) {
    js_obj *o = js_obj_new(J, JS_NATIVE);
    o->u.nat.fn = fn;
    o->u.nat.name = name;
    return js_vo(o);
}

void js_register(js *J, js_obj *o, const js_reg *r) {
    for (; r->name; r++) js_prop_set(J, o, js_intern(J, r->name, strlen(r->name)), js_function(J, r->name, r->fn));
}

/* ---- properties, in the order they were added */

static void index_add(js_obj *o, uint32_t hash, uint32_t pos) {
    uint32_t i = hash & (o->index_size - 1);
    while (o->index[i]) i = (i + 1) & (o->index_size - 1);
    o->index[i] = pos + 1;
}

static void reindex(js *J, js_obj *o) {
    uint32_t want = 32;
    while (want < o->cap_props * 2) want *= 2;
    if (want != o->index_size) {
        o->index = js_alloc(J, want * sizeof *o->index);
        o->index_size = want;
    } else {
        memset(o->index, 0, want * sizeof *o->index);
    }
    js_charge(J, o->nprops);
    for (uint32_t i = 0; i < o->nprops; i++) index_add(o, js_str_hash(J, o->props[i].key), i);
}

static js_prop *find(js *J, js_obj *o, js_str *key) {
    if (!o->index) {
        for (uint32_t i = 0; i < o->nprops; i++)
            if (js_str_eq(J, o->props[i].key, key)) return &o->props[i];
        return NULL;
    }
    uint32_t h = js_str_hash(J, key);
    for (uint32_t i = h & (o->index_size - 1); o->index[i]; i = (i + 1) & (o->index_size - 1)) {
        js_prop *p = &o->props[o->index[i] - 1];
        if (js_str_hash(J, p->key) == h && js_str_eq(J, p->key, key)) return p;
        JS_STEP(J); /* keys chosen to collide cost time, which has a limit */
    }
    return NULL;
}

js_val *js_prop_find(js *J, js_obj *o, js_str *key) {
    js_prop *p = find(J, o, key);
    return p ? &p->v : NULL;
}

void js_prop_set(js *J, js_obj *o, js_str *key, js_val v) {
    js_prop *p = find(J, o, key);
    if (p) {
        p->v = v;
        return;
    }
    if (o->nprops == o->cap_props) {
        uint32_t cap = o->cap_props ? o->cap_props * 2 : 4;
        o->props = js_grow(J, o->props, o->nprops * sizeof *o->props, cap * sizeof *o->props);
        o->cap_props = cap;
        if (cap > INDEX_FROM) {
            o->index_size = 0;
            reindex(J, o);
        }
    }
    uint32_t h = o->index ? js_str_hash(J, key) : 0;
    o->props[o->nprops] = (js_prop){key, v};
    if (o->index) index_add(o, h, o->nprops);
    o->nprops++;
}

bool js_prop_delete(js *J, js_obj *o, js_str *key) {
    js_prop *p = find(J, o, key);
    if (!p) return false;
    size_t after = (size_t)(o->props + o->nprops - (p + 1));
    memmove(p, p + 1, after * sizeof *p);
    o->nprops--;
    js_charge(J, after / 4);
    if (o->index) reindex(J, o);
    return true;
}

/* ---- arrays: always dense */

void js_arr_resize(js *J, js_obj *a, size_t n) {
    if (n > a->u.arr.cap) {
        if (n > J->limits.memory / sizeof(js_val)) js_throw(J, "RangeError", "the array gets too long");
        size_t cap = a->u.arr.cap ? a->u.arr.cap : 4;
        while (cap < n) cap += cap / 2 + 1;
        a->u.arr.v = js_grow(J, a->u.arr.v, a->u.arr.n * sizeof(js_val), cap * sizeof(js_val));
        a->u.arr.cap = cap;
    }
    if (n > a->u.arr.n) memset(a->u.arr.v + a->u.arr.n, 0, (n - a->u.arr.n) * sizeof(js_val)); /* undefined */
    a->u.arr.n = n;
}

void js_arr_push(js *J, js_obj *a, js_val v) {
    size_t n = a->u.arr.n;
    if (n < a->u.arr.cap) a->u.arr.n++;
    else js_arr_resize(J, a, n + 1);
    a->u.arr.v[n] = v;
}

void js_push(js *J, js_val arr, js_val v) { js_arr_push(J, arr.u.o, v); }

/* key as a position: a whole number, or a text that is one ("0", "17") */
static bool position(js *J, js_val key, size_t *at) {
    double d = -1;
    if (key.tag == JS_NUMBER) d = key.u.n;
    else if (key.tag == JS_STRING && key.u.s->len && key.u.s->len < 16) {
        const char *p = js_flat(J, key.u.s);
        if (p[0] == '0' && key.u.s->len > 1) return false;
        for (d = 0; *p; p++) {
            if (*p < '0' || *p > '9') return false;
            d = d * 10 + (*p - '0');
        }
    }
    if (!(d >= 0 && d < 9007199254740992.0) || d != floor(d)) return false;
    *at = (size_t)d;
    return true;
}

/* ---- access */

static _Noreturn void no_props(js *J, js_val base, js_str *key, const char *what) {
    js_throw(J, "TypeError", "cannot %s '%.60s' of %s", what, js_flat(J, key), base.tag == JS_NULL ? "null" : "undefined");
}

js_val js_get_str(js *J, js_val base, js_str *key) {
    js_obj *table = NULL;
    js_val *v;
    JS_STEP(J);
    switch (base.tag) {
    case JS_STRING:
        if (js_str_eq(J, key, J->s_length)) return js_number((double)js_str_chars(J, base.u.s));
        table = J->p_string;
        break;
    case JS_NUMBER: table = J->p_number; break;
    case JS_BOOL: table = J->p_object; break;
    case JS_OBJECT: {
        js_obj *o = base.u.o;
        if (o->nprops && (v = js_prop_find(J, o, key))) return *v;
        switch (o->cls) {
        case JS_ARRAY:
            if (js_str_eq(J, key, J->s_length)) return js_number((double)o->u.arr.n);
            table = J->p_array;
            break;
        case JS_CLOSURE:
        case JS_NATIVE:
            if (js_str_eq(J, key, js_intern(J, "name", 4))) {
                if (o->cls == JS_CLOSURE) return js_vs(o->u.fn.f->name ? o->u.fn.f->name : J->empty);
                return js_string(J, o->u.nat.name, strlen(o->u.nat.name));
            }
            table = J->p_function;
            break;
        case JS_DATE: table = J->p_date; break;
        default: break;
        }
        break;
    }
    default: no_props(J, base, key, "read");
    }
    if (table && (v = js_prop_find(J, table, key))) return *v;
    return (v = js_prop_find(J, J->p_object, key)) ? *v : js_undefined();
}

js_val js_get_index(js *J, js_val base, js_val key) {
    size_t at;
    if ((base.tag == JS_STRING || js_is(base, JS_ARRAY)) && position(J, key, &at)) {
        JS_STEP(J);
        if (base.tag == JS_OBJECT) return at < base.u.o->u.arr.n ? base.u.o->u.arr.v[at] : js_undefined();
        return at < js_str_chars(J, base.u.s) ? js_vs(js_str_sub(J, base.u.s, at, at + 1)) : js_undefined();
    }
    return js_get_str(J, base, js_to_str(J, key));
}

static js_obj *writable(js *J, js_val base, js_str *key) {
    if (base.tag == JS_UNDEFINED || base.tag == JS_NULL) no_props(J, base, key, "set");
    if (base.tag != JS_OBJECT) js_throw(J, "TypeError", "cannot set '%.60s' of a %s", js_flat(J, key), js_typeof(base));
    if (base.u.o->frozen || base.u.o->cls == JS_NATIVE)
        js_throw(J, "TypeError", "cannot set '%.60s': the object is read-only", js_flat(J, key));
    return base.u.o;
}

void js_set_str(js *J, js_val base, js_str *key, js_val v) {
    JS_STEP(J);
    js_obj *o = writable(J, base, key);
    if (o->cls == JS_ARRAY) {
        if (js_str_eq(J, key, J->s_length)) {
            size_t n;
            if (!position(J, v, &n) || v.tag != JS_NUMBER) js_throw(J, "RangeError", "the array length is not valid");
            js_arr_resize(J, o, n);
            return;
        }
        size_t at;
        if (position(J, js_vs(key), &at)) {
            js_set_index(J, base, js_number((double)at), v);
            return;
        }
    }
    js_prop_set(J, o, js_intern_str(J, key), v);
}

void js_set_index(js *J, js_val base, js_val key, js_val v) {
    size_t at;
    if (js_is(base, JS_ARRAY) && position(J, key, &at)) {
        JS_STEP(J);
        js_obj *a = base.u.o;
        if (a->frozen) writable(J, base, js_to_str(J, key));
        if (at >= a->u.arr.n) js_arr_resize(J, a, at + 1);
        a->u.arr.v[at] = v;
        return;
    }
    js_set_str(J, base, js_to_str(J, key), v);
}

void js_set(js *J, js_val obj, const char *key, js_val v) { js_prop_set(J, obj.u.o, js_intern(J, key, strlen(key)), v); }
void js_set_global(js *J, const char *name, js_val v) { js_set(J, js_vo(J->globals), name, v); }
js_val js_get(js *J, js_val obj, const char *key) { return js_get_str(J, obj, js_intern(J, key, strlen(key))); }

/* ---- walking */

js_val js_items(js *J, js_val v) {
    if (js_is(v, JS_ARRAY)) return v;
    if (v.tag != JS_STRING)
        js_throw(J, "TypeError", "%s cannot be walked through (only arrays and strings can)",
                 v.tag == JS_OBJECT ? "the object" : js_typeof(v));
    js_val a = js_array(J);
    const char *s = js_flat(J, v.u.s);
    for (size_t i = 0, k; i < v.u.s->len; i += k) {
        js_utf8_get(s + i, v.u.s->len - i, &k);
        js_push(J, a, js_vs(js_str_new(J, s + i, k)));
        JS_STEP(J);
    }
    return a;
}

js_obj *js_keys(js *J, js_val v) {
    js_obj *out = js_obj_new(J, JS_ARRAY);
    if (v.tag == JS_STRING) v = js_items(J, v);
    if (v.tag != JS_OBJECT) return out;
    if (v.u.o->cls == JS_ARRAY)
        for (size_t i = 0; i < v.u.o->u.arr.n; i++) js_arr_push(J, out, js_vs(js_num_str(J, (double)i)));
    for (uint32_t i = 0; i < v.u.o->nprops; i++) js_arr_push(J, out, js_vs(v.u.o->props[i].key));
    js_charge(J, out->u.arr.n);
    return out;
}
