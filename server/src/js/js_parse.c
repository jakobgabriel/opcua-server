/* Statements, scopes and declarations. */
#include <stdarg.h>
#include <stdio.h>

#include "js_int.h"

void js_syntax(js_parser *P, const char *fmt, ...) {
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    P->J->line = P->t->line;
    js_throw(P->J, "SyntaxError", "%s", buf);
}

js_node *js_node_new(js_parser *P, js_type type) {
    js_node *n = js_alloc(P->J, sizeof *n);
    n->type = (uint8_t)type;
    n->line = P->t->line;
    return n;
}

bool js_at(js_parser *P, uint32_t p) { return P->t->type == T_PUNCT && P->t->p == p; }

bool js_take(js_parser *P, uint32_t p) {
    if (!js_at(P, p)) return false;
    P->t++;
    return true;
}

static bool at_key(js_parser *P, js_key k) { return P->t->type == T_KEY && P->t->p == (uint32_t)k; }

static bool take_key(js_parser *P, js_key k) {
    if (!at_key(P, k)) return false;
    P->t++;
    return true;
}

void js_expect(js_parser *P, uint32_t p) {
    if (js_take(P, p)) return;
    char want[5] = {(char)p, (char)(p >> 8), (char)(p >> 16), (char)(p >> 24), 0};
    if (P->t->type == T_EOF) js_syntax(P, "'%s' is missing at the end", want);
    js_syntax(P, "'%s' is expected here", want);
}

static void semicolon(js_parser *P) {
    if (js_take(P, ';') || js_at(P, '}') || P->t->type == T_EOF || P->t->nl) return;
    if (P->t->type == T_KEY && P->t->p == K_UNSUPPORTED) js_syntax(P, "'%s' is not supported", P->t->str->data);
    js_syntax(P, "a statement ends with ';' or a new line");
}

/* ---- scopes */

js_scope *js_scope_push(js_parser *P, bool function) {
    js_scope *s = js_alloc(P->J, sizeof *s);
    s->up = P->scope;
    s->function = function;
    return P->scope = s;
}

void js_scope_pop(js_parser *P) { P->scope = P->scope->up; }

uint32_t js_declare(js_parser *P, js_str *name, js_kind kind) {
    js_scope *s = P->scope;
    if (kind == V_VAR)
        while (!s->function) {
            for (uint32_t i = 0; i < s->n; i++)
                if (s->names[i].name == name) js_syntax(P, "'%.60s' is declared twice", name->data);
            s = s->up;
        }
    js_charge(P->J, s->n / 8 + 1);
    for (uint32_t i = 0; i < s->n; i++)
        if (s->names[i].name == name) {
            if (kind == V_VAR && s->names[i].kind == V_VAR) return i;
            js_syntax(P, "'%.60s' is declared twice", name->data);
        }
    if (s->n == s->cap) {
        uint32_t cap = s->cap ? s->cap * 2 : 4;
        s->names = js_grow(P->J, s->names, s->n * sizeof *s->names, cap * sizeof *s->names);
        s->cap = cap;
    }
    s->names[s->n].name = name;
    s->names[s->n].kind = kind;
    return s->n++;
}

void js_declare_pattern(js_parser *P, js_node *p, js_kind kind) {
    js_stack(P->J);
    switch (p->type) {
    case N_NAME: js_declare(P, p->str, kind); break;
    case N_ASSIGN: js_declare_pattern(P, p->a, kind); break;
    case N_SPREAD: js_declare_pattern(P, p->a, kind); break;
    case N_PROP: js_declare_pattern(P, p->b, kind); break;
    case N_HOLE: break;
    case N_ARRAY:
    case N_OBJECT:
        for (js_node *x = p->a; x; x = x->next) js_declare_pattern(P, x, kind);
        break;
    default: js_syntax(P, "a declaration needs a name here");
    }
}

/* ---- statements */

static js_node *statement(js_parser *P);

js_node *js_statements(js_parser *P, bool to_eof) {
    js_node *first = NULL, **at = &first;
    while (P->t->type != T_EOF && !js_at(P, '}') && !at_key(P, K_CASE) && !at_key(P, K_DEFAULT)) {
        *at = statement(P);
        at = &(*at)->next;
    }
    if (to_eof && P->t->type != T_EOF) js_syntax(P, "a '%s' too many", P->t->type == T_KEY ? P->t->str->data : "}");
    return first;
}

static js_node *block(js_parser *P) {
    js_node *n = js_node_new(P, S_BLOCK);
    js_expect(P, '{');
    n->scope = js_scope_push(P, false);
    n->a = js_statements(P, false);
    js_scope_pop(P);
    js_expect(P, '}');
    return n;
}

