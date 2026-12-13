/* Beckhoff ADS codec: AMS/TCP frames, sum commands, symbol and datatype tables, IEC
 * values, notifications, route registration. See gw_ads.h. Every parser checks its
 * bounds: the input comes from the network (and from the fuzzer). */
#define _GNU_SOURCE
#include "gw_ads.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "gw_util.h"

/* ============================================================ helpers */

static void *fail_why(char **why, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void *fail_why(char **why, const char *fmt, ...) {
    if (why && !*why) {
        va_list ap;
        va_start(ap, fmt);
        char *s = NULL;
        if (vasprintf(&s, fmt, ap) < 0) s = NULL;
        va_end(ap);
        *why = s;
    }
    return NULL;
}

uint16_t ads_u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
uint32_t ads_u32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
uint64_t ads_u64(const uint8_t *p) { return (uint64_t)ads_u32(p) | (uint64_t)ads_u32(p + 4) << 32; }

static void put_le(uint8_t *p, uint64_t v, int n) {
    for (int i = 0; i < n; i++) p[i] = (uint8_t)(v >> (8 * i));
}

void ads_buf_free(ads_buf *b) {
    free(b->p);
    *b = (ads_buf){0};
}

void ads_put(ads_buf *b, const void *p, size_t n) {
    if (b->err || !n) return;
    if (b->n + n > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 256;
        while (nc < b->n + n) nc *= 2;
        uint8_t *g = realloc(b->p, nc);
        if (!g) {
            b->err = true;
            return;
        }
        b->p = g;
        b->cap = nc;
    }
    memcpy(b->p + b->n, p, n);
    b->n += n;
}
void ads_put_u8(ads_buf *b, uint8_t v) { ads_put(b, &v, 1); }
void ads_put_u16(ads_buf *b, uint16_t v) {
    uint8_t x[2];
    put_le(x, v, 2);
    ads_put(b, x, 2);
}
void ads_put_u32(ads_buf *b, uint32_t v) {
    uint8_t x[4];
    put_le(x, v, 4);
    ads_put(b, x, 4);
}

/* ============================================================ AMS */

bool ads_netid_parse(const char *s, ads_netid *out) {
    if (!s) return false;
    const char *q = s;
    for (int i = 0; i < 6; i++) {
        if (!isdigit((unsigned char)*q)) return false;
        char *end = NULL;
        unsigned long v = strtoul(q, &end, 10);
        if (v > 255 || end - q > 3) return false;
        out->b[i] = (uint8_t)v;
        q = end;
        if (i < 5) {
            if (*q != '.') return false;
            q++;
        }
    }
    return *q == 0;
}

const char *ads_netid_format(const ads_netid *n, char buf[24]) {
    snprintf(buf, 24, "%u.%u.%u.%u.%u.%u", n->b[0], n->b[1], n->b[2], n->b[3], n->b[4], n->b[5]);
    return buf;
}

void ads_frame(ads_buf *out, const ads_hdr *h, const void *data, size_t n) {
    uint8_t x[ADS_HDR];
    memset(x, 0, sizeof x);
    put_le(x + 2, ADS_AMS_HDR + n, 4);
    uint8_t *a = x + ADS_TCP_HDR;
    memcpy(a, h->target.b, 6);
    put_le(a + 6, h->target_port, 2);
    memcpy(a + 8, h->source.b, 6);
    put_le(a + 14, h->source_port, 2);
    put_le(a + 16, h->cmd, 2);
    put_le(a + 18, h->flags, 2);
    put_le(a + 20, n, 4);
    put_le(a + 24, h->error, 4);
    put_le(a + 28, h->invoke, 4);
    ads_put(out, x, sizeof x);
    ads_put(out, data, n);
}

size_t ads_frame_size(const uint8_t *p, size_t n) {
    if (n < ADS_TCP_HDR) return 0;
    if (p[0] || p[1]) return SIZE_MAX; /* reserved: not AMS/TCP */
    uint32_t len = ads_u32(p + 2);
    if (len > ADS_MAX_FRAME) return SIZE_MAX;
    return n < ADS_TCP_HDR + (size_t)len ? 0 : ADS_TCP_HDR + (size_t)len;
}

bool ads_parse_frame(const uint8_t *p, size_t n, ads_hdr *h, const uint8_t **data, size_t *dn) {
    if (n < ADS_HDR) return false;
    uint32_t len = ads_u32(p + 2);
    if ((size_t)len + ADS_TCP_HDR != n) return false;
    const uint8_t *a = p + ADS_TCP_HDR;
    memcpy(h->target.b, a, 6);
    h->target_port = ads_u16(a + 6);
    memcpy(h->source.b, a + 8, 6);
    h->source_port = ads_u16(a + 14);
    h->cmd = ads_u16(a + 16);
    h->flags = ads_u16(a + 18);
    h->len = ads_u32(a + 20);
    h->error = ads_u32(a + 24);
    h->invoke = ads_u32(a + 28);
    if ((size_t)h->len > n - ADS_HDR) return false;
    *data = p + ADS_HDR;
    *dn = h->len;
    return true;
}

const char *ads_error_text(uint32_t c) {
    switch (c) {
    case 0x0001: return "internal error of the AMS router";
    case 0x0004: return "the AMS router has no such port";
    case 0x0006: return "target port not found (is a PLC runtime running on this AMS port?)";
    case 0x0007: return "target machine not found (no route: add one on the PLC for this gateway's AMS NetId)";
    case 0x0008: return "unknown command id";
    case 0x000A: return "the PLC has no route back to this gateway";
    case 0x0012: return "the AMS port is disabled";
    case 0x0018: return "the AMS router refused the source port";
    case 0x0700: return "general device error";
    case 0x0701: return "service not supported";
    case 0x0702: return "invalid index group";
    case 0x0703: return "invalid index offset";
    case 0x0704: return "reading or writing not permitted";
    case 0x0705: return "parameter size not correct";
    case 0x0706: return "invalid data";
    case 0x0707: return "device not ready";
    case 0x0708: return "device busy";
    case 0x0709: return "invalid context (the PLC must be in RUN?)";
    case 0x070A: return "the PLC is out of memory";
    case 0x070B: return "invalid parameter values";
    case 0x070C: return "not found";
    case 0x070D: return "syntax error";
    case 0x070E: return "objects do not match";
    case 0x070F: return "object already exists";
    case 0x0710: return "symbol not found";
    case 0x0711: return "symbol version invalid (online change or download)";
    case 0x0712: return "the PLC is in an invalid state";
    case 0x0713: return "transmission mode not supported";
    case 0x0714: return "notification handle invalid";
    case 0x0715: return "notification client not registered";
    case 0x0716: return "no more notification handles";
    case 0x0717: return "notification size too large";
    case 0x0718: return "device not initialized";
    case 0x0719: return "device timeout";
    case 0x071A: return "query interface failed";
    case 0x071B: return "wrong interface requested";
    case 0x071C: return "invalid class id";
    case 0x071D: return "invalid object id";
    case 0x071E: return "request pending";
    case 0x071F: return "request aborted";
    case 0x0720: return "signal warning";
    case 0x0721: return "invalid array index";
    case 0x0722: return "symbol not active";
    case 0x0723: return "access denied";
    case 0x0724: return "missing license";
    case 0x0740: return "client error";
    case 0x0741: return "invalid parameter (client)";
    case 0x0745: return "timeout";
    case 0x0746: return "no AMS address";
    case 0x0750: return "the request is too large";
    default: return "ADS error";
    }
}

/* ============================================================ sum commands */

void ads_sum_read_req(ads_buf *out, const ads_item *items, size_t n) {
    for (size_t i = 0; i < n; i++) {
        ads_put_u32(out, items[i].ig);
        ads_put_u32(out, items[i].io);
        ads_put_u32(out, items[i].len);
    }
}

uint32_t ads_sum_read_reply_len(const ads_item *items, size_t n) {
    uint64_t t = 4 * (uint64_t)n;
    for (size_t i = 0; i < n; i++) t += items[i].len;
    return t > UINT32_MAX ? UINT32_MAX : (uint32_t)t;
}

bool ads_sum_read_parse(const uint8_t *p, size_t n, const ads_item *items, size_t k, uint32_t *errs,
                        const uint8_t **data) {
    if (n < 4 * k) return false;
    size_t off = 4 * k;
    for (size_t i = 0; i < k; i++) {
        errs[i] = ads_u32(p + 4 * i);
        /* TwinCAT sends each item's space even for an error: the data stay aligned */
        if (items[i].len > n - off) return false;
        data[i] = errs[i] ? NULL : p + off;
        off += items[i].len;
    }
    return true;
}

void ads_sum_write_req(ads_buf *out, const ads_item *items, const uint8_t *const *data, size_t n) {
    ads_sum_read_req(out, items, n);
    for (size_t i = 0; i < n; i++) ads_put(out, data[i], items[i].len);
}

bool ads_sum_codes_parse(const uint8_t *p, size_t n, size_t k, uint32_t *errs) {
    if (n < 4 * k) return false;
    for (size_t i = 0; i < k; i++) errs[i] = ads_u32(p + 4 * i);
    return true;
}

#define INFO_REPLY_MAX 0x1000 /* room for one symbol entry with a long name and comment */

void ads_sum_info_req(ads_buf *out, const char *const *names, size_t k) {
    for (size_t i = 0; i < k; i++) {
        ads_put_u32(out, ADSIG_SYM_INFOBYNAMEEX);
        ads_put_u32(out, 0);
        ads_put_u32(out, INFO_REPLY_MAX);
        ads_put_u32(out, (uint32_t)strlen(names[i]) + 1);
    }
    for (size_t i = 0; i < k; i++) ads_put(out, names[i], strlen(names[i]) + 1);
}

uint32_t ads_sum_info_reply_len(size_t k) { return (uint32_t)(k * (8 + INFO_REPLY_MAX)); }

bool ads_sum_rw_parse(const uint8_t *p, size_t n, size_t k, uint32_t *errs, const uint8_t **data, uint32_t *lens) {
    if (n / 8 < k) return false;
    size_t off = 8 * k;
    for (size_t i = 0; i < k; i++) {
        errs[i] = ads_u32(p + 8 * i);
        lens[i] = ads_u32(p + 8 * i + 4);
        if (lens[i] > n - off) return false;
        data[i] = p + off;
        off += lens[i];
    }
    return true;
}

/* ============================================================ symbols */

void ads_symbol_free(ads_symbol *s) {
    free(s->name);
    free(s->type);
    free(s->comment);
    *s = (ads_symbol){0};
}

/* A string of n bytes at p (not necessarily terminated), as UTF-8 for JSON: the
 * PLC writes names in Windows-1252, which is Latin-1 for every byte we keep. */
static char *latin1(const uint8_t *p, size_t n) {
    char *o = malloc(2 * n + 1);
    if (!o) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < n && p[i]; i++) {
        if (p[i] < 0x80) o[k++] = (char)p[i];
        else {
            o[k++] = (char)(0xC0 | p[i] >> 6);
            o[k++] = (char)(0x80 | (p[i] & 0x3F));
        }
    }
    o[k] = 0;
    return o;
}

