/* EtherNet/IP and CIP codec for Logix tag services. See gw_cip.h and the design of the
 * OpenSpec change add-ethernetip-connector. */
#define _GNU_SOURCE
#include "gw_cip.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

/* ------------------------------------------------------------------ little-endian */

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static void wr32(uint8_t *p, uint32_t v) {
    wr16(p, (uint16_t)v);
    wr16(p + 2, (uint16_t)(v >> 16));
}
static void wr64(uint8_t *p, uint64_t v) {
    wr32(p, (uint32_t)v);
    wr32(p + 4, (uint32_t)(v >> 32));
}

static bool fail(char **why, char *msg) {
    *why = msg;
    return false;
}

/* ------------------------------------------------------------------ types */

static const struct {
    const char *name;
    uint16_t code;
    int size;
} TYPES[] = {
    {"BOOL", CIP_BOOL, 1},   {"SINT", CIP_SINT, 1},   {"INT", CIP_INT, 2},     {"DINT", CIP_DINT, 4},
    {"LINT", CIP_LINT, 8},   {"USINT", CIP_USINT, 1}, {"UINT", CIP_UINT, 2},   {"UDINT", CIP_UDINT, 4},
    {"ULINT", CIP_ULINT, 8}, {"REAL", CIP_REAL, 4},   {"LREAL", CIP_LREAL, 8}, {"DWORD", CIP_DWORD, 4},
    {"STRING", CIP_TYPE_STRING, 0},
};
#define NTYPES (sizeof TYPES / sizeof TYPES[0])

uint16_t cip_type_parse(const char *name) {
    for (size_t i = 0; i < NTYPES; i++)
        if (!strcasecmp(name, TYPES[i].name)) return TYPES[i].code;
    return 0;
}

const char *cip_type_name(uint16_t type) {
    for (size_t i = 0; i < NTYPES; i++)
        if (TYPES[i].code == type) return TYPES[i].name;
    return "STRUCT";
}

int cip_type_size(uint16_t type) {
    for (size_t i = 0; i < NTYPES; i++)
        if (TYPES[i].code == type) return TYPES[i].size;
    return 0;
}

bool cip_type_integer(uint16_t type) {
    switch (type) {
    case CIP_SINT:
    case CIP_INT:
    case CIP_DINT:
    case CIP_LINT:
    case CIP_USINT:
    case CIP_UINT:
    case CIP_UDINT:
    case CIP_ULINT:
    case CIP_DWORD: return true;
    default: return false;
    }
}

/* ------------------------------------------------------------------ addresses */

#define SYNTAX "expected <tag>[.<member>][[<index>]][.<bit>][{<count>}][:<type>], e.g. Speed, Line.Motor[2].Amps, Program:Main.Count"

static bool name_char(char c) { return isalnum((unsigned char)c) || c == '_'; }

/* Appends a symbol segment. */
static bool add_symbol(cip_addr *a, const char *s, size_t n) {
    size_t need = 2 + n + (n & 1);
    if (n == 0 || n > 255 || a->eplen + need > CIP_MAX_EPATH) return false;
    a->epath[a->eplen++] = 0x91;
    a->epath[a->eplen++] = (uint8_t)n;
    memcpy(a->epath + a->eplen, s, n);
    a->eplen += n;
    if (n & 1) a->epath[a->eplen++] = 0;
    return true;
}

static bool add_element(cip_addr *a, uint32_t i) {
    size_t need = i <= 0xFF ? 2 : i <= 0xFFFF ? 4 : 6;
    if (a->eplen + need > CIP_MAX_EPATH) return false;
    uint8_t *p = a->epath + a->eplen;
    if (i <= 0xFF) {
        p[0] = 0x28;
        p[1] = (uint8_t)i;
    } else if (i <= 0xFFFF) {
        p[0] = 0x29;
        p[1] = 0;
        wr16(p + 2, (uint16_t)i);
    } else {
        p[0] = 0x2A;
        p[1] = 0;
        wr32(p + 2, i);
    }
    a->eplen += need;
    return true;
}

static bool all_digits(const char *s, size_t n) {
    if (!n) return false;
    for (size_t i = 0; i < n; i++)
        if (!isdigit((unsigned char)s[i])) return false;
    return true;
}

