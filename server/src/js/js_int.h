/* Shared by the files of the interpreter; see js.h. */
#ifndef JS_INT_H
#define JS_INT_H

#include <setjmp.h>
#include <string.h>

#include "js.h"

#define JS_HOLDS 16

struct js_str {
    const char *data; /* NULL: left + right, not joined yet; else NUL-terminated */
    js_str *left, *right;
    size_t len;       /* bytes */
    size_t chars;     /* characters + 1; 0: not counted yet */
    uint32_t hash;    /* 0: not computed yet */
    uint32_t depth;   /* of the tree of joins */
    js_str *chain;    /* interned strings of one bucket */
    bool interned;
};

typedef struct {
    js_str *key;
    js_val v;
} js_prop;

typedef enum { JS_PLAIN, JS_ARRAY, JS_CLOSURE, JS_NATIVE, JS_ERROR, JS_DATE } js_class;

struct js_obj {
    js_class cls;
    bool frozen;
    js_prop *props;
    uint32_t nprops, cap_props;
    uint32_t *index; /* open addressing over props (position + 1) once there are many */
    uint32_t index_size;
    union {
        struct { js_val *v; size_t n, cap; } arr;
        struct { struct js_func *f; struct js_env *env; js_val self; } fn;
        struct { js_native fn; const char *name; } nat;
        double time; /* JS_DATE, ms */
    } u;
};

/* ---- syntax tree */

typedef enum {
    N_CONST, N_NAME, N_THIS, N_TEMPLATE, N_ARRAY, N_OBJECT, N_PROP, N_HOLE, N_SPREAD, N_FUNC, N_MEMBER, N_INDEX,
    N_CALL, N_NEW, N_UNARY, N_UPDATE, N_BIN, N_AND, N_OR, N_NULLISH, N_COND, N_ASSIGN, N_SEQ,
    S_EMPTY, S_EXPR, S_VAR, S_DECL, S_BLOCK, S_IF, S_FOR, S_FOROF, S_FORIN, S_WHILE, S_DO, S_RETURN, S_BREAK,
    S_CONTINUE, S_THROW, S_TRY, S_SWITCH, S_CASE, S_LABEL
} js_type;

typedef struct js_node {
    uint8_t type;
    bool flag;     /* N_NAME: v is its value (a global); N_UPDATE: prefix; N_MEMBER, N_INDEX, N_CALL: ?.; N_OBJECT: only a pattern; S_VAR: "var" */
    bool resolved; /* N_NAME: hops and slot are known */
    uint16_t hops;
    uint32_t slot;
    int line;
    uint32_t op;
    struct js_node *a, *b, *c, *d, *next;
    js_str *str;
    js_val v; /* N_CONST; N_NAME of a global */
    struct js_scope *scope;
    struct js_func *func;
} js_node;

typedef enum { V_VAR, V_LET, V_CONST } js_kind;

typedef struct js_scope {
    struct js_scope *up;
    struct { js_str *name; js_kind kind; } *names;
    uint32_t n, cap;
    bool function; /* where "var" goes */
    bool captured; /* a function inside may keep its variables */
    js_node *funcs; /* function declarations, made when the scope is entered */
} js_scope;

typedef struct js_func {
    js_str *name;
    js_node *params, *body; /* body: statements, or the expression of an arrow function */
    js_scope *scope;
    bool arrow, expr;
    int self_slot; /* the function's own name inside it; -1: none */
} js_func;

typedef struct js_env {
    struct js_env *up;
    js_scope *scope;
    js_val v[];
} js_env;

/* ---- interpreter */

typedef struct js_handler {
    jmp_buf jb;
    struct js_handler *prev;
    js_val self;
    int holds;
} js_handler;

typedef struct js_chunk {
    struct js_chunk *next;
    size_t used, size;
    max_align_t data[];
} js_chunk;

#define JS_ENV_CLASSES 16
#define JS_INTERN 1024

