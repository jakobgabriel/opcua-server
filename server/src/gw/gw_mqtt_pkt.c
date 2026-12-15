/* MQTT control packets; see gw_mqtt_pkt.h. */
#define _GNU_SOURCE
#include "gw_mqtt_pkt.h"

#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- building */

static void put_u16(gw_sb *out, size_t v) {
    gw_sb_addc(out, (char)(v >> 8));
    gw_sb_addc(out, (char)v);
}

static void put_str(gw_sb *out, const char *s, size_t n) {
    put_u16(out, n);
    if (n) gw_sb_addn(out, s, n);
}

/* The fixed header and the body built in `body`. */
static void finish(gw_sb *out, int type, int flags, const gw_sb *body) {
    gw_sb_addc(out, (char)(type << 4 | flags));
    gw_mqtt_varint_write(out, (uint32_t)body->len);
    if (body->len) gw_sb_addn(out, body->buf, body->len);
}

void gw_mqtt_build_connect(gw_sb *out, const gw_mqtt_connect_opts *o) {
    gw_sb b = {0};
    put_str(&b, "MQTT", 4);
    gw_sb_addc(&b, o->v5 ? 5 : 4);
    const gw_mqtt_will *w = o->will && o->will->topic ? o->will : NULL;
    int flags = (o->clean ? 0x02 : 0) | (w ? 0x04 | (w->qos & 3) << 3 | (w->retain ? 0x20 : 0) : 0) |
                (o->username ? 0x80 : 0) | (o->username && o->password ? 0x40 : 0);
    gw_sb_addc(&b, (char)flags);
    put_u16(&b, (size_t)(o->keepalive_s < 0 ? 0 : o->keepalive_s > 65535 ? 65535 : o->keepalive_s));
    if (o->v5) {
        gw_mqtt_props p = {0};
        gw_mqtt_props_add_int(&p, GW_MQTT_PROP_MAXIMUM_PACKET_SIZE, GW_MQTT_MAX_PACKET);
        gw_mqtt_props_write(&b, &p);
        gw_mqtt_props_free(&p);
    }
    const char *id = o->client_id ? o->client_id : "";
    put_str(&b, id, strlen(id));
    if (w) {
        if (o->v5) gw_mqtt_varint_write(&b, 0); /* will properties */
        put_str(&b, w->topic, strlen(w->topic));
        put_str(&b, w->payload ? w->payload : "", w->payload && w->len > 0 ? (size_t)w->len : 0);
    }
    if (o->username) put_str(&b, o->username, strlen(o->username));
    if (o->username && o->password) put_str(&b, o->password, strlen(o->password));
    finish(out, GW_MQTT_CONNECT, 0, &b);
    gw_sb_free(&b);
}

size_t gw_mqtt_build_publish(gw_sb *out, bool v5, const char *topic, const void *payload, size_t len, int qos, bool retain,
                             bool dup, uint16_t id, const gw_mqtt_props *props) {
    size_t tl = strlen(topic), start = out->len;
    size_t plen = v5 ? gw_mqtt_props_size(props) : 0;
    size_t rem = 2 + tl + (qos ? 2 : 0) + (v5 ? gw_mqtt_varint_size((uint32_t)plen) + plen : 0) + len;
    gw_sb_addc(out, (char)(GW_MQTT_PUBLISH << 4 | (dup ? 8 : 0) | (qos & 3) << 1 | (retain ? 1 : 0)));
    gw_mqtt_varint_write(out, (uint32_t)rem);
    put_str(out, topic, tl);
    if (qos) put_u16(out, id);
    if (v5) gw_mqtt_props_write(out, props);
    if (len) gw_sb_addn(out, payload, len);
    return out->len - start;
}

void gw_mqtt_build_ack(gw_sb *out, int type, uint16_t id) {
    gw_sb_addc(out, (char)(type << 4 | (type == GW_MQTT_PUBREL ? 2 : 0)));
    gw_sb_addc(out, 2);
    put_u16(out, id);
}

