/* A small JavaScript interpreter for short scripts from outside: no I/O, hard limits on time, memory and
 * stack. Everything a script makes lives in one arena and is freed with it, so there is no garbage
 * collector and no object lifetime to get wrong. What it leaves out of the language: docs/scripting.md.
 *
 * An error (thrown by the script or a limit) leaves C functions by longjmp. A native function that holds
 * memory of its own while it calls the interpreter registers it with js_hold. */
#ifndef JS_H
#define JS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct js js;
typedef struct js_str js_str;
typedef struct js_obj js_obj;

typedef enum { JS_UNDEFINED, JS_NULL, JS_BOOL, JS_NUMBER, JS_STRING, JS_OBJECT, JS_TDZ /* internal */ } js_tag;

typedef struct {
    js_tag tag;
    union {
        bool b;
        double n;
        js_str *s;
        js_obj *o;
    } u;
} js_val;

typedef struct {
    size_t memory;   /* bytes */
    int64_t time_us; /* of js_run */
    size_t stack;    /* bytes of the C stack */
} js_limits;

typedef js_val (*js_native)(js *J, js_val self, int argc, js_val *argv);

js *js_new(const js_limits *limits); /* NULL: out of memory */
void js_free(js *J);

/* Runs src; *out is what it returns, or the value of its last expression statement. Once per js.
 * false: js_error says why. setup (may be NULL) adds to the global scope, inside the same limits. */
bool js_run(js *J, const char *src, size_t len, void (*setup)(js *J, void *arg), void *arg, js_val *out);
const char *js_error(const js *J);
int64_t js_used_us(const js *J);
size_t js_used_memory(const js *J);
void *js_user(const js *J);
void js_set_user(js *J, void *user);

/* fn(arg) inside the limits of a finished run, e.g. to turn its result into JSON; false: js_error */
bool js_guard(js *J, void (*fn)(js *J, void *arg), void *arg);

/* ---- for native functions: these may leave by longjmp */

js_val js_undefined(void);
js_val js_null(void);
js_val js_bool(bool b);
js_val js_number(double n);
js_val js_string(js *J, const char *s, size_t len); /* a copy; bytes that are not UTF-8 become U+FFFD */
js_val js_join(js *J, const char *a, size_t na, const char *b, size_t nb); /* a + b, both UTF-8 */
js_val js_object(js *J);
js_val js_array(js *J);
js_val js_function(js *J, const char *name, js_native fn);
js_val js_arg(int argc, const js_val *argv, int i); /* undefined past the end */

void js_set(js *J, js_val obj, const char *key, js_val v);
js_val js_get(js *J, js_val obj, const char *key);
void js_push(js *J, js_val arr, js_val v);
void js_set_global(js *J, const char *name, js_val v); /* in setup only */

const char *js_cstr(js *J, js_val v, size_t *len); /* String(v), NUL-terminated, valid until js_free */
js_val js_call(js *J, js_val fn, js_val self, int argc, js_val *argv);
js_val js_json_parse(js *J, const char *s, size_t len);
const char *js_json_text(js *J, js_val v, size_t *len); /* NULL: undefined and functions have none */

_Noreturn void js_throw(js *J, const char *type, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
/* The same with a property more, such as {status: "BadNodeIdUnknown"} */
_Noreturn void js_throw_with(js *J, const char *type, const char *key, const char *value, const char *msg);

void js_charge(js *J, size_t work); /* counts work done in C; stops the script when its time is up */
/* p is freed with fn when the script ends early; js_drop takes back the latest, and frees it */
void js_hold(js *J, void *p, void (*fn)(void *));
void js_drop(js *J);

#endif
