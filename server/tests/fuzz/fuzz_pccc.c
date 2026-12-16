/* What an SLC 500 / MicroLogix (or anything on its EtherNet/IP port) may send, addresses from
 * configuration and the API, and values encoded for writes. The first byte picks what the rest
 * of the input is:
 *   0 an encapsulation packet: the 24-byte header, then the common packet format of an
 *     unconnected (SendRRData) or connected (SendUnitData) reply and the CIP message in it
 *   1 a CIP message alone: an Execute PCCC, Forward Open or identity reply
 *   2 "<address>\0<u16 first element><bytes>": the address parsed, the bytes decoded as its value
 *   3 "<address>\0<JSON value>": the write built, and what encodes must decode again */
#include <math.h>
#include <stdio.h>

#include "fuzz_common.h"
#include "gw_pccc.h"

static void within(const uint8_t *p, size_t n, const uint8_t *q, size_t m) {
    if (q < p || m > n || q + m > p + n) abort();
}

static void message(const uint8_t *p, size_t n) {
    char buf[200];
    pc_reply r;
    if (!pc_parse_execute_reply(p, n, &r)) {
        if (r.len && !r.data) abort();
        if (r.len) within(p, n, r.data, r.len);
        if (!pc_sts_text(r.sts, r.ext_sts, buf, sizeof buf)) abort();
        if (!pc_cip_status_text(r.cip_status, r.cip_ext, buf, sizeof buf)) abort();
    }
    pc_conn c = {.to_id = 1, .serial = 2, .vendor = 0xFFFE, .orig_serial = 3};
    pc_forward_open_reply(p, n, &c, buf, sizeof buf);
    char name[33];
    int major, minor;
    if (pc_identity_parse(p, n, name, sizeof name, &major, &minor) && strlen(name) >= sizeof name) abort();
}

static void packet(const uint8_t *p, size_t n) {
    if (n < PC_ENCAP_HDR) return;
    pc_encap h;
    if (pc_encap_parse(p, &h)) return;
    if (h.length > PC_MAX_ENCAP) abort();
    const uint8_t *body = p + PC_ENCAP_HDR;
    size_t bn = n - PC_ENCAP_HDR < h.length ? n - PC_ENCAP_HDR : h.length;
    if (!pc_encap_status_text(h.status)) abort();
    const uint8_t *msg;
    size_t ml;
    uint32_t id;
    uint16_t seq;
    if (!pc_rr_parse(body, bn, &msg, &ml)) {
        within(body, bn, msg, ml);
        message(msg, ml);
    }
    if (!pc_unit_parse(body, bn, &id, &seq, &msg, &ml)) {
        within(body, bn, msg, ml);
        message(msg, ml);
    }
}

static void decode(const uint8_t *data, size_t size) {
    char *addr, *rest;
    fz_split(data, size, &addr, &rest);
    const uint8_t *z = memchr(data, 0, size);
    pc_addr a;
    char *why = NULL;
    if (!pc_parse_address(addr, &a, &why)) {
        if (!why) abort();
    } else {
        if (a.file > PC_MAX_FILE || a.element > PC_MAX_ELEMENT || a.bit > 31 || !a.esize) abort();
        if (!pc_writable(&a) && !pc_why_readonly(&a)) abort();
        char back[64];
        pc_format_address(&a, back, sizeof back);
        pc_addr b;
        free(why);
        why = NULL;
        if (!pc_parse_address(back, &b, &why) || b.file != a.file || b.element != a.element || b.bit != a.bit ||
            b.ftype != a.ftype)
            abort(); /* the canonical form parses to the same address */
        size_t nb = z ? size - (size_t)(z + 1 - data) : 0;
        if (nb >= 2) {
            uint16_t first = (uint16_t)(z[1] | z[2] << 8);
            cJSON *j = pc_decode(&a, z + 3, nb - 2, first, &why);
            if (!j && !why) abort();
            if (j && cJSON_IsNumber(j) && !isfinite(j->valuedouble)) abort();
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
    pc_addr a;
    char *why = NULL;
    cJSON *v = cJSON_Parse(json);
    if (v && pc_parse_address(addr, &a, &why)) {
        pc_write w;
        gw_err err = {0};
        if (pc_encode(&a, v, &w, &err)) {
            if (!pc_writable(&a) || w.len > sizeof w.data || !w.size) abort();
            if (w.fnc == PC_FNC_WRITE && a.bit < 0) {
                /* a whole value: what was written decodes to the same value */
                uint8_t el[PC_STRING_SIZE] = {0};
                size_t off = a.sub > 0 && (a.ftype == PC_FT_TIMER || a.ftype == PC_FT_COUNTER || a.ftype == PC_FT_CONTROL)
                                 ? (size_t)a.sub * 2
                                 : 0;
                if (off + w.len > sizeof el) abort();
                memcpy(el + off, w.data, w.len);
                pc_addr whole = a;
                whole.sub = (a.ftype == PC_FT_INPUT || a.ftype == PC_FT_OUTPUT) ? -1 : whole.sub;
                cJSON *back = pc_decode(&whole, el, a.esize, a.element, &why);
                if (!back) abort();
                /* an A element always holds two characters: a shorter string is padded with spaces */
                char want[PC_STRING_SIZE + 1] = "";
                if (cJSON_IsString(v)) snprintf(want, sizeof want, a.vtype == PC_ASCII ? "%-2s" : "%s", v->valuestring);
                if (cJSON_IsString(v) && (!cJSON_IsString(back) || strcmp(want, back->valuestring))) abort();
                if (cJSON_IsNumber(v) && a.vtype != PC_FLOAT &&
                    (!cJSON_IsNumber(back) || back->valuedouble != v->valuedouble))
                    abort();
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
    case 0: packet(data + 1, size - 1); break;
    case 1: message(data + 1, size - 1); break;
    case 2: decode(data + 1, size - 1); break;
    case 3: encode(data + 1, size - 1); break;
    }
    return 0;
}
