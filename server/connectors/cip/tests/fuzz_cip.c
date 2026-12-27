/* EtherNet/IP and CIP as a controller (or anything answering on port 44818) may send it,
 * addresses from configuration and the API, and values encoded for writes. The first byte
 * picks what the rest of the input is:
 *   0 a received byte stream: encapsulation headers, SendRRData items, CIP replies,
 *     Multiple Service Packet replies
 *   1 a CIP reply's data as identity, tag list and template attributes
 *   2 template data (member list and names), then Read Tag data decoded with that template
 *   3 "<address>\0<bytes>": the address parsed, the bytes decoded as Read Tag data
 *   4 "<address>\0<JSON value>": encoded, and what encodes must decode again
 *   5 a route path text */
#include <math.h>

#include "fuzz_common.h"
#include "gw_cip.h"

static void reply(const uint8_t *p, size_t n) {
    cip_reply r;
    if (!cip_parse_reply(p, n, &r)) return;
    if (r.data < p || r.data + r.len > p + n) abort();
    if (!cip_status_text(r.status, r.ext)) abort();
    if (r.service == CIP_MULTIPLE_SERVICE) {
        int count = n > 0 ? p[0] % 8 + 1 : 1;
        cip_reply sub[8];
        const char *why = NULL;
        if (cip_msp_parse(&r, sub, count, &why)) {
            for (int i = 0; i < count; i++)
                if (sub[i].data < r.data || sub[i].data + sub[i].len > r.data + r.len) abort();
        } else if (!why) {
            abort();
        }
    }
}

static void stream(const uint8_t *p, size_t n) {
    for (int i = 0; i < 64 && n >= CIP_ENCAP_HDR; i++) {
        cip_encap h;
        if (cip_encap_parse(p, &h)) return;
        if (h.length > CIP_MAX_FRAME) abort();
        if (!cip_encap_status_text(h.status)) abort();
        p += CIP_ENCAP_HDR;
        n -= CIP_ENCAP_HDR;
        if (h.length > n) return;
        const uint8_t *msg = NULL;
        size_t len = 0;
        if (!cip_rr_parse(p, h.length, &msg, &len)) {
            if (msg < p || msg + len > p + h.length) abort();
            reply(msg, len);
        }
        p += h.length;
        n -= h.length;
    }
}

static int nsym;
static void on_symbol(void *ctx, const cip_symbol *s) {
    (void)ctx;
    if (strlen(s->name) >= sizeof s->name) abort();
    (void)cip_symbol_user(s);
    nsym++;
}

static void objects(const uint8_t *p, size_t n) {
    cip_identity id;
    if (cip_identity_parse(p, n, &id)) {
        if (strlen(id.name) > 32) abort();
        int m = cip_logix_program(id.vendor, id.status);
        if (m < -1 || m > 1) abort();
        (void)cip_major_fault(id.status);
    }
    uint32_t last = 0;
    const char *why = NULL;
    nsym = 0;
    int got = cip_symbols_parse(p, n, on_symbol, NULL, &last, &why);
    if ((got < 0 && !why) || (got >= 0 && got != nsym)) abort();
    cip_template t;
    memset(&t, 0, sizeof t);
    (void)cip_template_attrs(p, n, &t);
    cip_template_free(&t);
}

typedef struct {
    cip_template t[2];
} tpls;

static const cip_template *lookup(void *ctx, bool by_handle, uint16_t key) {
    tpls *s = ctx;
    for (int i = 0; i < 2; i++)
        if (by_handle ? s->t[i].handle == key : s->t[i].instance == key) return &s->t[i];
    return NULL;
}

/* [nmembers u8][size u16][handle u16][instance u16][template data len u16][template data][Read Tag data] */
static void structured(const uint8_t *p, size_t n) {
    if (n < 9) return;
    tpls s;
    memset(&s, 0, sizeof s);
    cip_template_string(&s.t[1]);
    cip_template *t = &s.t[0];
    t->nmembers = p[0];
    t->size = (uint32_t)(p[1] | p[2] << 8);
    t->handle = (uint16_t)(p[3] | p[4] << 8);
    t->instance = (uint16_t)(p[5] | p[6] << 8);
    size_t tl = (size_t)(p[7] | p[8] << 8);
    p += 9;
    n -= 9;
    if (tl > n) tl = n;
    const char *why = NULL;
    if (cip_template_parse(p, tl, t, &why)) {
        for (int i = 0; i < t->nmembers; i++)
            if (strlen(t->members[i].name) >= sizeof t->members[i].name) abort();
        if (t->string && (t->data_off > t->size || t->strmax > t->size)) abort();
        uint16_t type = 0, handle = 0;
        char *dwhy = NULL;
        int count = n > tl && p[tl] ? p[tl] % 4 + 1 : 1;
        cJSON *v = cip_decode(p + tl, n - tl, count, count > 1, -1, lookup, &s, &type, &handle, &dwhy);
        if (!v && !dwhy) abort();
        free(dwhy);
        cJSON_Delete(v);
    } else if (!why) {
        abort();
    }
    cip_template_free(&s.t[0]);
    cip_template_free(&s.t[1]);
}

