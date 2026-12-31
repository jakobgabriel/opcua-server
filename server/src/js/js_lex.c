/* Source text to tokens. Everything is read ahead, so the parser can look forward. */
#include <stdio.h>
#include <stdlib.h>

#include "js_int.h"

#define MAX_NESTED 32 /* template literals inside template literals */

typedef struct {
    js *J;
    const char *s;
    size_t i, n;
    int line;
    js_tok *t;
    size_t nt, cap;
    int braces, tpl[MAX_NESTED], ntpl; /* open braces; how many were open at each ${ */
} lexer;

static const struct { const char *word; js_key key; } words[] = {
    {"break", K_BREAK}, {"case", K_CASE}, {"catch", K_CATCH}, {"const", K_CONST}, {"continue", K_CONTINUE},
    {"default", K_DEFAULT}, {"delete", K_DELETE}, {"do", K_DO}, {"else", K_ELSE}, {"false", K_FALSE},
    {"finally", K_FINALLY}, {"for", K_FOR}, {"function", K_FUNCTION}, {"if", K_IF}, {"in", K_IN},
    {"instanceof", K_INSTANCEOF}, {"let", K_LET}, {"new", K_NEW}, {"null", K_NULL}, {"return", K_RETURN},
    {"switch", K_SWITCH}, {"this", K_THIS}, {"throw", K_THROW}, {"true", K_TRUE}, {"try", K_TRY},
    {"typeof", K_TYPEOF}, {"var", K_VAR}, {"void", K_VOID}, {"while", K_WHILE},
    {"async", K_UNSUPPORTED}, {"await", K_UNSUPPORTED}, {"class", K_UNSUPPORTED}, {"debugger", K_UNSUPPORTED},
    {"enum", K_UNSUPPORTED}, {"export", K_UNSUPPORTED}, {"extends", K_UNSUPPORTED}, {"import", K_UNSUPPORTED},
    {"super", K_UNSUPPORTED}, {"with", K_UNSUPPORTED}, {"yield", K_UNSUPPORTED},
};

static _Noreturn void fail(lexer *L, const char *what) {
    L->J->line = L->line;
    js_throw(L->J, "SyntaxError", "%s", what);
}

