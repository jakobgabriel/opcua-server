/* The JavaScript interpreter (src/js): the results of node for a list of scripts, the errors, and the limits. */
#include <cJSON.h>

#include "gw_test.h"
#include "js.h"

static char result[4096];

typedef struct {
    js_val v;
    const char *text;
} out;

static void to_text(js *J, void *arg) {
    out *o = arg;
    o->text = js_json_text(J, o->v, NULL);
}

static const char *eval_in(const char *src, js_limits l) {
    js *J = js_new(&l);
    out o = {0};
    bool ok = js_run(J, src, strlen(src), NULL, NULL, &o.v) && js_guard(J, to_text, &o);
    snprintf(result, sizeof result, "%s", !ok ? js_error(J) : o.text ? o.text : "");
    CHECKM(js_used_memory(J) <= l.memory, "%.80s used %zu bytes", src, js_used_memory(J));
    js_free(J);
    return result;
}

static const js_limits usual = {8 << 20, 5000000, 512 << 10};
static const char *eval(const char *src) { return eval_in(src, usual); }

static void test_like_node(void) {
    FILE *f = fopen(SOURCE_ROOT "/server/tests/fixtures/js/cases.json", "rb");
    CHECK(f != NULL);
    if (!f) return;
    static char buf[1 << 16];
    buf[fread(buf, 1, sizeof buf - 1, f)] = 0;
    fclose(f);
    cJSON *cases = cJSON_Parse(buf), *c;
    CHECK(cJSON_GetArraySize(cases) > 100);
    cJSON_ArrayForEach(c, cases) {
        const char *src = cJSON_GetArrayItem(c, 0)->valuestring, *want = cJSON_GetArrayItem(c, 1)->valuestring;
        CHECKM(!strcmp(eval(src), want), "%s\n  gives %s\n  not   %s", src, result, want);
    }
    cJSON_Delete(cases);
}

static void test_errors(void) {
    CHECK_STR(eval("let a = 1;\na.b.c"), "TypeError: cannot read 'c' of undefined (line 2)");
    CHECK_STR(eval("let a = {};\n\na.run()"), "TypeError: a.run is not a function (line 3)");
    CHECK_STR(eval("x + 1"), "ReferenceError: x is not defined (line 1)");
    CHECK_STR(eval("throw new RangeError('no')"), "RangeError: no (line 1)");
    CHECK_STR(eval("throw 'text'"), "text");
    CHECK_STR(eval("throw {code: 7}"), "{\"code\":7}");
    CHECK_STR(eval("let a = [1, 2"), "SyntaxError: ',' is missing at the end (line 1)");
    CHECK_STR(eval("let a = 1; let a = 2"), "SyntaxError: 'a' is declared twice (line 1)");
    CHECK_STR(eval("const a;"), "SyntaxError: this declaration needs a value (line 1)");
    CHECK_STR(eval("class A {}"), "SyntaxError: 'class' is not supported (line 1)");
    CHECK_STR(eval("async () => 1"), "SyntaxError: 'async' is not supported (line 1)");
    CHECK_STR(eval("let r = /x/"), "SyntaxError: regular expressions are not supported (line 1)");
    CHECK_STR(eval("function* g() {}"), "SyntaxError: generators are not supported (line 1)");
    CHECK_STR(eval("Math.PI = 3"), "TypeError: cannot set 'PI': the object is read-only (line 1)");
    CHECK_STR(eval("Math = 1"), "TypeError: Math cannot be changed (line 1)");
    CHECK_STR(eval("break"), "SyntaxError: break stands outside of a loop (line 1)");
    CHECK_STR(eval("'a\nb'"), "SyntaxError: a string is not closed (line 1)");
    CHECK_STR(eval("if (1) {"), "SyntaxError: '}' is missing at the end (line 1)");
    CHECK_STR(eval("new (() => 1)()"), "TypeError: new works with Object, Array, Date and the errors only (line 1)");
}

