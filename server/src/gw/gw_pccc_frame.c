/* PCCC over EtherNet/IP: the frames (gw_pccc.h). EtherNet/IP encapsulation, SendRRData and
 * SendUnitData with their common packet format, Forward Open and Forward Close, Execute PCCC
 * requests and replies, and the Identity object. Every length read from a frame is checked
 * against the bytes that are there. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>

#include "gw_pccc.h"

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) | (uint32_t)rd16(p + 2) << 16; }
static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void wr32(uint8_t *p, uint32_t v) {
    wr16(p, (uint16_t)v);
    wr16(p + 2, (uint16_t)(v >> 16));
}

/* ----------------------------------------------------------- encapsulation */

size_t pc_encap_build(uint8_t *buf, size_t cap, uint16_t command, uint32_t session, uint64_t context,
                      const uint8_t *data, size_t len) {
    if (len > 0xFFFF || cap < PC_ENCAP_HDR + len) return 0;
    wr16(buf, command);
    wr16(buf + 2, (uint16_t)len);
    wr32(buf + 4, session);
    wr32(buf + 8, 0);
    wr32(buf + 12, (uint32_t)context);
    wr32(buf + 16, (uint32_t)(context >> 32));
    wr32(buf + 20, 0);
    if (len) memcpy(buf + PC_ENCAP_HDR, data, len);
    return PC_ENCAP_HDR + len;
}

const char *pc_encap_parse(const uint8_t h[PC_ENCAP_HDR], pc_encap *out) {
    out->command = rd16(h);
    out->length = rd16(h + 2);
    out->session = rd32(h + 4);
    out->status = rd32(h + 8);
    out->context = (uint64_t)rd32(h + 12) | (uint64_t)rd32(h + 16) << 32;
    if (out->length > PC_MAX_ENCAP) return "the encapsulation length is larger than any reply";
    return NULL;
}

const char *pc_encap_status_text(uint32_t status) {
    switch (status) {
    case 0x0001: return "invalid or unsupported encapsulation command";
    case 0x0002: return "the device is out of memory";
    case 0x0003: return "malformed data in the encapsulation";
    case 0x0064: return "invalid session handle";
    case 0x0065: return "invalid length";
    case 0x0069: return "unsupported encapsulation protocol version";
    default: return "encapsulation error";
    }
}

/* The common packet format: interface handle, timeout, then items. */
static size_t cpf_header(uint8_t *buf, size_t cap) {
    if (cap < 8) return 0;
    wr32(buf, 0);
    wr16(buf + 4, 0);
    wr16(buf + 6, 2);
    return 8;
}

size_t pc_rr_build(uint8_t *buf, size_t cap, const uint8_t *msg, size_t len) {
    size_t n = cpf_header(buf, cap);
    if (!n || len > 0xFFFF || cap < n + 8 + len) return 0;
    wr16(buf + n, 0x0000); /* null address item */
    wr16(buf + n + 2, 0);
    wr16(buf + n + 4, 0x00B2); /* unconnected data item */
    wr16(buf + n + 6, (uint16_t)len);
    memcpy(buf + n + 8, msg, len);
    return n + 8 + len;
}

size_t pc_unit_build(uint8_t *buf, size_t cap, uint32_t conn_id, uint16_t seq, const uint8_t *msg, size_t len) {
    size_t n = cpf_header(buf, cap);
    if (!n || len + 2 > 0xFFFF || cap < n + 16 + len) return 0;
    wr16(buf + n, 0x00A1); /* connected address item */
    wr16(buf + n + 2, 4);
    wr32(buf + n + 4, conn_id);
    wr16(buf + n + 8, 0x00B1); /* connected data item: the sequence count, then the message */
    wr16(buf + n + 10, (uint16_t)(len + 2));
    wr16(buf + n + 12, seq);
    memcpy(buf + n + 14, msg, len);
    return n + 14 + len;
}

/* Walk the items of a common packet format reply; *addr and *data point at the items' bodies. */
static const char *cpf_items(const uint8_t *d, size_t n, uint16_t *atype, const uint8_t **addr, size_t *alen,
                             uint16_t *dtype, const uint8_t **data, size_t *dlen) {
    if (n < 8) return "the reply is shorter than its packet header";
    uint16_t count = rd16(d + 6);
    if (count < 2) return "the reply has no data item";
    size_t o = 8;
    for (uint16_t i = 0; i < count && i < 8; i++) {
        if (n - o < 4) return "an item header runs past the end of the reply";
        uint16_t type = rd16(d + o), len = rd16(d + o + 2);
        o += 4;
        if (len > n - o) return "an item runs past the end of the reply";
        if (i == 0) *atype = type, *addr = d + o, *alen = len;
        else if (i == 1) *dtype = type, *data = d + o, *dlen = len;
        o += len;
    }
    return NULL;
}

