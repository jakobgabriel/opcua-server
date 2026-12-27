/* Omron FINS as a PLC (or anything answering on port 9600) may send it, addresses from
 * configuration and the API, and values encoded for writes. The first byte picks what the
 * rest of the input is:
 *   0 a received FINS/TCP byte stream (headers, bodies, FINS responses)
 *   1 a FINS/UDP datagram: a response, then its data as controller data and status
 *   2 "<address>\0<bytes>": the address parsed, the bytes decoded as its value
 *   3 "<address>\0<JSON value>": encoded, and what encodes must decode again */
#include <math.h>

#include "fuzz_common.h"
#include "gw_fins.h"

static void response(const uint8_t *p, size_t n) {
    fins_response r;
    if (!fins_parse_response(p, n, &r)) return;
    if (r.data < p || r.data + r.len > p + n || !(r.icf & 0x40)) abort();
    if (!fins_end_text(r.end)) abort();
    char model[21], version[21];
    if (fins_cpu_data(&r, model, version) && (strlen(model) > 20 || strlen(version) > 20)) abort();
    int mode = fins_cpu_mode(&r);
    if (mode < -1 || mode > 255 || !fins_mode_name(mode)) abort();
}

static void stream(const uint8_t *p, size_t n) {
    for (int i = 0; i < 64 && n >= FINS_TCP_HDR; i++) {
        uint32_t command, error;
        size_t len;
        if (fins_tcp_header(p, &command, &error, &len)) return;
        if (len > FINS_MAX_FRAME) abort();
        if (!fins_tcp_error_text(error)) abort();
        p += FINS_TCP_HDR;
        n -= FINS_TCP_HDR;
        if (len > n) return;
        if (command == FINS_TCP_FRAME) response(p, len);
        p += len;
        n -= len;
    }
}

static void decode(const uint8_t *data, size_t size) {
    char *addr, *rest;
    fz_split(data, size, &addr, &rest);
    const uint8_t *z = memchr(data, 0, size);
    const uint8_t *bytes = z ? z + 1 : data + size;
    size_t nb = z ? size - (size_t)(bytes - data) : 0;
    fins_addr a;
    char *why = NULL;
    if (!fins_parse_address(addr, nb ? (const char *[]){"abcd", "cdab", "badc", "dcba"}[bytes[0] % 4] : NULL, &a, &why)) {
        if (!why) abort();
        free(why);
    } else {
        int count = fins_count(&a), us = fins_unit_size(fins_read_code(&a));
        if (count < 1 || count > 125 || (us != 1 && us != 2) || a.word + count - 1 > 65535) abort();
        if ((size_t)(count * us) <= nb) {
            cJSON *j = fins_decode(&a, bytes, &why);
            if (!j && !why) abort();
            free(why);
            cJSON_Delete(j);
        }
    }
    free(addr);
    free(rest);
}

static void encode(const uint8_t *data, size_t size) {
    char *addr, *json;
    fz_split(data, size, &addr, &json);
    fins_addr a;
    char *why = NULL;
    cJSON *v = cJSON_Parse(json);
    if (fins_parse_address(addr, "cdab", &a, &why) && v) {
        fins_write w;
        gw_err err = {0};
        if (fins_encode(&a, v, &w, &err)) {
            if (w.len > sizeof w.data || (a.bit < 0 && w.len != 2u * w.count) || (a.bit >= 0 && w.len != 1)) abort();
            uint8_t params[6 + sizeof w.data];
            if (fins_write_params(params, sizeof params, &w) != 6 + w.len) abort();
            if (a.bit < 0) { /* what was written reads back as the same value */
                cJSON *back = fins_decode(&a, w.data, &why);
                if (!back) abort();
                bool num = cJSON_IsNumber(v) || cJSON_IsBool(v);
                double want = cJSON_IsBool(v) ? cJSON_IsTrue(v) : num ? v->valuedouble : 0;
                if (num && a.type != FINS_F32 && a.type != FINS_F64 && a.type != FINS_STRING &&
                    (!cJSON_IsNumber(back) || back->valuedouble != want))
                    abort();
                if (a.type == FINS_STRING && cJSON_IsString(v) && strcmp(back->valuestring, v->valuestring)) abort();
                cJSON_Delete(back);
            }
        } else if (!err.message) {
            abort();
        }
        gw_err_clear(&err);
    }
    free(why);
    cJSON_Delete(v);
    free(addr);
    free(json);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1) return 0;
    switch (data[0] % 4) {
    case 0: stream(data + 1, size - 1); break;
    case 1: response(data + 1, size - 1); break;
    case 2: decode(data + 1, size - 1); break;
    case 3: encode(data + 1, size - 1); break;
    }
    return 0;
}
