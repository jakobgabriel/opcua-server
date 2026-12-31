/* Expressions, patterns and functions. */
#include "js_int.h"

static js_node *unary(js_parser *P);

static bool key(js_parser *P, js_key k) { return P->t->type == T_KEY && P->t->p == (uint32_t)k; }

static js_node *constant(js_parser *P, js_val v) {
    js_node *n = js_node_new(P, N_CONST);
    n->v = v;
    P->t++;
    return n;
}

/* ---- functions */

/* Whether the parenthesis at the current token is the parameter list of an arrow function */
static bool arrow_ahead(js_parser *P) {
    int depth = 0;
    for (js_tok *t = P->t; t->type != T_EOF; t++) {
        js_charge(P->J, 1);
        if (t->type != T_PUNCT) continue;
        if (t->p == '(' || t->p == '[' || t->p == '{') depth++;
        if ((t->p == ')' || t->p == ']' || t->p == '}') && !--depth)
            return t[1].type == T_PUNCT && t[1].p == P2('=', '>') && !t[1].nl;
    }
    return false;
}

static void params(js_parser *P, js_func *f) {
    js_node **at = &f->params;
    js_expect(P, '(');
    while (!js_take(P, ')')) {
        js_node *n = js_node_new(P, N_SPREAD);
        bool rest = js_take(P, P3('.', '.', '.'));
        js_node *target = js_target(P);
        js_declare_pattern(P, target, V_VAR);
        if (rest) {
            n->a = target;
        } else if (js_take(P, '=')) {
            n->type = N_ASSIGN;
            n->op = '=';
            n->a = target;
            n->b = js_assign(P, true);
        } else {
            n = target;
        }
        *at = n;
        at = &n->next;
        if (js_take(P, ')')) return;
        if (rest) js_syntax(P, "a rest parameter comes last");
        js_expect(P, ',');
    }
}

/* At the "(" of the parameters, or at the only parameter of an arrow function */
static js_node *function(js_parser *P, js_str *name, bool arrow, bool own_name) {
    js_node *n = js_node_new(P, N_FUNC);
    js_func *f = n->func = js_alloc(P->J, sizeof *f);
    js_stack(P->J);
    for (js_scope *s = P->scope; s && !s->captured; s = s->up) s->captured = true;
    f->name = name;
    f->arrow = arrow;
    f->scope = js_scope_push(P, true);
    if (P->t->type == T_NAME) {
        f->params = js_target(P);
        js_declare(P, f->params->str, V_VAR);
    } else {
        params(P, f);
    }
    int loops = P->loops, breakables = P->breakables;
    const js_label *labels = P->labels;
    P->loops = P->breakables = 0;
    P->labels = NULL;
    if (arrow) js_expect(P, P2('=', '>'));
    if (arrow && !js_at(P, '{')) {
        f->expr = true;
        f->body = js_assign(P, true);
    } else {
        js_expect(P, '{');
        f->body = js_statements(P, false);
        js_expect(P, '}');
    }
    f->self_slot = -1;
    if (own_name) { /* its name inside itself, unless it declares the same */
        bool taken = false;
        for (uint32_t i = 0; i < f->scope->n; i++) taken |= f->scope->names[i].name == name;
        if (!taken) f->self_slot = (int)js_declare(P, name, V_VAR);
    }
    P->loops = loops, P->breakables = breakables, P->labels = labels;
    js_scope_pop(P);
    return n;
}

js_node *js_function_node(js_parser *P, js_str *name, bool own_name) { return function(P, name, false, own_name); }

/* ---- literals */

static js_node *array(js_parser *P) {
    js_node *n = js_node_new(P, N_ARRAY), **at = &n->a;
    js_expect(P, '[');
    while (!js_take(P, ']')) {
        js_node *x;
        if (js_at(P, ',')) {
            x = js_node_new(P, N_HOLE);
        } else if (js_at(P, P3('.', '.', '.'))) {
            x = js_node_new(P, N_SPREAD);
            P->t++;
            x->a = js_assign(P, true);
        } else {
            x = js_assign(P, true);
        }
        *at = x;
        at = &x->next;
        if (!js_at(P, ']')) js_expect(P, ',');
    }
    return n;
}

