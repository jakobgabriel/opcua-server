/* Modbus client (gw_mbclient.h): the PDU codec, CRC-16, RTU frame lengths, MBAP headers and
 * the texts of results. Pure functions, no I/O: every length is checked against the request
 * and the bytes given before it is used. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "gw_mbclient.h"

static bool is_read(uint8_t fc) { return fc >= MBCL_FC_READ_COILS && fc <= MBCL_FC_READ_IR; }
/* Functions with their own fields in mbcl_req; every other one is raw (data in, data out). */
static bool is_raw(uint8_t fc) {
    return !(fc <= MBCL_FC_WRITE_REG || fc == MBCL_FC_WRITE_COILS || fc == MBCL_FC_WRITE_REGS ||
             fc == MBCL_FC_MASK_WRITE || fc == MBCL_FC_READ_WRITE);
}
static bool is_bits(uint8_t fc) { return fc == MBCL_FC_READ_COILS || fc == MBCL_FC_READ_DI; }

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }

/* The count range a function allows, and that the request stays inside the 65536 addresses. */
static bool count_ok(const mbcl_req *r) {
    int max;
    if (!r->fc || r->fc >= 0x80) return false;
    if (is_raw(r->fc)) return r->data_len <= MBCL_MAX_PDU - 1 && (r->data || !r->data_len);
    switch (r->fc) {
    case MBCL_FC_READ_COILS:
    case MBCL_FC_READ_DI: max = MBCL_MAX_READ_BITS; break;
    case MBCL_FC_READ_HR:
    case MBCL_FC_READ_IR: max = MBCL_MAX_READ_REGS; break;
    case MBCL_FC_WRITE_COIL:
    case MBCL_FC_WRITE_REG: max = 1; break;
    case MBCL_FC_WRITE_COILS: max = MBCL_MAX_WRITE_BITS; break;
    case MBCL_FC_WRITE_REGS: max = MBCL_MAX_WRITE_REGS; break;
    case MBCL_FC_MASK_WRITE: max = 1; break;
    case MBCL_FC_READ_WRITE:
        max = MBCL_MAX_READ_REGS;
        if (r->wcount < 1 || r->wcount > MBCL_MAX_RW_WRITE || (uint32_t)r->waddr + r->wcount > 65536 || !r->wregs)
            return false;
        break;
    default: return false;
    }
    if (r->count < 1 || r->count > max || (uint32_t)r->addr + r->count > 65536) return false;
    return r->regs != NULL;
}

size_t mbcl_pdu_build(const mbcl_req *r, uint8_t *pdu) {
    if (!count_ok(r)) return 0;
    pdu[0] = r->fc;
    if (is_raw(r->fc)) {
        if (r->data_len) memcpy(pdu + 1, r->data, r->data_len);
        return 1 + r->data_len;
    }
    put16(pdu + 1, r->addr);
    switch (r->fc) {
    case MBCL_FC_MASK_WRITE:
        put16(pdu + 3, r->regs[0]);
        put16(pdu + 5, r->regs[1]);
        return 7;
    case MBCL_FC_READ_WRITE:
        put16(pdu + 3, r->count);
        put16(pdu + 5, r->waddr);
        put16(pdu + 7, r->wcount);
        pdu[9] = (uint8_t)(2 * r->wcount);
        for (int i = 0; i < r->wcount; i++) put16(pdu + 10 + 2 * i, r->wregs[i]);
        return 10 + 2 * (size_t)r->wcount;
    case MBCL_FC_WRITE_COIL: put16(pdu + 3, r->regs[0] ? 0xFF00 : 0x0000); return 5;
    case MBCL_FC_WRITE_REG: put16(pdu + 3, r->regs[0]); return 5;
    case MBCL_FC_WRITE_COILS: {
        int bc = (r->count + 7) / 8;
        put16(pdu + 3, r->count);
        pdu[5] = (uint8_t)bc;
        memset(pdu + 6, 0, (size_t)bc);
        for (int i = 0; i < r->count; i++)
            if (r->regs[i]) pdu[6 + i / 8] |= (uint8_t)(1u << (i % 8));
        return 6 + (size_t)bc;
    }
    case MBCL_FC_WRITE_REGS:
        put16(pdu + 3, r->count);
        pdu[5] = (uint8_t)(2 * r->count);
        for (int i = 0; i < r->count; i++) put16(pdu + 6 + 2 * i, r->regs[i]);
        return 6 + 2 * (size_t)r->count;
    default: /* reads */
        put16(pdu + 3, r->count);
        return 5;
    }
}