static int peek(const lexer *L, size_t k) { return L->i + k < L->n ? (unsigned char)L->s[L->i + k] : -1; }
static bool digit(int c) { return c >= '0' && c <= '9'; }
static bool name_start(int c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '$' || c >= 0x80; }
static int hex(int c) { return digit(c) ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

static js_tok *emit(lexer *L, js_tok_type type, bool nl, int line) {
    if (L->nt == L->cap) {
        size_t cap = L->cap ? L->cap * 2 : 64;
        L->t = js_grow(L->J, L->t, L->nt * sizeof *L->t, cap * sizeof *L->t);
        L->cap = cap;
    }
    js_tok *t = &L->t[L->nt++];
    *t = (js_tok){.type = type, .nl = nl, .line = line};
    js_charge(L->J, 1);
    return t;
}

static bool skip_space(lexer *L) { /* true: a line break was in it */
    bool nl = false;
    for (;;) {
        int c = peek(L, 0);
        if (c == '\n') nl = true, L->line++, L->i++;
        else if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f') L->i++;
        else if (c == 0xEF && peek(L, 1) == 0xBB && peek(L, 2) == 0xBF) L->i += 3;
        else if (c == 0xC2 && peek(L, 1) == 0xA0) L->i += 2; /* no-break space, from a web page */
        else if (c == '/' && peek(L, 1) == '/') while (peek(L, 0) != -1 && peek(L, 0) != '\n') L->i++;
        else if (c == '/' && peek(L, 1) == '*') {
            for (L->i += 2; !(peek(L, 0) == '*' && peek(L, 1) == '/'); L->i++) {
                if (peek(L, 0) == -1) fail(L, "a comment is not closed");
                if (peek(L, 0) == '\n') nl = true, L->line++;
            }
            L->i += 2;
        } else return nl;
    }
}

static double number(lexer *L) {
    int c = peek(L, 1) | 0x20;
    double v = 0;
    if (peek(L, 0) == '0' && (c == 'x' || c == 'b' || c == 'o')) {
        int base = c == 'x' ? 16 : c == 'b' ? 2 : 8, d;
        size_t from = L->i += 2;
        for (; (d = hex(peek(L, 0))) >= 0 || peek(L, 0) == '_'; L->i++) {
            if (peek(L, 0) == '_') continue;
            if (d >= base) fail(L, "a digit does not fit the number");
            v = v * base + d;
        }
        if (L->i == from) fail(L, "digits are missing");
    } else {
        char buf[400];
        size_t n = 0;
        for (;; L->i++) {
            c = peek(L, 0);
            if (c == '_') continue;
            bool sign = (c == '+' || c == '-') && n && (buf[n - 1] == 'e' || buf[n - 1] == 'E');
            if (!digit(c) && c != '.' && c != 'e' && c != 'E' && !sign) break;
            if (n + 1 >= sizeof buf) fail(L, "a number is too long");
            buf[n++] = (char)c;
        }
        buf[n] = 0;
        char *end;
        v = strtod(buf, &end);
        if (*end) fail(L, "a number is not valid");
    }
    if (name_start(peek(L, 0))) fail(L, peek(L, 0) == 'n' ? "BigInt is not supported" : "a name follows a number");
    return v;
}

static uint32_t hex_digits(lexer *L, int count) {
    uint32_t v = 0;
    for (; count; count--, L->i++) {
        int d = hex(peek(L, 0));
        if (d < 0) fail(L, "an escape in a string is not valid");
        v = v << 4 | (uint32_t)d;
    }
    return v;
}

static void escape(lexer *L, js_buf *b) { /* after the backslash */
    int c = peek(L, 0);
    char out[4];
    uint32_t cp;
    L->i++;
    switch (c) {
    case 'n': cp = '\n'; break;
    case 't': cp = '\t'; break;
    case 'r': cp = '\r'; break;
    case 'b': cp = '\b'; break;
    case 'f': cp = '\f'; break;
    case 'v': cp = '\v'; break;
    case '0': cp = 0; break;
    case 'x': cp = hex_digits(L, 2); break;
    case 'u':
        if (peek(L, 0) == '{') {
            L->i++;
            for (cp = 0; peek(L, 0) != '}';) {
                cp = cp << 4 | hex_digits(L, 1);
                if (cp > 0x10FFFF) fail(L, "an escape in a string is not valid");
            }
            L->i++;
        } else {
            cp = hex_digits(L, 4);
            if (cp >= 0xD800 && cp < 0xDC00 && peek(L, 0) == '\\' && peek(L, 1) == 'u') {
                L->i += 2;
                uint32_t low = hex_digits(L, 4);
                cp = low >= 0xDC00 && low < 0xE000 ? 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00) : 0xFFFD;
            }
        }
        break;
    case '\r':
        if (peek(L, 0) == '\n') L->i++;
        L->line++;
        return;
    case '\n': L->line++; return;
    case -1: fail(L, "a string is not closed");
    default: /* the character itself; the rest of a longer one follows as it is */
        out[0] = (char)c;
        js_buf_add(L->J, b, out, 1);
        return;
    }
    js_buf_add(L->J, b, out, js_utf8_put(out, cp));
}

static js_str *string(lexer *L, int quote) {
    js_buf b = {0};
    for (L->i++;;) {
        int c = peek(L, 0);
        if (c == -1 || c == '\n') fail(L, "a string is not closed");
        L->i++;
        if (c == quote) return js_buf_str(L->J, &b);
        if (c == '\\') escape(L, &b);
        else js_buf_add(L->J, &b, &L->s[L->i - 1], 1);
    }
}

