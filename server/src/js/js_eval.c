/* Expressions. */
#include "js_int.h"

#define FEW 8 /* arguments that fit on the stack */

typedef struct {
    js_val few[FEW];
    js_val *v;
    int n;
} args;

static void add_arg(js *J, args *a, int *cap, js_val v) {
    if (a->n == *cap) {
        a->v = js_grow(J, a->v, (size_t)a->n * sizeof(js_val), (size_t)*cap * 2 * sizeof(js_val));
        *cap *= 2;
    }
    a->v[a->n++] = v;
}

static void eval_args(js *J, js_env *env, js_node *list, args *a) {
    int cap = FEW;
    a->v = a->few;
    a->n = 0;
    for (js_node *x = list; x; x = x->next) {
        js_val v = js_eval(J, env, x->a);
        if (x->type != N_SPREAD) {
            add_arg(J, a, &cap, v);
            continue;
        }
        v = js_items(J, v);
        if (v.u.o->u.arr.n > 100000) js_throw(J, "RangeError", "too many arguments");
        for (size_t i = 0; i < v.u.o->u.arr.n; i++) add_arg(J, a, &cap, v.u.o->u.arr.v[i]);
        js_charge(J, v.u.o->u.arr.n);
        if (a->n > 100000) js_throw(J, "RangeError", "too many arguments");
    }
}

static js_val call_closure(js *J, js_obj *fn, js_val self, int argc, js_val *argv) {
    js_func *f = fn->u.fn.f;
    js_val outer = J->self, last = J->last;
    js_env *env = js_enter(J, fn->u.fn.env, f->scope);
    J->self = f->arrow ? fn->u.fn.self : self;
    if (f->self_slot >= 0) env->v[f->self_slot] = js_vo(fn);
    int i = 0;
    for (js_node *p = f->params; p; p = p->next, i++) {
        if (p->type == N_SPREAD) {
            js_val rest = js_array(J);
            for (; i < argc; i++) js_push(J, rest, argv[i]);
            js_bind(J, env, p->a, rest, true);
            break;
        }
        js_bind(J, env, p, js_arg(argc, argv, i), true);
    }
    js_val r = js_undefined();
    if (f->expr) r = js_eval(J, env, f->body);
    else if (js_exec_list(J, env, f->body) == C_RETURN) r = J->ret;
    js_leave(J, env, fn->u.fn.env);
    J->self = outer;
    J->last = last;
    return r;
}

js_val js_call(js *J, js_val fn, js_val self, int argc, js_val *argv) {
    js_stack(J);
    JS_STEP(J);
    if (js_is(fn, JS_CLOSURE)) return call_closure(J, fn.u.o, self, argc, argv);
    if (js_is(fn, JS_NATIVE)) return fn.u.o->u.nat.fn(J, self, argc, argv);
    js_throw(J, "TypeError", "%s is not a function", js_typeof(fn));
}

/* The source of a callee as far as it is a name, for the error message */
static js_str *name_of(js *J, js_node *n) {
    if (n->type == N_NAME) return n->str;
    if (n->type == N_THIS) return js_intern(J, "this", 4);
    if (n->type != N_MEMBER) return js_intern(J, "the value", 9);
    if (n->a->type != N_NAME && n->a->type != N_THIS) return n->str;
    return js_concat(J, js_concat(J, name_of(J, n->a), js_intern(J, ".", 1)), n->str);
}

/* a.b, a[b], a(b) and what follows them. *cut: a ?. found nothing, so the rest of the chain is skipped.
 * self: the object a method was taken from. */
static js_val chain(js *J, js_env *env, js_node *n, js_val *self, bool *cut) {
    js_val base, inner = js_undefined();
    js_stack(J);
    if (n->type != N_MEMBER && n->type != N_INDEX && n->type != N_CALL) return js_eval(J, env, n);
    base = chain(J, env, n->a, &inner, cut);
    if (*cut) return js_undefined();
    if (n->flag && (base.tag == JS_UNDEFINED || base.tag == JS_NULL)) {
        *cut = true;
        return js_undefined();
    }
    J->line = n->line;
    if (n->type == N_MEMBER) {
        *self = base;
        return js_get_str(J, base, n->str);
    }
    if (n->type == N_INDEX) {
        *self = base;
        js_val key = js_eval(J, env, n->b);
        J->line = n->line;
        return js_get_index(J, base, key);
    }
    args a;
    eval_args(J, env, n->b, &a);
    J->line = n->line;
    if (!js_callable(base)) js_throw(J, "TypeError", "%.80s is not a function", js_flat(J, name_of(J, n->a)));
    *self = js_undefined();
    return js_call(J, base, inner, a.n, a.v);
}

