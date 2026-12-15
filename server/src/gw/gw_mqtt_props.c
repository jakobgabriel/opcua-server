/* MQTT 5 properties; see gw_mqtt_props.h. */
#define _GNU_SOURCE
#include "gw_mqtt_props.h"

#include <stdlib.h>
#include <string.h>

#include "gw_mqtt.h"

/* The value type of each identifier (MQTT 5.0, table 2-4); 0 for identifiers that do not exist. */
enum { T_BYTE = 1, T_U16, T_U32, T_VARINT, T_STR, T_BIN, T_PAIR };

static int type_of(int id) {
    switch (id) {
    case 1: case 23: case 25: case 36: case 37: case 40: case 41: case 42: return T_BYTE;
    case 19: case 33: case 34: case 35: return T_U16;
    case 2: case 17: case 24: case 39: return T_U32;
    case 11: return T_VARINT;
    case 3: case 8: case 18: case 21: case 26: case 28: case 31: return T_STR;
    case 9: case 22: return T_BIN;
    case 38: return T_PAIR;
    default: return 0;
    }
}

/* ---------------------------------------------------------------- list */

static gw_mqtt_prop *push(gw_mqtt_props *p, int id) {
    if (p->n == p->cap) {
        size_t cap = p->cap ? p->cap * 2 : 4;
        gw_mqtt_prop *v = realloc(p->v, cap * sizeof *v);
        if (!v) abort();
        p->v = v;
        p->cap = cap;
    }
    gw_mqtt_prop *e = &p->v[p->n++];
    memset(e, 0, sizeof *e);
    e->id = (uint8_t)id;
    return e;
}

static char *dup_n(const void *s, size_t n) {
    char *d = malloc(n + 1);
    if (!d) abort();
    if (n) memcpy(d, s, n);
    d[n] = 0;
    return d;
}

void gw_mqtt_props_add_int(gw_mqtt_props *p, int id, uint32_t v) { push(p, id)->num = v; }

void gw_mqtt_props_add_str(gw_mqtt_props *p, int id, const char *s) {
    push(p, id)->str = dup_n(s ? s : "", s ? strlen(s) : 0);
}

void gw_mqtt_props_add_pair(gw_mqtt_props *p, int id, const char *name, const char *value) {
    gw_mqtt_prop *e = push(p, id);
    e->str = dup_n(name ? name : "", name ? strlen(name) : 0);
    e->val = dup_n(value ? value : "", value ? strlen(value) : 0);
}

void gw_mqtt_props_add_bin(gw_mqtt_props *p, int id, const void *data, size_t len) {
    gw_mqtt_prop *e = push(p, id);
    e->bin = (uint8_t *)dup_n(data, len);
    e->len = len;
}

const gw_mqtt_prop *gw_mqtt_props_get(const gw_mqtt_props *p, int id) {
    for (size_t i = 0; p && i < p->n; i++)
        if (p->v[i].id == id) return &p->v[i];
    return NULL;
}

void gw_mqtt_props_free(gw_mqtt_props *p) {
    if (!p) return;
    for (size_t i = 0; i < p->n; i++) {
        free(p->v[i].str);
        free(p->v[i].val);
        free(p->v[i].bin);
    }
    free(p->v);
    memset(p, 0, sizeof *p);
}

/* ---------------------------------------------------------------- varints */

size_t gw_mqtt_varint_size(uint32_t v) { return v < 128 ? 1 : v < 16384 ? 2 : v < 2097152 ? 3 : 4; }

void gw_mqtt_varint_write(gw_sb *out, uint32_t v) {
    do {
        char b = (char)(v & 0x7f);
        v >>= 7;
        if (v) b = (char)(b | 0x80);
        gw_sb_addc(out, b);
    } while (v);
}

bool gw_mqtt_varint_read(const uint8_t *data, size_t len, size_t *off, uint32_t *v) {
    uint32_t x = 0;
    for (int i = 0; i < 4; i++) {
        if (*off >= len) return false;
        uint8_t b = data[(*off)++];
        x |= (uint32_t)(b & 0x7f) << (7 * i);
        if (!(b & 0x80)) {
            *v = x;
            return true;
        }
    }
    return false;
}

/* ---------------------------------------------------------------- writing */

static size_t value_size(const gw_mqtt_prop *e) {
    switch (type_of(e->id)) {
    case T_BYTE: return 1;
    case T_U16: return 2;
    case T_U32: return 4;
    case T_VARINT: return gw_mqtt_varint_size(e->num);
    case T_STR: return 2 + strlen(e->str);
    case T_BIN: return 2 + e->len;
    case T_PAIR: return 4 + strlen(e->str) + strlen(e->val);
    default: return 0;
    }
}