struct js {
    js_limits limits;
    js_chunk *chunks;
    size_t used;
    int64_t start_us, end_us;
    long steps; /* until the clock is read again */
    uintptr_t stack_base;
    js_handler *handler;
    js_val thrown;
    bool aborted; /* a limit: no catch block sees it */
    js_val self, ret, last;
    js_str *label; /* of the break or continue under way */
    int line;
    js_env *free_env[JS_ENV_CLASSES]; /* by number of variables */
    js_str *intern[JS_INTERN];
    js_str *empty, *s_length;
    js_obj *globals, *p_string, *p_array, *p_number, *p_object, *p_function, *p_date;
    struct { void *p; void (*fn)(void *); } held[JS_HOLDS];
    int holds;
    char error[512];
    void *user;
};

/* js_mem.c */
void *js_alloc(js *J, size_t n); /* zeroed */
void *js_grow(js *J, const void *old, size_t old_n, size_t new_n);
_Noreturn void js_abort(js *J, const char *why);
void js_stack(js *J); /* throws when the C stack gets too deep */
int64_t js_clock_us(void);
#define JS_STEP(J) do { if (--(J)->steps < 0) js_charge(J, 1); } while (0)

/* js_str.c */
js_str *js_str_new(js *J, const char *s, size_t n);
js_str *js_str_own(js *J, char *s, size_t n); /* s: from js_alloc, NUL-terminated */
js_str *js_intern(js *J, const char *s, size_t n);
js_str *js_intern_str(js *J, js_str *s);
js_str *js_concat(js *J, js_str *a, js_str *b);
const char *js_flat(js *J, js_str *s);
uint32_t js_str_hash(js *J, js_str *s);
bool js_str_eq(js *J, js_str *a, js_str *b);
int js_str_cmp(js *J, js_str *a, js_str *b);
size_t js_str_chars(js *J, js_str *s);
size_t js_str_offset(js *J, js_str *s, size_t ch); /* the byte where a character starts */
js_str *js_str_sub(js *J, js_str *s, size_t from, size_t to); /* characters */
size_t js_utf8_put(char *out, uint32_t cp);
uint32_t js_utf8_get(const char *s, size_t n, size_t *len); /* of valid UTF-8 */

typedef struct {
    char *p;
    size_t n, cap;
} js_buf;
void js_buf_add(js *J, js_buf *b, const char *s, size_t n);
void js_buf_puts(js *J, js_buf *b, const char *s);
js_str *js_buf_str(js *J, js_buf *b);

/* js_obj.c */
js_obj *js_obj_new(js *J, js_class cls);
js_val *js_prop_find(js *J, js_obj *o, js_str *key);
void js_prop_set(js *J, js_obj *o, js_str *key, js_val v);
bool js_prop_delete(js *J, js_obj *o, js_str *key);
void js_arr_push(js *J, js_obj *a, js_val v);
void js_arr_resize(js *J, js_obj *a, size_t n);
js_val js_get_str(js *J, js_val base, js_str *key);
js_val js_get_index(js *J, js_val base, js_val key);
void js_set_str(js *J, js_val base, js_str *key, js_val v);
void js_set_index(js *J, js_val base, js_val key, js_val v);
bool js_is(js_val v, js_class cls);
bool js_callable(js_val v);
/* What for-of and spread go through: the elements of an array, the characters of a string */
js_val js_items(js *J, js_val v);
js_obj *js_keys(js *J, js_val v); /* an array of strings */

/* js_ops.c */
bool js_truthy(js_val v);
double js_to_num(js *J, js_val v);
double js_to_int(js *J, js_val v); /* truncated; NaN is 0 */
int32_t js_to_i32(js *J, js_val v);
js_str *js_to_str(js *J, js_val v);
js_str *js_num_str(js *J, double n);
double js_str_num(js *J, js_str *s);
bool js_strict_eq(js *J, js_val a, js_val b);
const char *js_typeof(js_val v);
js_val js_binary(js *J, uint32_t op, js_val a, js_val b);

/* js_lex.c */
#define P1(a) ((uint32_t)(a))
#define P2(a, b) (P1(a) | (uint32_t)(b) << 8)
#define P3(a, b, c) (P2(a, b) | (uint32_t)(c) << 16)
#define P4(a, b, c, d) (P3(a, b, c) | (uint32_t)(d) << 24)

