/* BACnet/IP frames: BVLC (Annex J), NPDU (clause 6), APDU (clause 20.1) and the services the
 * kind uses: ReadProperty, ReadPropertyMultiple, WriteProperty, Who-Is and I-Am (gw_bacnet.h). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bacnet.h"
#include "gw_util.h"

/* ------------------------------------------------------------------ BVLC and NPDU */

size_t bn_frame(uint8_t *out, size_t cap, const bn_route *r, bool expect_reply, bool broadcast, const uint8_t *apdu,
                size_t alen) {
    size_t n = 4;
    uint8_t npdu[16];
    size_t nn = 0;
    npdu[nn++] = 0x01;
    npdu[nn++] = (uint8_t)((expect_reply ? 0x04 : 0) | (r && r->routed ? 0x20 : 0));
    if (r && r->routed) {
        uint8_t dlen = r->dlen > 8 ? 8 : r->dlen;
        npdu[nn++] = (uint8_t)(r->dnet >> 8);
        npdu[nn++] = (uint8_t)r->dnet;
        npdu[nn++] = dlen;
        memcpy(npdu + nn, r->dadr, dlen);
        nn += dlen;
        npdu[nn++] = 255; /* hop count */
    }
    size_t total = n + nn + alen;
    if (total > cap || total > 0xFFFF) return 0;
    out[0] = 0x81;
    out[1] = broadcast ? 0x0B : 0x0A;
    out[2] = (uint8_t)(total >> 8);
    out[3] = (uint8_t)total;
    memcpy(out + n, npdu, nn);
    memcpy(out + n + nn, apdu, alen);
    return total;
}

bool bn_parse_frame(const uint8_t *b, size_t n, const uint8_t **apdu, size_t *alen) {
    if (n < 4 || b[0] != 0x81) return false;
    size_t len = (size_t)b[2] << 8 | b[3];
    if (len < 4 || len > n) return false;
    size_t pos = 4;
    if (b[1] == 0x04) pos += 6; /* Forwarded-NPDU: the original B/IP address */
    else if (b[1] != 0x0A && b[1] != 0x0B) return false;
    if (pos + 2 > len || b[pos] != 0x01) return false;
    uint8_t ctl = b[pos + 1];
    pos += 2;
    if (ctl & 0x80) return false; /* a network layer message */
    if (ctl & 0x20) {             /* DNET, DLEN, DADR */
        if (pos + 3 > len) return false;
        pos += 3 + b[pos + 2];
    }
    if (ctl & 0x08) { /* SNET, SLEN, SADR: an answer through a router */
        if (pos + 3 > len) return false;
        pos += 3 + b[pos + 2];
    }
    if (ctl & 0x20) pos += 1; /* hop count */
    if (pos >= len) return false;
    *apdu = b + pos;
    *alen = len - pos;
    return true;
}

/* ------------------------------------------------------------------ APDU */

/* an application-tagged enumerated or unsigned at *pos */
static bool app_unsigned(const uint8_t *p, size_t n, size_t *pos, uint8_t num, uint64_t *v) {
    bn_tag t;
    if (*pos >= n || !bn_tag_read(p + *pos, n - *pos, &t) || t.ctx || t.num != num) return false;
    if (!bn_read_unsigned(p + *pos + t.hdr, t.len, v)) return false;
    *pos += t.hdr + t.len;
    return true;
}

static bool error_pair(const uint8_t *p, size_t n, size_t *pos, uint32_t *cls, uint32_t *code) {
    uint64_t a, b;
    if (!app_unsigned(p, n, pos, 9, &a) || !app_unsigned(p, n, pos, 9, &b)) return false;
    *cls = (uint32_t)(a > 0xFFFFFFFF ? 0xFFFFFFFF : a);
    *code = (uint32_t)(b > 0xFFFFFFFF ? 0xFFFFFFFF : b);
    return true;
}