bool cip_parse_address(const char *address, cip_addr *out, char **why) {
    memset(out, 0, sizeof *out);
    out->bit = -1;
    out->count = 1;
    *why = NULL;
    if (!address || !*address) return fail(why, gw_printf("empty address; " SYNTAX));
    size_t len = strlen(address);
    if (len > 512) return fail(why, gw_printf("the address is longer than 512 characters"));
    char *s = strndup(address, len);
    char *end = s + len;
    /* the type suffix: after the last ':' unless that ':' is the one of "Program:" */
    char *colon = strrchr(s, ':');
    bool program = !strncasecmp(s, "Program:", 8);
    if (colon && !(program && colon == s + 7)) {
        uint16_t t = cip_type_parse(colon + 1);
        if (!t || t == CIP_DWORD) {
            bool ok = fail(why, gw_printf("unknown type '%s' (use BOOL, SINT, INT, DINT, LINT, USINT, UINT, UDINT, ULINT, "
                                          "REAL, LREAL or STRING)",
                                          colon + 1));
            free(s);
            return ok;
        }
        out->type = t;
        *colon = 0;
        end = colon;
    }
    /* the element count */
    if (end > s && end[-1] == '}') {
        char *open = memrchr(s, '{', (size_t)(end - s));
        if (!open || !all_digits(open + 1, (size_t)(end - 1 - open - 1))) {
            free(s);
            return fail(why, gw_printf("'%s': the element count is {<n>}, e.g. Speeds[0]{10}", address));
        }
        long n = strtol(open + 1, NULL, 10);
        if (n < 1 || n > CIP_MAX_ELEMENTS || end - 1 - open - 1 > 6) {
            free(s);
            return fail(why, gw_printf("'%s': the element count is 1 to %d", address, CIP_MAX_ELEMENTS));
        }
        out->count = (int)n;
        out->has_count = true;
        *open = 0;
        end = open;
    }
    char *p = s;
    if (program) {
        /* "Program:<name>" is one symbol */
        char *q = s + 8;
        while (q < end && name_char(*q)) q++;
        if (q == s + 8 || !add_symbol(out, s, (size_t)(q - s))) {
            free(s);
            return fail(why, gw_printf("'%s': a program-scoped tag is Program:<program>.<tag>", address));
        }
        if (q >= end || *q != '.') {
            free(s);
            return fail(why, gw_printf("'%s': a program-scoped tag is Program:<program>.<tag>", address));
        }
        out->program = true;
        p = q + 1;
    }
    bool first = true, indexed_last = false;
    while (p < end) {
        char *q = p;
        while (q < end && name_char(*q)) q++;
        size_t n = (size_t)(q - p);
        if (!n) {
            bool ok = fail(why, gw_printf("'%s': a name is missing at position %d; " SYNTAX, address, (int)(p - s) + 1));
            free(s);
            return ok;
        }
        if (all_digits(p, n)) {
            /* a bit: the last member of all */
            long b = strtol(p, NULL, 10);
            if (first || q != end || n > 2 || b > 63) {
                bool ok = fail(why, first ? gw_printf("'%s': a tag name starts with a letter or _", address)
                                          : q != end ? gw_printf("'%s': a bit number must come last", address)
                                                     : gw_printf("'%s': the bit is 0 to 63", address));
                free(s);
                return ok;
            }
            out->bit = (int)b;
            p = q;
            break;
        }
        if (isdigit((unsigned char)*p) || n > 40) {
            bool ok = fail(why, gw_printf("'%s': '%.*s' is not a tag or member name (a letter or _ first, at most 40 "
                                          "characters)",
                                          address, (int)(n > 40 ? 40 : n), p));
            free(s);
            return ok;
        }
        if (!add_symbol(out, p, n)) {
            free(s);
            return fail(why, gw_printf("'%s': the tag path is too long", address));
        }
        first = false;
        indexed_last = false;
        p = q;
        if (p < end && *p == '[') {
            int dims = 0;
            p++;
            for (;;) {
                char *e;
                if (!isdigit((unsigned char)*p)) {
                    free(s);
                    return fail(why, gw_printf("'%s': an index is a number, e.g. Speeds[3] or Grid[1,2]", address));
                }
                unsigned long long v = strtoull(p, &e, 10);
                if (v > 0xFFFFFFFFull || e - p > 10) {
                    free(s);
                    return fail(why, gw_printf("'%s': an index is at most 4294967295", address));
                }
                if (++dims > 3 || !add_element(out, (uint32_t)v)) {
                    free(s);
                    return fail(why, gw_printf("'%s': at most three indexes", address));
                }
                p = e;
                if (p < end && *p == ',') {
                    p++;
                    continue;
                }
                if (p < end && *p == ']') {
                    p++;
                    break;
                }
                free(s);
                return fail(why, gw_printf("'%s': an index ends with ]", address));
            }
            indexed_last = true;
        }
        if (p == end) break;
        if (*p != '.') {
            bool ok = fail(why, gw_printf("'%s': unexpected '%c'; " SYNTAX, address, *p));
            free(s);
            return ok;
        }
        p++;
        if (p == end) {
            free(s);
            return fail(why, gw_printf("'%s': a member name is missing after '.'", address));
        }
    }
    (void)indexed_last;
    free(s);
    if (out->bit >= 0 && out->has_count) return fail(why, gw_printf("'%s': a bit cannot have an element count", address));
    if (out->bit >= 0 && out->type && !cip_type_integer(out->type))
        return fail(why, gw_printf("'%s': a bit needs an integer type", address));
    return true;
}

