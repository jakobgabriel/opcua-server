/* MELSEC MC protocol frames, binary 3E and 4E (see gw_melsec.h). */
#include <stdio.h>
#include <string.h>

#include "gw_melsec.h"

static void put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

size_t mc_request(uint8_t *buf, size_t cap, const mc_route *r, uint16_t serial, uint16_t timer, uint16_t cmd,
                  uint16_t sub, const uint8_t *data, size_t dlen) {
    size_t head = r->frame4e ? MC_HDR_4E : MC_HDR_3E, n = head + 6 + dlen;
    if (n > cap || 6 + dlen > 0xFFFF) return 0;
    size_t k = 0;
    buf[k++] = r->frame4e ? 0x54 : 0x50;
    buf[k++] = 0x00;
    if (r->frame4e) {
        put16(buf + k, serial);
        buf[k + 2] = buf[k + 3] = 0;
        k += 4;
    }
    buf[k++] = r->network;
    buf[k++] = r->pc;
    put16(buf + k, r->module_io);
    k += 2;
    buf[k++] = r->module_station;
    put16(buf + k, (uint16_t)(6 + dlen)); /* the bytes after the length: timer, command, subcommand, data */
    k += 2;
    put16(buf + k, timer);
    put16(buf + k + 2, cmd);
    put16(buf + k + 4, sub);
    k += 6;
    if (dlen) memcpy(buf + k, data, dlen);
    return n;
}

uint16_t mc_subcommand(mc_series s, bool bits) { return (uint16_t)((s == MC_IQR ? 2 : 0) | (bits ? 1 : 0)); }

size_t mc_device_spec(uint8_t *p, mc_series s, uint8_t code, uint32_t number, uint16_t count) {
    size_t k = 0;
    p[k++] = (uint8_t)number;
    p[k++] = (uint8_t)(number >> 8);
    p[k++] = (uint8_t)(number >> 16);
    if (s == MC_IQR) p[k++] = (uint8_t)(number >> 24);
    p[k++] = code;
    if (s == MC_IQR) p[k++] = 0;
    put16(p + k, count);
    return k + 2;
}

size_t mc_write_data(uint8_t *p, size_t cap, mc_series s, const mc_write *w) {
    if (cap < 8 + w->len) return 0;
    size_t k = mc_device_spec(p, s, w->code, w->number, w->count);
    memcpy(p + k, w->data, w->len);
    return k + w->len;
}

const char *mc_response_header(const uint8_t *h, bool frame4e, uint16_t *serial, size_t *len) {
    if (h[0] != (frame4e ? 0xD4 : 0xD0) || h[1] != 0) {
        if ((h[0] == 0xD0 || h[0] == 0xD4) && h[1] == 0)
            return frame4e ? "the PLC answered with a 3E frame; set frame to 3e" : "the PLC answered with a 4E frame; set frame to 4e";
        return "the PLC answered with something that is not an MC protocol binary response (check that the port "
               "is set to binary, not ASCII)";
    }
    *serial = frame4e ? get16(h + 2) : 0;
    size_t l = get16(h + (frame4e ? 11 : 7));
    if (l < 2 || l > 2 + MC_MAX_DATA) return "the PLC sent an MC response with an invalid length";
    *len = l;
    return NULL;
}

bool mc_parse_response(const uint8_t *buf, size_t n, bool frame4e, mc_response *out) {
    memset(out, 0, sizeof *out);
    size_t head = frame4e ? MC_HDR_4E : MC_HDR_3E, len;
    if (n < head + 2) return false;
    if (mc_response_header(buf, frame4e, &out->serial, &len) || n != head + len) return false;
    out->end = get16(buf + head);
    out->data = buf + head + 2;
    out->len = len - 2;
    if (out->end && out->len >= 9) { /* error information: route of the station, command, subcommand */
        out->err_cmd = get16(out->data + 5);
        out->err_sub = get16(out->data + 7);
    }
    return true;
}

const char *mc_end_text(uint16_t end) {
    static const struct {
        uint16_t code;
        const char *text;
    } T[] = {
        {0x0000, "normal completion"},
        {0x0055, "writing during RUN is not allowed (enable it in the PLC's parameters)"},
        {0xC050, "ASCII data that cannot be converted to binary (the port expects ASCII)"},
        {0xC051, "too many points"},
        {0xC052, "too many points"},
        {0xC053, "too many points"},
        {0xC054, "too many points"},
        {0xC056, "the request runs past the last device number"},
        {0xC057, "the request data length does not match"},
        {0xC058, "the request data length does not match after ASCII conversion"},
        {0xC059, "the command or subcommand is not supported (check the series setting)"},
        {0xC05A, "the device cannot be read or written"},
        {0xC05B, "the device cannot be read or written"},
        {0xC05C, "the request is invalid (e.g. a bit access to a word device)"},
        {0xC05D, "monitor registration missing"},
        {0xC05F, "the request cannot be executed for the target CPU"},
        {0xC060, "the request is invalid (bit data)"},
        {0xC061, "the request data length does not match the number of points"},
        {0xC06F, "the PLC expects the other data code (binary or ASCII)"},
        {0xC070, "device memory extension is not possible for the target station"},
        {0xC0B5, "data the CPU cannot handle"},
        {0xC200, "remote password error"},
        {0xC201, "the port is locked by a remote password"},
        {0xC204, "another device holds the remote password unlock"},
    };
    for (size_t i = 0; i < sizeof T / sizeof *T; i++)
        if (T[i].code == end) return T[i].text;
    if (end >= 0x4000 && end <= 0x4FFF) return "error detected by the CPU (see the CPU's error codes)";
    return "unknown end code";
}

bool mc_cpu_model(const mc_response *r, char model[17]) {
    model[0] = 0;
    if (r->len < 16) return false;
    size_t k = 0;
    for (size_t i = 0; i < 16; i++) model[k++] = r->data[i] >= 0x20 && r->data[i] < 0x7F ? (char)r->data[i] : ' ';
    while (k && model[k - 1] == ' ') k--;
    model[k] = 0;
    return true;
}

const char *mc_mode_name(int mode) {
    switch (mode) {
    case 0: return "RUN";
    case 1: return "STEP-RUN";
    case 2: return "STOP";
    case 3: return "PAUSE";
    default: return "unknown";
    }
}
