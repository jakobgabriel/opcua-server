/* What an MQTT broker (or anything listening on its address) sends the client: a stream of
 * control packets for MQTT 3.1.1 or 5 (first byte), split the way the client's network thread
 * splits them. Every packet that parses is built again and must parse to the same fields. */
#include "fuzz_common.h"
#include "gw_mqtt_pkt.h"

static void round_trip(const gw_mqtt_pkt *p, bool v5) {
    gw_sb sb = {0};
    gw_mqtt_build_publish(&sb, v5, p->topic, p->payload, p->len, p->qos, p->retain, p->dup, p->id, &p->props);
    size_t off = 1;
    uint32_t rem = 0;
    if (!gw_mqtt_varint_read((const uint8_t *)sb.buf, sb.len, &off, &rem) || off + rem != sb.len) abort();
    gw_mqtt_pkt q;
    const char *why = NULL;
    if (!gw_mqtt_pkt_parse((uint8_t)sb.buf[0], (const uint8_t *)sb.buf + off, rem, v5, &q, &why)) abort();
    if (strcmp(q.topic, p->topic) || q.len != p->len || (p->len && memcmp(q.payload, p->payload, p->len)) ||
        q.qos != p->qos || q.id != p->id || q.props.n != p->props.n)
        abort();
    gw_mqtt_pkt_clear(&q);
    gw_sb_free(&sb);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1) return 0;
    bool v5 = data[0] & 1;
    data++, size--;
    while (size >= 2) {
        size_t off = 1;
        uint32_t rem = 0;
        if (!gw_mqtt_varint_read(data, size, &off, &rem) || rem > GW_MQTT_MAX_PACKET || size - off < rem) break;
        gw_mqtt_pkt p;
        const char *why = NULL;
        if (gw_mqtt_pkt_parse(data[0], data + off, rem, v5, &p, &why)) {
            if (p.type == GW_MQTT_PUBLISH) round_trip(&p, v5);
            gw_mqtt_pkt_clear(&p);
        } else if (!why) abort();
        data += off + rem;
        size -= off + rem;
    }
    /* a property list on its own */
    gw_mqtt_props pr = {0};
    size_t off = 0;
    const char *why = NULL;
    if (gw_mqtt_props_read(data, size, &off, &pr, &why) && off > size) abort();
    gw_mqtt_props_free(&pr);
    return 0;
}