bool cip_parse_route(const char *route, uint8_t *out, size_t cap, size_t *len, char **why) {
    *len = 0;
    *why = NULL;
    if (!route) return true;
    while (isspace((unsigned char)*route)) route++;
    if (!*route) return true;
    char *copy = strdup(route), *save = NULL;
    int n = 0;
    long port = 0;
    for (char *tok = strtok_r(copy, ",", &save); tok; tok = strtok_r(NULL, ",", &save), n++) {
        while (isspace((unsigned char)*tok)) tok++;
        char *e = tok + strlen(tok);
        while (e > tok && isspace((unsigned char)e[-1])) *--e = 0;
        if (n % 2 == 0) {
            char *x;
            port = strtol(tok, &x, 10);
            if (*x || x == tok || port < 1 || port > 14) {
                free(copy);
                return fail(why, gw_printf("path '%s': a port is a number from 1 to 14 (1 is the backplane)", route));
            }
            continue;
        }
        char *x;
        long link = strtol(tok, &x, 10);
        bool numeric = !*x && x != tok;
        size_t ll = strlen(tok);
        if (numeric && (link < 0 || link > 255)) {
            free(copy);
            return fail(why, gw_printf("path '%s': a link address is 0 to 255 or an IPv4 address", route));
        }
        if (!numeric) {
            unsigned a, b, c, d;
            char tail;
            if (sscanf(tok, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) != 4 || a > 255 || b > 255 || c > 255 || d > 255 ||
                ll > 15) {
                char *msg = gw_printf("path '%s': '%s' is not a link address (0 to 255 or an IPv4 address)", route, tok);
                free(copy); /* tok points into copy */
                return fail(why, msg);
            }
        }
        size_t need = numeric ? 2 : 2 + ll + (ll & 1);
        if (*len + need > cap) {
            free(copy);
            return fail(why, gw_printf("path '%s' is too long", route));
        }
        if (numeric) {
            out[(*len)++] = (uint8_t)port;
            out[(*len)++] = (uint8_t)link;
        } else {
            out[(*len)++] = (uint8_t)(port | 0x10);
            out[(*len)++] = (uint8_t)ll;
            memcpy(out + *len, tok, ll);
            *len += ll;
            if (ll & 1) out[(*len)++] = 0;
        }
    }
    free(copy);
    if (n % 2) return fail(why, gw_printf("path '%s': ports and links come in pairs, e.g. 1,0", route));
    return true;
}

/* ------------------------------------------------------------------ framing */

size_t cip_encap_build(uint8_t *buf, size_t cap, uint16_t command, uint32_t session, uint64_t context,
                       const uint8_t *data, size_t len) {
    if (len > 0xFFFF || cap < CIP_ENCAP_HDR + len) return 0;
    wr16(buf, command);
    wr16(buf + 2, (uint16_t)len);
    wr32(buf + 4, session);
    wr32(buf + 8, 0);
    wr64(buf + 12, context);
    wr32(buf + 20, 0);
    if (len) memcpy(buf + CIP_ENCAP_HDR, data, len);
    return CIP_ENCAP_HDR + len;
}

const char *cip_encap_parse(const uint8_t h[CIP_ENCAP_HDR], cip_encap *out) {
    out->command = rd16(h);
    out->length = rd16(h + 2);
    out->session = rd32(h + 4);
    out->status = rd32(h + 8);
    out->context = rd64(h + 12);
    if (out->length > CIP_MAX_FRAME) return "an EtherNet/IP reply longer than the connector accepts";
    if (out->command != CIP_REGISTER_SESSION && out->command != CIP_UNREGISTER_SESSION &&
        out->command != CIP_SEND_RR_DATA && out->command != 0x0063 && out->command != 0x0004 &&
        out->command != 0x0070 && out->command != 0x0000)
        return "an unknown EtherNet/IP command";
    return NULL;
}

const char *cip_encap_status_text(uint32_t status) {
    switch (status) {
    case 0x0000: return "success";
    case 0x0001: return "invalid or unsupported command";
    case 0x0002: return "insufficient memory in the target";
    case 0x0003: return "poorly formed or incorrect data";
    case 0x0064: return "invalid session handle";
    case 0x0065: return "invalid length";
    case 0x0069: return "unsupported protocol version";
    default: return "unknown encapsulation status";
    }
}

size_t cip_rr_build(uint8_t *buf, size_t cap, uint16_t timeout_s, const uint8_t *msg, size_t len) {
    if (len > 0xFFFF || cap < 16 + len) return 0;
    wr32(buf, 0); /* interface handle */
    wr16(buf + 4, timeout_s);
    wr16(buf + 6, 2);      /* items */
    wr16(buf + 8, 0);      /* null address item */
    wr16(buf + 10, 0);
    wr16(buf + 12, 0xB2);  /* unconnected data item */
    wr16(buf + 14, (uint16_t)len);
    memcpy(buf + 16, msg, len);
    return 16 + len;
}

const char *cip_rr_parse(const uint8_t *data, size_t n, const uint8_t **msg, size_t *len) {
    if (n < 8) return "a SendRRData reply shorter than its header";
    uint16_t items = rd16(data + 6);
    if (items < 2 || items > 4) return "a SendRRData reply with an unexpected item count";
    size_t off = 8;
    for (uint16_t i = 0; i < items; i++) {
        if (off + 4 > n) return "a SendRRData item cut off";
        uint16_t type = rd16(data + off), ilen = rd16(data + off + 2);
        off += 4;
        if (ilen > n - off) return "a SendRRData item longer than the reply";
        if (type == 0xB2) {
            *msg = data + off;
            *len = ilen;
            return NULL;
        }
        off += ilen;
    }
    return "a SendRRData reply without unconnected data";
}

size_t cip_request(uint8_t *buf, size_t cap, uint8_t service, const uint8_t *path, size_t plen, const uint8_t *data,
                   size_t dlen) {
    if ((plen & 1) || plen > 510 || cap < 2 + plen + dlen) return 0;
    buf[0] = service;
    buf[1] = (uint8_t)(plen / 2);
    memcpy(buf + 2, path, plen);
    if (dlen) memcpy(buf + 2 + plen, data, dlen);
    return 2 + plen + dlen;
}

