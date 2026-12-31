/* Statements. */
#include "js_int.h"

js_completion js_exec_list(js *J, js_env *env, js_node *n) {
    for (; n; n = n->next) {
        js_completion c = js_exec(J, env, n);
        if (c != C_NORMAL) return c;
    }
    return C_NORMAL;
}

/* After the body of a loop: true ends the loop, *c is then what it ends with */
static bool ends(js *J, js_node *loop, js_completion *c) {
    bool mine = !J->label || J->label == loop->str;
    if (*c == C_NORMAL) return false;
    if (*c == C_CONTINUE && mine) {
        J->label = NULL;
        *c = C_NORMAL;
        return false;
    }
    if (*c == C_BREAK && mine) {
        J->label = NULL;
        *c = C_NORMAL;
    }
    return true;
}

/* Every round has its own variables, which a function made in the round keeps */
static js_env *next_round(js *J, js_env *env, js_env *up) {
    if (env == up || !env->scope->captured) return env;
    js_env *e = js_enter(J, up, env->scope);
    memcpy(e->v, env->v, env->scope->n * sizeof(js_val));
    return e;
}

static js_completion exec_for(js *J, js_env *up, js_node *n) {
    js_completion c = C_NORMAL;
    js_env *env = js_enter(J, up, n->scope);
    if (n->a) {
        if (n->a->type == S_VAR) js_exec(J, env, n->a);
        else js_eval(J, env, n->a);
    }
    for (;;) {
        if (n->b && !js_truthy(js_eval(J, env, n->b))) break;
        c = js_exec(J, env, n->d);
        if (ends(J, n, &c)) break;
        env = next_round(J, env, up);
        if (n->c) js_eval(J, env, n->c);
        JS_STEP(J);
    }
    js_leave(J, env, up);
    return c;
}

static js_completion exec_walk(js *J, js_env *up, js_node *n) { /* for-of and for-in */
    js_completion c = C_NORMAL;
    js_env *env = js_enter(J, up, n->scope);
    js_val v = js_eval(J, env, n->b);
    J->line = n->line;
    js_obj *items = n->type == S_FOROF ? js_items(J, v).u.o : js_keys(J, v);
    for (size_t i = 0; i < items->u.arr.n; i++) { /* the length is read again: the body may change it */
        js_bind(J, env, n->a, items->u.arr.v[i], n->flag);
        c = js_exec(J, env, n->d);
        if (ends(J, n, &c)) break;
        env = next_round(J, env, up);
        JS_STEP(J);
    }
    js_leave(J, env, up);
    return c;
}

static js_completion exec_while(js *J, js_env *env, js_node *n) {
    js_completion c = C_NORMAL;
    bool first = n->type == S_DO;
    while (first || js_truthy(js_eval(J, env, n->a))) {
        first = false;
        c = js_exec(J, env, n->d);
        if (ends(J, n, &c)) break;
        JS_STEP(J);
    }
    return c;
}

static js_completion exec_switch(js *J, js_env *up, js_node *n) {
    js_val v = js_eval(J, up, n->a);
    js_env *env = js_enter(J, up, n->scope);
    js_node *from = NULL;
    for (js_node *x = n->b; x && !from; x = x->next)
        if (x->a && js_strict_eq(J, v, js_eval(J, env, x->a))) from = x;
    for (js_node *x = n->b; x && !from; x = x->next)
        if (!x->a) from = x;
    js_completion c = C_NORMAL;
    for (; from && c == C_NORMAL; from = from->next) c = js_exec_list(J, env, from->b);
    if (c == C_BREAK && !J->label) c = C_NORMAL;
    js_leave(J, env, up);
    return c;
}

/* The block and its catch. The variables of this function do not change after setjmp. */
static js_completion exec_catch(js *J, js_env *up, js_node *n) {
    js_handler h;
    if (!n->c) return js_exec(J, up, n->a);
    h.prev = J->handler;
    h.self = J->self;
    h.holds = J->holds;
    J->handler = &h;
    if (!setjmp(h.jb)) {
        js_completion c = js_exec(J, up, n->a);
        J->handler = h.prev;
        return c;
    }
    if (J->aborted) js_unwind(J);
    js_val thrown = J->thrown;
    js_env *env = js_enter(J, up, n->scope);
    if (n->b) js_bind(J, env, n->b, thrown, true);
    js_completion c = js_exec(J, env, n->c);
    js_leave(J, env, up);
    return c;
}

static js_completion exec_try(js *J, js_env *env, js_node *n) {
    js_handler h;
    if (!n->d) return exec_catch(J, env, n);
    h.prev = J->handler;
    h.self = J->self;
    h.holds = J->holds;
    J->handler = &h;
    if (!setjmp(h.jb)) {
        js_completion c = exec_catch(J, env, n);
        J->handler = h.prev;
        js_val ret = J->ret;
        js_str *label = J->label;
        J->label = NULL;
        js_completion f = js_exec(J, env, n->d);
        if (f != C_NORMAL) return f;
        J->ret = ret;
        J->label = label;
        return c;
    }
    if (J->aborted) js_unwind(J);
    js_val thrown = J->thrown;
    js_completion f = js_exec(J, env, n->d);
    if (f != C_NORMAL) return f;
    js_throw_val(J, thrown);
}

js_completion js_exec(js *J, js_env *env, js_node *n) {
    js_completion c;
    js_env *e;
    js_stack(J);
    JS_STEP(J);
    J->line = n->line;
    switch ((js_type)n->type) {
    case S_EMPTY: return C_NORMAL;
    case S_EXPR: J->last = js_eval(J, env, n->a); return C_NORMAL;
    case S_VAR:
        for (js_node *d = n->a; d; d = d->next) {
            if (n->flag && !d->b) continue; /* "var x;" changes nothing */
            js_bind(J, env, d->a, d->b ? js_eval(J, env, d->b) : js_undefined(), true);
        }
        return C_NORMAL;
    case S_BLOCK:
        e = js_enter(J, env, n->scope);
        c = js_exec_list(J, e, n->a);
        js_leave(J, e, env);
        return c;
    case S_IF:
        if (js_truthy(js_eval(J, env, n->a))) return js_exec(J, env, n->b);
        return n->c ? js_exec(J, env, n->c) : C_NORMAL;
    case S_FOR: return exec_for(J, env, n);
    case S_FOROF:
    case S_FORIN: return exec_walk(J, env, n);
    case S_WHILE:
    case S_DO: return exec_while(J, env, n);
    case S_RETURN: J->ret = n->a ? js_eval(J, env, n->a) : js_undefined(); return C_RETURN;
    case S_THROW: {
        js_val v = js_eval(J, env, n->a);
        J->line = n->line;
        js_throw_val(J, v);
    }
    case S_BREAK: J->label = n->str; return C_BREAK;
    case S_CONTINUE: J->label = n->str; return C_CONTINUE;
    case S_SWITCH: return exec_switch(J, env, n);
    case S_TRY: return exec_try(J, env, n);
    case S_LABEL:
        c = js_exec(J, env, n->a);
        if (c == C_BREAK && J->label == n->str) {
            J->label = NULL;
            return C_NORMAL;
        }
        return c;
    default: js_throw(J, "SyntaxError", "this is not expected here");
    }
}
