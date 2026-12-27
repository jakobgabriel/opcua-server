/* What a Saia PCD (or anything answering on its Ether-S-Bus port) may send, addresses from
 * configuration and the API, and values encoded for writes. The first byte picks what the rest is:
 *   0 "<want><telegram>": a reply, as it is or (odd want) with its length and checksum made right
 *   1 "<address>\0<raw>": the address parsed, its requests built, the element decoded
 *   2 "<address>\0<JSON value>": encoded, and what encodes must decode again */
#include <math.h>

#include "fuzz_common.h"
#include "gw_saia.h"

static bool parse(const char *s, sb_addr *a) {
    char *why = NULL;
    bool ok = sb_parse_address(s, a, &why);
    if (ok != !why) abort();
    free(why);
    return ok;
}

static void reply(const uint8_t *p, size_t n) {
    static uint32_t v[SB_MAX_ITEMS];
    sb_addr r, f;
    if (!parse("R0", &r) || !parse("F0", &f)) abort();
    int want = p[0] >> 1;
    n--;
    uint8_t *b = malloc(n ? n : 1); /* exactly as long as the reply, so that reading past it is seen */
    memcpy(b, p + 1, n);
    if ((p[0] & 1) && n >= 4) {
        b[0] = b[1] = 0;
        b[2] = (uint8_t)(n >> 8);
        b[3] = (uint8_t)n;
        uint32_t c = 0;
        for (size_t i = 0; i + 2 < n; i++) {
            c ^= (uint32_t)b[i] << 8;
            for (int k = 0; k < 8; k++) c = (c & 0x8000 ? c << 1 ^ 0x1021 : c << 1) & 0xFFFF;
        }
        b[n - 2] = (uint8_t)(c >> 8);
        b[n - 1] = (uint8_t)c;
    }
    sb_reply rep;
    sb_result res = sb_parse_reply(b, n, 1, &rep);
    if (res == SB_ACK && !*sb_error_text(rep.code)) abort();
    if (res == SB_DATA) {
        if (rep.data < b || rep.data + rep.len > b + n) abort();
        if (sb_elements(&r, rep.data, rep.len, v, want) && rep.len != 4 * (size_t)want) abort();
        sb_elements(&r, rep.data, rep.len, v, rep.len / 4 <= 32 ? (int)(rep.len / 4) : 32);
        sb_elements(&f, rep.data, rep.len, v, want + 1);
        for (int i = 0; i <= want; i++)
            if (rep.len == ((size_t)want + 8) / 8 && v[i] > 1) abort();
    }
    free(b);
}

static void decode(const uint8_t *data, size_t size) {
    char *addr, *rest;
    fz_split(data, size, &addr, &rest);
    sb_addr a;
    uint8_t b[SB_MAX_REQUEST];
    if (parse(addr, &a)) {
        uint32_t raw = 0;
        for (size_t i = 0; i < 4 && rest[i]; i++) raw = raw << 8 | (uint8_t)rest[i];
        if (sb_read_request(b, 7, 10, &a, a.number, sb_max_items(&a)) != (a.m->block ? 18u : 16u)) abort();
        cJSON *j = sb_decode(&a, raw);
        if (!j) abort();
        cJSON_Delete(j);
    }
    free(addr);
    free(rest);
}

static void encode(const uint8_t *data, size_t size) {
    char *addr, *json;
    fz_split(data, size, &addr, &json);
    sb_addr a;
    cJSON *v = cJSON_Parse(json);
    if (parse(addr, &a) && v) {
        uint32_t raw = 0;
        uint8_t b[SB_MAX_REQUEST];
        gw_err err = {0};
        bool ok = sb_encode(&a, v, &raw, &err);
        if (ok != !err.message) abort();
        if (ok) {
            if (sb_why_readonly(&a) || sb_write_request(b, 7, 10, &a, raw) != (a.m->bit ? 18u : 20u)) abort();
            cJSON *back = sb_decode(&a, raw);
            if (!back) abort();
            if (cJSON_IsNumber(v)) {
                double want = v->valuedouble, got = cJSON_IsBool(back) ? cJSON_IsTrue(back) : back->valuedouble;
                if (a.type == SB_FFP && (float)want != 0 && fabs(want) < 0x1p-65) want = 0; /* below ffp's range */
                if ((a.type == SB_F32 || a.type == SB_FFP ? (double)(float)want : want) != got) abort();
            }
            cJSON_Delete(back);
        }
        gw_err_clear(&err);
    }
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
