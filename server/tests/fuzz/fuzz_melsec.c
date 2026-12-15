/* What a Mitsubishi PLC (or anything answering on its MC protocol port) may send, addresses
 * from configuration and the API, and values encoded for writes. The first byte picks what
 * the rest of the input is; the second, for 0 and 1, picks the frame (even 3E, odd 4E):
 *   0 a received TCP byte stream of responses (headers, end codes, data)
 *   1 a UDP datagram: one response, its data as a CPU model
 *   2 "<address>\0<series><order><offset><bytes>": the address parsed, the bytes decoded as its
 *     value, at the start of a read or <offset> units into it
 *   3 "<address>\0<JSON value>": encoded, and what encodes must decode again */
#include <math.h>

#include "fuzz_common.h"
#include "gw_melsec.h"

static void response(const uint8_t *p, size_t n, bool frame4e) {
    mc_response r;
    if (!mc_parse_response(p, n, frame4e, &r)) return;
    size_t head = frame4e ? MC_HDR_4E : MC_HDR_3E;
    if (r.data != p + head + 2 || r.data + r.len != p + n || r.len > MC_MAX_DATA) abort();
    if (!mc_end_text(r.end)) abort();
    char model[17];
    if (mc_cpu_model(&r, model) && strlen(model) > 16) abort();
}

static void stream(const uint8_t *p, size_t n, bool frame4e) {
    size_t head = frame4e ? MC_HDR_4E : MC_HDR_3E;
    for (int i = 0; i < 64 && n >= head; i++) {
        uint16_t serial;
        size_t len;
        if (mc_response_header(p, frame4e, &serial, &len)) return;
        if (len < 2 || len > 2 + MC_MAX_DATA) abort();
        if (head + len > n) return;
        response(p, head + len, frame4e);
        p += head + len;
        n -= head + len;
    }
}

static void decode(const uint8_t *data, size_t size) {
    char *addr, *rest;
    fz_split(data, size, &addr, &rest);
    const uint8_t *z = memchr(data, 0, size);
    const uint8_t *bytes = z ? z + 1 : data + size;
    size_t nb = z ? size - (size_t)(bytes - data) : 0;
    if (nb >= 3) {
        mc_series series = (mc_series)(bytes[0] % 3);
        const char *order = (const char *[]){"abcd", "cdab", "badc", "dcba"}[bytes[1] % 4];
        uint32_t back = bytes[2] % 8;
        bytes += 3;
        nb -= 3;
        mc_addr a;
        char *why = NULL;
        if (!mc_parse_address(addr, series, order, &a, &why)) {
            if (!why) abort();
            free(why);
        } else {
            int count = mc_count(&a);
            uint32_t start = mc_read_start(&a);
            if (count < 1 || count > 125 || (mc_bit_read(&a) && count != 1)) abort();
            if (mc_read_number(&a, start) > a.number || !mc_writable(&a) != (mc_why_readonly(&a) != NULL)) abort();
            if (back > start) back = start;
            /* the run starts back units earlier: the bytes before the value are part of it */
            size_t need = mc_bit_read(&a) ? (back + 1 + 1) / 2 : 2 * ((size_t)back + (size_t)count);
            if (need <= nb) {
                cJSON *j = mc_decode(&a, bytes, start - back, &why);
                if (!j && !why) abort();
                free(why);
                cJSON_Delete(j);
            }
        }
    }
    free(addr);
    free(rest);
}

static void encode(const uint8_t *data, size_t size) {
    char *addr, *json;
    fz_split(data, size, &addr, &json);
    mc_addr a;
    char *why = NULL;
    cJSON *v = cJSON_Parse(json);
    if (mc_parse_address(addr, MC_QL, "cdab", &a, &why) && v) {
        mc_write w;
        gw_err err = {0};
        if (mc_encode(&a, v, &w, &err)) {
            if (!mc_writable(&a) || w.len > sizeof w.data || (!w.bits && w.len != 2u * w.count) ||
                (w.bits && (w.len != 1 || w.count != 1)))
                abort();
            uint8_t buf[8 + sizeof w.data];
            if (mc_write_data(buf, sizeof buf, MC_QL, &w) != 6 + w.len) abort();
            if (!w.bits) { /* what was written reads back as the same value */
                cJSON *back = mc_decode(&a, w.data, mc_read_start(&a), &why);
                if (!back) abort();
                bool num = cJSON_IsNumber(v) || cJSON_IsBool(v);
                double want = cJSON_IsBool(v) ? cJSON_IsTrue(v) : num ? v->valuedouble : 0;
                if (num && a.type != MC_F32 && a.type != MC_F64 && a.type != MC_STRING &&
                    (!cJSON_IsNumber(back) || back->valuedouble != want))
                    abort();
                if (a.type == MC_STRING && cJSON_IsString(v) && strcmp(back->valuestring, v->valuestring)) abort();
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
    if (size < 2) return 0;
    switch (data[0] % 4) {
    case 0: stream(data + 2, size - 2, data[1] & 1); break;
    case 1: response(data + 2, size - 2, data[1] & 1); break;
    case 2: decode(data + 1, size - 1); break;
    case 3: encode(data + 1, size - 1); break;
    }
    return 0;
}