size_t cip_logical_path(uint8_t out[12], uint16_t cls, uint32_t instance, int attribute) {
    size_t n = 0;
    if (cls <= 0xFF) {
        out[n++] = 0x20;
        out[n++] = (uint8_t)cls;
    } else {
        out[n++] = 0x21;
        out[n++] = 0;
        wr16(out + n, cls);
        n += 2;
    }
    if (instance <= 0xFF) {
        out[n++] = 0x24;
        out[n++] = (uint8_t)instance;
    } else if (instance <= 0xFFFF) {
        out[n++] = 0x25;
        out[n++] = 0;
        wr16(out + n, (uint16_t)instance);
        n += 2;
    } else {
        out[n++] = 0x26;
        out[n++] = 0;
        wr32(out + n, instance);
        n += 4;
    }
    if (attribute >= 0 && n + 2 <= 12) {
        out[n++] = 0x30;
        out[n++] = (uint8_t)attribute;
    }
    return n;
}

size_t cip_unconnected_send(uint8_t *buf, size_t cap, const uint8_t *req, size_t len, const uint8_t *route,
                            size_t rlen) {
    size_t need = 10 + len + (len & 1) + 2 + rlen;
    if (len > 0xFFFF || rlen > 510 || (rlen & 1) || cap < need) return 0;
    size_t n = 0;
    buf[n++] = CIP_UNCONNECTED_SEND;
    buf[n++] = 2; /* path: class 6, instance 1 */
    buf[n++] = 0x20;
    buf[n++] = 0x06;
    buf[n++] = 0x24;
    buf[n++] = 0x01;
    buf[n++] = 0x0A; /* priority / time tick */
    buf[n++] = 0x05; /* timeout ticks */
    wr16(buf + n, (uint16_t)len);
    n += 2;
    memcpy(buf + n, req, len);
    n += len;
    if (len & 1) buf[n++] = 0;
    buf[n++] = (uint8_t)(rlen / 2);
    buf[n++] = 0;
    memcpy(buf + n, route, rlen);
    return n + rlen;
}

bool cip_parse_reply(const uint8_t *buf, size_t n, cip_reply *out) {
    memset(out, 0, sizeof *out);
    if (n < 4 || !(buf[0] & 0x80)) return false;
    out->service = buf[0] & 0x7F;
    out->status = buf[2];
    size_t ext = (size_t)buf[3] * 2;
    if (4 + ext > n) return false;
    if (ext >= 2) out->ext = rd16(buf + 4);
    out->data = buf + 4 + ext;
    out->len = n - 4 - ext;
    return true;
}

const char *cip_status_text(uint8_t status, uint16_t ext) {
    switch (status) {
    case 0x00: return "success";
    case 0x01:
        switch (ext) {
        case 0x0100: return "connection in use";
        case 0x0204: return "unconnected message timeout (check the path)";
        case 0x0205: return "unconnected send parameter error";
        case 0x0206: return "message too large";
        case 0x0311: return "port not available (check the path)";
        case 0x0312: return "link address not available (check the path)";
        case 0x0315: return "invalid segment in the path";
        default: return "connection failure";
        }
    case 0x02: return "resource unavailable";
    case 0x03: return "invalid parameter value";
    case 0x04: return "path segment error (no such tag or member)";
    case 0x05: return "path destination unknown (no such tag or member)";
    case 0x06: return "partial transfer";
    case 0x08: return "service not supported";
    case 0x09: return "invalid attribute value";
    case 0x0A: return "attribute list error";
    case 0x0C: return "object state conflict";
    case 0x0E: return "attribute not settable";
    case 0x0F: return "privilege violation";
    case 0x10: return "device state conflict (the controller's mode does not allow it)";
    case 0x11: return "reply data too large";
    case 0x13: return "not enough data";
    case 0x14: return "attribute not supported";
    case 0x15: return "too much data";
    case 0x16: return "object does not exist";
    case 0x1E: return "embedded service error";
    case 0x20: return "invalid parameter";
    case 0x26: return "invalid path size";
    case 0xFF:
        switch (ext) {
        case 0x2101: return "invalid keyswitch position";
        case 0x2102: return "password invalid";
        case 0x2104: return "address out of range";
        case 0x2105: return "attempt to access beyond the end of the object";
        case 0x2106: return "data in use";
        case 0x2107: return "data type mismatch";
        default: return "general error";
        }
    default: return "unknown CIP status";
    }
}

size_t cip_msp_build(uint8_t *buf, size_t cap, const uint8_t *const *reqs, const size_t *lens, int n) {
    if (n < 1 || n > 200) return 0;
    size_t total = 6 + 2 + 2 * (size_t)n;
    for (int i = 0; i < n; i++) total += lens[i];
    if (cap < total) return 0;
    size_t o = 0;
    buf[o++] = CIP_MULTIPLE_SERVICE;
    buf[o++] = 2;
    buf[o++] = 0x20;
    buf[o++] = 0x02; /* Message Router */
    buf[o++] = 0x24;
    buf[o++] = 0x01;
    size_t base = o;
    wr16(buf + o, (uint16_t)n);
    o += 2 + 2 * (size_t)n;
    for (int i = 0; i < n; i++) {
        wr16(buf + base + 2 + 2 * (size_t)i, (uint16_t)(o - base));
        memcpy(buf + o, reqs[i], lens[i]);
        o += lens[i];
    }
    return o;
}