/* Declarations after let, const or var; in: "in" may be an operator (not in the head of a for) */
static js_node *declarations(js_parser *P, js_kind kind, bool in) {
    js_node *n = js_node_new(P, S_VAR), **at = &n->a;
    n->flag = kind == V_VAR;
    do {
        js_node *d = js_node_new(P, S_DECL);
        d->a = js_target(P);
        js_declare_pattern(P, d->a, kind);
        if (js_take(P, '=')) {
            d->b = js_assign(P, in);
            if (d->b->type == N_FUNC && !d->b->func->name && d->a->type == N_NAME) d->b->func->name = d->a->str;
        }
        if (!d->b && in && (kind == V_CONST || d->a->type != N_NAME)) js_syntax(P, "this declaration needs a value");
        *at = d;
        at = &d->next;
    } while (js_take(P, ','));
    return n;
}

static bool of_or_in(js_parser *P, bool *of) {
    *of = P->t->type == T_NAME && !strcmp(P->t->str->data, "of");
    if (!*of && !at_key(P, K_IN)) return false;
    P->t++;
    return true;
}

static js_node *loop_body(js_parser *P) {
    P->loops++, P->breakables++;
    js_node *n = statement(P);
    P->loops--, P->breakables--;
    return n;
}

static js_node *for_statement(js_parser *P) {
    js_node *n = js_node_new(P, S_FOR);
    bool of = false, walk = false;
    P->t++;
    js_expect(P, '(');
    n->scope = js_scope_push(P, false);
    js_node *init = NULL;
    if (at_key(P, K_LET) || at_key(P, K_CONST) || at_key(P, K_VAR)) {
        js_kind kind = at_key(P, K_LET) ? V_LET : at_key(P, K_CONST) ? V_CONST : V_VAR;
        P->t++;
        init = declarations(P, kind, false);
        walk = !init->a->next && !init->a->b && of_or_in(P, &of);
        for (js_node *d = init->a; d && !walk; d = d->next)
            if (!d->b && (kind == V_CONST || d->a->type != N_NAME)) js_syntax(P, "this declaration needs a value");
        if (walk) n->flag = true, init = init->a->a;
    } else if (!js_at(P, ';')) {
        init = js_expr(P, false);
        walk = of_or_in(P, &of);
        if (walk && init->type != N_NAME && init->type != N_MEMBER && init->type != N_INDEX && init->type != N_ARRAY &&
            init->type != N_OBJECT)
            js_syntax(P, "for needs a variable before 'of' and 'in'");
    }
    n->a = init;
    if (walk) {
        n->type = of ? S_FOROF : S_FORIN;
        n->b = js_expr(P, true);
    } else {
        js_expect(P, ';');
        if (!js_at(P, ';')) n->b = js_expr(P, true);
        js_expect(P, ';');
        if (!js_at(P, ')')) n->c = js_expr(P, true);
    }
    js_expect(P, ')');
    n->d = loop_body(P);
    js_scope_pop(P);
    return n;
}

static js_node *parenthesis(js_parser *P) {
    js_expect(P, '(');
    js_node *n = js_expr(P, true);
    js_expect(P, ')');
    return n;
}

static js_node *switch_statement(js_parser *P) {
    js_node *n = js_node_new(P, S_SWITCH), **at = &n->b;
    bool has_default = false;
    P->t++;
    n->a = parenthesis(P);
    js_expect(P, '{');
    n->scope = js_scope_push(P, false);
    P->breakables++;
    while (!js_at(P, '}')) {
        js_node *c = js_node_new(P, S_CASE);
        if (take_key(P, K_CASE)) c->a = js_expr(P, true);
        else if (take_key(P, K_DEFAULT) && !has_default) has_default = true;
        else js_syntax(P, "'case' is expected here");
        js_expect(P, ':');
        c->b = js_statements(P, false);
        *at = c;
        at = &c->next;
    }
    P->breakables--;
    js_scope_pop(P);
    P->t++;
    return n;
}

static js_node *try_statement(js_parser *P) {
    js_node *n = js_node_new(P, S_TRY);
    P->t++;
    n->a = block(P);
    if (take_key(P, K_CATCH)) {
        n->scope = js_scope_push(P, false);
        if (js_take(P, '(')) {
            n->b = js_target(P);
            js_declare_pattern(P, n->b, V_LET);
            js_expect(P, ')');
        }
        n->c = block(P);
        js_scope_pop(P);
    }
    if (take_key(P, K_FINALLY)) n->d = block(P);
    if (!n->c && !n->d) js_syntax(P, "try needs a catch or a finally");
    return n;
}