static js_node *object(js_parser *P) {
    js_node *n = js_node_new(P, N_OBJECT), **at = &n->a;
    js_expect(P, '{');
    while (!js_take(P, '}')) {
        js_node *x = js_node_new(P, N_PROP);
        js_tok *t = P->t;
        if (js_take(P, P3('.', '.', '.'))) {
            x->type = N_SPREAD;
            x->a = js_assign(P, true);
        } else {
            if (js_take(P, '[')) {
                x->a = js_assign(P, true);
                js_expect(P, ']');
            } else if (t->type == T_NAME || t->type == T_KEY || t->type == T_STR) {
                x->str = js_intern_str(P->J, t->str);
                P->t++;
            } else if (t->type == T_NUM) {
                x->str = js_intern_str(P->J, js_num_str(P->J, t->num));
                P->t++;
            } else {
                js_syntax(P, "a property needs a name here");
            }
            if (js_take(P, ':')) {
                x->b = js_assign(P, true);
            } else if (js_at(P, '(')) {
                x->b = function(P, x->str, false, false);
            } else if (t->type == T_NAME) { /* {a} and, in a pattern, {a = 1} */
                if (P->t->type != T_PUNCT) js_syntax(P, "getters, setters and async methods are not supported");
                js_node *v = js_node_new(P, N_NAME);
                v->str = x->str;
                if (js_at(P, '=')) {
                    js_node *d = js_node_new(P, N_ASSIGN);
                    P->t++;
                    d->op = '=';
                    d->a = v;
                    d->b = js_assign(P, true);
                    v = d;
                    n->flag = true;
                }
                x->b = v;
            } else {
                js_expect(P, ':');
            }
        }
        *at = x;
        at = &x->next;
        if (!js_at(P, '}')) js_expect(P, ',');
    }
    return n;
}

js_node *js_target(js_parser *P) {
    js_stack(P->J);
    if (js_at(P, '[')) return array(P);
    if (js_at(P, '{')) return object(P);
    if (P->t->type != T_NAME) js_syntax(P, "a name is expected here");
    js_node *n = js_node_new(P, N_NAME);
    n->str = (P->t++)->str;
    return n;
}

static js_node *template(js_parser *P) {
    js_node *n = js_node_new(P, N_TEMPLATE), **at = &n->a;
    for (;;) {
        if (P->t->type != T_TEMPLATE) js_syntax(P, "'}' is expected in a template string");
        bool last = P->t->p & 1;
        js_node *s = constant(P, js_vs(P->t->str));
        *at = s;
        at = &s->next;
        if (last) return n;
        *at = js_node_new(P, S_EXPR); /* its own node: the expression may be part of no list */
        (*at)->a = js_expr(P, true);
        at = &(*at)->next;
    }
}

static js_node *primary(js_parser *P) {
    js_tok *t = P->t;
    js_node *n;
    switch (t->type) {
    case T_NUM: return constant(P, js_number(t->num));
    case T_STR: return constant(P, js_vs(t->str));
    case T_TEMPLATE: return template(P);
    case T_NAME: return js_target(P);
    case T_PUNCT:
        if (t->p == '[') return array(P);
        if (t->p == '{') return object(P);
        if (t->p == '(') {
            P->t++;
            n = js_expr(P, true);
            js_expect(P, ')');
            return n;
        }
        if (t->p == '/') js_syntax(P, "regular expressions are not supported");
        break;
    case T_KEY:
        switch ((js_key)t->p) {
        case K_TRUE: return constant(P, js_bool(true));
        case K_FALSE: return constant(P, js_bool(false));
        case K_NULL: return constant(P, js_null());
        case K_THIS:
            n = js_node_new(P, N_THIS);
            P->t++;
            return n;
        case K_FUNCTION: {
            P->t++;
            if (js_at(P, '*')) js_syntax(P, "generators are not supported");
            js_str *name = P->t->type == T_NAME ? (P->t++)->str : NULL;
            return function(P, name, false, name != NULL);
        }
        case K_UNSUPPORTED: js_syntax(P, "'%s' is not supported", t->str->data);
        default: js_syntax(P, "'%s' is not expected here", t->str->data);
        }
    default: break;
    }
    if (t->type == T_EOF) js_syntax(P, "the script ends too early");
    char what[5] = {(char)t->p, (char)(t->p >> 8), (char)(t->p >> 16), (char)(t->p >> 24), 0};
    js_syntax(P, "'%s' is not expected here", what);
}

