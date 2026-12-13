/* Beckhoff ADS as a PLC (or anything answering on port 48898/48899) may send it, symbol
 * paths from configuration and the API, and values encoded for writes. The first byte
 * picks what the rest of the input is:
 *   0 a received byte stream (AMS/TCP frames)
 *   1 a symbol upload, then lookups of the names it holds
 *   2 "<type>\0<datatype upload>": the datatypes, then the rest decoded as <type>
 *   3 a sum reply (the next byte: the number of items asked for)
 *   4 a DeviceNotification
 *   5 an address and a path; also a route reply
 *   6 "<IEC type>\0<JSON value>": encoded, and what encodes must decode again */
#include <strings.h>

#include "fuzz_common.h"
#include "gw_ads.h"

static void stream(const uint8_t *p, size_t n) {
    for (int i = 0; i < 64 && n; i++) {
        size_t fs = ads_frame_size(p, n);
        if (fs == 0 || fs == SIZE_MAX) break;
        if (fs > n || fs < ADS_TCP_HDR) abort();
        ads_hdr h;
        const uint8_t *d;
        size_t dn;
        if (ads_parse_frame(p, fs, &h, &d, &dn) && (d < p || d + dn > p + fs)) abort();
        p += fs;
        n -= fs;
    }
}

static void symbols(const uint8_t *p, size_t n) {
    ads_symbols t = {0};
    char *why = NULL;
    if (!ads_parse_symbols(p, n, &t, &why)) {
        if (!why) abort();
        free(why);
        return;
    }
    for (size_t i = 0; i < t.n; i++) {
        if (!t.s[i].name || !t.s[i].type || !t.s[i].comment) abort();
        if (i < 16 && !ads_symbols_find(&t, t.s[i].name)) abort();
        if (i + 1 < t.n && strcasecmp(t.s[i].name, t.s[i + 1].name) > 0) abort(); /* sorted */
        size_t lo = ads_symbols_lower(&t, t.s[i].name, strlen(t.s[i].name));
        if (lo > i) abort();
    }
    ads_symbols_free(&t);
}

static void dtypes(const uint8_t *data, size_t size) {
    char *type, *rest;
    fz_split(data, size, &type, &rest);
    const uint8_t *z = memchr(data, 0, size);
    const uint8_t *tp = z ? z + 1 : data + size;
    size_t tn = z ? size - (size_t)(tp - data) : 0;
    ads_dtypes t = {0};
    char *why = NULL;
    if (ads_parse_dtypes(tp, tn, &t, &why)) {
        for (size_t i = 0; i < t.n && i < 16; i++)
            if (!ads_dtypes_find(&t, t.t[i].name)) abort();
        uint32_t adst = tn ? tp[0] % 70 : 0;
        (void)ads_type_info(&t, type, adst, (uint32_t)tn);
        char *dw = NULL;
        cJSON *v = ads_decode(&t, type, adst, tp, tn, &dw);
        if (!v && !dw) abort();
        cJSON_Delete(v);
        free(dw);
        ads_dtypes_free(&t);
    } else if (!why) {
        abort();
    }
    free(why);
    free(type);
    free(rest);
}

static void sums(const uint8_t *p, size_t n) {
    if (!n) return;
    size_t k = (size_t)(p[0] % 32) + 1;
    p++, n--;
    ads_item items[32];
    for (size_t i = 0; i < k; i++) items[i] = (ads_item){0x4020, (uint32_t)i, (uint32_t)(i % 9)};
    uint32_t errs[32], lens[32];
    const uint8_t *data[32];
    if (ads_sum_read_parse(p, n, items, k, errs, data))
        for (size_t i = 0; i < k; i++)
            if (data[i] && (data[i] < p || data[i] + items[i].len > p + n)) abort();
    (void)ads_sum_codes_parse(p, n, k, errs);
    if (ads_sum_rw_parse(p, n, k, errs, data, lens))
        for (size_t i = 0; i < k; i++)
            if (data[i] && (data[i] < p || data[i] + lens[i] > p + n)) abort();
}

typedef struct {
    const uint8_t *lo, *hi;
} span;

static void sample(void *ctx, int64_t ts, uint32_t handle, const uint8_t *data, uint32_t len) {
    span *s = ctx;
    (void)ts;
    (void)handle;
    if (data < s->lo || data + len > s->hi) abort();
}

static void addresses(const uint8_t *data, size_t size) {
    char *s = fz_str(data, size);
    ads_addr a;
    char *why = NULL;
    if (ads_parse_address(s, &a, &why)) {
        if (a.raw && (!a.type || !a.size)) abort();
        if (!a.raw && !a.name) abort();
        ads_addr_free(&a);
    } else if (!why) {
        abort();
    }
    free(why);
    why = NULL;
    ads_path path;
    if (ads_path_parse(s, &path, &why)) {
        for (size_t i = 0; i < path.n; i++)
            if (!path.p[i].name || path.p[i].nidx < 0 || path.p[i].nidx > 6) abort();
        ads_path_free(&path);
    } else if (!why) {
        abort();
    }
    free(why);
    free(s);
    uint32_t code;
    (void)ads_route_reply(data, size, size >= 8 ? ads_u32(data + 4) : 0, &code);
}

static void values(const uint8_t *data, size_t size) {
    char *type, *json;
    fz_split(data, size, &type, &json);
    uint32_t len = 0;
    ads_base b = ads_base_parse(type, &len);
    cJSON *j = cJSON_Parse(json);
    if (b != ADS_T_NONE && j && len <= 1024) {
        uint32_t sz = ads_base_size(b, len);
        uint8_t *out = calloc(1, sz ? sz : 1);
        char *why = NULL;
        ads_dtypes none = {0};
        if (ads_encode(&none, type, 0, sz, j, out, &why)) {
            char *dw = NULL;
            cJSON *back = ads_decode(&none, type, 0, out, sz, &dw);
            if (!back) abort(); /* what we encode must decode */
            cJSON_Delete(back);
            free(dw);
        } else if (!why) {
            abort();
        }
        free(why);
        free(out);
    }
    cJSON_Delete(j);
    free(type);
    free(json);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (!size) return 0;
    const uint8_t *p = data + 1;
    size_t n = size - 1;
    switch (data[0] % 7) {
    case 0: stream(p, n); break;
    case 1: symbols(p, n); break;
    case 2: dtypes(p, n); break;
    case 3: sums(p, n); break;
    case 4: {
        span s = {p, p + n};
        (void)ads_parse_notification(p, n, sample, &s);
        break;
    }
    case 5: addresses(p, n); break;
    default: values(p, n); break;
    }
    return 0;
}