bool bn_parse_apdu(const uint8_t *p, size_t n, bn_apdu *o) {
    memset(o, 0, sizeof *o);
    if (n < 1) return false;
    o->type = p[0] >> 4;
    size_t h;
    switch (o->type) {
    case BN_PDU_UNCONFIRMED:
        if (n < 2) return false;
        o->service = p[1];
        h = 2;
        break;
    case BN_PDU_SIMPLE_ACK:
    case BN_PDU_REJECT:
    case BN_PDU_ABORT:
        if (n < 3) return false;
        o->invoke = p[1];
        if (o->type == BN_PDU_SIMPLE_ACK) o->service = p[2];
        else o->reason = p[2];
        return true;
    case BN_PDU_COMPLEX_ACK:
        o->segmented = p[0] & 0x08;
        h = o->segmented ? 5 : 3;
        if (n < h) return false;
        o->invoke = p[1];
        o->service = p[h - 1];
        break;
    case BN_PDU_ERROR: {
        if (n < 3) return false;
        o->invoke = p[1];
        o->service = p[2];
        size_t pos = 3;
        bn_tag t;
        if (pos < n && bn_tag_read(p + pos, n - pos, &t) && t.open) pos += t.hdr; /* [0] error-type */
        if (!error_pair(p, n, &pos, &o->err_class, &o->err_code)) o->err_class = o->err_code = 0xFFFFFFFF;
        return true;
    }
    default: return o->type == BN_PDU_CONFIRMED; /* a request to us: ignored by the caller */
    }
    o->data = p + h;
    o->len = n - h;
    return true;
}

/* ------------------------------------------------------------------ requests */

void bn_confirmed_header(bn_buf *w, uint8_t invoke, uint8_t service) {
    uint8_t h[4] = {0x00, 0x05, invoke, service}; /* no segmentation accepted, up to 1476 bytes */
    bn_put(w, h, 4);
}

static void prop_ref(bn_buf *w, const bn_addr *a, uint8_t prop_tag) {
    bn_put_ctx_unsigned(w, prop_tag, a->property);
    if (a->index != BN_NO_INDEX) bn_put_ctx_unsigned(w, (uint8_t)(prop_tag + 1), (uint32_t)a->index);
}

void bn_req_read_property(bn_buf *w, const bn_addr *a) {
    bn_put_ctx_object(w, 0, a->type, a->instance);
    prop_ref(w, a, 1);
}

void bn_req_rpm(bn_buf *w, const bn_addr *const *list, size_t n) {
    for (size_t i = 0; i < n;) {
        const bn_addr *o = list[i];
        bn_put_ctx_object(w, 0, o->type, o->instance);
        bn_put_open(w, 1);
        for (; i < n && list[i]->type == o->type && list[i]->instance == o->instance; i++) prop_ref(w, list[i], 0);
        bn_put_close(w, 1);
    }
}

bool bn_req_write_property(bn_buf *w, const bn_addr *a, const cJSON *v, int priority, char **why) {
    bn_put_ctx_object(w, 0, a->type, a->instance);
    prop_ref(w, a, 1);
    bn_put_open(w, 3);
    if (!bn_encode_value(w, a, v, why)) return false;
    bn_put_close(w, 3);
    if (priority >= 1 && priority <= 16 && a->property == BN_PROP_PRESENT_VALUE) bn_put_ctx_unsigned(w, 4, (uint64_t)priority);
    return !w->overflow;
}

void bn_req_who_is(bn_buf *w, int64_t instance) {
    uint8_t h[2] = {0x10, BN_SVC_WHO_IS};
    bn_put(w, h, 2);
    if (instance >= 0) {
        bn_put_ctx_unsigned(w, 0, (uint64_t)instance);
        bn_put_ctx_unsigned(w, 1, (uint64_t)instance);
    }
}

/* ------------------------------------------------------------------ answers */

static bool ctx_object(const uint8_t *p, size_t n, size_t *pos, uint8_t num, uint16_t *type, uint32_t *inst) {
    bn_tag t;
    if (*pos >= n || !bn_tag_read(p + *pos, n - *pos, &t) || !t.ctx || t.num != num || t.len != 4) return false;
    const uint8_t *c = p + *pos + t.hdr;
    uint32_t v = (uint32_t)c[0] << 24 | (uint32_t)c[1] << 16 | (uint32_t)c[2] << 8 | c[3];
    *type = (uint16_t)(v >> 22);
    *inst = v & 0x3FFFFF;
    *pos += t.hdr + 4;
    return true;
}