bool ads_parse_symbol(const uint8_t *p, size_t n, ads_symbol *out, size_t *used) {
    *out = (ads_symbol){0};
    if (n < 30) return false;
    uint32_t len = ads_u32(p);
    if (len < 30 || len > n) return false;
    uint16_t nl = ads_u16(p + 24), tl = ads_u16(p + 26), cl = ads_u16(p + 28);
    if ((size_t)30 + nl + 1 + tl + 1 + cl > len) return false;
    out->ig = ads_u32(p + 4);
    out->io = ads_u32(p + 8);
    out->size = ads_u32(p + 12);
    out->adst = ads_u32(p + 16);
    out->flags = ads_u32(p + 20);
    const uint8_t *s = p + 30;
    out->name = latin1(s, nl);
    out->type = latin1(s + nl + 1, tl);
    out->comment = latin1(s + nl + 1 + tl + 1, cl);
    if (!out->name || !out->type || !out->comment) {
        ads_symbol_free(out);
        return false;
    }
    *used = len;
    return true;
}

static int cmp_symbol(const void *a, const void *b) {
    return strcasecmp(((const ads_symbol *)a)->name, ((const ads_symbol *)b)->name);
}

void ads_symbols_free(ads_symbols *t) {
    for (size_t i = 0; i < t->n; i++) ads_symbol_free(&t->s[i]);
    free(t->s);
    *t = (ads_symbols){0};
}

bool ads_parse_symbols(const uint8_t *p, size_t n, ads_symbols *out, char **why) {
    *out = (ads_symbols){0};
    size_t cap = 0, off = 0;
    while (off < n) {
        if (n - off < 4 || !ads_u32(p + off)) break; /* padding at the end */
        ads_symbol s;
        size_t used = 0;
        if (!ads_parse_symbol(p + off, n - off, &s, &used)) {
            ads_symbols_free(out);
            return fail_why(why, "malformed symbol entry at byte %zu", off), false;
        }
        if (out->n == cap) {
            size_t nc = cap ? cap * 2 : 256;
            ads_symbol *g = realloc(out->s, nc * sizeof *g);
            if (!g) {
                ads_symbol_free(&s);
                ads_symbols_free(out);
                return fail_why(why, "out of memory"), false;
            }
            out->s = g;
            cap = nc;
        }
        out->s[out->n++] = s;
        off += used;
    }
    if (out->n) qsort(out->s, out->n, sizeof *out->s, cmp_symbol);
    return true;
}

const ads_symbol *ads_symbols_find(const ads_symbols *t, const char *name) {
    if (!t->n) return NULL;
    ads_symbol key = {.name = (char *)name};
    return bsearch(&key, t->s, t->n, sizeof *t->s, cmp_symbol);
}