static void decode(const uint8_t *data, size_t size) {
    char *addr, *rest;
    fz_split(data, size, &addr, &rest);
    const uint8_t *z = memchr(data, 0, size);
    const uint8_t *bytes = z ? z + 1 : data + size;
    size_t nb = z ? size - (size_t)(bytes - data) : 0;
    cip_addr a;
    char *why = NULL;
    if (!cip_parse_address(addr, &a, &why)) {
        if (!why) abort();
        free(why);
    } else {
        if (a.eplen > CIP_MAX_EPATH || a.count < 1 || a.count > CIP_MAX_ELEMENTS || a.bit > 63) abort();
        tpls s;
        memset(&s, 0, sizeof s);
        cip_template_string(&s.t[1]);
        uint16_t type = 0, handle = 0;
        cJSON *v = cip_decode(bytes, nb, a.count, a.has_count, a.bit, lookup, &s, &type, &handle, &why);
        if (!v && !why) abort();
        free(why);
        cJSON_Delete(v);
        cip_template_free(&s.t[1]);
    }
    free(addr);
    free(rest);
}

static uint16_t wire_type(uint16_t t) { return t == CIP_TYPE_STRING ? CIP_STRUCT : t; }

static void encode(const uint8_t *data, size_t size) {
    char *addr, *json;
    fz_split(data, size, &addr, &json);
    cip_addr a;
    char *why = NULL;
    cJSON *v = cJSON_Parse(json);
    if (cip_parse_address(addr, &a, &why) && v && a.type && a.bit < 0) {
        tpls s;
        memset(&s, 0, sizeof s);
        cip_template_string(&s.t[1]);
        uint16_t type = wire_type(a.type);
        const cip_template *tpl = type == CIP_STRUCT ? &s.t[1] : NULL;
        static uint8_t out[CIP_MAX_VALUE + 64];
        size_t len = 0;
        gw_err err = {0};
        if (cip_encode(type, tpl ? tpl->handle : 0, tpl, a.count, a.has_count, v, out, sizeof out, &len, &err)) {
            if (len > sizeof out) abort();
            /* the Write Tag data minus the element count reads back as Read Tag data */
            size_t head = type == CIP_STRUCT ? 4 : 2;
            if (len < head + 2) abort();
            static uint8_t back[CIP_MAX_VALUE + 64];
            memcpy(back, out, head);
            memcpy(back + head, out + head + 2, len - head - 2);
            uint16_t bt = 0, bh = 0;
            char *bwhy = NULL;
            cJSON *r = cip_decode(back, len - 2, a.count, a.has_count, -1, lookup, &s, &bt, &bh, &bwhy);
            if (!r) abort();
            if (cJSON_IsNumber(v) && !a.has_count && cip_type_integer(type) && (!cJSON_IsNumber(r) || r->valuedouble != v->valuedouble))
                abort();
            if (cJSON_IsString(v) && type == CIP_STRUCT && (!cJSON_IsString(r) || strcmp(r->valuestring, v->valuestring)))
                abort();
            cJSON_Delete(r);
        } else if (!err.message) {
            abort();
        }
        gw_err_clear(&err);
        cip_template_free(&s.t[1]);
    }
    free(why);
    cJSON_Delete(v);
    free(addr);
    free(json);
}

static void route(const uint8_t *data, size_t size) {
    char *text = fz_str(data, size);
    uint8_t out[CIP_MAX_EPATH];
    size_t len = 0;
    char *why = NULL;
    if (cip_parse_route(text, out, sizeof out, &len, &why)) {
        if (len > sizeof out || (len & 1)) abort();
    } else {
        if (!why) abort();
        free(why);
    }
    free(text);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (size < 1) return 0;
    switch (data[0] % 6) {
    case 0: stream(data + 1, size - 1); break;
    case 1: objects(data + 1, size - 1); break;
    case 2: structured(data + 1, size - 1); break;
    case 3: decode(data + 1, size - 1); break;
    case 4: encode(data + 1, size - 1); break;
    case 5: route(data + 1, size - 1); break;
    }
    return 0;
}