int mbcl_pdu_parse(const mbcl_req *r, const uint8_t *pdu, size_t n) {
    if (n < 1 || !count_ok(r)) return MBCL_E_BADDATA;
    if (pdu[0] == (r->fc | 0x80)) return n == 2 && pdu[1] ? MBCL_E_EXCEPTION(pdu[1]) : MBCL_E_BADDATA;
    if (pdu[0] != r->fc) return MBCL_E_BADDATA;
    if (is_raw(r->fc)) {
        /* 17: a byte count and as many bytes; 43: the MEI type asked for; the rest as it comes */
        if (r->fc == MBCL_FC_REPORT_ID && (n < 2 || pdu[1] != n - 2)) return MBCL_E_BADDATA;
        if (r->fc == MBCL_FC_MEI && (n < 2 || r->data_len < 1 || pdu[1] != r->data[0])) return MBCL_E_BADDATA;
        if (n - 1 > r->out_cap) return MBCL_E_BADDATA;
        if (n > 1) memcpy(r->out, pdu + 1, n - 1);
        ((mbcl_req *)r)->out_len = n - 1;
        return 0;
    }
    if (r->fc == MBCL_FC_MASK_WRITE)
        return n == 7 && get16(pdu + 1) == r->addr && get16(pdu + 3) == r->regs[0] && get16(pdu + 5) == r->regs[1]
                   ? 0
                   : MBCL_E_BADDATA;
    if (is_read(r->fc) || r->fc == MBCL_FC_READ_WRITE) {
        size_t bc = is_bits(r->fc) ? ((size_t)r->count + 7) / 8 : 2 * (size_t)r->count;
        if (n < 2 || pdu[1] != bc || n != 2 + bc) return MBCL_E_BADDATA;
        if (is_bits(r->fc)) /* a byte at a time: eight values per load */
            for (int i = 0; i < r->count; i += 8) {
                unsigned b = pdu[2 + i / 8];
                for (int k = 0; k < 8 && i + k < r->count; k++) r->regs[i + k] = (uint16_t)(b >> k & 1);
            }
        else
            for (int i = 0; i < r->count; i++) r->regs[i] = get16(pdu + 2 + 2 * i);
        return 0;
    }
    /* writes: 5 and 6 echo the request; 15 and 16 repeat address and count */
    if (n != 5 || get16(pdu + 1) != r->addr) return MBCL_E_BADDATA;
    uint16_t v = get16(pdu + 3);
    switch (r->fc) {
    case MBCL_FC_WRITE_COIL: return v == (r->regs[0] ? 0xFF00 : 0x0000) ? 0 : MBCL_E_BADDATA;
    case MBCL_FC_WRITE_REG: return v == r->regs[0] ? 0 : MBCL_E_BADDATA;
    default: return v == r->count ? 0 : MBCL_E_BADDATA;
    }
}

uint16_t mbcl_crc16(const uint8_t *p, size_t n) {
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = crc & 1 ? (uint16_t)(crc >> 1 ^ 0xA001) : (uint16_t)(crc >> 1);
    }
    return crc;
}

/* unit, function, data, CRC (2). The reply length of every function the specification
 * defines: a byte count (1-4, 12, 17, 20, 21, 23), two (24), fixed (5-8, 11, 15, 16, 22) or the
 * objects of a device identification (43/14). */