size_t ads_symbols_lower(const ads_symbols *t, const char *name, size_t len) {
    size_t lo = 0, hi = t->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (strncasecmp(t->s[mid].name, name, len) < 0) lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* ============================================================ datatypes */

static void dtype_free(ads_dtype *d) {
    free(d->name);
    free(d->type);
    free(d->comment);
    free(d->dims);
    for (size_t i = 0; i < d->nsub; i++) dtype_free(&d->sub[i]);
    free(d->sub);
    *d = (ads_dtype){0};
}

void ads_dtypes_free(ads_dtypes *t) {
    for (size_t i = 0; i < t->n; i++) dtype_free(&t->t[i]);
    free(t->t);
    *t = (ads_dtypes){0};
}

/* One datatype entry: entryLength, version, hash, typeHash, size, offs, dataType,
 * flags, nameLength, typeLength, commentLength, arrayDim, subItems, then name, type,
 * comment (each terminated), array info, sub items (entries themselves), and
 * whatever newer runtimes append (GUID, attributes, enum infos), skipped by length. */
static bool parse_dtype(const uint8_t *p, size_t n, int depth, ads_dtype *d, size_t *used) {
    *d = (ads_dtype){0};
    if (depth > ADS_MAX_DEPTH || n < 42) return false;
    uint32_t len = ads_u32(p);
    if (len < 42 || len > n) return false;
    d->size = ads_u32(p + 16);
    d->offs = ads_u32(p + 20);
    d->adst = ads_u32(p + 24);
    d->flags = ads_u32(p + 28);
    uint16_t nl = ads_u16(p + 32), tl = ads_u16(p + 34), cl = ads_u16(p + 36), nd = ads_u16(p + 38),
             ns = ads_u16(p + 40);
    size_t off = 42;
    if ((size_t)nl + 1 + tl + 1 + cl + 1 > len - off) return false;
    d->name = latin1(p + off, nl);
    off += (size_t)nl + 1;
    d->type = latin1(p + off, tl);
    off += (size_t)tl + 1;
    d->comment = latin1(p + off, cl);
    off += (size_t)cl + 1;
    if (!d->name || !d->type || !d->comment) goto bad;
    if (nd) {
        if (nd > 6 || (size_t)nd * 8 > len - off) goto bad;
        d->dims = calloc(nd, sizeof *d->dims);
        if (!d->dims) goto bad;
        for (uint16_t i = 0; i < nd; i++) {
            d->dims[i].lower = (int32_t)ads_u32(p + off);
            d->dims[i].count = ads_u32(p + off + 4);
            off += 8;
        }
        d->ndims = nd;
    }
    if (ns) {
        d->sub = calloc(ns, sizeof *d->sub);
        if (!d->sub) goto bad;
        for (uint16_t i = 0; i < ns; i++) {
            size_t u = 0;
            if (!parse_dtype(p + off, len - off, depth + 1, &d->sub[i], &u)) {
                d->nsub = i + 1; /* free what was filled */
                goto bad;
            }
            off += u;
            d->nsub = i + 1;
        }
    }
    *used = len;
    return true;
bad:
    dtype_free(d);
    return false;
}

static int cmp_dtype(const void *a, const void *b) {
    return strcasecmp(((const ads_dtype *)a)->name, ((const ads_dtype *)b)->name);
}

bool ads_parse_dtypes(const uint8_t *p, size_t n, ads_dtypes *out, char **why) {
    *out = (ads_dtypes){0};
    size_t cap = 0, off = 0;
    while (off < n) {
        if (n - off < 4 || !ads_u32(p + off)) break;
        ads_dtype d;
        size_t used = 0;
        if (!parse_dtype(p + off, n - off, 0, &d, &used)) {
            ads_dtypes_free(out);
            return fail_why(why, "malformed datatype entry at byte %zu", off), false;
        }
        if (out->n == cap) {
            size_t nc = cap ? cap * 2 : 128;
            ads_dtype *g = realloc(out->t, nc * sizeof *g);
            if (!g) {
                dtype_free(&d);
                ads_dtypes_free(out);
                return fail_why(why, "out of memory"), false;
            }
            out->t = g;
            cap = nc;
        }
        out->t[out->n++] = d;
        off += used;
    }
    if (out->n) qsort(out->t, out->n, sizeof *out->t, cmp_dtype);
    return true;
}

const ads_dtype *ads_dtypes_find(const ads_dtypes *t, const char *name) {
    if (!t || !t->n || !name) return NULL;
    ads_dtype key = {.name = (char *)name};
    return bsearch(&key, t->t, t->n, sizeof *t->t, cmp_dtype);
}

/* ============================================================ IEC types */

static const struct {
    const char *name;
    ads_base t;
} BASES[] = {
    {"BOOL", ADS_T_BOOL},    {"BIT", ADS_T_BOOL},       {"BYTE", ADS_T_BYTE},       {"SINT", ADS_T_SINT},
    {"USINT", ADS_T_USINT},  {"WORD", ADS_T_WORD},      {"INT", ADS_T_INT},         {"UINT", ADS_T_UINT},
    {"DWORD", ADS_T_DWORD},  {"DINT", ADS_T_DINT},      {"UDINT", ADS_T_UDINT},     {"LWORD", ADS_T_LWORD},
    {"LINT", ADS_T_LINT},    {"ULINT", ADS_T_ULINT},    {"REAL", ADS_T_REAL},       {"LREAL", ADS_T_LREAL},
    {"TIME", ADS_T_TIME},    {"LTIME", ADS_T_LTIME},    {"TOD", ADS_T_TOD},         {"TIME_OF_DAY", ADS_T_TOD},
    {"LTOD", ADS_T_LTOD},    {"LTIME_OF_DAY", ADS_T_LTOD}, {"DATE", ADS_T_DATE},    {"D", ADS_T_DATE},
    {"DT", ADS_T_DT},        {"DATE_AND_TIME", ADS_T_DT}, {"LDATE", ADS_T_LDATE},   {"LDT", ADS_T_LDT},
    {"LDATE_AND_TIME", ADS_T_LDT},
    /* pointers and references read as addresses (numbers) */
    {"PVOID", ADS_T_ULINT},  {"UXINT", ADS_T_ULINT},    {"XINT", ADS_T_LINT},       {"XWORD", ADS_T_LWORD},
};

ads_base ads_base_parse(const char *type, uint32_t *len) {
    if (!type) return ADS_T_NONE;
    while (*type == ' ') type++;
    bool w = !strncasecmp(type, "WSTRING", 7), s = !w && !strncasecmp(type, "STRING", 6);
    if (w || s) {
        const char *q = type + (w ? 7 : 6);
        while (*q == ' ') q++;
        uint32_t l = 80;
        if (*q == '(' || *q == '[') {
            char *end = NULL;
            unsigned long v = strtoul(q + 1, &end, 10);
            if (!end || (*end != ')' && *end != ']') || v == 0 || v > 65535) return ADS_T_NONE;
            l = (uint32_t)v;
            q = end + 1;
            while (*q == ' ') q++;
        }
        if (*q) return ADS_T_NONE;
        if (len) *len = l;
        return w ? ADS_T_WSTRING : ADS_T_STRING;
    }
    size_t n = strlen(type);
    while (n && type[n - 1] == ' ') n--;
    for (size_t i = 0; i < sizeof BASES / sizeof *BASES; i++)
        if (strlen(BASES[i].name) == n && !strncasecmp(BASES[i].name, type, n)) return BASES[i].t;
    return ADS_T_NONE;
}

const char *ads_base_name(ads_base t) {
    static const char *N[] = {"",      "BOOL",  "BYTE",  "SINT",  "USINT", "WORD",  "INT",  "UINT",   "DWORD",
                              "DINT",  "UDINT", "LWORD", "LINT",  "ULINT", "REAL",  "LREAL", "STRING", "WSTRING",
                              "TIME",  "LTIME", "TOD",   "LTOD",  "DATE",  "DT",    "LDATE", "LDT"};
    return (size_t)t < sizeof N / sizeof *N ? N[t] : "";
}

uint32_t ads_base_size(ads_base t, uint32_t len) {
    switch (t) {
    case ADS_T_BOOL: case ADS_T_BYTE: case ADS_T_SINT: case ADS_T_USINT: return 1;
    case ADS_T_WORD: case ADS_T_INT: case ADS_T_UINT: return 2;
    case ADS_T_DWORD: case ADS_T_DINT: case ADS_T_UDINT: case ADS_T_REAL: case ADS_T_TIME: case ADS_T_TOD:
    case ADS_T_DATE: case ADS_T_DT: return 4;
    case ADS_T_LWORD: case ADS_T_LINT: case ADS_T_ULINT: case ADS_T_LREAL: case ADS_T_LTIME: case ADS_T_LTOD:
    case ADS_T_LDATE: case ADS_T_LDT: return 8;
    case ADS_T_STRING: return len + 1;
    case ADS_T_WSTRING: return 2 * (len + 1);
    default: return 0;
    }
}

ads_base ads_base_of_adst(uint32_t adst, uint32_t size) {
    switch (adst) {
    case ADST_INT8: return ADS_T_SINT;
    case ADST_UINT8: return ADS_T_USINT;
    case ADST_INT16: return ADS_T_INT;
    case ADST_UINT16: return ADS_T_UINT;
    case ADST_INT32: return ADS_T_DINT;
    case ADST_UINT32: return ADS_T_UDINT;
    case ADST_INT64: return ADS_T_LINT;
    case ADST_UINT64: return ADS_T_ULINT;
    case ADST_REAL32: return ADS_T_REAL;
    case ADST_REAL64: return ADS_T_LREAL;
    case ADST_BIT: return ADS_T_BOOL;
    case ADST_STRING: return size ? ADS_T_STRING : ADS_T_NONE;
    case ADST_WSTRING: return size >= 2 ? ADS_T_WSTRING : ADS_T_NONE;
    default: return ADS_T_NONE;
    }
}

bool ads_parse_array_type(const char *type, ads_dim *dims, uint16_t *ndims, uint16_t max, char **elem) {
    if (!type) return false;
    while (*type == ' ') type++;
    if (strncasecmp(type, "ARRAY", 5)) return false;
    const char *q = type + 5;
    while (*q == ' ') q++;
    if (*q++ != '[') return false;
    uint16_t n = 0;
    for (;;) {
        while (*q == ' ') q++;
        char *end = NULL;
        errno = 0;
        long lo = strtol(q, &end, 10);
        if (end == q || errno) return false;
        q = end;
        while (*q == ' ') q++;
        if (q[0] != '.' || q[1] != '.') return false;
        q += 2;
        while (*q == ' ') q++;
        long hi = strtol(q, &end, 10);
        if (end == q || errno || hi < lo || lo < INT32_MIN || hi > INT32_MAX || n >= max) return false;
        dims[n].lower = (int32_t)lo;
        dims[n].count = (uint32_t)(hi - lo + 1);
        n++;
        q = end;
        while (*q == ' ') q++;
        if (*q == ',') {
            q++;
            continue;
        }
        if (*q++ != ']') return false;
        break;
    }
    while (*q == ' ') q++;
    if (strncasecmp(q, "OF", 2) || (q[2] != ' ')) return false;
    q += 2;
    while (*q == ' ') q++;
    if (!*q) return false;
    *ndims = n;
    if (elem && !(*elem = strdup(q))) return false;
    return true;
}

/* What a type name resolves to: an elementary type (through aliases and enums), an
 * array, a structure, or nothing known. */
typedef struct {
    ads_base base;
    uint32_t slen;           /* strings: declared length */
    const ads_dtype *d;      /* structure (nsub) or array (ndims) from the table, if any */
    ads_dim dims[6];         /* array: from the table or the type string */
    uint16_t ndims;
    char *elem;              /* array: the element type (malloc'd) */
    const ads_dtype *struct_; /* a structure */
} resolved;

static void resolved_free(resolved *r) { free(r->elem); }

static bool resolve_type(const ads_dtypes *dt, const char *type, uint32_t adst, uint32_t size, int depth, resolved *r) {
    memset(r, 0, sizeof *r);
    if (depth > ADS_MAX_DEPTH) return false;
    uint32_t sl = 80;
    ads_base b = ads_base_parse(type, &sl);
    if (b != ADS_T_NONE) {
        r->base = b;
        r->slen = sl;
        if (b == ADS_T_STRING && size >= 1 && !strchr(type, '(') && !strchr(type, '['))
            r->slen = size - 1; /* "STRING" with the size reported */
        if (b == ADS_T_WSTRING && size >= 2 && !strchr(type, '(') && !strchr(type, '['))
            r->slen = size / 2 - 1;
        return true;
    }
    if (ads_parse_array_type(type, r->dims, &r->ndims, 6, &r->elem)) return true;
    const ads_dtype *d = ads_dtypes_find(dt, type);
    if (d) {
        if (d->ndims && d->type && *d->type) {
            for (uint16_t i = 0; i < d->ndims; i++) r->dims[i] = d->dims[i];
            r->ndims = d->ndims;
            r->elem = strdup(d->type);
            return r->elem != NULL;
        }
        if (d->nsub) {
            r->struct_ = d;
            return true;
        }
        if (d->type && *d->type && strcasecmp(d->type, type)) /* alias or enum: its base */
            return resolve_type(dt, d->type, d->adst, d->size, depth + 1, r);
        b = ads_base_of_adst(d->adst, d->size);
        if (b != ADS_T_NONE) {
            r->base = b;
            r->slen = b == ADS_T_STRING ? d->size - 1 : b == ADS_T_WSTRING ? d->size / 2 - 1 : 0;
            return true;
        }
        return false;
    }
    b = ads_base_of_adst(adst, size);
    if (b == ADS_T_NONE) return false;
    r->base = b;
    r->slen = b == ADS_T_STRING ? size - 1 : b == ADS_T_WSTRING ? size / 2 - 1 : 0;
    return true;
}

static const char *base_datatype(ads_base b) {
    switch (b) {
    case ADS_T_BOOL: return "bool";
    case ADS_T_BYTE: case ADS_T_USINT: return "uint8";
    case ADS_T_SINT: return "int8";
    case ADS_T_WORD: case ADS_T_UINT: return "uint16";
    case ADS_T_INT: return "int16";
    case ADS_T_DWORD: case ADS_T_UDINT: case ADS_T_TIME: case ADS_T_TOD: return "uint32";
    case ADS_T_DINT: return "int32";
    case ADS_T_LWORD: case ADS_T_ULINT: return "uint64";
    case ADS_T_LINT: return "int64";
    case ADS_T_REAL: return "float";
    case ADS_T_LREAL: case ADS_T_LTIME: case ADS_T_LTOD: return "double";
    case ADS_T_STRING: case ADS_T_WSTRING: return "string";
    case ADS_T_DATE: case ADS_T_DT: case ADS_T_LDATE: case ADS_T_LDT: return "datetime";
    default: return "json";
    }
}

ads_typeinfo ads_type_info(const ads_dtypes *dt, const char *type, uint32_t adst, uint32_t size) {
    ads_typeinfo ti = {.datatype = "json"};
    resolved r;
    if (!resolve_type(dt, type, adst, size, 0, &r)) return ti;
    if (!r.elem && !r.struct_) {
        ti.base = r.base;
        ti.datatype = base_datatype(r.base);
        ti.integral = r.base >= ADS_T_BYTE && r.base <= ADS_T_ULINT;
        ti.numeric = ti.integral || r.base == ADS_T_REAL || r.base == ADS_T_LREAL || r.base == ADS_T_TIME ||
                     r.base == ADS_T_LTIME || r.base == ADS_T_TOD || r.base == ADS_T_LTOD;
        ti.writable = true;
    }
    resolved_free(&r);
    return ti;
}

/* ---- decode */

static size_t type_size(const ads_dtypes *dt, const resolved *r, int depth);

static size_t resolved_elem_size(const ads_dtypes *dt, const char *elem, int depth) {
    resolved e;
    if (!resolve_type(dt, elem, 0, 0, depth + 1, &e)) return 0;
    size_t s = type_size(dt, &e, depth + 1);
    resolved_free(&e);
    return s;
}

static size_t type_size(const ads_dtypes *dt, const resolved *r, int depth) {
    if (depth > ADS_MAX_DEPTH) return 0;
    if (r->struct_) return r->struct_->size;
    if (r->elem) {
        size_t es = resolved_elem_size(dt, r->elem, depth), total = es;
        for (uint16_t i = 0; i < r->ndims; i++) {
            if (r->dims[i].count && total > SIZE_MAX / r->dims[i].count) return 0;
            total *= r->dims[i].count;
        }
        return total;
    }
    return ads_base_size(r->base, r->slen);
}

static char *utf8_of_utf16le(const uint8_t *p, size_t units) {
    char *o = malloc(units * 3 + 1);
    if (!o) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < units; i++) {
        uint32_t c = ads_u16(p + 2 * i);
        if (!c) break;
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < units) {
            uint32_t lo = ads_u16(p + 2 * (i + 1));
            if (lo >= 0xDC00 && lo < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                i++;
            } else {
                c = 0xFFFD;
            }
        } else if (c >= 0xD800 && c < 0xE000) {
            c = 0xFFFD;
        }
        if (c < 0x80) o[k++] = (char)c;
        else if (c < 0x800) o[k++] = (char)(0xC0 | c >> 6), o[k++] = (char)(0x80 | (c & 0x3F));
        else if (c < 0x10000) {
            o[k++] = (char)(0xE0 | c >> 12);
            o[k++] = (char)(0x80 | ((c >> 6) & 0x3F));
            o[k++] = (char)(0x80 | (c & 0x3F));
        } else {
            char *g = realloc(o, units * 3 + 2 + k); /* 4 bytes for 2 units: fits, but be safe */
            if (!g) {
                free(o);
                return NULL;
            }
            o = g;
            o[k++] = (char)(0xF0 | c >> 18);
            o[k++] = (char)(0x80 | ((c >> 12) & 0x3F));
            o[k++] = (char)(0x80 | ((c >> 6) & 0x3F));
            o[k++] = (char)(0x80 | (c & 0x3F));
        }
    }
    o[k] = 0;
    return o;
}