bool cip_msp_parse(const cip_reply *r, cip_reply *out, int n, const char **why) {
    *why = NULL;
    if (r->status != CIP_OK && r->status != CIP_EMBEDDED_ERROR) {
        *why = "the packet failed";
        return false;
    }
    if (r->len < 2 || rd16(r->data) != n || r->len < 2 + 2 * (size_t)n) {
        *why = "a Multiple Service Packet reply with the wrong number of replies";
        return false;
    }
    size_t prev = 2 + 2 * (size_t)n;
    for (int i = 0; i < n; i++) {
        size_t off = rd16(r->data + 2 + 2 * i);
        size_t next = i + 1 < n ? rd16(r->data + 2 + 2 * (i + 1)) : r->len;
        if (off < prev || next < off || next > r->len || !cip_parse_reply(r->data + off, next - off, &out[i])) {
            *why = "a malformed Multiple Service Packet reply";
            return false;
        }
        prev = next;
    }
    return true;
}

/* ------------------------------------------------------------------ identity */

static void printable(char *dst, size_t cap, const uint8_t *src, size_t n) {
    size_t j = 0;
    for (size_t i = 0; i < n && j + 1 < cap; i++) dst[j++] = src[i] >= 0x20 && src[i] < 0x7F ? (char)src[i] : '?';
    while (j && dst[j - 1] == ' ') j--;
    dst[j] = 0;
}

bool cip_identity_parse(const uint8_t *d, size_t n, cip_identity *out) {
    memset(out, 0, sizeof *out);
    if (n < 15) return false;
    out->vendor = rd16(d);
    out->device_type = rd16(d + 2);
    out->product_code = rd16(d + 4);
    out->major = d[6];
    out->minor = d[7];
    out->status = rd16(d + 8);
    out->serial = rd32(d + 10);
    size_t len = d[14];
    if (15 + len > n) return false;
    printable(out->name, sizeof out->name, d + 15, len);
    return true;
}

bool cip_major_fault(uint16_t status) { return (status & 0x0C00) != 0; }

int cip_logix_program(uint16_t vendor, uint16_t status) {
    if (vendor != 1) return -1;
    int ext = (status >> 4) & 0x0F;
    return ext == 7 ? 1 : ext == 6 ? 0 : -1;
}

/* ------------------------------------------------------------------ tag list */

int cip_symbols_parse(const uint8_t *d, size_t n, void (*cb)(void *ctx, const cip_symbol *s), void *ctx,
                      uint32_t *last, const char **why) {
    *why = NULL;
    size_t o = 0;
    int count = 0;
    while (o < n) {
        cip_symbol s;
        memset(&s, 0, sizeof s);
        if (o + 6 > n) {
            *why = "a tag list entry cut off";
            return -1;
        }
        s.instance = rd32(d + o);
        size_t len = rd16(d + o + 4);
        o += 6;
        if (len >= sizeof s.name || len == 0) {
            *why = "a tag name of an impossible length";
            return -1;
        }
        if (o + len + 2 + 12 > n) {
            *why = "a tag list entry cut off";
            return -1;
        }
        printable(s.name, sizeof s.name, d + o, len);
        o += len;
        s.type = rd16(d + o);
        for (int i = 0; i < 3; i++) s.dims[i] = rd32(d + o + 2 + 4 * i);
        o += 14;
        if (last) *last = s.instance;
        if (cb) cb(ctx, &s);
        count++;
    }
    return count;
}

bool cip_symbol_struct(uint16_t type) { return (type & 0x8000) != 0; }
bool cip_symbol_system(uint16_t type) { return (type & 0x1000) != 0; }
int cip_symbol_dims(uint16_t type) { return (type >> 13) & 3; }
uint16_t cip_symbol_template(uint16_t type) { return type & 0x0FFF; }
uint16_t cip_symbol_atomic(uint16_t type) { return type & 0x00FF; }

bool cip_symbol_user(const cip_symbol *s) {
    if (cip_symbol_system(s->type) || !strncmp(s->name, "__", 2)) return false;
    if (!strncmp(s->name, "Program:", 8)) return true;
    return strchr(s->name, ':') == NULL;
}

/* ------------------------------------------------------------------ templates */

bool cip_template_attrs(const uint8_t *d, size_t n, cip_template *t) {
    if (n < 2) return false;
    uint16_t count = rd16(d);
    size_t o = 2;
    bool got4 = false, got5 = false, got2 = false, got1 = false;
    for (uint16_t i = 0; i < count; i++) {
        if (o + 4 > n) return false;
        uint16_t id = rd16(d + o), st = rd16(d + o + 2);
        o += 4;
        if (st) return false;
        size_t sz = id == 4 || id == 5 ? 4 : 2;
        if (o + sz > n) return false;
        switch (id) {
        case 4: t->def_words = rd32(d + o), got4 = true; break;
        case 5: t->size = rd32(d + o), got5 = true; break;
        case 2: t->nmembers = rd16(d + o), got2 = true; break;
        case 1: t->handle = rd16(d + o), got1 = true; break;
        default: return false;
        }
        o += sz;
    }
    return got4 && got5 && got2 && got1 && t->size <= CIP_MAX_VALUE && t->nmembers <= 4096 &&
           t->def_words <= 0x10000;
}

static bool hidden_name(const char *n) { return !strncmp(n, "__", 2) || !strncmp(n, "ZZZZZZZZZZ", 10) || !*n; }