void gw_mqtt_build_subscribe(gw_sb *out, bool v5, uint16_t id, const char *filter, int qos) {
    gw_sb b = {0};
    put_u16(&b, id);
    if (v5) gw_mqtt_varint_write(&b, 0);
    put_str(&b, filter, strlen(filter));
    gw_sb_addc(&b, (char)(qos & 3)); /* subscription options: QoS; no-local, retain flags 0 */
    finish(out, GW_MQTT_SUBSCRIBE, 2, &b);
    gw_sb_free(&b);
}

void gw_mqtt_build_unsubscribe(gw_sb *out, bool v5, uint16_t id, const char *filter) {
    gw_sb b = {0};
    put_u16(&b, id);
    if (v5) gw_mqtt_varint_write(&b, 0);
    put_str(&b, filter, strlen(filter));
    finish(out, GW_MQTT_UNSUBSCRIBE, 2, &b);
    gw_sb_free(&b);
}

void gw_mqtt_build_empty(gw_sb *out, int type) {
    gw_sb_addc(out, (char)(type << 4));
    gw_sb_addc(out, 0);
}

/* ---------------------------------------------------------------- parsing */

static bool u16_at(const uint8_t *b, size_t len, size_t *off, uint16_t *v) {
    if (len - *off < 2) return false;
    *v = (uint16_t)(b[*off] << 8 | b[*off + 1]);
    *off += 2;
    return true;
}

static bool props_at(const uint8_t *b, size_t len, size_t *off, bool v5, gw_mqtt_pkt *p, const char **why) {
    return !v5 || gw_mqtt_props_read(b, len, off, &p->props, why);
}

static bool parse_publish(int flags, const uint8_t *b, size_t len, bool v5, gw_mqtt_pkt *p, const char **why) {
    p->dup = flags & 8;
    p->qos = flags >> 1 & 3;
    p->retain = flags & 1;
    if (p->qos == 3) return *why = "PUBLISH with QoS 3", false;
    if (p->qos == 0 && p->dup) return *why = "PUBLISH with QoS 0 and DUP set", false;
    size_t off = 0;
    uint16_t tl;
    if (!u16_at(b, len, &off, &tl) || len - off < tl) return *why = "PUBLISH topic runs past the packet", false;
    const char *t = (const char *)b + off;
    if (!tl) return *why = "PUBLISH without a topic", false; /* topic aliases are not enabled */
    if (!gw_utf8_valid(t, tl) || memchr(t, 0, tl) || memchr(t, '+', tl) || memchr(t, '#', tl))
        return *why = "PUBLISH topic is not a valid topic name", false;
    off += tl;
    if (p->qos && (!u16_at(b, len, &off, &p->id) || !p->id)) return *why = "PUBLISH without a packet identifier", false;
    if (!props_at(b, len, &off, v5, p, why)) return false;
    if (gw_mqtt_props_get(&p->props, GW_MQTT_PROP_TOPIC_ALIAS)) return *why = "PUBLISH with a topic alias", false;
    p->topic = strndup(t, tl);
    if (!p->topic) abort();
    p->payload = b + off;
    p->len = len - off;
    return true;
}

/* PUBACK, PUBREC, PUBREL, PUBCOMP: id, then (MQTT 5) an optional reason code and properties. */
static bool parse_ack(const uint8_t *b, size_t len, bool v5, gw_mqtt_pkt *p, const char **why) {
    size_t off = 0;
    if (!u16_at(b, len, &off, &p->id) || !p->id) return *why = "acknowledgement without a packet identifier", false;
    if (!v5) return len == 2 || (*why = "acknowledgement longer than 2 bytes", false);
    if (len > 2) p->reason = b[off++];
    return len <= 3 || props_at(b, len, &off, v5, p, why);
}

static bool parse_suback(const uint8_t *b, size_t len, bool v5, bool unsub, gw_mqtt_pkt *p, const char **why) {
    size_t off = 0;
    if (!u16_at(b, len, &off, &p->id) || !p->id) return *why = "SUBACK without a packet identifier", false;
    if (unsub && !v5) return len == 2 || (*why = "UNSUBACK longer than 2 bytes", false);
    if (!props_at(b, len, &off, v5, p, why)) return false;
    if (off == len) return *why = "SUBACK without reason codes", false;
    p->codes = b + off;
    p->ncodes = len - off;
    return true;
}