static cJSON *date_json(int64_t ms) {
    char b[32];
    if (ms < 0 || ms >= 253402300800000LL) return NULL; /* 9999-12-31 */
    return cJSON_CreateString(gw_ts_format(ms, b));
}

static cJSON *decode_base(ads_base b, uint32_t slen, const uint8_t *p, size_t n, char **why) {
    size_t need = ads_base_size(b, slen);
    if (b == ADS_T_STRING || b == ADS_T_WSTRING) {
        if (!n) return fail_why(why, "no data for a %s", ads_base_name(b));
        if (need > n) need = n; /* take what came */
    } else if (n < need) {
        return fail_why(why, "%zu bytes for a %s", n, ads_base_name(b));
    }
    switch (b) {
    case ADS_T_BOOL: return cJSON_CreateBool(p[0] != 0);
    case ADS_T_BYTE: case ADS_T_USINT: return cJSON_CreateNumber(p[0]);
    case ADS_T_SINT: return cJSON_CreateNumber((int8_t)p[0]);
    case ADS_T_WORD: case ADS_T_UINT: return cJSON_CreateNumber(ads_u16(p));
    case ADS_T_INT: return cJSON_CreateNumber((int16_t)ads_u16(p));
    case ADS_T_DWORD: case ADS_T_UDINT: case ADS_T_TIME: case ADS_T_TOD: return cJSON_CreateNumber(ads_u32(p));
    case ADS_T_DINT: return cJSON_CreateNumber((int32_t)ads_u32(p));
    case ADS_T_LWORD: case ADS_T_ULINT: return cJSON_CreateNumber((double)ads_u64(p));
    case ADS_T_LINT: return cJSON_CreateNumber((double)(int64_t)ads_u64(p));
    case ADS_T_REAL: {
        uint32_t u = ads_u32(p);
        float f;
        memcpy(&f, &u, 4);
        if (!isfinite(f)) return cJSON_CreateNull();
        return cJSON_CreateNumber(f);
    }
    case ADS_T_LREAL: {
        uint64_t u = ads_u64(p);
        double d;
        memcpy(&d, &u, 8);
        if (!isfinite(d)) return cJSON_CreateNull();
        return cJSON_CreateNumber(d);
    }
    case ADS_T_LTIME: case ADS_T_LTOD: return cJSON_CreateNumber((double)ads_u64(p) / 1e6);
    case ADS_T_DATE: case ADS_T_DT: {
        cJSON *j = date_json((int64_t)ads_u32(p) * 1000);
        return j ? j : (cJSON *)fail_why(why, "date out of range");
    }
    case ADS_T_LDATE: case ADS_T_LDT: {
        cJSON *j = date_json((int64_t)(ads_u64(p) / 1000000));
        return j ? j : (cJSON *)fail_why(why, "date out of range");
    }
    case ADS_T_STRING: {
        char *s = latin1(p, need);
        cJSON *j = s ? cJSON_CreateString(s) : NULL;
        free(s);
        return j;
    }
    case ADS_T_WSTRING: {
        char *s = utf8_of_utf16le(p, need / 2);
        cJSON *j = s ? cJSON_CreateString(s) : NULL;
        free(s);
        return j;
    }
    default: return fail_why(why, "unsupported type");
    }
}