static void detect_string(cip_template *t) {
    int visible = 0;
    const cip_member *len = NULL, *data = NULL;
    for (int i = 0; i < t->nmembers; i++) {
        if (t->members[i].hidden) continue;
        visible++;
        if (!strcmp(t->members[i].name, "LEN")) len = &t->members[i];
        if (!strcmp(t->members[i].name, "DATA")) data = &t->members[i];
    }
    if (visible == 2 && len && data && len->type == CIP_DINT && len->offset == 0 && data->type == CIP_SINT &&
        data->info > 0 && data->offset + data->info <= t->size && len->offset + 4 <= t->size) {
        t->string = true;
        t->strmax = data->info;
        t->data_off = data->offset;
    }
}

bool cip_template_parse(const uint8_t *d, size_t n, cip_template *t, const char **why) {
    *why = NULL;
    free(t->members);
    t->members = NULL;
    size_t info = (size_t)t->nmembers * 8;
    if (info > n) {
        *why = "a template shorter than its member list";
        return false;
    }
    t->members = calloc(t->nmembers ? t->nmembers : 1, sizeof *t->members);
    for (int i = 0; i < t->nmembers; i++) {
        cip_member *m = &t->members[i];
        m->info = rd16(d + 8 * i);
        m->type = rd16(d + 8 * i + 2);
        m->offset = rd32(d + 8 * i + 4);
    }
    /* names: "TemplateName;n...\0member\0member\0" */
    size_t o = info;
    int idx = -1;
    while (o < n && idx < (int)t->nmembers) {
        const uint8_t *z = memchr(d + o, 0, n - o);
        size_t len = z ? (size_t)(z - (d + o)) : n - o;
        char name[64];
        printable(name, sizeof name, d + o, len < 63 ? len : 63);
        if (idx < 0) {
            char *semi = strchr(name, ';');
            if (semi) *semi = 0;
            snprintf(t->name, sizeof t->name, "%s", name);
        } else {
            snprintf(t->members[idx].name, sizeof t->members[idx].name, "%s", name);
        }
        idx++;
        o += len + 1;
    }
    if (!strcmp(t->name, "ASCIISTRING82")) snprintf(t->name, sizeof t->name, "STRING");
    for (int i = 0; i < t->nmembers; i++) {
        cip_member *m = &t->members[i];
        m->hidden = hidden_name(m->name);
        size_t esz = (m->type & 0x8000) ? 0 : (size_t)cip_type_size(m->type);
        size_t cnt = m->type == CIP_BOOL ? 1 : m->info ? m->info : 1;
        if (m->type == CIP_BOOL && m->info > 7 && !m->hidden) {
            /* a BOOL member names a bit of the byte at its offset */
            *why = "a template BOOL member with a bit number beyond 7";
            return false;
        }
        if (m->offset > t->size || (esz && esz * cnt > t->size - m->offset)) {
            *why = "a template member outside the structure";
            return false;
        }
    }
    detect_string(t);
    return true;
}

void cip_template_free(cip_template *t) {
    free(t->members);
    t->members = NULL;
}

void cip_template_string(cip_template *t) {
    cip_template_free(t);
    memset(t, 0, sizeof *t);
    t->handle = CIP_STRING_HANDLE;
    t->size = 88;
    t->nmembers = 2;
    snprintf(t->name, sizeof t->name, "STRING");
    t->members = calloc(2, sizeof *t->members);
    snprintf(t->members[0].name, sizeof t->members[0].name, "LEN");
    t->members[0].type = CIP_DINT;
    snprintf(t->members[1].name, sizeof t->members[1].name, "DATA");
    t->members[1].type = CIP_SINT;
    t->members[1].info = 82;
    t->members[1].offset = 4;
    t->string = true;
    t->strmax = 82;
    t->data_off = 4;
}

/* ------------------------------------------------------------------ values */

static cJSON *atomic(uint16_t type, const uint8_t *p) {
    switch (type) {
    case CIP_BOOL: return cJSON_CreateBool(p[0] != 0);
    case CIP_SINT: return cJSON_CreateNumber((int8_t)p[0]);
    case CIP_USINT: return cJSON_CreateNumber(p[0]);
    case CIP_INT: return cJSON_CreateNumber((int16_t)rd16(p));
    case CIP_UINT: return cJSON_CreateNumber(rd16(p));
    case CIP_DINT: return cJSON_CreateNumber((int32_t)rd32(p));
    case CIP_UDINT:
    case CIP_DWORD: return cJSON_CreateNumber(rd32(p));
    case CIP_LINT: return cJSON_CreateNumber((double)(int64_t)rd64(p));
    case CIP_ULINT: return cJSON_CreateNumber((double)rd64(p));
    case CIP_REAL: {
        uint32_t u = rd32(p);
        float f;
        memcpy(&f, &u, sizeof f);
        return gw_json_float(f);
    }
    case CIP_LREAL: {
        uint64_t u = rd64(p);
        double f;
        memcpy(&f, &u, sizeof f);
        return isfinite(f) ? cJSON_CreateNumber(f) : cJSON_CreateNull();
    }
    default: return cJSON_CreateNull();
    }
}

static cJSON *decode_struct(const cip_template *t, const uint8_t *p, size_t n, cip_tpl_lookup lookup, void *ctx,
                            int depth, char **why);

