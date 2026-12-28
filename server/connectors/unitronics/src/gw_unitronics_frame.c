/* PCOM messages over TCP (see gw_unitronics.h).
 *   TCP header  message id (2), mode 101 ASCII or 102 binary, 0, length of the rest (2, low byte first)
 *   ASCII       '/', unit (2 hex digits), command, data, checksum (2 hex digits: the sum of all
 *               after the '/'), CR. The reply begins with "/A" and repeats two letters of the command.
 *   binary      "/_OPLC", unit, 0xFE, 1, 0 0 0, command, 0, 6 bytes for the command, length of the data (2),
 *               checksum of the 22 bytes (2), data, checksum of the data (2), '\'. In the reply
 *               0xFE comes before the unit and the command has bit 7 set. Numbers have their low
 *               byte first; the checksum is the two's complement of the sum.
 * In ASCII a 32-bit number is 8 digits, high digit first. A float is stored as a 32-bit number with its
 * halves swapped, which both modes send like any other. */
#include "gw_unitronics.h"

#include <stdio.h>
#include <string.h>

enum { ASCII = 101, BINARY = 102, READ_OPERANDS = 77, BIN_HEAD = 24 };
static const uint8_t STX[6] = {'/', '_', 'O', 'P', 'L', 'C'};

static uint8_t *put16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    return p + 2;
}

static unsigned get16(const uint8_t *p) { return p[0] | (unsigned)p[1] << 8; }
static uint32_t swap_halves(uint32_t v) { return v << 16 | v >> 16; }

static size_t header(uint8_t *b, uint16_t id, uint8_t mode, size_t payload) {
    put16(b, id);
    b[2] = mode;
    b[3] = 0;
    put16(b + 4, (unsigned)payload);
    return UN_HEAD + payload;
}

int un_payload_len(const uint8_t h[UN_HEAD]) {
    unsigned n = get16(h + 4);
    return (h[2] == ASCII || h[2] == BINARY) && !h[3] && n && n <= UN_MAX_PAYLOAD ? (int)n : -1;
}

uint16_t un_message_id(const uint8_t h[UN_HEAD]) { return (uint16_t)get16(h); }

/* ------------------------------------------------------------------ ASCII */

static int hex_digit(uint8_t c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1; }

static bool hex(const uint8_t *p, int digits, uint32_t *out) {
    *out = 0;
    for (int i = 0; i < digits; i++) {
        int d = hex_digit(p[i]);
        if (d < 0) return false;
        *out = *out << 4 | (uint32_t)d;
    }
    return true;
}

static unsigned sum(const uint8_t *p, size_t n) {
    unsigned s = 0;
    while (n--) s += *p++;
    return s;
}

static size_t ascii_request(uint8_t *b, uint16_t id, uint8_t unit, const char *cmd, const char *data) {
    char *p = (char *)b + UN_HEAD;
    int n = snprintf(p, UN_MAX_REQUEST - UN_HEAD, "/%02X%s%s", unit, cmd, data);
    n += snprintf(p + n, UN_MAX_REQUEST - UN_HEAD - (size_t)n, "%02X\r", sum((uint8_t *)p + 1, (size_t)n - 1) & 0xFF);
    return header(b, id, ASCII, (size_t)n);
}

size_t un_id_request(uint8_t buf[UN_MAX_REQUEST], uint16_t id, uint8_t unit) { return ascii_request(buf, id, unit, "ID", ""); }

size_t un_write_request(uint8_t buf[UN_MAX_REQUEST], uint16_t id, uint8_t unit, const un_addr *a, uint32_t raw) {
    char data[24];
    int digits = a->op->type == UN_BOOL ? 1 : 4 * un_units(a);
    snprintf(data, sizeof data, "%04X01%0*X", a->number, digits, (unsigned)(a->op->type == UN_F32 ? swap_halves(raw) : raw));
    return ascii_request(buf, id, unit, a->op->write, data);
}