static cJSON *decode_r(const ads_dtypes *dt, const char *type, uint32_t adst, const uint8_t *p, size_t n, int depth,
                       size_t *left, char **why);

/* The datatype table comes from the PLC: its dimensions and sizes are not trusted. Every
 * element must take bytes of the value (no zero-size blocks, no overflowing products), and
 * a decode creates at most a number of JSON nodes proportional to the value's size. */
static cJSON *decode_array(const ads_dtypes *dt, const char *elem, const ads_dim *dims, uint16_t nd, size_t es,
                           const uint8_t *p, size_t n, int depth, size_t *left, char **why) {
    size_t block = es;
    for (uint16_t i = 1; i < nd; i++) {
        if (!dims[i].count || block > n / dims[i].count) return fail_why(why, "%zu bytes for the array", n);
        block *= dims[i].count;
    }
    if (!block || dims[0].count > n / block) return fail_why(why, "%zu bytes for the array", n);
    cJSON *a = cJSON_CreateArray();
    for (uint32_t i = 0; i < dims[0].count; i++) {
        cJSON *e = nd > 1 ? decode_array(dt, elem, dims + 1, (uint16_t)(nd - 1), es, p + (size_t)i * block, block,
                                         depth + 1, left, why)
                          : decode_r(dt, elem, 0, p + (size_t)i * block, block, depth + 1, left, why);
        if (!e) {
            cJSON_Delete(a);
            return NULL;
        }
        cJSON_AddItemToArray(a, e);
    }
    return a;
}