bool gw_mqtt_pkt_parse(uint8_t header, const uint8_t *body, size_t len, bool v5, gw_mqtt_pkt *out, const char **why) {
    memset(out, 0, sizeof *out);
    out->type = header >> 4;
    int flags = header & 15;
    if (out->type != GW_MQTT_PUBLISH && flags != (out->type == GW_MQTT_PUBREL ? 2 : 0))
        return *why = "reserved flags set in the fixed header", false;
    bool ok;
    size_t off = 0;
    switch (out->type) {
    case GW_MQTT_CONNACK:
        if (len < 2 || (body[0] & 0xfe)) return *why = "malformed CONNACK", false;
        out->session_present = body[0] & 1;
        out->reason = body[1];
        off = 2;
        ok = v5 ? props_at(body, len, &off, v5, out, why) && (off == len || (*why = "CONNACK too long", false))
                : len == 2 || (*why = "CONNACK too long", false);
        break;
    case GW_MQTT_PUBLISH: ok = parse_publish(flags, body, len, v5, out, why); break;
    case GW_MQTT_PUBACK: case GW_MQTT_PUBREC: case GW_MQTT_PUBREL: case GW_MQTT_PUBCOMP:
        ok = parse_ack(body, len, v5, out, why);
        break;
    case GW_MQTT_SUBACK: ok = parse_suback(body, len, v5, false, out, why); break;
    case GW_MQTT_UNSUBACK: ok = parse_suback(body, len, v5, true, out, why); break;
    case GW_MQTT_PINGRESP: ok = len == 0 || (*why = "PINGRESP with a body", false); break;
    case GW_MQTT_DISCONNECT:
        if (!v5) return *why = "DISCONNECT from the broker in MQTT 3.1.1", false;
        if (len) out->reason = body[off++];
        ok = len <= 1 || props_at(body, len, &off, v5, out, why);
        break;
    default: return *why = "a packet a broker may not send", false; /* CONNECT, SUBSCRIBE, PINGREQ, AUTH, 0 */
    }
    if (!ok) gw_mqtt_pkt_clear(out);
    return ok;
}

void gw_mqtt_pkt_clear(gw_mqtt_pkt *p) {
    free(p->topic);
    gw_mqtt_props_free(&p->props);
    memset(p, 0, sizeof *p);
}

/* ---------------------------------------------------------------- texts */

const char *gw_mqtt_connack_string(int code) {
    switch (code) {
    case 0: return "connection accepted";
    case 1: return "unacceptable protocol version";
    case 2: return "identifier rejected";
    case 3: return "server unavailable";
    case 4: return "bad user name or password";
    case 5: return "not authorized";
    default: return "unknown CONNACK code";
    }
}

const char *gw_mqtt_reason_string(int code) {
    switch (code) {
    case 0x00: return "success";
    case 0x04: return "disconnect with will message";
    case 0x80: return "unspecified error";
    case 0x81: return "malformed packet";
    case 0x82: return "protocol error";
    case 0x83: return "implementation specific error";
    case 0x84: return "unsupported protocol version";
    case 0x85: return "client identifier not valid";
    case 0x86: return "bad user name or password";
    case 0x87: return "not authorized";
    case 0x88: return "server unavailable";
    case 0x89: return "server busy";
    case 0x8A: return "banned";
    case 0x8B: return "server shutting down";
    case 0x8C: return "bad authentication method";
    case 0x8D: return "keep alive timeout";
    case 0x8E: return "session taken over";
    case 0x8F: return "topic filter invalid";
    case 0x90: return "topic name invalid";
    case 0x93: return "receive maximum exceeded";
    case 0x94: return "topic alias invalid";
    case 0x95: return "packet too large";
    case 0x96: return "message rate too high";
    case 0x97: return "quota exceeded";
    case 0x98: return "administrative action";
    case 0x99: return "payload format invalid";
    case 0x9A: return "retain not supported";
    case 0x9B: return "QoS not supported";
    case 0x9C: return "use another server";
    case 0x9D: return "server moved";
    case 0x9E: return "shared subscriptions not supported";
    case 0x9F: return "connection rate exceeded";
    case 0xA0: return "maximum connect time";
    case 0xA1: return "subscription identifiers not supported";
    case 0xA2: return "wildcard subscriptions not supported";
    default: return "unknown reason code";
    }
}