const char *pc_rr_parse(const uint8_t *data, size_t n, const uint8_t **msg, size_t *len) {
    uint16_t at = 0, dt = 0;
    const uint8_t *a = NULL;
    size_t al = 0;
    const char *bad = cpf_items(data, n, &at, &a, &al, &dt, msg, len);
    if (bad) return bad;
    if (dt != 0x00B2) return "the reply carries no unconnected data item";
    return NULL;
}

const char *pc_unit_parse(const uint8_t *data, size_t n, uint32_t *conn_id, uint16_t *seq, const uint8_t **msg,
                          size_t *len) {
    uint16_t at = 0, dt = 0;
    const uint8_t *a = NULL, *d = NULL;
    size_t al = 0, dl = 0;
    const char *bad = cpf_items(data, n, &at, &a, &al, &dt, &d, &dl);
    if (bad) return bad;
    if (at != 0x00A1 || al != 4) return "the reply carries no connected address item";
    if (dt != 0x00B1 || dl < 2) return "the reply carries no connected data item";
    *conn_id = rd32(a);
    *seq = rd16(d);
    *msg = d + 2;
    *len = dl - 2;
    return NULL;
}

/* --------------------------------------------------------- Forward Open */

static const uint8_t CM_PATH[] = {0x20, 0x06, 0x24, 0x01};  /* the Connection Manager */
static const uint8_t MR_PATH[] = {0x20, 0x02, 0x24, 0x01};  /* the Message Router: the connection's end */

size_t pc_forward_open(uint8_t *buf, size_t cap, const pc_conn *c, uint32_t rpi_us, uint16_t size) {
    if (cap < 6 + 36 + sizeof MR_PATH) return 0;
    uint8_t *p = buf;
    *p++ = 0x54;
    *p++ = sizeof CM_PATH / 2;
    memcpy(p, CM_PATH, sizeof CM_PATH);
    p += sizeof CM_PATH;
    *p++ = 0x0A; /* priority and time tick */
    *p++ = 0x0E; /* timeout ticks */
    wr32(p, 0), p += 4; /* O->T connection ID: the target chooses */
    wr32(p, c->to_id), p += 4;
    wr16(p, c->serial), p += 2;
    wr16(p, c->vendor), p += 2;
    wr32(p, c->orig_serial), p += 4;
    *p++ = 3; /* timeout multiplier: x32 */
    *p++ = 0, *p++ = 0, *p++ = 0;
    uint16_t params = (uint16_t)(0x4200 | (size & 0x1FF)); /* point to point, variable size */
    wr32(p, rpi_us), p += 4;
    wr16(p, params), p += 2;
    wr32(p, rpi_us), p += 4;
    wr16(p, params), p += 2;
    *p++ = 0xA3; /* server, application triggered, class 3 */
    *p++ = sizeof MR_PATH / 2;
    memcpy(p, MR_PATH, sizeof MR_PATH);
    p += sizeof MR_PATH;
    return (size_t)(p - buf);
}

size_t pc_forward_close(uint8_t *buf, size_t cap, const pc_conn *c) {
    if (cap < 6 + 12 + 2 + sizeof MR_PATH) return 0;
    uint8_t *p = buf;
    *p++ = 0x4E;
    *p++ = sizeof CM_PATH / 2;
    memcpy(p, CM_PATH, sizeof CM_PATH);
    p += sizeof CM_PATH;
    *p++ = 0x0A;
    *p++ = 0x0E;
    wr16(p, c->serial), p += 2;
    wr16(p, c->vendor), p += 2;
    wr32(p, c->orig_serial), p += 4;
    *p++ = sizeof MR_PATH / 2;
    *p++ = 0;
    memcpy(p, MR_PATH, sizeof MR_PATH);
    p += sizeof MR_PATH;
    return (size_t)(p - buf);
}

/* The general status, the first extended status word and the reply data of a CIP reply. */
static const char *cip_reply(const uint8_t *msg, size_t n, uint8_t want, uint8_t *status, uint16_t *ext,
                             const uint8_t **data, size_t *len) {
    if (n < 4) return "the CIP reply is shorter than its header";
    if (msg[0] != (uint8_t)(want | 0x80)) return "the CIP reply is for another service";
    *status = msg[2];
    size_t words = msg[3];
    if (n - 4 < words * 2) return "the CIP reply's extended status runs past its end";
    *ext = words ? rd16(msg + 4) : 0;
    *data = msg + 4 + words * 2;
    *len = n - 4 - words * 2;
    return NULL;
}