static cJSON *decode_r(const ads_dtypes *dt, const char *type, uint32_t adst, const uint8_t *p, size_t n, int depth,
                       size_t *left, char **why) {
    if (depth > ADS_MAX_DEPTH) return fail_why(why, "types nested too deep");
    if (!*left) return fail_why(why, "more members than the value has bytes for");
    (*left)--;
    resolved r;
    if (!resolve_type(dt, type, adst, (uint32_t)(n > UINT32_MAX ? UINT32_MAX : n), depth, &r))
        return fail_why(why, "unknown type %s", type && *type ? type : "(none)");
    cJSON *out = NULL;
    if (r.struct_) {
        if (r.struct_->size && n < r.struct_->size)
            return fail_why(why, "%zu bytes for %s of %u bytes", n, r.struct_->name, r.struct_->size);
        out = cJSON_CreateObject();
        for (size_t i = 0; i < r.struct_->nsub; i++) {
            const ads_dtype *m = &r.struct_->sub[i];
            if (m->offs > n || m->size > n - m->offs) continue; /* e.g. a member behind a reference */
            char *mw = NULL;
            cJSON *v = decode_r(dt, m->type, m->adst, p + m->offs, m->size, depth + 1, left, &mw);
            free(mw);
            if (!v) continue; /* a member we cannot decode (a reference, an interface): left out */
            cJSON_AddItemToObject(out, m->name, v);
        }
    } else if (r.elem) {
        size_t es = resolved_elem_size(dt, r.elem, depth);
        if (!es || r.ndims == 0) {
            fail_why(why, "unknown element type %s", r.elem);
        } else {
            out = decode_array(dt, r.elem, r.dims, r.ndims, es, p, n, depth, left, why);
        }
    } else {
        out = decode_base(r.base, r.slen, p, n, why);
    }
    resolved_free(&r);
    return out;
}

cJSON *ads_decode(const ads_dtypes *dt, const char *type, uint32_t adst, const uint8_t *p, size_t n, char **why) {
    /* every leaf takes at least a byte; structures add a node each, nested at most
     * ADS_MAX_DEPTH deep, and BIT members may share a byte */
    size_t left = 256 + (n < SIZE_MAX / 16 ? n * 16 : SIZE_MAX);
    return decode_r(dt, type, adst, p, n, 0, &left, why);
}

/* ---- encode */

/* A JSON number, or a bool/number string, as a double. */
static bool num_of(const cJSON *v, double *d) {
    if (cJSON_IsNumber(v)) return *d = v->valuedouble, true;
    if (cJSON_IsBool(v)) return *d = cJSON_IsTrue(v), true;
    if (cJSON_IsString(v) && *v->valuestring) {
        char *end = NULL;
        *d = strtod(v->valuestring, &end);
        return end && !*end && isfinite(*d);
    }
    return false;
}

static bool int_fits(double d, double lo, double hi) { return d == floor(d) && d >= lo && d <= hi; }

/* UTF-8 -> Latin-1; false when a character is outside it. */
static bool to_latin1(const char *s, uint8_t *out, size_t max, size_t *n) {
    size_t k = 0;
    for (const unsigned char *q = (const unsigned char *)s; *q;) {
        uint32_t c;
        if (*q < 0x80) c = *q++;
        else if ((*q & 0xE0) == 0xC0 && (q[1] & 0xC0) == 0x80) c = (uint32_t)(*q & 0x1F) << 6 | (q[1] & 0x3F), q += 2;
        else return false;
        if (c > 0xFF || k >= max) return false;
        out[k++] = (uint8_t)c;
    }
    *n = k;
    return true;
}

static bool to_utf16(const char *s, uint8_t *out, size_t max_units, size_t *n) {
    size_t k = 0;
    for (const unsigned char *q = (const unsigned char *)s; *q;) {
        uint32_t c;
        int len = *q < 0x80 ? 1 : (*q & 0xE0) == 0xC0 ? 2 : (*q & 0xF0) == 0xE0 ? 3 : (*q & 0xF8) == 0xF0 ? 4 : 0;
        if (!len) return false;
        c = len == 1 ? *q : len == 2 ? (*q & 0x1Fu) : len == 3 ? (*q & 0x0Fu) : (*q & 0x07u);
        for (int i = 1; i < len; i++) {
            if ((q[i] & 0xC0) != 0x80) return false;
            c = c << 6 | (q[i] & 0x3F);
        }
        q += len;
        if (c >= 0x10000) {
            if (k + 2 > max_units) return false;
            c -= 0x10000;
            put_le(out + 2 * k++, 0xD800 + (c >> 10), 2);
            put_le(out + 2 * k++, 0xDC00 + (c & 0x3FF), 2);
        } else {
            if (k + 1 > max_units) return false;
            put_le(out + 2 * k++, c, 2);
        }
    }
    *n = k;
    return true;
}