static void test_limits(void) {
    js_limits brief = {1 << 20, 20000, 256 << 10};
    static const char *const endless[] = {
        "while (true) {}", "for (;;);", "try { while (true) {} } catch (e) { 1 } finally { 2 }",
        "for (;;) { try { for (;;) {} } catch (e) {} }", "[3, 2, 1].sort(() => { for (;;); })",
        "let s = 'a'.repeat(3e5); for (;;) s.indexOf('b')", "let s = 'a'.repeat(3e5); for (;;) s.lastIndexOf('a')",
        "let a = [1]; for (const x of a) a.push(x)",
        "let a = new Array(9000); for (;;) a.fill(0)"};
    for (size_t i = 0; i < sizeof endless / sizeof *endless; i++) {
        eval_in(endless[i], brief);
        CHECKM(!strncmp(result, "TimeoutError", 12) || !strncmp(result, "MemoryError", 11), "%s: %s", endless[i], result);
    }
    static const char *const large[] = {
        "let a = []; for (;;) a.push(a)", "let o = {}; for (let i = 0;; i++) o['k' + i] = i",
        "let s = ''; for (;;) s += 'some text that is long enough to be joined later'", "let f; for (;;) { let g = f; f = () => g }"};
    for (size_t i = 0; i < sizeof large / sizeof *large; i++)
        CHECKM(!strncmp(eval(large[i]), "MemoryError", 11), "%s: %s", large[i], result);
    CHECK_STR(eval("'abc'.repeat(1e12)"), "RangeError: the string gets too long (line 1)");
    CHECK_STR(eval("let a = []; a.length = 1e15"), "RangeError: the array gets too long (line 1)");
    CHECK_STR(eval("function f() { return f() } f()"), "RangeError: too much recursion (line 1)");
    CHECK_STR(eval("function f() { return f() } try { f() } catch (e) { e.name }"), "\"RangeError\"");
    CHECK_STR(eval("let a = []; a[0] = a; String(a)"), "RangeError: too much recursion (line 1)");
    CHECK_STR(eval("let o = {}; o.o = o; o"), "TypeError: the value is nested too deep for JSON, or contains itself (line 1)");
}

static void test_deep_source(void) {
    static const char *const parts[] = {"(", "[", "{", "!", "if(1)", "a=>", "`${", "1+(", "x?", "{a:", "for(;;)", "f("};
    static char src[60001];
    for (size_t i = 0; i < sizeof parts / sizeof *parts; i++) {
        size_t n = 0, k = strlen(parts[i]);
        while (n + k < sizeof src) memcpy(src + n, parts[i], k), n += k;
        src[n] = 0;
        eval(src);
        CHECKM(strstr(result, "Error: "), "%s...: %s", parts[i], result);
    }
}

/* ---- the C interface */

static int freed;
static void note(void *p) { freed++, free(p); }

static js_val holder(js *J, js_val self, int argc, js_val *argv) {
    js_hold(J, malloc(8), note);
    js_val v = argc ? js_call(J, argv[0], js_undefined(), 0, NULL) : js_null();
    js_drop(J);
    return v;
}

static void setup(js *J, void *arg) {
    js_set_global(J, "hold", js_function(J, "hold", holder));
    js_set_global(J, "args", js_json_parse(J, arg, strlen(arg)));
}

static const char *with_setup(const char *src, const char *args) {
    js *J = js_new(&usual);
    out o = {0};
    bool ok = js_run(J, src, strlen(src), setup, (void *)(uintptr_t)args, &o.v) && js_guard(J, to_text, &o);
    snprintf(result, sizeof result, "%s", !ok ? js_error(J) : o.text ? o.text : "");
    js_free(J);
    return result;
}

static void test_native(void) {
    CHECK_STR(with_setup("args.a[1] + args.b", "{\"a\":[1,2],\"b\":3}"), "5");
    CHECK_STR(with_setup("1", "{nope"), "SyntaxError: the JSON text is not valid at position 1");
    freed = 0;
    CHECK_STR(with_setup("hold(() => 7)", "1"), "7");
    CHECK(freed == 1);
    CHECK_STR(with_setup("try { hold(() => hold(() => { throw 1 })) } catch (e) { e }", "1"), "1");
    CHECK(freed == 3);
    CHECK_STR(with_setup("hold(() => nope)", "1"), "ReferenceError: nope is not defined (line 1)");
    CHECK(freed == 4);
    CHECK_STR(with_setup("function f() { return hold(f) } f()", "1"), "RangeError: too many nested calls (line 1)");
    CHECK(freed == 4 + 17); /* 16 that were held and the one there was no room for */
    /* bytes that are not UTF-8 */
    CHECK_STR(eval("'a\xff\xc3'"), "\"a\xEF\xBF\xBD\xEF\xBF\xBD\"");
    CHECK_STR(eval("'\\ud800'"), "\"\xEF\xBF\xBD\"");
}

int main(void) {
    RUN(test_like_node);
    RUN(test_errors);
    RUN(test_limits);
    RUN(test_deep_source);
    RUN(test_native);
    TEST_MAIN_END();
}
