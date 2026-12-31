/* The arena, the limits, and how errors travel. */
#define _GNU_SOURCE
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "js_int.h"

#define CHUNK (64 * 1024)
#define CLOCK_EVERY 1000 /* steps between two looks at the clock */

int64_t js_clock_us(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

void *js_alloc(js *J, size_t n) {
    if (n > J->limits.memory) js_abort(J, "out of memory");
    n = (n + sizeof(max_align_t) - 1) / sizeof(max_align_t) * sizeof(max_align_t);
    js_chunk *c = J->chunks;
    if (!c || c->size - c->used < n) {
        size_t size = n > CHUNK / 4 ? n : CHUNK;
        if (J->used + size > J->limits.memory) size = n; /* the last bytes of the limit */
        if (J->used + size > J->limits.memory) js_abort(J, "out of memory");
        js_chunk *k = malloc(sizeof *k + size);
        if (!k) js_abort(J, "out of memory");
        k->size = size;
        k->used = 0;
        J->used += size;
        if (c && size == n && c->size > c->used) { /* a large block: go on filling the current chunk after it */
            k->next = c->next;
            c->next = k;
        } else {
            k->next = c;
            J->chunks = k;
        }
        c = k;
    }
    void *p = (char *)c->data + c->used;
    c->used += n;
    return memset(p, 0, n);
}

void *js_grow(js *J, const void *old, size_t old_n, size_t new_n) {
    void *p = js_alloc(J, new_n);
    if (old_n) memcpy(p, old, old_n < new_n ? old_n : new_n);
    js_charge(J, new_n / 256);
    return p;
}

void js_charge(js *J, size_t work) {
    if (work < CLOCK_EVERY && (J->steps -= (long)work) >= 0) return;
    J->steps = CLOCK_EVERY;
    if (J->end_us && js_clock_us() > J->end_us) js_abort(J, "timeout");
}

void js_stack(js *J) {
    uintptr_t here = (uintptr_t)__builtin_frame_address(0);
    uintptr_t used = here < J->stack_base ? J->stack_base - here : here - J->stack_base;
    if (used > J->limits.stack) js_throw(J, "RangeError", "too much recursion");
}

/* ---- errors */

void js_unwind(js *J) {
    js_handler *h = J->handler;
    if (!h) abort(); /* only inside js_run and js_guard */
    while (J->holds > h->holds) js_drop(J);
    J->self = h->self;
    J->handler = h->prev;
    longjmp(h->jb, 1);
}

void js_abort(js *J, const char *why) {
    J->aborted = true;
    if (!strcmp(why, "timeout"))
        snprintf(J->error, sizeof J->error, "TimeoutError: the script ran longer than %lld ms",
                 (long long)(J->limits.time_us / 1000));
    else
        snprintf(J->error, sizeof J->error, "MemoryError: the script needs more than %zu KB",
                 J->limits.memory / 1024);
    js_unwind(J);
}

void js_throw_val(js *J, js_val v) {
    J->thrown = v;
    js_unwind(J);
}

js_val js_error_new(js *J, const char *type, js_val message) {
    js_val e = js_vo(js_obj_new(J, JS_ERROR));
    js_set(J, e, "name", js_string(J, type, strlen(type)));
    js_set(J, e, "message", message);
    js_set(J, e, "line", js_number(J->line));
    return e;
}

void js_throw(js *J, const char *type, const char *fmt, ...) {
    char buf[300];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    js_throw_val(J, js_error_new(J, type, js_string(J, buf, strlen(buf))));
}

void js_throw_with(js *J, const char *type, const char *key, const char *value, const char *msg) {
    js_val e = js_error_new(J, type, js_string(J, msg, strlen(msg)));
    js_set(J, e, key, js_string(J, value, strlen(value)));
    js_throw_val(J, e);
}

void js_hold(js *J, void *p, void (*fn)(void *)) {
    if (J->holds == JS_HOLDS) {
        fn(p);
        js_throw(J, "RangeError", "too many nested calls");
    }
    J->held[J->holds].p = p;
    J->held[J->holds++].fn = fn;
}

void js_drop(js *J) {
    if (!J->holds) return;
    J->holds--;
    J->held[J->holds].fn(J->held[J->holds].p);
}

/* ---- life */

js *js_new(const js_limits *limits) {
    js *J = calloc(1, sizeof *J);
    if (!J) return NULL;
    J->limits = *limits;
    return J;
}

void js_free(js *J) {
    if (!J) return;
    while (J->holds) js_drop(J);
    while (J->chunks) {
        js_chunk *c = J->chunks;
        J->chunks = c->next;
        free(c);
    }
    free(J);
}

const char *js_error(const js *J) { return J->error; }
int64_t js_used_us(const js *J) { return J->start_us ? js_clock_us() - J->start_us : 0; }
size_t js_used_memory(const js *J) { return J->used; }
void *js_user(const js *J) { return J->user; }
void js_set_user(js *J, void *user) { J->user = user; }

typedef struct {
    js *J;
    char *out;
    size_t size;
} message;

/* At most max bytes of s, without cutting a character */
static int clip(const char *s, size_t n, size_t max) {
    if (n <= max) return (int)n;
    while (max && ((unsigned char)s[max] & 0xC0) == 0x80) max--;
    return (int)max;
}

/* What the caller reads about a value nobody caught: "TypeError: x is not a function (line 3)" */
static void describe(js *J, void *arg) {
    message *m = arg;
    js_val v = J->thrown;
    if (js_is(v, JS_ERROR)) {
        size_t nn, nt;
        const char *name = js_cstr(J, js_get(J, v, "name"), &nn), *text = js_cstr(J, js_get(J, v, "message"), &nt);
        js_val line = js_get(J, v, "line");
        int at = line.tag == JS_NUMBER && line.u.n >= 1 && line.u.n < 1e9 ? (int)line.u.n : 0;
        int n = snprintf(m->out, m->size, "%.*s: %.*s", clip(name, nn, 60), name, clip(text, nt, 400), text);
        if (at && n > 0 && (size_t)n < m->size) snprintf(m->out + n, m->size - (size_t)n, " (line %d)", at);
    } else {
        size_t n = 0;
        const char *t = v.tag == JS_OBJECT ? js_json_text(J, v, &n) : NULL;
        if (!t) t = js_cstr(J, v, &n);
        snprintf(m->out, m->size, "%.*s", clip(t, n, 500), t);
    }
}

static bool guard(js *J, void (*fn)(js *, void *), void *arg) {
    js_handler h;
    h.prev = NULL;
    h.self = js_undefined();
    h.holds = J->holds;
    J->handler = &h;
    if (setjmp(h.jb)) return false;
    fn(J, arg);
    J->handler = NULL;
    return true;
}

bool js_guard(js *J, void (*fn)(js *J, void *arg), void *arg) {
    J->stack_base = (uintptr_t)__builtin_frame_address(0);
    if (guard(J, fn, arg)) return true;
    if (!J->aborted) {
        char buf[sizeof J->error] = "error";
        message m = {J, buf, sizeof buf};
        if (guard(J, describe, &m) || !J->aborted) memcpy(J->error, buf, sizeof buf);
    }
    return false;
}

typedef struct {
    const char *src;
    size_t len;
    void (*setup)(js *, void *);
    void *arg;
    js_val *out;
} job;

static void run(js *J, void *arg) {
    job *w = arg;
    J->empty = js_intern(J, "", 0);
    J->s_length = js_intern(J, "length", 6);
    J->globals = js_obj_new(J, JS_PLAIN);
    js_lib_core(J);
    js_lib_string(J);
    js_lib_array(J);
    js_lib_array_fn(J);
    js_lib_math(J);
    js_lib_date(J);
    js_lib_json(J);
    if (w->setup) w->setup(J, w->arg);
    js_str *src = js_string(J, w->src, w->len).u.s; /* valid UTF-8 from here on */
    js_func *f = js_parse(J, src->data, src->len);
    js_env *env = js_enter(J, NULL, f->scope);
    js_completion c = js_exec_list(J, env, f->body);
    *w->out = c == C_RETURN ? J->ret : J->last;
}

bool js_run(js *J, const char *src, size_t len, void (*setup)(js *J, void *arg), void *arg, js_val *out) {
    J->start_us = js_clock_us();
    J->end_us = J->start_us + J->limits.time_us;
    job w = {src, len, setup, arg, out};
    return js_guard(J, run, &w);
}