static cJSON *string_value(const cip_template *t, const uint8_t *p, size_t n, char **why) {
    if (n < t->size || t->data_off + t->strmax > n) {
        *why = gw_printf("%s: the data is shorter than the string structure", t->name);
        return NULL;
    }
    uint32_t len = rd32(p); /* LEN: a DINT at offset 0 */
    if (len > t->strmax) len = t->strmax;
    char *s = malloc(len + 1);
    for (uint32_t i = 0; i < len; i++) {
        uint8_t c = p[t->data_off + i];
        s[i] = c >= 0x20 && c < 0x7F ? (char)c : '?';
    }
    s[len] = 0;
    cJSON *v = cJSON_CreateString(s);
    free(s);
    return v;
}

static cJSON *member_value(const cip_member *m, const uint8_t *p, size_t n, cip_tpl_lookup lookup, void *ctx,
                           int depth, char **why) {
    if (m->type == CIP_BOOL) {
        if (m->offset >= n) goto short_data;
        return cJSON_CreateBool((p[m->offset] >> (m->info & 7)) & 1);
    }
    size_t cnt = m->info ? m->info : 1;
    const cip_template *sub = NULL;
    size_t esz;
    if (m->type & 0x8000) {
        sub = lookup ? lookup(ctx, false, m->type & 0x0FFF) : NULL;
        if (!sub) {
            *why = gw_printf("no template for structure %u", m->type & 0x0FFF);
            return NULL;
        }
        esz = sub->size;
    } else {
        esz = (size_t)cip_type_size(m->type);
        if (!esz) return cJSON_CreateNull(); /* a type the connector does not know */
    }
    if (m->offset > n || esz * cnt > n - m->offset) goto short_data;
    cJSON *arr = m->info ? cJSON_CreateArray() : NULL;
    for (size_t i = 0; i < cnt; i++) {
        const uint8_t *q = p + m->offset + i * esz;
        cJSON *v = sub ? decode_struct(sub, q, esz, lookup, ctx, depth + 1, why) : atomic(m->type, q);
        if (!v) {
            cJSON_Delete(arr);
            return NULL;
        }
        if (!arr) return v;
        cJSON_AddItemToArray(arr, v);
    }
    return arr;
short_data:
    *why = gw_printf("member %s lies outside the data", m->name);
    return NULL;
}

static cJSON *decode_struct(const cip_template *t, const uint8_t *p, size_t n, cip_tpl_lookup lookup, void *ctx,
                            int depth, char **why) {
    if (depth > CIP_MAX_DEPTH) {
        *why = gw_printf("structures nested deeper than %d", CIP_MAX_DEPTH);
        return NULL;
    }
    if (t->string) return string_value(t, p, n, why);
    if (n < t->size) {
        *why = gw_printf("%s: the data is shorter than the structure (template does not match the data)", t->name);
        return NULL;
    }
    cJSON *o = cJSON_CreateObject();
    for (int i = 0; i < t->nmembers; i++) {
        const cip_member *m = &t->members[i];
        if (m->hidden) continue;
        cJSON *v = member_value(m, p, t->size, lookup, ctx, depth, why);
        if (!v) {
            cJSON_Delete(o);
            return NULL;
        }
        cJSON_AddItemToObject(o, m->name, v);
    }
    return o;
}

cJSON *cip_decode(const uint8_t *d, size_t n, int count, bool as_array, int bit, cip_tpl_lookup lookup, void *ctx,
                  uint16_t *type, uint16_t *handle, char **why) {
    *why = NULL;
    *type = 0;
    *handle = 0;
    if (n < 2) {
        *why = gw_printf("a Read Tag reply without a type");
        return NULL;
    }
    uint16_t t = rd16(d);
    size_t o = 2;
    const cip_template *tpl = NULL;
    size_t esz;
    if (t == CIP_STRUCT) {
        if (n < 4) {
            *why = gw_printf("a structure reply without its handle");
            return NULL;
        }
        *handle = rd16(d + 2);
        o = 4;
        tpl = lookup ? lookup(ctx, true, *handle) : NULL;
        if (!tpl) {
            *why = gw_printf("no template for the structure with handle 0x%04X", *handle);
            return NULL;
        }
        esz = tpl->size;
    } else {
        esz = (size_t)cip_type_size(t);
        if (!esz || t == CIP_TYPE_STRING) {
            *why = gw_printf("unsupported data type 0x%04X", t);
            return NULL;
        }
    }
    *type = t;
    if (count < 1) count = 1;
    if (!esz || (n - o) / esz < (size_t)count) {
        *why = gw_printf("the reply holds %zu bytes, %d %s need %zu", n - o, count, count == 1 ? "value" : "values",
                         esz * (size_t)count);
        return NULL;
    }
    if (bit >= 0) {
        if (!cip_type_integer(t) || (size_t)bit >= esz * 8) {
            *why = gw_printf("bit %d of a %s", bit, cip_type_name(t));
            return NULL;
        }
        uint64_t u = 0;
        for (size_t i = 0; i < esz; i++) u |= (uint64_t)d[o + i] << (8 * i);
        return cJSON_CreateBool((u >> bit) & 1);
    }
    cJSON *arr = as_array ? cJSON_CreateArray() : NULL;
    for (int i = 0; i < count; i++) {
        const uint8_t *p = d + o + (size_t)i * esz;
        cJSON *v = tpl ? decode_struct(tpl, p, esz, lookup, ctx, 0, why) : atomic(t, p);
        if (!v) {
            cJSON_Delete(arr);
            return NULL;
        }
        if (!arr) return v;
        cJSON_AddItemToArray(arr, v);
    }
    return arr;
}