bool ads_encode(const ads_dtypes *dt, const char *type, uint32_t adst, uint32_t size, const cJSON *v, uint8_t *out,
                char **why) {
    resolved r;
    if (!resolve_type(dt, type, adst, size, 0, &r)) return fail_why(why, "unknown type %s", type ? type : ""), false;
    if (r.elem || r.struct_) {
        resolved_free(&r);
        return fail_why(why, "write the members of a %s one by one", r.struct_ ? "structure" : "array"), false;
    }
    ads_base b = r.base;
    uint32_t need = ads_base_size(b, r.slen);
    if (b == ADS_T_STRING || b == ADS_T_WSTRING) {
        if (size && size < need) need = size;
        if (need < (b == ADS_T_STRING ? 1u : 2u)) return fail_why(why, "no room for a %s", ads_base_name(b)), false;
    }
    if (size && need != size) return fail_why(why, "%s takes %u bytes, the variable %u", ads_base_name(b), need, size), false;
    memset(out, 0, need);
    double d = 0;
    if (b == ADS_T_STRING || b == ADS_T_WSTRING) {
        if (!cJSON_IsString(v)) return fail_why(why, "a %s needs a string", ads_base_name(b)), false;
        size_t k = 0;
        bool ok = b == ADS_T_STRING ? to_latin1(v->valuestring, out, need - 1, &k)
                                    : to_utf16(v->valuestring, out, need / 2 - 1, &k);
        if (!ok)
            return fail_why(why, "the text does not fit a %s(%u)%s", ads_base_name(b), r.slen,
                            b == ADS_T_STRING ? " (Latin-1 only)" : ""),
                   false;
        return true;
    }
    if (b == ADS_T_DATE || b == ADS_T_DT || b == ADS_T_LDATE || b == ADS_T_LDT) {
        int64_t ms;
        if (!gw_ts_parse(v, &ms) || ms < 0) return fail_why(why, "a %s needs a date", ads_base_name(b)), false;
        if (b == ADS_T_DATE) ms -= ms % 86400000;
        if (b == ADS_T_DATE || b == ADS_T_DT) {
            if (ms / 1000 > UINT32_MAX) return fail_why(why, "date out of range"), false;
            put_le(out, (uint64_t)(ms / 1000), 4);
        } else {
            if (ms > INT64_MAX / 1000000) return fail_why(why, "date out of range"), false;
            put_le(out, (uint64_t)ms * 1000000, 8);
        }
        return true;
    }
    if (!num_of(v, &d)) return fail_why(why, "a %s needs %s", ads_base_name(b), b == ADS_T_BOOL ? "true or false" : "a number"), false;
    switch (b) {
    case ADS_T_BOOL:
        if (d != 0 && d != 1) return fail_why(why, "a BOOL is true or false"), false;
        out[0] = (uint8_t)d;
        return true;
    case ADS_T_REAL: {
        if (!isfinite(d) || fabs(d) > 3.4028234663852886e38) return fail_why(why, "out of range for a REAL"), false;
        float f = (float)d;
        uint32_t u;
        memcpy(&u, &f, 4);
        put_le(out, u, 4);
        return true;
    }
    case ADS_T_LREAL: {
        uint64_t u;
        memcpy(&u, &d, 8);
        put_le(out, u, 8);
        return true;
    }
    case ADS_T_LTIME: case ADS_T_LTOD:
        if (d < 0 || d > 1.8e13) return fail_why(why, "out of range for a %s", ads_base_name(b)), false;
        put_le(out, (uint64_t)llround(d * 1e6), 8);
        return true;
    default: break;
    }
    static const struct {
        ads_base b;
        double lo, hi;
    } R[] = {{ADS_T_BYTE, 0, 255},
             {ADS_T_USINT, 0, 255},
             {ADS_T_SINT, -128, 127},
             {ADS_T_WORD, 0, 65535},
             {ADS_T_UINT, 0, 65535},
             {ADS_T_INT, -32768, 32767},
             {ADS_T_DWORD, 0, 4294967295.0},
             {ADS_T_UDINT, 0, 4294967295.0},
             {ADS_T_TIME, 0, 4294967295.0},
             {ADS_T_TOD, 0, 86399999},
             {ADS_T_DINT, -2147483648.0, 2147483647.0},
             {ADS_T_LWORD, 0, 18446744073709549568.0},
             {ADS_T_ULINT, 0, 18446744073709549568.0},
             {ADS_T_LINT, -9223372036854775808.0, 9223372036854774784.0}};
    for (size_t i = 0; i < sizeof R / sizeof *R; i++) {
        if (R[i].b != b) continue;
        if (!int_fits(d, R[i].lo, R[i].hi))
            return fail_why(why, "%g is out of range for a %s", d, ads_base_name(b)), false;
        uint64_t u = d < 0 ? (uint64_t)(int64_t)d : (uint64_t)d;
        put_le(out, u, (int)need);
        return true;
    }
    return fail_why(why, "cannot write a %s", ads_base_name(b)), false;
}

/* ============================================================ addresses */

void ads_addr_free(ads_addr *a) {
    free(a->type);
    free(a->name);
    *a = (ads_addr){0};
}

static bool parse_u32(const char *s, size_t n, uint32_t *out) {
    char b[24];
    if (!n || n >= sizeof b) return false;
    memcpy(b, s, n);
    b[n] = 0;
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(b, &end, 0);
    if (errno || *end || v > UINT32_MAX || b[0] == '-') return false;
    *out = (uint32_t)v;
    return true;
}

bool ads_parse_address(const char *address, ads_addr *out, char **why) {
    *out = (ads_addr){0};
    if (!address) return fail_why(why, "empty address"), false;
    while (*address == ' ') address++;
    size_t n = strlen(address);
    while (n && address[n - 1] == ' ') n--;
    if (!n) return fail_why(why, "empty address"), false;
    if (n > 1024) return fail_why(why, "address too long"), false;
    if (!strncasecmp(address, "ig=", 3)) {
        const char *comma = memchr(address, ',', n), *colon = memchr(address, ':', n);
        if (!comma || !colon || colon < comma || strncasecmp(comma + 1, "io=", 3))
            return fail_why(why, "a raw address is ig=<group>,io=<offset>:<type>"), false;
        if (!parse_u32(address + 3, (size_t)(comma - address - 3), &out->ig) ||
            !parse_u32(comma + 4, (size_t)(colon - comma - 4), &out->io))
            return fail_why(why, "ig and io must be numbers (decimal or 0x hex)"), false;
        out->type = gw_strndup(colon + 1, n - (size_t)(colon + 1 - address));
        uint32_t sl = 0;
        ads_base b = out->type ? ads_base_parse(out->type, &sl) : ADS_T_NONE;
        if (b == ADS_T_NONE) {
            fail_why(why, "unknown type %s (raw addresses take an elementary IEC type)", out->type ? out->type : "");
            ads_addr_free(out);
            return false;
        }
        out->size = ads_base_size(b, sl);
        out->raw = true;
        return true;
    }
    ads_path p;
    if (!ads_path_parse(address, &p, why)) return false;
    ads_path_free(&p);
    out->name = gw_strndup(address, n);
    return out->name != NULL;
}

void ads_path_free(ads_path *p) {
    for (size_t i = 0; i < p->n; i++) free(p->p[i].name);
    free(p->p);
    *p = (ads_path){0};
}