size_t gw_mqtt_props_size(const gw_mqtt_props *p) {
    size_t n = 0;
    for (size_t i = 0; p && i < p->n; i++)
        if (type_of(p->v[i].id)) n += 1 + value_size(&p->v[i]);
    return n;
}

const char *gw_mqtt_props_check(const gw_mqtt_props *p) {
    for (size_t i = 0; p && i < p->n; i++) {
        const gw_mqtt_prop *e = &p->v[i];
        if ((e->str && strlen(e->str) > 65535) || (e->val && strlen(e->val) > 65535) || e->len > 65535)
            return "a message property is longer than 65,535 bytes";
    }
    return NULL;
}

static void put_u16(gw_sb *out, size_t v) {
    gw_sb_addc(out, (char)(v >> 8));
    gw_sb_addc(out, (char)v);
}

/* Strings and binary data longer than 65,535 bytes are cut there (the callers check first). */
static void put_bytes(gw_sb *out, const void *s, size_t n) {
    if (n > 65535) n = 65535;
    put_u16(out, n);
    if (n) gw_sb_addn(out, s, n);
}

void gw_mqtt_props_write(gw_sb *out, const gw_mqtt_props *p) {
    gw_mqtt_varint_write(out, (uint32_t)gw_mqtt_props_size(p));
    for (size_t i = 0; p && i < p->n; i++) {
        const gw_mqtt_prop *e = &p->v[i];
        int t = type_of(e->id);
        if (!t) continue;
        gw_sb_addc(out, (char)e->id);
        switch (t) {
        case T_BYTE: gw_sb_addc(out, (char)e->num); break;
        case T_U16: put_u16(out, e->num); break;
        case T_U32: put_u16(out, e->num >> 16), put_u16(out, e->num & 0xffff); break;
        case T_VARINT: gw_mqtt_varint_write(out, e->num); break;
        case T_STR: put_bytes(out, e->str, strlen(e->str)); break;
        case T_BIN: put_bytes(out, e->bin, e->len); break;
        case T_PAIR: put_bytes(out, e->str, strlen(e->str)), put_bytes(out, e->val, strlen(e->val)); break;
        }
    }
}

/* ---------------------------------------------------------------- reading */

/* A two-byte length and that many bytes; false when it runs past len. */
static bool get_bytes(const uint8_t *d, size_t len, size_t *off, const uint8_t **s, size_t *n) {
    if (len - *off < 2) return false;
    *n = (size_t)d[*off] << 8 | d[*off + 1];
    *off += 2;
    if (len - *off < *n) return false;
    *s = d + *off;
    *off += *n;
    return true;
}

static bool get_str(const uint8_t *d, size_t len, size_t *off, char **out, const char **why) {
    const uint8_t *s;
    size_t n;
    if (!get_bytes(d, len, off, &s, &n)) return *why = "property string runs past the packet", false;
    if (!gw_utf8_valid(s, n) || memchr(s, 0, n)) return *why = "property string is not valid UTF-8", false;
    *out = dup_n(s, n);
    return true;
}

bool gw_mqtt_props_read(const uint8_t *data, size_t len, size_t *off, gw_mqtt_props *out, const char **why) {
    memset(out, 0, sizeof *out);
    uint32_t plen;
    if (!gw_mqtt_varint_read(data, len, off, &plen) || plen > len - *off) {
        *why = "property length runs past the packet";
        return false;
    }
    size_t end = *off + plen;
    while (*off < end) {
        int id = data[(*off)++], t = type_of(id);
        if (!t) {
            *why = "unknown property identifier";
            goto fail;
        }
        gw_mqtt_prop *e = push(out, id);
        size_t o = *off;
        bool ok = true;
        switch (t) {
        case T_BYTE: ok = end - o >= 1 && (e->num = data[o], *off += 1, true); break;
        case T_U16: ok = end - o >= 2 && (e->num = (uint32_t)data[o] << 8 | data[o + 1], *off += 2, true); break;
        case T_U32:
            ok = end - o >= 4 &&
                 (e->num = (uint32_t)data[o] << 24 | (uint32_t)data[o + 1] << 16 | (uint32_t)data[o + 2] << 8 | data[o + 3],
                  *off += 4, true);
            break;
        case T_VARINT: ok = gw_mqtt_varint_read(data, end, off, &e->num); break;
        case T_STR:
            if (!get_str(data, end, off, &e->str, why)) goto fail;
            break;
        case T_BIN: {
            const uint8_t *s;
            ok = get_bytes(data, end, off, &s, &e->len) && (e->bin = (uint8_t *)dup_n(s, e->len), true);
            break;
        }
        case T_PAIR:
            if (!get_str(data, end, off, &e->str, why) || !get_str(data, end, off, &e->val, why)) goto fail;
            break;
        }
        if (!ok) {
            *why = "property value runs past the property list";
            goto fail;
        }
    }
    return true;
fail:
    gw_mqtt_props_free(out);
    return false;
}