typedef enum { T_EOF, T_NUM, T_STR, T_TEMPLATE, T_NAME, T_KEY, T_PUNCT } js_tok_type;
typedef enum {
    K_NONE, K_BREAK, K_CASE, K_CATCH, K_CONST, K_CONTINUE, K_DEFAULT, K_DELETE, K_DO, K_ELSE, K_FALSE, K_FINALLY,
    K_FOR, K_FUNCTION, K_IF, K_IN, K_INSTANCEOF, K_LET, K_NEW, K_NULL, K_RETURN, K_SWITCH, K_THIS, K_THROW, K_TRUE,
    K_TRY, K_TYPEOF, K_VAR, K_VOID, K_WHILE, K_UNSUPPORTED
} js_key;

typedef struct {
    js_tok_type type;
    uint32_t p; /* T_PUNCT: packed characters; T_KEY: js_key; T_TEMPLATE: 1 its last part, 2 its first */
    int line;
    bool nl; /* a line break stands before it */
    js_str *str;
    double num;
} js_tok;

js_tok *js_lex(js *J, const char *src, size_t len, size_t *n);

/* js_parse.c, js_parse_expr.c */
typedef struct js_label {
    js_str *name;
    const struct js_label *up;
} js_label;

typedef struct {
    js *J;
    js_tok *t; /* the current token; the last one is T_EOF */
    js_scope *scope;
    int loops, breakables; /* around the current statement, in its function */
    const js_label *labels;
} js_parser;

js_func *js_parse(js *J, const char *src, size_t len);
_Noreturn void js_syntax(js_parser *P, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
js_node *js_node_new(js_parser *P, js_type type);
bool js_at(js_parser *P, uint32_t p);
bool js_take(js_parser *P, uint32_t p);
void js_expect(js_parser *P, uint32_t p);
js_scope *js_scope_push(js_parser *P, bool function);
void js_scope_pop(js_parser *P);
uint32_t js_declare(js_parser *P, js_str *name, js_kind kind);
void js_declare_pattern(js_parser *P, js_node *pat, js_kind kind);
js_node *js_statements(js_parser *P, bool to_eof);
js_node *js_expr(js_parser *P, bool in);
js_node *js_assign(js_parser *P, bool in);
js_node *js_target(js_parser *P); /* a name, or a pattern in [] or {} */
js_node *js_function_node(js_parser *P, js_str *name, bool own_name);

/* js_eval.c, js_exec.c, js_bind.c */
typedef enum { C_NORMAL, C_BREAK, C_CONTINUE, C_RETURN } js_completion;

js_val js_eval(js *J, js_env *env, js_node *n);
js_completion js_exec(js *J, js_env *env, js_node *n);
js_completion js_exec_list(js *J, js_env *env, js_node *n);
js_env *js_enter(js *J, js_env *up, js_scope *s);
void js_leave(js *J, js_env *env, js_env *up);
js_val js_closure(js *J, js_env *env, js_func *f);
js_val *js_lookup(js *J, js_env *env, js_node *name, bool write);
/* Assigns v to a name, a property or a pattern; declare: initializes variables instead */
void js_bind(js *J, js_env *env, js_node *target, js_val v, bool declare);
_Noreturn void js_throw_val(js *J, js_val v);
_Noreturn void js_unwind(js *J);

/* the library */
typedef struct {
    const char *name;
    js_native fn;
} js_reg;
void js_register(js *J, js_obj *o, const js_reg *r); /* up to a NULL name */
js_val js_error_new(js *J, const char *type, js_val message);
void js_lib_string(js *J);
void js_lib_array(js *J);
void js_lib_array_fn(js *J);
void js_lib_core(js *J);
void js_lib_math(js *J);
void js_lib_date(js *J);
void js_lib_json(js *J);
js_val js_date_iso(js *J, js_val self, int argc, js_val *argv);

static inline js_val js_vs(js_str *s) { return (js_val){.tag = JS_STRING, .u.s = s}; }
static inline js_val js_vo(js_obj *o) { return (js_val){.tag = JS_OBJECT, .u.o = o}; }

#endif