/* From a ` or the } that closes ${ up to the next ${ or the closing ` */
static void template(lexer *L, bool nl) {
    int line = L->line;
    js_buf b = {0};
    bool last, first = peek(L, 0) == '`';
    for (L->i++;;) {
        int c = peek(L, 0);
        if (c == -1) fail(L, "a template string is not closed");
        L->i++;
        if (c == '`') { last = true; break; }
        if (c == '$' && peek(L, 0) == '{') { L->i++; last = false; break; }
        if (c == '\n') L->line++;
        if (c == '\\') escape(L, &b);
        else if (c != '\r') js_buf_add(L->J, &b, &L->s[L->i - 1], 1);
    }
    js_str *s = js_buf_str(L->J, &b);
    js_tok *t = emit(L, T_TEMPLATE, nl, line);
    t->str = s;
    t->p = (uint32_t)last | (uint32_t)first << 1;
    if (last) return;
    if (L->ntpl == MAX_NESTED) fail(L, "template strings are nested too deep");
    L->tpl[L->ntpl++] = L->braces;
}

static void punct(lexer *L, bool nl) {
    static const char *const all[] = {">>>=", "...", "===", "!==", "**=", "<<=", ">>=", ">>>", "&&=", "||=", "?\?=", "=>", "==", "!=",
                                      "<=", ">=", "&&", "||", "??", "?.", "++", "--", "+=", "-=", "*=", "/=", "%=", "&=", "|=",
                                      "^=", "<<", ">>", "**", NULL};
    size_t len = 1;
    for (const char *const *p = all; *p; p++) {
        size_t k = strlen(*p);
        if (L->n - L->i < k || memcmp(L->s + L->i, *p, k)) continue;
        if (!strcmp(*p, "?.") && digit(peek(L, 2))) continue; /* a?.5:1 */
        len = k;
        break;
    }
    int c = peek(L, 0);
    if (len == 1 && (!c || !strchr("{}()[];,<>+-*/%&|^!~?:=.", c))) {
        char msg[60];
        snprintf(msg, sizeof msg, c > 32 && c < 127 ? "'%c' is not expected here" : "character %d is not expected here", c);
        fail(L, msg);
    }
    js_tok *t = emit(L, T_PUNCT, nl, L->line);
    for (size_t k = 0; k < len; k++) t->p |= (uint32_t)(unsigned char)L->s[L->i + k] << 8 * k;
    L->i += len;
    if (c == '{') L->braces++;
    if (c == '}') L->braces--;
}

js_tok *js_lex(js *J, const char *src, size_t len, size_t *n) {
    lexer L = {.J = J, .s = src, .n = len, .line = 1};
    for (;;) {
        bool nl = skip_space(&L);
        int c = peek(&L, 0), line = L.line;
        if (c == -1) break;
        if (digit(c) || (c == '.' && digit(peek(&L, 1)))) {
            double v = number(&L);
            emit(&L, T_NUM, nl, line)->num = v;
        } else if (c == '"' || c == '\'') {
            js_str *s = string(&L, c);
            emit(&L, T_STR, nl, line)->str = s;
        } else if (c == '`') {
            template(&L, nl);
        } else if (c == '}' && L.ntpl && L.tpl[L.ntpl - 1] == L.braces) {
            L.ntpl--;
            template(&L, nl);
        } else if (name_start(c)) {
            size_t from = L.i;
            while (name_start(peek(&L, 0)) || digit(peek(&L, 0))) L.i++;
            js_str *s = js_intern(J, src + from, L.i - from);
            js_tok *t = emit(&L, T_NAME, nl, line);
            t->str = s;
            for (size_t k = 0; k < sizeof words / sizeof *words; k++)
                if (!strcmp(words[k].word, s->data)) t->type = T_KEY, t->p = words[k].key;
        } else {
            punct(&L, nl);
        }
    }
    if (L.ntpl) fail(&L, "a template string is not closed");
    emit(&L, T_EOF, true, L.line);
    *n = L.nt;
    return L.t;
}