/* ---- operators */

static js_node *arguments(js_parser *P) { /* after the "(" */
    js_node *first = NULL, **at = &first;
    while (!js_take(P, ')')) {
        js_node *x = js_node_new(P, N_SPREAD);
        if (js_take(P, P3('.', '.', '.'))) {
            x->a = js_assign(P, true);
        } else {
            x->type = S_EXPR;
            x->a = js_assign(P, true);
        }
        *at = x;
        at = &x->next;
        if (!js_at(P, ')')) js_expect(P, ',');
    }
    return first;
}

static js_node *postfix(js_parser *P, js_node *n, bool calls) {
    for (;;) {
        js_node *x = js_node_new(P, N_MEMBER);
        bool opt = calls && js_take(P, P2('?', '.'));
        x->a = n;
        x->flag = opt;
        if (js_at(P, '(') && calls) {
            P->t++;
            x->type = N_CALL;
            x->b = arguments(P);
        } else if (js_take(P, '[')) {
            x->type = N_INDEX;
            x->b = js_expr(P, true);
            js_expect(P, ']');
        } else if (opt || js_take(P, '.')) {
            if (P->t->type != T_NAME && P->t->type != T_KEY) js_syntax(P, "a property needs a name here");
            x->str = (P->t++)->str;
        } else {
            if (P->t->type == T_TEMPLATE && P->t->p & 2 && !P->t->nl) js_syntax(P, "tagged template strings are not supported");
            return n;
        }
        n = x;
        js_charge(P->J, 1);
    }
}

static bool assignable(const js_node *n) { return (n->type == N_NAME || n->type == N_MEMBER || n->type == N_INDEX) && !n->flag; }

static js_node *unary(js_parser *P) {
    js_stack(P->J);
    js_tok *t = P->t;
    js_node *n = js_node_new(P, N_UNARY);
    if (key(P, K_NEW)) {
        P->t++;
        n->type = N_NEW;
        n->a = postfix(P, primary(P), false);
        if (js_take(P, '(')) n->b = arguments(P);
        return postfix(P, n, true);
    }
    if ((t->type == T_KEY && (t->p == K_TYPEOF || t->p == K_VOID || t->p == K_DELETE)) || js_at(P, '-') || js_at(P, '+') ||
        js_at(P, '!') || js_at(P, '~')) {
        P->t++;
        n->op = t->type == T_KEY ? t->p << 24 : t->p;
        n->a = unary(P);
        if (js_at(P, P2('*', '*'))) js_syntax(P, "** after a sign needs parentheses");
        if (n->op == K_DELETE << 24 && n->a->type != N_MEMBER && n->a->type != N_INDEX) js_syntax(P, "delete needs a property");
        return n;
    }
    n->type = N_UPDATE;
    if (js_at(P, P2('+', '+')) || js_at(P, P2('-', '-'))) {
        P->t++;
        n->op = t->p & 0xFF;
        n->flag = true;
        n->a = unary(P);
    } else {
        js_node *x = postfix(P, primary(P), true);
        if ((!js_at(P, P2('+', '+')) && !js_at(P, P2('-', '-'))) || P->t->nl) return x;
        n->op = (P->t++)->p & 0xFF;
        n->a = x;
    }
    if (!assignable(n->a)) js_syntax(P, "++ and -- need a variable");
    return n;
}