/* a context-tagged unsigned with tag num; optional: absent is not an error */
static int ctx_unsigned(const uint8_t *p, size_t n, size_t *pos, uint8_t num, uint64_t *v) {
    bn_tag t;
    if (*pos >= n || !bn_tag_read(p + *pos, n - *pos, &t) || !t.ctx || t.open || t.close || t.num != num) return 0;
    if (!bn_read_unsigned(p + *pos + t.hdr, t.len, v)) return -1;
    *pos += t.hdr + t.len;
    return 1;
}

static bool open_tag(const uint8_t *p, size_t n, size_t *pos, uint8_t num) {
    bn_tag t;
    if (*pos >= n || !bn_tag_read(p + *pos, n - *pos, &t) || !t.open || t.num != num) return false;
    *pos += t.hdr;
    return true;
}

static void *malformed(char **why, const char *what) {
    *why = gw_printf("the device sent a malformed %s", what);
    return NULL;
}

cJSON *bn_read_property_ack(const bn_apdu *ap, const bn_addr *a, char **why) {
    *why = NULL;
    const uint8_t *p = ap->data;
    size_t n = ap->len, pos = 0, inner, total;
    uint16_t type;
    uint32_t inst;
    uint64_t prop, idx;
    if (!ctx_object(p, n, &pos, 0, &type, &inst) || ctx_unsigned(p, n, &pos, 1, &prop) != 1)
        return malformed(why, "ReadProperty answer");
    int hi = ctx_unsigned(p, n, &pos, 2, &idx);
    if (hi < 0) return malformed(why, "ReadProperty answer");
    if (type != a->type || inst != a->instance || prop != a->property ||
        (a->index != BN_NO_INDEX) != (hi == 1) || (hi == 1 && idx != (uint64_t)a->index)) {
        *why = strdup("the device answered for a different property");
        return NULL;
    }
    if (!open_tag(p, n, &pos, 3) || !bn_constructed(p + pos, n - pos, 3, &inner, &total))
        return malformed(why, "ReadProperty answer");
    return bn_decode_values(p + pos, inner, a, why);
}

bool bn_rpm_ack(const bn_apdu *ap, bn_result *out, size_t max, size_t *count, char **why) {
    *why = NULL;
    *count = 0;
    const uint8_t *p = ap->data;
    size_t n = ap->len, pos = 0;
    while (pos < n) {
        uint16_t type;
        uint32_t inst;
        if (!ctx_object(p, n, &pos, 0, &type, &inst) || !open_tag(p, n, &pos, 1))
            return malformed(why, "ReadPropertyMultiple answer"), false;
        for (;;) {
            bn_tag t;
            if (pos >= n || !bn_tag_read(p + pos, n - pos, &t)) return malformed(why, "ReadPropertyMultiple answer"), false;
            if (t.close && t.num == 1) {
                pos += t.hdr;
                break;
            }
            uint64_t prop, idx;
            if (ctx_unsigned(p, n, &pos, 2, &prop) != 1) return malformed(why, "ReadPropertyMultiple answer"), false;
            int hi = ctx_unsigned(p, n, &pos, 3, &idx);
            if (hi < 0 || *count >= max) {
                if (hi >= 0) *why = strdup("the device sent more results than were asked for");
                else malformed(why, "ReadPropertyMultiple answer");
                return false;
            }
            bn_result *r = &out[(*count)++];
            memset(r, 0, sizeof *r);
            r->a.type = type;
            r->a.instance = inst;
            r->a.property = (uint32_t)(prop > 0xFFFFFFFF ? 0xFFFFFFFF : prop);
            r->a.index = hi == 1 ? (int32_t)(idx > INT32_MAX ? INT32_MAX : idx) : BN_NO_INDEX;
            size_t inner, total;
            if (open_tag(p, n, &pos, 4)) {
                if (!bn_constructed(p + pos, n - pos, 4, &inner, &total))
                    return malformed(why, "ReadPropertyMultiple value"), false;
                r->val = p + pos;
                r->vlen = inner;
                pos += total;
            } else if (open_tag(p, n, &pos, 5)) {
                r->error = true;
                if (!error_pair(p, n, &pos, &r->err_class, &r->err_code) || !bn_constructed(p + pos, n - pos, 5, &inner, &total) ||
                    inner)
                    return malformed(why, "ReadPropertyMultiple error"), false;
                pos += total;
            } else return malformed(why, "ReadPropertyMultiple answer"), false;
        }
    }
    return true;
}

