/* MEWTOCOL-COM frames and what a PLC answers (see gw_panasonic.h). */
#include "gw_panasonic.h"

#include <stdio.h>
#include <string.h>

static unsigned bcc(const char *s, size_t n) {
    unsigned x = 0;
    for (size_t i = 0; i < n; i++) x ^= (unsigned char)s[i];
    return x;
}

static void station_text(char out[3], int station) {
    if (station) snprintf(out, 3, "%02u", (unsigned)station % 100);
    else memcpy(out, "EE", 3);
}

size_t mw_frame(char *buf, size_t cap, bool ext, int station, const char *cmd) {
    char st[3];
    station_text(st, station);
    int n = snprintf(buf, cap, "%c%s#%s", ext ? '<' : '%', st, cmd);
    if (n < 0 || (size_t)n + 4 > cap) return 0;
    return (size_t)n + (size_t)snprintf(buf + n, cap - (size_t)n, "%02X\r", bcc(buf, (size_t)n));
}

static int hexdigit(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* Two hexadecimal digits, or -1. */
static int hexbyte(const char *s) {
    int h = hexdigit(s[0]), l = hexdigit(s[1]);
    return h < 0 || l < 0 ? -1 : h << 4 | l;
}

mw_result mw_parse_reply(const char *line, size_t n, int station, const char *cmd, mw_reply *r) {
    memset(r, 0, sizeof *r);
    if (n < 8 || (line[0] != '%' && line[0] != '<')) return MW_INVALID;
    size_t body = n - 2; /* a PLC may send "**" for no checksum */
    if (memcmp(line + body, "**", 2) && hexbyte(line + body) != (int)bcc(line, body)) return MW_INVALID;
    char st[3];
    station_text(st, station);
    if (station && memcmp(line + 1, st, 2)) return MW_INVALID;
    if (line[3] == '!') {
        if (body != 6 || line[4] < '0' || line[4] > '9' || line[5] < '0' || line[5] > '9') return MW_INVALID;
        r->error = (line[4] - '0') * 10 + (line[5] - '0');
        return MW_ERROR;
    }
    if (line[3] != '$' || memcmp(line + 4, cmd, 2)) return MW_INVALID;
    r->data = line + 6;
    r->len = body - 6;
    return MW_OK;
}

const char *mw_error_text(int code) {
    switch (code) {
    case 21: return "NACK";
    case 22: return "WACK";
    case 23: return "the station number is used twice";
    case 24: return "transmission error";
    case 25: return "link unit hardware error";
    case 26: return "wrong station number setting";
    case 27: return "the frame is too long";
    case 28: return "no response";
    case 29: return "buffer closed";
    case 30: return "timeout in the PLC";
    case 32: return "transmission impossible";
    case 33: return "communication is stopped";
    case 36: return "no such station";
    case 38: return "other communication error";
    case 40: return "checksum error";
    case 41: return "format error";
    case 42: return "the PLC does not support this command";
    case 43: return "procedure error";
    case 50: return "link setting error";
    case 51: return "simultaneous operation";
    case 52: return "sending is disabled";
    case 53: return "the PLC is busy";
    case 60: return "wrong parameter";
    case 61: return "the PLC does not have this device number";
    case 62: return "registration error";
    case 63: return "not possible in the PLC's operating mode";
    case 65: return "the PLC is write-protected";
    case 66: return "wrong address";
    case 67: return "no data";
    case 72:
    case 73: return "timeout in the PLC";
    }
    return "unknown error";
}

bool mw_words(const char *data, size_t n, uint16_t *out, size_t want) {
    if (n != 4 * want) return false;
    for (size_t i = 0; i < want; i++) {
        int lo = hexbyte(data + 4 * i), hi = hexbyte(data + 4 * i + 2);
        if (lo < 0 || hi < 0) return false;
        out[i] = (uint16_t)(hi << 8 | lo);
    }
    return true;
}

bool mw_bits(const char *data, size_t n, bool *out, size_t want) {
    if (n != want) return false;
    for (size_t i = 0; i < want; i++) {
        if (data[i] != '0' && data[i] != '1') return false;
        out[i] = data[i] == '1';
    }
    return true;
}

/* model, version, capacity, operating state, link state, error flags (2 digits each), then the
 * self-diagnostic error as a word */
bool mw_status(const char *data, size_t n, bool *run, uint32_t *error) {
    if (n < 16) return false;
    int state = hexbyte(data + 6);
    uint16_t e;
    if (state < 0 || !mw_words(data + 12, 4, &e, 1)) return false;
    *run = state & 1;
    *error = e;
    return true;
}
