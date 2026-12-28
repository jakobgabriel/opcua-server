/* What a Unitronics PLC (or anything answering on its PCOM port) may send, addresses from
 * configuration and the API, and values encoded for writes. The first byte picks what the rest is:
 *   0 "<how><want><payload>": a reply to a read, as it is or (odd how) with its header and
 *     checksums made right; how / 2 picks the operand read
 *   1 "<address>\0<raw>": the address parsed, its requests built, the element decoded
 *   2 "<address>\0<JSON value>": encoded, and what encodes must decode again */
#include "fuzz_common.h"
#include "gw_unitronics.h"

static bool parse(const char *s, un_addr *a) {
    char *why = NULL;
    bool ok = un_parse_address(s, a, &why);
    if (ok != !why) abort();
    free(why);
    return ok;
}

static unsigned sum(const uint8_t *p, size_t n) {
    unsigned s = 0;
    while (n--) s += *p++;
    return s;
}

static void complement(uint8_t *at, const uint8_t *p, size_t n) {
    unsigned c = -sum(p, n);
    at[0] = (uint8_t)c;
    at[1] = (uint8_t)(c >> 8);
}

/* Make b (header and payload) a reply to q as far as its length allows. */
static void repair(uint8_t *b, size_t n, const uint8_t *q) {
    uint8_t *p = b + UN_HEAD;
    size_t len = n - UN_HEAD;
    memcpy(b, q, 4);
    b[4] = (uint8_t)len;
    b[5] = (uint8_t)(len >> 8);
    if (q[2] == 101 && len >= 9) {
        static const char HEX[] = "0123456789ABCDEF";
        memcpy(p, "/A", 2);
        memcpy(p + 2, q + UN_HEAD + 1, 4);
        unsigned s = sum(p + 2, len - 5);
        p[len - 3] = (uint8_t)HEX[s >> 4 & 15];
        p[len - 2] = (uint8_t)HEX[s & 15];
        p[len - 1] = '\r';
    } else if (q[2] == 102 && len >= 27) {
        memcpy(p, "/_OPLC\xFE", 7);
        p[7] = q[UN_HEAD + 6];
        p[12] = 77 | 0x80;
        p[20] = (uint8_t)(len - 27);
        p[21] = (uint8_t)((len - 27) >> 8);
        complement(p + 22, p, 22);
        complement(p + len - 3, p + 24, len - 27);
        p[len - 1] = '\\';
    }
}

static void reply(const uint8_t *data, size_t n) {
    static const char *const READS[] = {"MB0", "MI0", "ML0", "MF0", "T0", "C0"};
    static uint32_t v[UN_MAX_BITS];
    if (n < 2 + UN_HEAD) return;
    un_addr a;
    if (!parse(READS[data[0] / 2 % 6], &a)) abort();
    int want = data[1];
    n -= 2;
    uint8_t q[UN_MAX_REQUEST];
    un_read_request(q, 7, 1, &a, 0, want ? want : 1);
    uint8_t *b = malloc(n); /* exactly as long as the message, so that reading past it is seen */
    memcpy(b, data + 2, n);
    if (data[0] & 1) repair(b, n, q);
    un_reply r;
    un_message_id(b);
    if (un_parse_reply(b, n, q, &r)) {
        if (un_payload_len(b) != (int)(n - UN_HEAD) || r.data < b || r.data + r.len > b + n) abort();
        if (un_elements(&a, &r, v, want))
            for (int i = 0; i < want; i++)
                if (!un_units(&a) && v[i] > 1) abort();
    }
    free(b);
}

static void decode(const uint8_t *data, size_t size) {
    char *addr, *rest;
    fz_split(data, size, &addr, &rest);
    un_addr a;
    uint8_t b[UN_MAX_REQUEST];
    if (parse(addr, &a)) {
        uint32_t raw = 0;
        for (size_t i = 0; i < 4 && rest[i]; i++) raw = raw << 8 | (uint8_t)rest[i];
        size_t n = un_read_request(b, 7, 127, &a, a.number, UN_MAX_BITS);
        if (n > sizeof b || un_payload_len(b) != (int)(n - UN_HEAD)) abort();
        cJSON *j = un_decode(&a, raw);
        if (!j) abort();
        cJSON_Delete(j);
    }
    free(addr);
    free(rest);
}

static void encode(const uint8_t *data, size_t size) {
    char *addr, *json;
    fz_split(data, size, &addr, &json);
    un_addr a;
    cJSON *v = cJSON_Parse(json);
    if (parse(addr, &a) && v) {
        uint32_t raw = 0;
        uint8_t b[UN_MAX_REQUEST];
        gw_err err = {0};
        bool ok = un_encode(&a, v, &raw, &err);
        if (ok != !err.message) abort();
        if (ok) {
            size_t n = un_write_request(b, 7, 127, &a, raw);
            if (un_why_readonly(&a) || n > sizeof b || un_payload_len(b) != (int)(n - UN_HEAD)) abort();
            cJSON *back = un_decode(&a, raw);
            if (!back) abort();
            if (cJSON_IsNumber(v)) {
                double want = v->valuedouble, got = cJSON_IsBool(back) ? cJSON_IsTrue(back) : back->valuedouble;
                if ((a.type == UN_F32 ? (double)(float)want : want) != got) abort();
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
