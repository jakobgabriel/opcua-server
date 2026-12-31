/* The JavaScript interpreter: whatever the source, it ends within its limits, and a result as JSON is JSON
 * it can read again. */
#include <string.h>

#include "fuzz_common.h"
#include "js.h"

typedef struct {
    js_val v;
    const char *text;
    size_t len;
} out;

static void to_text(js *J, void *arg) {
    out *o = arg;
    o->text = js_json_text(J, o->v, &o->len);
}

static void read_again(js *J, void *arg) {
    out *o = arg;
    js_json_parse(J, o->text, o->len);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    js_limits l = {2 << 20, 50000, 256 << 10};
    js *J = js_new(&l);
    out o = {0};
    if (!J) return 0;
    if (js_run(J, (const char *)data, size, NULL, NULL, &o.v) && js_guard(J, to_text, &o) && o.text)
        if (!js_guard(J, read_again, &o) && !strstr(js_error(J), "MemoryError") && !strstr(js_error(J), "TimeoutError")) abort();
    if (js_used_memory(J) > l.memory || strlen(js_error(J)) > 511) abort();
    js_free(J);
    return 0;
}