static int precedence(const js_tok *t, bool in) {
    if (t->type == T_KEY) return t->p == K_INSTANCEOF || (t->p == K_IN && in) ? 9 : 0;
    if (t->type != T_PUNCT) return 0;
    switch (t->p) {
    case P2('?', '?'): return 1;
    case P2('|', '|'): return 2;
    case P2('&', '&'): return 3;
    case '|': return 4;
    case '^': return 5;
    case '&': return 6;
    case P2('=', '='): case P2('!', '='): case P3('=', '=', '='): case P3('!', '=', '='): return 8;
    case '<': case '>': case P2('<', '='): case P2('>', '='): return 9;
    case P2('<', '<'): case P2('>', '>'): case P3('>', '>', '>'): return 10;
    case '+': case '-': return 11;
    case '*': case '/': case '%': return 12;
    case P2('*', '*'): return 13;
    default: return 0;
    }
}

static js_node *binary(js_parser *P, int min, bool in) {
    js_stack(P->J);
    js_node *left = unary(P);
    for (int p; (p = precedence(P->t, in)) >= min;) {
        js_node *n = js_node_new(P, N_BIN);
        n->op = P->t->type == T_KEY ? P->t->p << 24 : P->t->p;
        if (p <= 3) n->type = p == 1 ? N_NULLISH : p == 2 ? N_OR : N_AND;
        P->t++;
        n->a = left;
        n->b = binary(P, p == 13 ? p : p + 1, in);
        left = n;
        js_charge(P->J, 1);
    }
    return left;
}

js_node *js_assign(js_parser *P, bool in) {
    js_stack(P->J);
    js_tok *t = P->t;
    if ((t->type == T_NAME && t[1].type == T_PUNCT && t[1].p == P2('=', '>') && !t[1].nl) || (js_at(P, '(') && arrow_ahead(P)))
        return function(P, NULL, true, false);
    js_node *n = binary(P, 1, in);
    if (js_at(P, '?')) {
        js_node *c = js_node_new(P, N_COND);
        P->t++;
        c->a = n;
        c->b = js_assign(P, true);
        js_expect(P, ':');
        c->c = js_assign(P, in);
        return c;
    }
    if (P->t->type != T_PUNCT) return n;
    uint32_t op = P->t->p;
    switch (op) {
    case '=': break;
    case P2('+', '='): case P2('-', '='): case P2('*', '='): case P2('/', '='): case P2('%', '='): case P2('&', '='):
    case P2('|', '='): case P2('^', '='): op &= 0xFF; break;
    case P3('*', '*', '='): case P3('<', '<', '='): case P3('>', '>', '='): case P3('&', '&', '='): case P3('|', '|', '='):
    case P3('?', '?', '='): op &= 0xFFFF; break;
    case P4('>', '>', '>', '='): op &= 0xFFFFFF; break;
    default: return n;
    }
    if (!assignable(n) && !(op == '=' && (n->type == N_ARRAY || n->type == N_OBJECT)))
        js_syntax(P, "the left side of = cannot be assigned to");
    js_node *a = js_node_new(P, N_ASSIGN);
    P->t++;
    a->op = op;
    a->a = n;
    a->b = js_assign(P, in);
    if (a->b->type == N_FUNC && !a->b->func->name && n->type == N_NAME) a->b->func->name = n->str;
    return a;
}

js_node *js_expr(js_parser *P, bool in) {
    js_node *n = js_assign(P, in);
    while (js_at(P, ',')) {
        js_node *s = js_node_new(P, N_SEQ);
        P->t++;
        s->a = n;
        s->b = js_assign(P, in);
        n = s;
    }
    return n;
}