static js_val eval_new(js *J, js_env *env, js_node *n) {
    js_val fn = js_eval(J, env, n->a);
    args a;
    eval_args(J, env, n->b, &a);
    J->line = n->line;
    static const char *const ok[] = {"Object", "Array", "Date", "Error", "TypeError", "RangeError", "SyntaxError", "ReferenceError"};
    for (size_t i = 0; js_is(fn, JS_NATIVE) && i < sizeof ok / sizeof *ok; i++)
        if (!strcmp(fn.u.o->u.nat.name, ok[i])) return js_call(J, fn, js_undefined(), a.n, a.v);
    js_throw(J, "TypeError", "new works with Object, Array, Date and the errors only");
}

static js_val eval_array(js *J, js_env *env, js_node *n) {
    js_val a = js_array(J);
    for (js_node *x = n->a; x; x = x->next) {
        if (x->type == N_HOLE) {
            js_push(J, a, js_undefined());
        } else if (x->type == N_SPREAD) {
            js_val v = js_items(J, js_eval(J, env, x->a));
            for (size_t i = 0; i < v.u.o->u.arr.n; i++) js_push(J, a, v.u.o->u.arr.v[i]);
            js_charge(J, v.u.o->u.arr.n);
        } else {
            js_push(J, a, js_eval(J, env, x));
        }
    }
    return a;
}

static js_val eval_object(js *J, js_env *env, js_node *n) {
    js_val o = js_object(J);
    J->line = n->line;
    if (n->flag) js_throw(J, "SyntaxError", "'=' is not expected in an object");
    for (js_node *x = n->a; x; x = x->next) {
        if (x->type == N_SPREAD) {
            js_val v = js_eval(J, env, x->a);
            js_obj *keys = js_keys(J, v);
            for (size_t i = 0; i < keys->u.arr.n; i++)
                js_prop_set(J, o.u.o, js_intern_str(J, keys->u.arr.v[i].u.s), js_get_index(J, v, keys->u.arr.v[i]));
            continue;
        }
        js_str *k = x->str ? x->str : js_intern_str(J, js_to_str(J, js_eval(J, env, x->a)));
        js_prop_set(J, o.u.o, k, js_eval(J, env, x->b));
    }
    return o;
}

static js_val eval_unary(js *J, js_env *env, js_node *n) {
    if (n->op == K_TYPEOF << 24) {
        if (n->a->type == N_NAME && !n->a->resolved) { /* typeof of a name that does not exist is no error */
            bool there = js_prop_find(J, J->globals, n->a->str) != NULL;
            for (js_env *e = env; e && !there; e = e->up)
                for (uint32_t i = 0; i < e->scope->n; i++) there |= e->scope->names[i].name == n->a->str;
            if (!there) return js_vs(js_intern(J, "undefined", 9));
        }
        const char *t = js_typeof(js_eval(J, env, n->a));
        return js_vs(js_intern(J, t, strlen(t)));
    }
    if (n->op == K_DELETE << 24) {
        js_val base = js_eval(J, env, n->a->a);
        js_str *k = n->a->type == N_MEMBER ? n->a->str : js_to_str(J, js_eval(J, env, n->a->b));
        J->line = n->line;
        if (base.tag != JS_OBJECT || base.u.o->frozen || base.u.o->cls != JS_PLAIN)
            js_throw(J, "TypeError", "delete works on the properties of plain objects only");
        js_prop_delete(J, base.u.o, k);
        return js_bool(true);
    }
    js_val v = js_eval(J, env, n->a);
    switch (n->op) {
    case '-': return js_number(-js_to_num(J, v));
    case '+': return js_number(js_to_num(J, v));
    case '!': return js_bool(!js_truthy(v));
    case '~': return js_number(~js_to_i32(J, v));
    default: return js_undefined(); /* void */
    }
}

/* What an assignment writes to, worked out once: "a[i++] += 1" moves i by one */
typedef struct {
    js_val *var, base, key;
    js_str *name;
} place;

