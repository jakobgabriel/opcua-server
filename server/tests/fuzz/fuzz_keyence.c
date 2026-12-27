/* What a Keyence KV PLC (or anything answering on its Host Link port) may send, addresses from
 * configuration and the API, and values encoded for writes. The first byte picks what the rest is:
 *   0 "<want>": a reply line, read as that many numbers
 *   1 "<address>\0<back><words>": the address parsed, the words decoded as its value, <back>
 *     points into a read
 *   2 "<address>\0<JSON value>": encoded, and what encodes must decode again */
#include "fuzz_common.h"
#include "gw_keyence.h"

static void reply(const uint8_t *p, size_t n) {
    static uint32_t v[KV_MAX_VALUES];
    size_t want = (size_t)(p[0] | (p[1] & 3) << 8);
    if (want > KV_MAX_VALUES) want = KV_MAX_VALUES;
    const char *line = (const char *)p + 2;
    n -= 2;
    int e = kv_error(line, n);
    if (e < -1 || e > 9 || !kv_error_text(e)) abort();
    if (!kv_numbers(line, n, 0xFFFF, v, want)) return;
    if (e >= 0) abort();
    for (size_t i = 0; i < want; i++)
        if (v[i] > 0xFFFF) abort();
    if (want) kv_model(v[0]);
}

static void decode(const uint8_t *data, size_t size) {
    static uint32_t run[3 * 16 + 512];
    char *addr, *rest, *why;
    fz_split(data, size, &addr, &rest);
    const uint8_t *z = memchr(data, 0, size);
    const uint8_t *b = z ? z + 1 : data + size;
    size_t nb = (size_t)(data + size - b);
    kv_addr a;
    if (!kv_parse_address(addr, "cdab", &a, &why)) {
        if (!why) abort();
        free(why);
    } else if (nb) {
        uint32_t back = b[0] % 16, start = kv_start(&a);
        int count = kv_count(&a);
        if (count < 1 || count > 125 || count > a.dev->max_points) abort();
        if (back > start) back = start;
        char cmd[64];
        size_t n = kv_read_command(cmd, sizeof cmd, &a, start, count);
        if (!n || cmd[n - 1] != '\r') abort();
        /* exactly as many values as the PLC sends, so that reading past them is seen */
        size_t need = ((size_t)back + (size_t)count) * (size_t)kv_values(&a);
        uint32_t *v = malloc(need * sizeof *v);
        if (need > sizeof run / sizeof *run) abort();
        for (size_t i = 0; i < need; i++) {
            uint32_t w = 0;
            for (size_t k = 0; k < 4; k++) w = w << 8 | b[(4 * i + k) % nb];
            v[i] = a.dev->unit == KV_WORD ? w & 0xFFFF : w;
        }
        cJSON *j = kv_decode(&a, v, start - back, &why);
        if (!j != (why != NULL)) abort();
        free(v);
        free(why);
        cJSON_Delete(j);
    }
    free(addr);
    free(rest);
}

static void encode(const uint8_t *data, size_t size) {
    char *addr, *json, *why = NULL;
    fz_split(data, size, &addr, &json);
    kv_addr a;
    cJSON *v = cJSON_Parse(json);
    if (kv_parse_address(addr, "cdab", &a, &why) && v) {
        char cmd[KV_MAX_COMMAND];
        gw_err err = {0};
        size_t n = kv_write_command(cmd, sizeof cmd, &a, v, &err);
        if (!n != (err.message != NULL)) abort();
        if (n) {
            if (kv_why_readonly(&a) || n >= sizeof cmd || cmd[n - 1] != '\r' || memchr(cmd, '\r', n - 1)) abort();
            if (a.dev->unit == KV_WORD && a.type != KV_BOOL) { /* the words in the command read back as the value */
                uint32_t w[128];
                char *p = memchr(cmd, ' ', n);
                p = strchr(strchr(p + 1, ' ') + 1, ' ');
                if (!kv_numbers(p, n - 1 - (size_t)(p - cmd), 0xFFFF, w, (size_t)kv_count(&a))) abort();
                cJSON *back = kv_decode(&a, w, kv_start(&a), &why);
                if (!back) abort();
                if (cJSON_IsNumber(v) && a.type != KV_F32 && a.type != KV_F64 && back->valuedouble != v->valuedouble) abort();
                if (a.type == KV_STRING && strcmp(back->valuestring, v->valuestring)) abort();
                cJSON_Delete(back);
            }
        }
        gw_err_clear(&err);
    }
    free(why);
    cJSON_Delete(v);
    free(addr);
    free(json);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 4) return 0;
    switch (data[0] % 3) {
    case 0: reply(data + 1, size - 1); break;
    case 1: decode(data + 1, size - 1); break;
    case 2: encode(data + 1, size - 1); break;
    }
    return 0;
}
