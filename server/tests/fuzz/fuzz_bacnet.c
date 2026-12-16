/* What a BACnet device (or anything sending to the connector's UDP socket) may send, addresses
 * from configuration and the API, and values encoded for writes. The first byte picks what the
 * rest of the input is:
 *   0 a received datagram: BVLC, NPDU and APDU, and every answer it may hold
 *   1 an APDU alone, the same way
 *   2 "<address>\0<bytes>": the address parsed, the bytes decoded as its value(s)
 *   3 "<address>\0<JSON value>": a WriteProperty request built, and what encodes must decode
 *     again */
#include <math.h>

#include "fuzz_common.h"
#include "gw_bacnet.h"

static void within(const uint8_t *p, size_t n, const uint8_t *q, size_t m) {
    if (q < p || m > n || q + m > p + n) abort();
}

static void answer(const uint8_t *p, size_t n) {
    bn_apdu ap;
    if (!bn_parse_apdu(p, n, &ap)) return;
    if (ap.data) within(p, n, ap.data, ap.len);
    char buf[96];
    if (ap.type == BN_PDU_ERROR && !bn_error_text(ap.err_class, ap.err_code, buf, sizeof buf)) abort();
    if (ap.type == BN_PDU_REJECT && !bn_reject_text(ap.reason)) abort();
    if (ap.type == BN_PDU_ABORT && !bn_abort_text(ap.reason)) abort();
    if (ap.type != BN_PDU_COMPLEX_ACK) {
        uint32_t dev, max;
        uint16_t ven;
        if (bn_parse_i_am(p, n, &dev, &max, &ven) && dev > 0x3FFFFF) abort();
        return;
    }
    char *why = NULL;
    bn_result res[32];
    size_t got = 0;
    if (bn_rpm_ack(&ap, res, 32, &got, &why)) {
        if (got > 32) abort();
        for (size_t i = 0; i < got; i++) {
            if (res[i].error) continue;
            within(ap.data, ap.len, res[i].val, res[i].vlen);
            cJSON *j = bn_decode_values(res[i].val, res[i].vlen, &res[i].a, &why);
            if (!j && !why) abort();
            free(why);
            why = NULL;
            cJSON_Delete(j);
        }
    } else if (!why) abort();
    free(why);
    why = NULL;
    /* a ReadProperty ACK for whatever object and property it names */
    bn_addr a = {0, 0, BN_PROP_PRESENT_VALUE, BN_NO_INDEX};
    if (ap.len >= 5 && ap.data[0] == 0x0C) {
        uint32_t v = (uint32_t)ap.data[1] << 24 | (uint32_t)ap.data[2] << 16 | (uint32_t)ap.data[3] << 8 | ap.data[4];
        a.type = (uint16_t)(v >> 22);
        a.instance = v & 0x3FFFFF;
    }
    cJSON *j = bn_read_property_ack(&ap, &a, &why);
    if (!j && !why) abort();
    free(why);
    cJSON_Delete(j);
}

static void datagram(const uint8_t *p, size_t n) {
    const uint8_t *ap;
    size_t an;
    if (!bn_parse_frame(p, n, &ap, &an)) return;
    within(p, n, ap, an);
    if (!an) abort();
    answer(ap, an);
}

static void decode(const uint8_t *data, size_t size) {
    char *addr, *rest;
    fz_split(data, size, &addr, &rest);
    const uint8_t *z = memchr(data, 0, size);
    bn_addr a;
    char *why = NULL;
    if (!bn_parse_address(addr, &a, &why)) {
        if (!why) abort();
    } else {
        if (a.instance > 0x3FFFFF || a.type > 1023) abort();
        if (bn_write_type(&a) == BN_W_NONE && !bn_why_readonly(&a)) abort();
        if (z) {
            const uint8_t *b = z + 1;
            size_t nb = size - (size_t)(b - data);
            cJSON *j = bn_decode_values(b, nb, &a, &why);
            if (!j && !why) abort();
            cJSON_Delete(j);
        }
    }
    free(why);
    free(addr);
    free(rest);
}

static void encode(const uint8_t *data, size_t size) {
    char *addr, *json;
    fz_split(data, size, &addr, &json);
    bn_addr a;
    char *why = NULL;
    cJSON *v = cJSON_Parse(json);
    if (v && bn_parse_address(addr, &a, &why)) {
        uint8_t buf[BN_MAX_APDU];
        bn_buf w = {buf, sizeof buf, 0, false};
        if (bn_req_write_property(&w, &a, v, 8, &why)) {
            if (w.overflow || w.len > sizeof buf || bn_write_type(&a) == BN_W_NONE) abort();
            /* the value between the opening and closing tag 3 decodes again */
            size_t pos = 0, inner, total;
            bn_tag t;
            while (pos < w.len && bn_tag_read(buf + pos, w.len - pos, &t) && !(t.open && t.num == 3)) pos += t.hdr + t.len;
            if (pos >= w.len || !bn_constructed(buf + pos + t.hdr, w.len - pos - t.hdr, 3, &inner, &total)) abort();
            cJSON *back = bn_decode_values(buf + pos + t.hdr, inner, &a, &why);
            if (!back) abort();
            if (cJSON_IsString(v) && (!cJSON_IsString(back) || strcmp(v->valuestring, back->valuestring))) abort();
            if (cJSON_IsNumber(v) && bn_write_type(&a) != BN_W_REAL && bn_write_type(&a) != BN_W_BOOL_ENUM &&
                (!cJSON_IsNumber(back) || back->valuedouble != v->valuedouble))
                abort();
            if (cJSON_IsNull(v) && !cJSON_IsNull(back)) abort();
            cJSON_Delete(back);
        } else if (!why && !w.overflow) {
            abort();
        }
    }
    free(why);
    cJSON_Delete(v);
    free(addr);
    free(json);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1) return 0;
    switch (data[0] % 4) {
    case 0: datagram(data + 1, size - 1); break;
    case 1: answer(data + 1, size - 1); break;
    case 2: decode(data + 1, size - 1); break;
    case 3: encode(data + 1, size - 1); break;
    }
    return 0;
}