static bool parse_ascii(const uint8_t *b, size_t n, const uint8_t *req, un_reply *r) {
    uint32_t check;
    if (n < 9 || b[0] != '/' || b[1] != 'A' || b[n - 1] != '\r' || !hex(b + n - 3, 2, &check) || check != (sum(b + 2, n - 5) & 0xFF)) return false;
    if (memcmp(b + 2, req + UN_HEAD + 1, 4)) return false; /* unit and command */
    r->data = b + 6;
    r->len = n - 9;
    return true;
}

/* ------------------------------------------------------------------ binary */

static unsigned complement(const uint8_t *p, size_t n) { return (0x10000 - (sum(p, n) & 0xFFFF)) & 0xFFFF; }

size_t un_read_request(uint8_t buf[UN_MAX_REQUEST], uint16_t id, uint8_t unit, const un_addr *a, uint16_t start, int count) {
    if (a->op->read) {
        char data[8];
        snprintf(data, sizeof data, "%04X%02X", start, (unsigned)count & 0xFF);
        return ascii_request(buf, id, unit, a->op->read, data);
    }
    uint8_t *b = buf + UN_HEAD, *d = b + BIN_HEAD;
    memset(b, 0, BIN_HEAD);
    memcpy(b, STX, sizeof STX);
    b[6] = unit;
    b[7] = 0xFE;
    b[8] = 1;
    b[12] = READ_OPERANDS;
    b[18] = 1; /* one block: count, type, 0xFF, first number; bit 7 of the type: count in a row */
    put16(d, (unsigned)count);
    d[2] = (uint8_t)((a->preset ? a->op->preset : a->op->code) | (count > 1 ? 0x80 : 0));
    d[3] = 0xFF;
    put16(d + 4, start);
    put16(b + 20, 6);
    put16(b + 22, complement(b, 22));
    put16(d + 6, complement(d, 6));
    d[8] = '\\';
    return header(buf, id, BINARY, BIN_HEAD + 9);
}

static bool parse_binary(const uint8_t *b, size_t n, const uint8_t *req, un_reply *r) {
    if (n < BIN_HEAD + 3 || memcmp(b, STX, sizeof STX) || b[n - 1] != '\\') return false;
    size_t len = n - BIN_HEAD - 3;
    if (get16(b + 20) != len || get16(b + 22) != complement(b, 22) || get16(b + n - 3) != complement(b + BIN_HEAD, len)) return false;
    if (b[6] != 0xFE || b[7] != req[UN_HEAD + 6] || b[12] != (READ_OPERANDS | 0x80)) return false;
    r->data = b + BIN_HEAD;
    r->len = len;
    return true;
}

/* ------------------------------------------------------------------ replies */

bool un_parse_reply(const uint8_t *b, size_t n, const uint8_t *req, un_reply *r) {
    memset(r, 0, sizeof *r);
    if (n < UN_HEAD || un_payload_len(b) != (int)(n - UN_HEAD) || memcmp(b, req, 3)) return false; /* id and mode */
    return (b[2] == ASCII ? parse_ascii : parse_binary)(b + UN_HEAD, n - UN_HEAD, req, r);
}

bool un_elements(const un_addr *a, const un_reply *r, uint32_t *out, int want) {
    if (want < 1) return false;
    int size = !a->op->read ? 2 * un_units(a) : a->op->type == UN_BOOL ? 1 : 4 * un_units(a);
    if (r->len != (size_t)want * (size_t)size) return false;
    for (int i = 0; i < want; i++) {
        const uint8_t *p = r->data + i * size;
        if (a->op->read) {
            if (!hex(p, size, &out[i]) || (size == 1 && out[i] > 1)) return false;
            continue;
        }
        out[i] = get16(p) | (size == 4 ? (uint32_t)get16(p + 2) << 16 : 0);
        if (a->op->type == UN_F32) out[i] = swap_halves(out[i]);
    }
    return true;
}