const char *pc_forward_open_reply(const uint8_t *msg, size_t n, pc_conn *c, char *buf, size_t bn) {
    uint8_t st;
    uint16_t ext;
    const uint8_t *d;
    size_t len;
    const char *bad = cip_reply(msg, n, 0x54, &st, &ext, &d, &len);
    if (bad) return bad;
    if (st) {
        char t[120];
        snprintf(buf, bn, "the controller refused the connection: %s", pc_cip_status_text(st, ext, t, sizeof t));
        return buf;
    }
    if (len < 26) return "the reply to Forward Open is too short";
    if (rd16(d + 8) != c->serial || rd16(d + 10) != c->vendor || rd32(d + 12) != c->orig_serial)
        return "the reply to Forward Open is for another connection";
    c->ot_id = rd32(d);
    return NULL;
}

/* ----------------------------------------------------------- Execute PCCC */

size_t pc_address_fields(uint8_t *buf, size_t cap, uint8_t size, uint8_t ftype, uint16_t file, uint16_t element,
                         uint8_t sub) {
    uint8_t tmp[11];
    size_t o = 0;
    tmp[o++] = size;
    if (file > 254) tmp[o++] = 0xFF, wr16(tmp + o, file), o += 2;
    else tmp[o++] = (uint8_t)file;
    tmp[o++] = ftype;
    if (element > 254) tmp[o++] = 0xFF, wr16(tmp + o, element), o += 2;
    else tmp[o++] = (uint8_t)element;
    tmp[o++] = sub;
    if (cap < o) return 0;
    memcpy(buf, tmp, o);
    return o;
}

size_t pc_execute(uint8_t *buf, size_t cap, uint16_t vendor, uint32_t serial, uint16_t tns, uint8_t fnc,
                  const uint8_t *data, size_t len) {
    if (cap < 18 + len) return 0;
    static const uint8_t head[] = {0x4B, 0x02, 0x20, 0x67, 0x24, 0x01, 0x07};
    memcpy(buf, head, sizeof head);
    wr16(buf + 7, vendor);
    wr32(buf + 9, serial);
    buf[13] = PC_CMD;
    buf[14] = 0; /* STS */
    wr16(buf + 15, tns);
    buf[17] = fnc;
    if (len) memcpy(buf + 18, data, len);
    return 18 + len;
}

const char *pc_parse_execute_reply(const uint8_t *msg, size_t n, pc_reply *out) {
    memset(out, 0, sizeof *out);
    const uint8_t *d;
    size_t len;
    const char *bad = cip_reply(msg, n, 0x4B, &out->cip_status, &out->cip_ext, &d, &len);
    if (bad) return bad;
    if (out->cip_status) return NULL; /* no PCCC reply follows */
    if (len < 1 || d[0] < 1 || d[0] > len) return "the requestor ID of the PCCC reply runs past its end";
    size_t o = d[0];
    if (len - o < 4) return "the PCCC reply is shorter than its header";
    if (d[o] != PC_CMD_REPLY) return "the PCCC reply is not for a typed read or write";
    out->sts = d[o + 1];
    out->tns = rd16(d + o + 2);
    o += 4;
    if (out->sts == 0xF0) {
        if (len - o < 1) return "the PCCC reply's EXT STS is missing";
        out->ext_sts = d[o++];
    }
    out->data = d + o;
    out->len = len - o;
    return NULL;
}

static const char *remote_sts(uint8_t s) {
    switch (s) {
    case 0x10: return "illegal command or format (the file or element may not exist)";
    case 0x20: return "the processor has a problem and will not communicate";
    case 0x30: return "the remote node is missing, disconnected or shut down";
    case 0x40: return "a hardware fault kept the processor from completing the function";
    case 0x50: return "addressing problem or memory protect rungs";
    case 0x60: return "the function is not allowed by command protection";
    case 0x70: return "the processor is in program mode";
    case 0x80: return "compatibility mode file missing or communication zone problem";
    case 0x90: return "the remote node cannot buffer the command";
    case 0xB0: return "the remote node has a problem due to a download";
    default: return "remote error";
    }
}

