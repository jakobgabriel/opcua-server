/* Variables: scopes at run time, finding a name, and assigning to names, properties and patterns. */
#include "js_int.h"

js_env *js_enter(js *J, js_env *up, js_scope *s) {
    if (!s->n) return up; /* a scope without names has no environment, here and in js_lookup */
    js_env *e = s->n < JS_ENV_CLASSES ? J->free_env[s->n] : NULL;
    if (e) J->free_env[s->n] = e->up;
    else e = js_alloc(J, sizeof *e + s->n * sizeof(js_val));
    e->up = up;
    e->scope = s;
    for (uint32_t i = 0; i < s->n; i++) e->v[i] = (js_val){.tag = s->names[i].kind == V_VAR ? JS_UNDEFINED : JS_TDZ};
    for (js_node *f = s->funcs; f; f = f->next) e->v[f->slot] = js_closure(J, e, f->func);
    return e;
}

/* Only a function made inside could still use the environment. When none was, it is used again. */
void js_leave(js *J, js_env *env, js_env *up) {
    if (env == up || env->scope->captured || env->scope->n >= JS_ENV_CLASSES) return;
    env->up = J->free_env[env->scope->n];
    J->free_env[env->scope->n] = env;
}

js_val js_closure(js *J, js_env *env, js_func *f) {
    js_obj *o = js_obj_new(J, JS_CLOSURE);
    o->u.fn.f = f;
    o->u.fn.env = env;
    o->u.fn.self = J->self;
    return js_vo(o);
}

static void resolve(js *J, js_env *env, js_node *n) {
    uint32_t hops = 0;
    for (js_env *e = env; e; e = e->up, hops++) {
        js_charge(J, e->scope->n / 4 + 1);
        for (uint32_t i = 0; i < e->scope->n; i++)
            if (e->scope->names[i].name == n->str) {
                if (hops >= UINT16_MAX) js_throw(J, "RangeError", "too many nested blocks");
                n->hops = (uint16_t)hops;
                n->slot = i;
                n->resolved = true;
                return;
            }
    }
}

js_val *js_lookup(js *J, js_env *env, js_node *n, bool write) {
    JS_STEP(J);
    if (!n->resolved) {
        if (n->flag && !write) return &n->v; /* a global, found before: they do not change */
        resolve(J, env, n);
        if (!n->resolved) {
            js_val *g = js_prop_find(J, J->globals, n->str);
            J->line = n->line;
            if (!g) js_throw(J, "ReferenceError", "%.60s is not defined", n->str->data);
            if (write) js_throw(J, "TypeError", "%.60s cannot be changed", n->str->data);
            n->flag = true;
            n->v = *g;
            return &n->v;
        }
    }
    for (uint32_t h = n->hops; h; h--) env = env->up;
    js_val *v = &env->v[n->slot];
    if (v->tag == JS_TDZ) {
        J->line = n->line;
        js_throw(J, "ReferenceError", "%.60s is used before its declaration", n->str->data);
    }
    if (write && env->scope->names[n->slot].kind == V_CONST) {
        J->line = n->line;
        js_throw(J, "TypeError", "%.60s is a constant", n->str->data);
    }
    return v;
}

static void declare(js *J, js_env *env, js_node *n, js_val v) {
    if (!n->resolved) resolve(J, env, n);
    for (uint32_t h = n->hops; h; h--) env = env->up;
    env->v[n->slot] = v;
}

static void bind_array(js *J, js_env *env, js_node *pat, js_val v, bool decl) {
    v = js_items(J, v);
    size_t i = 0;
    for (js_node *x = pat->a; x; x = x->next, i++) {
        if (x->type == N_HOLE) continue;
        if (x->type == N_SPREAD) {
            js_val rest = js_array(J);
            for (; i < v.u.o->u.arr.n; i++) js_push(J, rest, v.u.o->u.arr.v[i]);
            js_bind(J, env, x->a, rest, decl);
            return;
        }
        js_bind(J, env, x, i < v.u.o->u.arr.n ? v.u.o->u.arr.v[i] : js_undefined(), decl);
    }
}

static void bind_object(js *J, js_env *env, js_node *pat, js_val v, bool decl) {
    if (v.tag == JS_UNDEFINED || v.tag == JS_NULL) js_throw(J, "TypeError", "cannot take properties from %s", js_flat(J, js_to_str(J, v)));
    js_val seen = js_object(J);
    for (js_node *x = pat->a; x; x = x->next) {
        if (x->type == N_SPREAD) {
            js_val rest = js_object(J);
            js_obj *keys = js_keys(J, v);
            for (size_t i = 0; i < keys->u.arr.n; i++) {
                js_str *k = keys->u.arr.v[i].u.s;
                if (!js_prop_find(J, seen.u.o, k)) js_prop_set(J, rest.u.o, k, js_get_index(J, v, keys->u.arr.v[i]));
            }
            js_bind(J, env, x->a, rest, decl);
            return;
        }
        js_str *k = x->str ? x->str : js_to_str(J, js_eval(J, env, x->a));
        js_prop_set(J, seen.u.o, k, js_null());
        js_bind(J, env, x->b, js_get_index(J, v, js_vs(k)), decl);
    }
}

void js_bind(js *J, js_env *env, js_node *n, js_val v, bool decl) {
    js_stack(J);
    switch (n->type) {
    case N_NAME:
        if (decl) declare(J, env, n, v);
        else *js_lookup(J, env, n, true) = v;
        break;
    case N_MEMBER: js_set_str(J, js_eval(J, env, n->a), n->str, v); break;
    case N_INDEX: {
        js_val base = js_eval(J, env, n->a);
        js_set_index(J, base, js_eval(J, env, n->b), v);
        break;
    }
    case N_ASSIGN: /* a default value */
        if (v.tag == JS_UNDEFINED) v = js_eval(J, env, n->b);
        js_bind(J, env, n->a, v, decl);
        break;
    case N_ARRAY: bind_array(J, env, n, v, decl); break;
    case N_OBJECT: bind_object(J, env, n, v, decl); break;
    default: J->line = n->line; js_throw(J, "SyntaxError", "this cannot be assigned to");
    }
}