static js_val place_get(js *J, js_env *env, js_node *n, place *p) {
    *p = (place){0};
    if (n->type == N_NAME) {
        p->var = js_lookup(J, env, n, true);
        return *p->var;
    }
    p->base = js_eval(J, env, n->a);
    p->name = n->str;
    if (n->type == N_INDEX) p->key = js_eval(J, env, n->b);
    J->line = n->line;
    return n->type == N_INDEX ? js_get_index(J, p->base, p->key) : js_get_str(J, p->base, p->name);
}

static void place_set(js *J, place *p, js_val v) {
    if (p->var) *p->var = v;
    else if (p->name) js_set_str(J, p->base, p->name, v);
    else js_set_index(J, p->base, p->key, v);
}

static js_val eval_assign(js *J, js_env *env, js_node *n) {
    place p;
    if (n->op != '=') {
        js_val old = place_get(J, env, n->a, &p);
        bool logical = n->op == P2('&', '&') || n->op == P2('|', '|') || n->op == P2('?', '?');
        if (logical) {
            bool keep = n->op == P2('&', '&') ? !js_truthy(old)
                        : n->op == P2('|', '|') ? js_truthy(old) : old.tag != JS_UNDEFINED && old.tag != JS_NULL;
            if (keep) return old;
        }
        js_val v = js_eval(J, env, n->b);
        J->line = n->line;
        if (!logical) v = js_binary(J, n->op, old, v);
        place_set(J, &p, v);
        return v;
    }
    js_val base = js_undefined(), key = js_undefined();
    if (n->a->type == N_MEMBER || n->a->type == N_INDEX) { /* the object before the value */
        base = js_eval(J, env, n->a->a);
        if (n->a->type == N_INDEX) key = js_eval(J, env, n->a->b);
    }
    js_val v = js_eval(J, env, n->b);
    J->line = n->line;
    if (n->a->type == N_MEMBER) js_set_str(J, base, n->a->str, v);
    else if (n->a->type == N_INDEX) js_set_index(J, base, key, v);
    else js_bind(J, env, n->a, v, false);
    return v;
}

static js_val eval_update(js *J, js_env *env, js_node *n) {
    place p;
    double old = js_to_num(J, place_get(J, env, n->a, &p)), now = n->op == '+' ? old + 1 : old - 1;
    place_set(J, &p, js_number(now));
    return js_number(n->flag ? now : old);
}

static js_val eval_template(js *J, js_env *env, js_node *n) {
    js_str *s = J->empty;
    for (js_node *x = n->a; x; x = x->next)
        s = js_concat(J, s, x->type == N_CONST ? x->v.u.s : js_to_str(J, js_eval(J, env, x->a)));
    return js_vs(s);
}

js_val js_eval(js *J, js_env *env, js_node *n) {
    js_val v, self;
    bool cut = false;
    JS_STEP(J);
    switch ((js_type)n->type) {
    case N_CONST: return n->v;
    case N_NAME: return *js_lookup(J, env, n, false);
    case N_THIS: return J->self;
    default: break;
    }
    js_stack(J);
    switch ((js_type)n->type) {
    case N_BIN:
        v = js_eval(J, env, n->a);
        self = js_eval(J, env, n->b);
        J->line = n->line;
        return js_binary(J, n->op, v, self);
    case N_MEMBER:
    case N_INDEX:
    case N_CALL: return chain(J, env, n, &self, &cut);
    case N_NEW: return eval_new(J, env, n);
    case N_ASSIGN: return eval_assign(J, env, n);
    case N_UPDATE: return eval_update(J, env, n);
    case N_UNARY: return eval_unary(J, env, n);
    case N_AND: v = js_eval(J, env, n->a); return js_truthy(v) ? js_eval(J, env, n->b) : v;
    case N_OR: v = js_eval(J, env, n->a); return js_truthy(v) ? v : js_eval(J, env, n->b);
    case N_NULLISH: v = js_eval(J, env, n->a); return v.tag == JS_UNDEFINED || v.tag == JS_NULL ? js_eval(J, env, n->b) : v;
    case N_COND: return js_eval(J, env, js_truthy(js_eval(J, env, n->a)) ? n->b : n->c);
    case N_SEQ: js_eval(J, env, n->a); return js_eval(J, env, n->b);
    case N_TEMPLATE: return eval_template(J, env, n);
    case N_ARRAY: return eval_array(J, env, n);
    case N_OBJECT: return eval_object(J, env, n);
    case N_FUNC: return js_closure(J, env, n->func);
    default: J->line = n->line; js_throw(J, "SyntaxError", "this is not expected here");
    }
}