static bool bad_value(gw_err *err, const char *why) { return gw_fail(err, "invalid_request", 422, "%s", why); }

static bool encode_atomic(uint16_t type, const cJSON *v, uint8_t *p, gw_err *err) {
    double d;
    if (cJSON_IsBool(v)) d = cJSON_IsTrue(v) ? 1 : 0;
    else if (cJSON_IsNumber(v)) d = v->valuedouble;
    else return gw_fail(err, "invalid_request", 422, "a %s value is a number%s", cip_type_name(type),
                        type == CIP_BOOL ? " or a boolean" : "");
    if (type == CIP_BOOL) {
        if (d != 0 && d != 1) return bad_value(err, "a BOOL value is true, false, 0 or 1");
        p[0] = d ? 1 : 0;
        return true;
    }
    if (type == CIP_REAL) {
        if (isfinite(d) && fabs(d) > 3.4028234663852886e38) return bad_value(err, "out of range for REAL");
        float f = (float)d;
        uint32_t u;
        memcpy(&u, &f, sizeof u);
        wr32(p, u);
        return true;
    }
    if (type == CIP_LREAL) {
        uint64_t u;
        memcpy(&u, &d, sizeof u);
        wr64(p, u);
        return true;
    }
    if (!isfinite(d) || d != floor(d))
        return gw_fail(err, "invalid_request", 422, "a %s value is an integer", cip_type_name(type));
    double lo, hi;
    switch (type) {
    case CIP_SINT: lo = -128, hi = 127; break;
    case CIP_USINT: lo = 0, hi = 255; break;
    case CIP_INT: lo = -32768, hi = 32767; break;
    case CIP_UINT: lo = 0, hi = 65535; break;
    case CIP_DINT: lo = -2147483648.0, hi = 2147483647.0; break;
    case CIP_UDINT:
    case CIP_DWORD: lo = 0, hi = 4294967295.0; break;
    case CIP_LINT: lo = -9223372036854775808.0, hi = 9223372036854774784.0; break;
    case CIP_ULINT: lo = 0, hi = 18446744073709549568.0; break;
    default: return gw_fail(err, "invalid_request", 422, "cannot write a value of type 0x%04X", type);
    }
    if (d < lo || d > hi) return gw_fail(err, "invalid_request", 422, "%.17g is out of range for %s", d, cip_type_name(type));
    uint64_t u = d < 0 ? (uint64_t)(int64_t)d : (uint64_t)d;
    int sz = cip_type_size(type);
    for (int i = 0; i < sz; i++) p[i] = (uint8_t)(u >> (8 * i));
    return true;
}

bool cip_encode(uint16_t type, uint16_t handle, const cip_template *tpl, int count, bool as_array, const cJSON *v,
                uint8_t *out, size_t cap, size_t *len, gw_err *err) {
    *len = 0;
    if (count < 1) count = 1;
    size_t o = 0;
    if (type == CIP_STRUCT) {
        if (!tpl || !tpl->string)
            return bad_value(err, "structures are written member by member (address a member, e.g. Motor.Speed)");
        if (as_array || count != 1) return bad_value(err, "arrays of strings are written element by element");
        if (!cJSON_IsString(v)) return bad_value(err, "a string value is a JSON string");
        size_t sl = strlen(v->valuestring);
        if (sl > tpl->strmax) return gw_fail(err, "invalid_request", 422, "the string is longer than %u characters", tpl->strmax);
        for (size_t i = 0; i < sl; i++) {
            unsigned char ch = (unsigned char)v->valuestring[i];
            if (ch < 0x20 || ch > 0x7E) /* reads show other bytes as '?' */
                return bad_value(err, "a STRING holds printable ASCII characters (0x20 to 0x7E)");
        }
        if (cap < 8 + tpl->size) return bad_value(err, "the string structure is too large to write");
        wr16(out, CIP_STRUCT);
        wr16(out + 2, handle);
        wr16(out + 4, 1);
        o = 6;
        memset(out + o, 0, tpl->size);
        wr32(out + o, (uint32_t)sl);
        memcpy(out + o + tpl->data_off, v->valuestring, sl);
        *len = o + tpl->size;
        return true;
    }
    int sz = cip_type_size(type);
    if (!sz || type == CIP_TYPE_STRING) return gw_fail(err, "invalid_request", 422, "cannot write a value of type 0x%04X", type);
    if (as_array) {
        if (!cJSON_IsArray(v) || cJSON_GetArraySize(v) != count)
            return gw_fail(err, "invalid_request", 422, "expected an array of %d values", count);
    } else if (cJSON_IsArray(v) || count != 1) {
        return bad_value(err, "expected a single value");
    }
    if (cap < 4 + (size_t)sz * (size_t)count) return bad_value(err, "the value is too large to write in one request");
    wr16(out, type);
    wr16(out + 2, (uint16_t)count);
    o = 4;
    if (as_array) {
        const cJSON *e;
        cJSON_ArrayForEach(e, v) {
            if (!encode_atomic(type, e, out + o, err)) return false;
            o += (size_t)sz;
        }
    } else {
        if (!encode_atomic(type, v, out + o, err)) return false;
        o += (size_t)sz;
    }
    *len = o;
    return true;
}