bool bn_parse_i_am(const uint8_t *p, size_t n, uint32_t *device, uint32_t *max_apdu, uint16_t *vendor) {
    if (n < 2 || p[0] >> 4 != BN_PDU_UNCONFIRMED || p[1] != BN_SVC_I_AM) return false;
    size_t pos = 2;
    bn_tag t;
    if (!bn_tag_read(p + pos, n - pos, &t) || t.ctx || t.num != 12 || t.len != 4) return false;
    const uint8_t *c = p + pos + t.hdr;
    uint32_t v = (uint32_t)c[0] << 24 | (uint32_t)c[1] << 16 | (uint32_t)c[2] << 8 | c[3];
    if (v >> 22 != BN_OBJ_DEVICE) return false;
    pos += t.hdr + 4;
    uint64_t apdu, seg, ven;
    if (!app_unsigned(p, n, &pos, 2, &apdu) || !app_unsigned(p, n, &pos, 9, &seg) || !app_unsigned(p, n, &pos, 2, &ven))
        return false;
    *device = v & 0x3FFFFF;
    *max_apdu = (uint32_t)(apdu > 0xFFFFFFFF ? 0xFFFFFFFF : apdu);
    *vendor = (uint16_t)(ven > 0xFFFF ? 0xFFFF : ven);
    return true;
}

/* ------------------------------------------------------------------ texts */

const char *bn_error_text(uint32_t cls, uint32_t code, char *buf, size_t n) {
    static const char *const CLASSES[] = {"device", "object", "property", "resources", "security", "services", "vt",
                                          "communication"};
    const char *c = NULL;
    switch (code) {
    case 0: c = "other"; break;
    case 2: c = "configuration in progress"; break;
    case 3: c = "device busy"; break;
    case 9: c = "invalid data type"; break;
    case 27: c = "read access denied"; break;
    case 29: c = "service request denied"; break;
    case 30: c = "timeout"; break;
    case 31: c = "unknown object"; break;
    case 32: c = "unknown property"; break;
    case 37: c = "value out of range"; break;
    case 40: c = "write access denied"; break;
    case 42: c = "invalid array index"; break;
    case 50: c = "property is not an array"; break;
    }
    const char *k = cls < sizeof CLASSES / sizeof *CLASSES ? CLASSES[cls] : "unknown";
    if (c) snprintf(buf, n, "%s (%s error %u)", c, k, code);
    else snprintf(buf, n, "%s error %u", k, code);
    return buf;
}

const char *bn_reject_text(uint8_t r) {
    static const char *const T[] = {"other",
                                    "buffer overflow",
                                    "inconsistent parameters",
                                    "invalid parameter data type",
                                    "invalid tag",
                                    "missing required parameter",
                                    "parameter out of range",
                                    "too many arguments",
                                    "undefined enumeration",
                                    "unrecognized service"};
    return r < sizeof T / sizeof *T ? T[r] : "an unknown reason";
}

const char *bn_abort_text(uint8_t r) {
    static const char *const T[] = {"other",
                                    "buffer overflow",
                                    "invalid APDU in this state",
                                    "preempted by a higher priority task",
                                    "segmentation not supported",
                                    "security error",
                                    "insufficient security",
                                    "window size out of range",
                                    "application exceeded reply time",
                                    "out of resources",
                                    "TSM timeout",
                                    "APDU too long"};
    return r < sizeof T / sizeof *T ? T[r] : "an unknown reason";
}
