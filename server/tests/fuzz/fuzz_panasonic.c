/* What a Panasonic FP PLC (or anything answering on its MEWTOCOL-COM port) may send, addresses from
 * configuration and the API, and values encoded for writes. The first byte picks what the rest is:
 *   0 "<want><frame>": a reply line, as it is or (odd want) with its checksum made right
 *   1 "<address>\0<back><words>": the address parsed, the words decoded as its value, <back>
 *     points into a read
 *   2 "<address>\0<JSON value>": encoded, and what encodes must decode again */
#include "fuzz_common.h"
#include "gw_panasonic.h"

static void reply(const uint8_t *p, size_t n) {
    static uint16_t w[MW_EXT_WORDS];
    bool bits[MW_MAX_CONTACTS], run;
    size_t want = p[0] >> 1;
    n--;
    char *line = malloc(n + 1); /* exactly as long as the reply, so that reading past it is seen */
    memcpy(line, p + 1, n);
    if ((p[0] & 1) && n > 2) {
        unsigned x = 0;
        for (size_t i = 0; i < n - 2; i++) x ^= (unsigned char)line[i];
        line[n - 2] = "0123456789ABCDEF"[x >> 4 & 15];
        line[n - 1] = "0123456789ABCDEF"[x & 15];
    }
    mw_reply r;
    uint32_t e;
    line = realloc(line, n ? n : 1);
    mw_result res = mw_parse_reply(line, n, want % 3 ? 1 : 0, "RD", &r);
    if (res == MW_ERROR && (r.error < 0 || r.error > 99 || !mw_error_text(r.error))) abort();
    if (res == MW_OK) {
        if (r.data < line || r.data + r.len > line + n) abort();
        mw_words(r.data, r.len, w, want);
        mw_words(r.data, r.len, w, r.len / 4 < MW_EXT_WORDS ? r.len / 4 : MW_EXT_WORDS);
        mw_bits(r.data, r.len, bits, want % (MW_MAX_CONTACTS + 1));
        mw_status(r.data, r.len, &run, &e);
    }
    free(line);
}

static void decode(const uint8_t *data, size_t size) {
    char *addr, *rest, *why;
    fz_split(data, size, &addr, &rest);
    const uint8_t *z = memchr(data, 0, size);
    const uint8_t *b = z ? z + 1 : data + size;
    size_t nb = (size_t)(data + size - b);
    mw_addr a;
    char cmd[64];
    if (!mw_parse_address(addr, "cdab", &a, &why)) {
        if (!why) abort();
        free(why);
    } else if (a.dev->group == MW_CONTACT) {
        const mw_addr *l[] = {&a, &a, &a};
        if (mw_contacts_command(cmd, sizeof cmd, l, 1) != 8 || mw_contacts_command(cmd, sizeof cmd, l, 3) != 19) abort();
    } else if (nb) {
        uint32_t back = b[0] % 16, start = mw_start(&a);
        int count = mw_count(&a);
        if (count < 1 || count > 125) abort();
        if (back > start) back = start;
        size_t n = mw_read_command(cmd, sizeof cmd, &a, start, count);
        if (n != (a.dev->group == MW_RELAYS ? 12u : a.dev->group == MW_DATA ? 13u : 10u)) abort();
        size_t need = (size_t)back + (size_t)count;
        uint16_t *v = malloc(need * sizeof *v);
        for (size_t i = 0; i < need; i++) v[i] = (uint16_t)(b[2 * i % nb] << 8 | b[(2 * i + 1) % nb]);
        cJSON *j = mw_decode(&a, v, start - back, &why);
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
    mw_addr a;
    cJSON *v = cJSON_Parse(json);
    if (mw_parse_address(addr, "cdab", &a, &why) && v) {
        size_t cap = (size & 1 ? MW_EXT_COMMAND : MW_STD_COMMAND) + 1;
        char *cmd = malloc(cap), frame[MW_MAX_LINE + 1];
        gw_err err = {0};
        size_t n = mw_write_command(cmd, cap, &a, v, &err);
        if (!n != (err.message != NULL)) abort();
        if (n) {
            if (mw_why_readonly(&a) || strlen(cmd) != n || !mw_frame(frame, cap + 7, size & 1, 1, cmd)) abort();
            if (a.type != MW_BOOL) { /* the words in the command read back as the value */
                uint16_t w[128];
                size_t hex = 4 * (size_t)mw_count(&a);
                if (!mw_words(cmd + n - hex, hex, w, (size_t)mw_count(&a))) abort();
                cJSON *back = mw_decode(&a, w, mw_start(&a), &why);
                if (!back) abort();
                if (cJSON_IsNumber(v) && a.type != MW_F32 && a.type != MW_F64 && back->valuedouble != v->valuedouble) abort();
                if (a.type == MW_STRING && strcmp(back->valuestring, v->valuestring)) abort();
                cJSON_Delete(back);
            }
        }
        free(cmd);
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