static js_node *jump(js_parser *P, js_type type) {
    js_node *n = js_node_new(P, type);
    P->t++;
    if (P->t->type == T_NAME && !P->t->nl) {
        const js_label *l = P->labels;
        while (l && l->name != P->t->str) l = l->up;
        if (!l) js_syntax(P, "the label '%.60s' does not stand before this statement", P->t->str->data);
        n->str = (P->t++)->str;
    }
    if (type == S_CONTINUE ? !P->loops : !P->breakables && !n->str)
        js_syntax(P, "%s stands outside of a loop", type == S_BREAK ? "break" : "continue");
    semicolon(P);
    return n;
}

static js_node *key_statement(js_parser *P) {
    js_node *n;
    switch ((js_key)P->t->p) {
    case K_LET:
    case K_CONST:
    case K_VAR: {
        js_kind kind = at_key(P, K_LET) ? V_LET : at_key(P, K_CONST) ? V_CONST : V_VAR;
        P->t++;
        n = declarations(P, kind, true);
        semicolon(P);
        return n;
    }
    case K_FUNCTION: {
        n = js_node_new(P, S_EMPTY);
        js_scope *s = P->scope;
        P->t++;
        if (js_at(P, '*')) js_syntax(P, "generators are not supported");
        if (P->t->type != T_NAME) js_syntax(P, "a function needs a name here");
        js_str *name = (P->t++)->str;
        js_node *decl = js_node_new(P, S_DECL);
        decl->slot = js_declare(P, name, s->function ? V_VAR : V_LET);
        decl->func = js_function_node(P, name, false)->func;
        decl->next = s->funcs;
        s->funcs = decl;
        return n;
    }
    case K_IF:
        n = js_node_new(P, S_IF);
        P->t++;
        n->a = parenthesis(P);
        n->b = statement(P);
        if (take_key(P, K_ELSE)) n->c = statement(P);
        return n;
    case K_FOR: return for_statement(P);
    case K_WHILE:
        n = js_node_new(P, S_WHILE);
        P->t++;
        n->a = parenthesis(P);
        n->d = loop_body(P);
        return n;
    case K_DO:
        n = js_node_new(P, S_DO);
        P->t++;
        n->d = loop_body(P);
        if (!take_key(P, K_WHILE)) js_syntax(P, "'while' is expected here");
        n->a = parenthesis(P);
        js_take(P, ';');
        return n;
    case K_RETURN:
        n = js_node_new(P, S_RETURN);
        P->t++;
        if (!js_at(P, ';') && !js_at(P, '}') && P->t->type != T_EOF && !P->t->nl) n->a = js_expr(P, true);
        semicolon(P);
        return n;
    case K_THROW:
        n = js_node_new(P, S_THROW);
        P->t++;
        if (P->t->nl) js_syntax(P, "throw needs a value");
        n->a = js_expr(P, true);
        semicolon(P);
        return n;
    case K_BREAK: return jump(P, S_BREAK);
    case K_CONTINUE: return jump(P, S_CONTINUE);
    case K_SWITCH: return switch_statement(P);
    case K_TRY: return try_statement(P);
    default: return NULL;
    }
}

static js_node *statement(js_parser *P) {
    js_stack(P->J);
    js_node *n;
    if (js_at(P, '{')) return block(P);
    if (js_at(P, ';')) {
        n = js_node_new(P, S_EMPTY);
        P->t++;
        return n;
    }
    if (P->t->type == T_KEY && (n = key_statement(P))) return n;
    if (P->t->type == T_NAME && P->t[1].type == T_PUNCT && P->t[1].p == ':') {
        n = js_node_new(P, S_LABEL);
        n->str = P->t->str;
        P->t += 2;
        js_label l = {n->str, P->labels};
        P->labels = &l;
        n->a = statement(P);
        P->labels = l.up;
        if (n->a->type >= S_FOR && n->a->type <= S_DO) n->a->str = n->str; /* a loop knows its label, for continue */
        return n;
    }
    n = js_node_new(P, S_EXPR);
    n->a = js_expr(P, true);
    semicolon(P);
    return n;
}

js_func *js_parse(js *J, const char *src, size_t len) {
    size_t n;
    js_parser P = {.J = J, .t = js_lex(J, src, len, &n)};
    js_func *f = js_alloc(J, sizeof *f);
    f->self_slot = -1;
    f->scope = js_scope_push(&P, true);
    f->body = js_statements(&P, true);
    return f;
}