static const char *ext_sts(uint8_t e) {
    static const char *const T[] = {
        "error",
        "a field has an illegal value",
        "fewer levels in the address than the minimum",
        "more levels in the address than the system supports",
        "symbol not found",
        "symbol of improper format",
        "the address does not point to something usable",
        "the file is the wrong size",
        "the situation changed since the command started",
        "the data or file is too large",
        "the transaction size plus the word address is too large",
        "access denied, improper privilege",
        "the resource is not available",
        "the resource is already available",
        "the command cannot be executed",
        "histogram overflow",
        "no access",
        "illegal data type",
        "invalid parameter or invalid data",
        "the address refers to a deleted area",
        "the command failed for an unknown reason",
        "data conversion error",
        "the scanner cannot communicate with a rack adapter",
        "type mismatch",
        "the module response was not valid",
        "duplicated label",
        "the file is open; another node owns it",
        "another node is the program owner",
        "reserved",
        "reserved",
        "data table element protection violation",
        "temporary internal problem",
    };
    return e < sizeof T / sizeof T[0] ? T[e] : "unknown extended error";
}

static const char *local_sts(uint8_t s) {
    switch (s) {
    case 0x01: return "the destination node is out of buffer space";
    case 0x02: return "delivery cannot be guaranteed";
    case 0x03: return "duplicate token holder detected";
    case 0x04: return "the local port is disconnected";
    case 0x05: return "the application layer timed out waiting for a response";
    case 0x06: return "duplicate node detected";
    case 0x07: return "the station is offline";
    case 0x08: return "hardware fault";
    default: return "local error";
    }
}

const char *pc_sts_text(uint8_t sts, uint8_t ext, char *buf, size_t n) {
    if (sts == 0xF0) snprintf(buf, n, "%s (EXT STS %02X)", ext_sts(ext), ext);
    else if (sts & 0xF0) snprintf(buf, n, "%s (STS %02X)", remote_sts(sts & 0xF0), sts);
    else snprintf(buf, n, "%s (STS %02X)", local_sts(sts & 0x0F), sts);
    return buf;
}

const char *pc_cip_status_text(uint8_t status, uint16_t ext, char *buf, size_t n) {
    const char *t;
    switch (status) {
    case 0x01:
        t = ext == 0x0100   ? "connection in use or duplicate Forward Open"
            : ext == 0x0103 ? "transport class and trigger not supported"
            : ext == 0x0106 ? "ownership conflict"
            : ext == 0x0107 ? "connection not found"
            : ext == 0x0108 ? "invalid connection type"
            : ext == 0x0109 ? "invalid connection size"
            : ext == 0x0113 ? "out of connections"
            : ext == 0x0203 ? "connection timed out"
            : ext == 0x0315 ? "invalid segment in the connection path"
                            : "connection failure";
        break;
    case 0x02: t = "resource unavailable"; break;
    case 0x04: t = "path segment error"; break;
    case 0x05: t = "path destination unknown (no PCCC object: not an SLC or MicroLogix?)"; break;
    case 0x08: t = "service not supported"; break;
    case 0x0C: t = "object state conflict"; break;
    case 0x0F: t = "privilege violation"; break;
    case 0x13: t = "not enough data"; break;
    case 0x15: t = "too much data"; break;
    case 0x26: t = "path size invalid"; break;
    default: t = "CIP error"; break;
    }
    if (ext) snprintf(buf, n, "%s (CIP status %02X, extended %04X)", t, status, ext);
    else snprintf(buf, n, "%s (CIP status %02X)", t, status);
    return buf;
}

/* ---------------------------------------------------------------- Identity */

size_t pc_identity_request(uint8_t *buf, size_t cap) {
    static const uint8_t req[] = {0x01, 0x02, 0x20, 0x01, 0x24, 0x01};
    if (cap < sizeof req) return 0;
    memcpy(buf, req, sizeof req);
    return sizeof req;
}

bool pc_identity_parse(const uint8_t *msg, size_t n, char *name, size_t cap, int *major, int *minor) {
    uint8_t st;
    uint16_t ext;
    const uint8_t *d;
    size_t len;
    if (cip_reply(msg, n, 0x01, &st, &ext, &d, &len) || st || len < 15 || !cap) return false;
    *major = d[6];
    *minor = d[7];
    size_t l = d[14];
    if (l > len - 15) l = len - 15;
    if (l >= cap) l = cap - 1;
    for (size_t i = 0; i < l; i++) name[i] = d[15 + i] >= 0x20 && d[15 + i] < 0x7F ? (char)d[15 + i] : '?';
    name[l] = 0;
    return true;
}