static bool ident_char(char c) { return isalnum((unsigned char)c) || c == '_' || c == '$' || (unsigned char)c >= 0x80; }

bool ads_path_parse(const char *s, ads_path *out, char **why) {
    *out = (ads_path){0};
    const char *q = s;
    while (*q == ' ') q++;
    if (*q == '.') q++; /* TwinCAT 2 globals: ".bVar" */
    size_t cap = 0;
    for (;;) {
        const char *st = q;
        while (ident_char(*q)) q++;
        if (q == st) {
            ads_path_free(out);
            return fail_why(why, "expected a name at \"%s\"", st), false;
        }
        if (out->n == cap) {
            size_t nc = cap ? cap * 2 : 4;
            if (nc > 64) {
                ads_path_free(out);
                return fail_why(why, "path too deep"), false;
            }
            ads_part *g = realloc(out->p, nc * sizeof *g);
            if (!g) {
                ads_path_free(out);
                return fail_why(why, "out of memory"), false;
            }
            out->p = g;
            cap = nc;
        }
        ads_part *pt = &out->p[out->n++];
        *pt = (ads_part){.name = gw_strndup(st, (size_t)(q - st))};
        if (!pt->name) {
            ads_path_free(out);
            return false;
        }
        while (*q == '[') {
            if (pt->nidx) { /* a[1][2]: an array of arrays; keep it as one more part */
                ads_path_free(out);
                return fail_why(why, "write a[1,2] rather than a[1][2]"), false;
            }
            q++;
            for (;;) {
                while (*q == ' ') q++;
                char *end = NULL;
                errno = 0;
                long v = strtol(q, &end, 10);
                if (end == q || errno || v < INT32_MIN || v > INT32_MAX || pt->nidx >= 6) {
                    ads_path_free(out);
                    return fail_why(why, "bad array index"), false;
                }
                pt->idx[pt->nidx++] = (int32_t)v;
                q = end;
                while (*q == ' ') q++;
                if (*q == ',') {
                    q++;
                    continue;
                }
                if (*q != ']') {
                    ads_path_free(out);
                    return fail_why(why, "expected ] after an index"), false;
                }
                q++;
                break;
            }
        }
        while (*q == ' ') q++;
        if (!*q) return true;
        if (*q != '.') {
            ads_path_free(out);
            return fail_why(why, "unexpected \"%c\"", *q), false;
        }
        q++;
    }
}

/* ============================================================ notifications */

int64_t ads_filetime_ms(uint64_t ft) {
    /* 100 ns since 1601-01-01 */
    const uint64_t EPOCH = 116444736000000000ULL;
    if (ft < EPOCH) return 0;
    return (int64_t)((ft - EPOCH) / 10000);
}

bool ads_parse_notification(const uint8_t *p, size_t n, ads_sample_cb cb, void *ctx) {
    if (n < 8) return false;
    uint32_t len = ads_u32(p), stamps = ads_u32(p + 4);
    if (len < 4 || len > n - 4) return false; /* the length counts the stamp count and the stamps */
    size_t off = 8, end = 4 + (size_t)len;
    for (uint32_t s = 0; s < stamps; s++) {
        if (end - off < 12) return false;
        int64_t ts = ads_filetime_ms(ads_u64(p + off));
        uint32_t samples = ads_u32(p + off + 8);
        off += 12;
        for (uint32_t k = 0; k < samples; k++) {
            if (end - off < 8) return false;
            uint32_t h = ads_u32(p + off), sz = ads_u32(p + off + 4);
            off += 8;
            if (sz > end - off) return false;
            if (cb) cb(ctx, ts, h, p + off, sz);
            off += sz;
        }
    }
    return true;
}

void ads_addnote_req(ads_buf *out, uint32_t ig, uint32_t io, uint32_t len, uint32_t mode, uint32_t max_delay_ms,
                     uint32_t cycle_ms) {
    ads_put_u32(out, ig);
    ads_put_u32(out, io);
    ads_put_u32(out, len);
    ads_put_u32(out, mode);
    ads_put_u32(out, max_delay_ms > 429496 ? UINT32_MAX : max_delay_ms * 10000);
    ads_put_u32(out, cycle_ms > 429496 ? UINT32_MAX : cycle_ms * 10000);
    uint8_t reserved[16] = {0};
    ads_put(out, reserved, sizeof reserved);
}

/* ============================================================ route registration */

static const uint8_t ROUTE_MAGIC[4] = {0x03, 0x66, 0x14, 0x71};
#define ROUTE_SVC_ADD 6u
#define ROUTE_TAG_ERROR 0x0001
#define ROUTE_TAG_PASSWORD 0x0002
#define ROUTE_TAG_HOST 0x0005
#define ROUTE_TAG_NETID 0x0007
#define ROUTE_TAG_TEMPORARY 0x0009
#define ROUTE_TAG_NAME 0x000C
#define ROUTE_TAG_USERNAME 0x000D

static void route_tag(ads_buf *b, uint16_t tag, const char *s) {
    ads_put_u16(b, tag);
    ads_put_u16(b, (uint16_t)(strlen(s) + 1));
    ads_put(b, s, strlen(s) + 1);
}

void ads_route_req(ads_buf *out, uint32_t invoke, const ads_netid *ours, const char *route_name, const char *host,
                   const char *username, const char *password, bool temporary) {
    ads_put(out, ROUTE_MAGIC, 4);
    ads_put_u32(out, invoke);
    ads_put_u32(out, ROUTE_SVC_ADD);
    ads_put(out, ours->b, 6);
    ads_put_u16(out, 10000); /* the system service port */
    ads_put_u32(out, temporary ? 6 : 5);
    route_tag(out, ROUTE_TAG_NAME, route_name);
    ads_put_u16(out, ROUTE_TAG_NETID);
    ads_put_u16(out, 6);
    ads_put(out, ours->b, 6);
    route_tag(out, ROUTE_TAG_USERNAME, username);
    route_tag(out, ROUTE_TAG_PASSWORD, password);
    route_tag(out, ROUTE_TAG_HOST, host);
    if (temporary) {
        ads_put_u16(out, ROUTE_TAG_TEMPORARY);
        ads_put_u16(out, 0);
    }
}

bool ads_route_reply(const uint8_t *p, size_t n, uint32_t invoke, uint32_t *code) {
    if (n < 24 || memcmp(p, ROUTE_MAGIC, 4) || ads_u32(p + 4) != invoke || ads_u32(p + 8) != (0x80000000u | ROUTE_SVC_ADD))
        return false;
    uint32_t count = ads_u32(p + 20);
    size_t off = 24;
    *code = 0;
    for (uint32_t i = 0; i < count && n - off >= 4; i++) {
        uint16_t tag = ads_u16(p + off), len = ads_u16(p + off + 2);
        off += 4;
        if (len > n - off) return false;
        if (tag == ROUTE_TAG_ERROR && len >= 4) *code = ads_u32(p + off);
        off += len;
    }
    return true;
}
