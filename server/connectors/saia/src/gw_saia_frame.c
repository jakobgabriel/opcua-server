/* Ether-S-Bus telegrams (see gw_saia.h). All numbers are big-endian:
 *   request  length (4, with the checksum), version 0, type 0, sequence (2), 0, station, command, data, CRC (2)
 *   reply    length (4), version, type, sequence (2), 1 data or 2 ACK/NAK, data or code (2), CRC (2)
 * The CRC is CRC-16 with polynomial 0x1021 and start value 0 over everything before it. */
#include "gw_saia.h"

#include <string.h>

#define HEAD 9 /* up to the attribute */

static uint16_t crc16(const uint8_t *p, size_t n) {
    uint32_t c = 0;
    while (n--) {
        c ^= (uint32_t)*p++ << 8;
        for (int i = 0; i < 8; i++) c = c & 0x8000 ? c << 1 ^ 0x1021 : c << 1;
        c &= 0xFFFF;
    }
    return (uint16_t)c;
}

static uint8_t *put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
    return p + 2;
}

static unsigned get16(const uint8_t *p) { return (unsigned)p[0] << 8 | p[1]; }
static uint32_t get32(const uint8_t *p) { return (uint32_t)get16(p) << 16 | get16(p + 2); }

static uint8_t *head(uint8_t *b, uint16_t seq, uint8_t station, uint8_t cmd) {
    memset(b, 0, HEAD);
    put16(b + 6, seq);
    b[9] = station;
    b[10] = cmd;
    return b + 11;
}

static size_t finish(uint8_t *b, uint8_t *end) {
    size_t n = (size_t)(end - b) + 2;
    put16(b + 2, (unsigned)n);
    put16(end, crc16(b, n - 2));
    return n;
}

size_t sb_request(uint8_t buf[SB_MAX_REQUEST], uint16_t seq, uint8_t station, uint8_t cmd) {
    return finish(buf, head(buf, seq, station, cmd));
}

size_t sb_read_request(uint8_t buf[SB_MAX_REQUEST], uint16_t seq, uint8_t station, const sb_addr *a, uint16_t start, int count) {
    uint8_t *p = head(buf, seq, station, a->m->read);
    *p++ = (uint8_t)(count - 1);
    if (a->m->block) p = put16(p, a->db);
    return finish(buf, put16(p, start));
}

size_t sb_write_request(uint8_t buf[SB_MAX_REQUEST], uint16_t seq, uint8_t station, const sb_addr *a, uint32_t raw) {
    uint8_t *p = head(buf, seq, station, a->m->write);
    *p = a->m->bit ? 3 : 5; /* the bytes that follow the number, + 1 */
    p = put16(p + 1, a->number);
    if (a->m->bit) {
        *p++ = 0; /* one bit */
        *p++ = raw & 1;
    } else {
        p = put16(put16(p, raw >> 16), raw & 0xFFFF);
    }
    return finish(buf, p);
}

sb_result sb_parse_reply(const uint8_t *b, size_t n, uint16_t seq, sb_reply *r) {
    memset(r, 0, sizeof *r);
    if (n < HEAD + 2 || get32(b) != n || crc16(b, n - 2) != get16(b + n - 2)) return SB_INVALID;
    size_t len = n - HEAD - 2;
    if ((b[8] != 1 && b[8] != 2) || (b[8] == 2 && len != 2)) return SB_INVALID;
    if (get16(b + 6) != seq) return SB_OTHER;
    if (b[8] == 2) {
        r->code = (int)get16(b + HEAD);
        return SB_ACK;
    }
    r->data = b + HEAD;
    r->len = len;
    return SB_DATA;
}

const char *sb_error_text(int code) {
    switch (code) {
    case 0: return "acknowledged";
    case 1: return "not possible, or no such element";
    case 2: return "the PLC asks for a password";
    case 3: return "the PLC's port is in reduced protocol";
    case 4: return "the PLC's programming port is in use";
    }
    return "unknown error";
}

bool sb_elements(const sb_addr *a, const uint8_t *data, size_t n, uint32_t *out, int want) {
    if (want < 1 || n != (a->m->bit ? ((size_t)want + 7) / 8 : (size_t)want * 4)) return false;
    for (int i = 0; i < want; i++) out[i] = a->m->bit ? data[i / 8] >> (i % 8) & 1u : get32(data + 4 * i);
    return true;
}