int mbcl_rtu_frame_len(uint8_t fc, const uint8_t *b, size_t have) {
    if (have < 2) return 0;
    if (b[1] == (fc | 0x80)) return 5;
    if (b[1] != fc) return -1;
    switch (fc) {
    case 1: case 2: case 3: case 4: case 12: case 17: case 20: case 21: case 23:
        if (have < 3) return 0;
        return b[2] > MBCL_MAX_PDU - 2 ? -1 : 5 + b[2];
    case 24:
        if (have < 4) return 0;
        return get16(b + 2) > MBCL_MAX_PDU - 3 ? -1 : 6 + get16(b + 2);
    case 5: case 6: case 8: case 11: case 15: case 16: return 8;
    case 7: return 5;
    case 22: return 10;
    case 43: {
        /* unit, 43, 0x0E, category, conformity, more, next, count, then id, length, value */
        if (have < 8) return 0;
        if (b[2] != 0x0E) return -1;
        size_t at = 8;
        for (int i = 0; i < b[7]; i++) {
            if (have < at + 2) return 0;
            at += 2 + (size_t)b[at + 1];
            if (at > MBCL_MAX_PDU + 1) return -1;
        }
        return (int)at + 2;
    }
    default: return -1;
    }
}

bool mbcl_rtu_len_known(uint8_t fc) {
    static const uint8_t b[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t f[8];
    memcpy(f, b, sizeof f);
    f[1] = fc;
    f[2] = 0x0E;
    return fc && fc < 0x80 && mbcl_rtu_frame_len(fc, f, sizeof f) != -1;
}

int mbcl_parse_device_id(const uint8_t *d, size_t n, mbcl_device_id *out, bool *more, uint8_t *next) {
    if (n < 6 || d[0] != 0x0E || (d[3] != 0 && d[3] != 0xFF)) return MBCL_E_BADDATA;
    out->conformity = d[2];
    *more = d[3] == 0xFF;
    *next = d[4];
    size_t at = 6;
    for (int i = 0; i < d[5]; i++) {
        if (at + 2 > n || at + 2 + d[at + 1] > n || out->n >= sizeof out->obj / sizeof *out->obj) return MBCL_E_BADDATA;
        mbcl_object *o = &out->obj[out->n++];
        o->id = d[at];
        o->len = d[at + 1];
        memcpy(o->value, d + at + 2, o->len);
        o->value[o->len] = 0;
        at += 2 + (size_t)o->len;
    }
    return at == n ? 0 : MBCL_E_BADDATA;
}

/* transaction id, protocol id (0), length (unit + PDU), unit */
int mbcl_mbap_parse(const uint8_t *h, uint16_t *tid, uint8_t *unit) {
    uint16_t len = get16(h + 4);
    if (get16(h + 2) != 0 || len < 2 || len > MBCL_MAX_PDU + 1) return -1;
    *tid = get16(h);
    *unit = h[6];
    return len - 1;
}

const char *mbcl_strerror(int rc, char *buf, size_t n) {
    static const char *const EXC[] = {
        NULL, "illegal function", "illegal data address", "illegal data value", "server device failure",
        "acknowledge (the device is still working on it)", "server device busy", NULL, "memory parity error", NULL,
        "gateway path unavailable", "gateway target device failed to respond",
    };
    if (rc == 0) snprintf(buf, n, "ok");
    else if (rc < 0) snprintf(buf, n, "%s", strerror(-rc));
    else if (MBCL_IS_EXCEPTION(rc)) {
        int code = rc & 0xFF;
        const char *t = code < (int)(sizeof EXC / sizeof *EXC) ? EXC[code] : NULL;
        if (t) snprintf(buf, n, "Modbus exception %d: %s", code, t);
        else snprintf(buf, n, "Modbus exception %d", code);
    } else if (rc == MBCL_E_TIMEOUT) snprintf(buf, n, "no reply in time");
    else if (rc == MBCL_E_CRC) snprintf(buf, n, "CRC error in the reply");
    else if (rc == MBCL_E_BADDATA) snprintf(buf, n, "the reply does not answer the request");
    else if (rc == MBCL_E_REQUEST) snprintf(buf, n, "request out of range for its function");
    else snprintf(buf, n, "error %d", rc);
    return buf;
}
