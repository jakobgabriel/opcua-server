/* Keyence KV Host Link: what a PLC answers (see gw_keyence.h). */
#include <string.h>

#include "gw_keyence.h"

int kv_error(const char *line, size_t n) {
    return n == 2 && line[0] == 'E' && line[1] >= '0' && line[1] <= '9' ? line[1] - '0' : -1;
}

const char *kv_error_text(int code) {
    switch (code) {
    case 0: return "the PLC does not have this device number";
    case 1: return "the PLC does not take this command";
    case 2: return "no program is registered in the PLC";
    case 4: return "the PLC is write-protected";
    case 5: return "a unit of the PLC reports an error";
    case 6: return "there is no comment";
    }
    return "unknown error";
}

static bool blank(char c) { return c == ' ' || c == ','; }

bool kv_numbers(const char *line, size_t n, uint32_t max, uint32_t *out, size_t want) {
    size_t got = 0, i = 0;
    for (;;) {
        while (i < n && blank(line[i])) i++;
        if (i == n) return got == want;
        if (got == want) return false;
        uint64_t v = 0;
        size_t digits = 0;
        for (; i < n && !blank(line[i]); i++, digits++) {
            if (line[i] < '0' || line[i] > '9' || digits == 10) return false;
            v = v * 10 + (uint64_t)(line[i] - '0');
        }
        if (v > max) return false;
        out[got++] = (uint32_t)v;
    }
}

const char *kv_model(uint32_t code) {
    static const struct {
        uint32_t code;
        const char *name;
    } MODELS[] = {{50, "KV-1000"}, {51, "KV-3000"},  {52, "KV-5000"}, {53, "KV-5500"}, {54, "KV-7300"}, {55, "KV-7500"}, {57, "KV-8000"},
                  {58, "KV-8000A"}, {59, "KV-X310"}, {60, "KV-X520"}, {61, "KV-X530"}, {62, "KV-X500"}, {63, "KV-X550"}};
    for (size_t i = 0; i < sizeof MODELS / sizeof *MODELS; i++)
        if (MODELS[i].code == code) return MODELS[i].name;
    return NULL;
}
