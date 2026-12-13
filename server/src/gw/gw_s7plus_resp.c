/* S7CommPlus codec: parsing the PLC's responses and notifications. */
#define _GNU_SOURCE
#include "gw_s7plus.h"

#include <ctype.h>
#include <math.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "gw_s7.h"
#include "gw_util.h"
#include "gw_s7plus_int.h"

/* ============================================================== responses */

s7p_rv s7p_return_value(uint64_t raw) {
    s7p_rv r = {.raw = raw};
    r.failed = raw >> 63;
    r.generic = (int)(raw >> 40 & 0x7F);
    r.source = (int)(raw >> 32 & 0xFF);
    r.code = r.source ? (int32_t)(uint32_t)raw : (int32_t)(int16_t)(uint16_t)raw;
    return r;
}

const char *s7p_rv_text(s7p_rv rv, char *buf, size_t n) {
    static const struct {
        int code;
        const char *name;
    } CODES[] = {
        {-520, "SERVICE_TLS_ONLY"},  {-270, "NOT_OMS"},          {-118, "SESSION_DELEGITIMATED"},
        {-113, "TOO_MANY_SESSIONS"}, {-100, "ACCESS_DENIED"},    {-12, "OBJECT_NOT_FOUND"},
        {19, "EXECUTED_WITH_PARTIAL_ERROR"}, {22, "SESSION_DELEGITIMATED"},
    };
    if (!rv.source)
        for (size_t i = 0; i < sizeof CODES / sizeof CODES[0]; i++)
            if (CODES[i].code == rv.code) {
                snprintf(buf, n, "%s (%d, 0x%016llX)", CODES[i].name, rv.code, (unsigned long long)rv.raw);
                return buf;
            }
    snprintf(buf, n, "error %d from source %d (0x%016llX)", rv.code, rv.source, (unsigned long long)rv.raw);
    return buf;
}

bool s7p_parse_create_object(const uint8_t *p, size_t n, s7p_created *out, const char **why) {
    *out = (s7p_created){0};
    s7p_rd r = s7p_rd_init(p, n);
    out->return_value = s7p_get_vlq64(&r);
    uint8_t count = s7p_get_u8(&r);
    for (uint8_t i = 0; i < count; i++) {
        uint32_t id = s7p_get_vlq32(&r);
        if (!i) out->session = id;
    }
    if (r.err) return *why = "the CreateObject reply is cut short", false;
    if (!count) return *why = "the PLC created no session", false;
    /* scan the object tree for the session attributes */
    while (s7p_left(&r)) {
        uint8_t tag = s7p_get_u8(&r);
        if (tag == 0xA3) {
            uint32_t id = s7p_get_vlq32(&r);
            if (r.err || s7p_left(&r) < 2) break;
            size_t start = r.off;
            uint8_t flags = r.p[r.off], dt = r.p[r.off + 1];
            if (id == 233 && dt == S7P_DT_WSTRING && !(flags & 0x70)) {
                r.off += 2;
                uint32_t len = s7p_get_vlq32(&r);
                const uint8_t *s = s7p_get_bytes(&r, len);
                if (!s) break;
                if (len == 19 && s[2] == ':') out->fingerprint = true; /* "FF:HHHHHHHHHHHHHHHH" */
                continue;
            }
            if (id == 303 && (flags & 0x10) && dt == S7P_DT_USINT) out->challenge = true;
            s7p_rd t = r;
            if (!s7p_pvalue_raw(&t, NULL, SIZE_MAX, NULL, NULL)) {
                r.off = start + 2; /* an unknown value: scan on byte by byte, as the reference does */
                continue;
            }
            r = t;
            if (id == 306 && !out->ssv) {
                out->nssv = r.off - start;
                out->ssv = malloc(out->nssv);
                if (!out->ssv) return *why = "out of memory", false;
                memcpy(out->ssv, p + start, out->nssv);
            }
        } else if (tag == 0xA1) {
            s7p_get_u32(&r);
            for (int i = 0; i < 3; i++) s7p_get_vlq32(&r);
            if (r.err) break;
        }
    }
    return true;
}

void s7p_created_free(s7p_created *c) {
    free(c->ssv);
    c->ssv = NULL;
}

bool s7p_paom(const uint8_t *ssv, size_t n, char *out, size_t cap) {
    static const uint8_t needle[] = {0x82, 0x3F}; /* VLQ 319 */
    for (size_t i = 0; i + 4 <= n; i++) {
        if (ssv[i] != needle[0] || ssv[i + 1] != needle[1] || ssv[i + 3] != S7P_DT_WSTRING) continue;
        uint32_t len;
        size_t k = s7p_vlq32_dec(ssv + i + 4, n - i - 4, &len);
        if (!k || len > n - i - 4 - k || len >= cap) continue;
        memcpy(out, ssv + i + 4 + k, len);
        out[len] = 0;
        if (memchr(out, 0, len) || strchr(out, '\n')) continue;
        return true;
    }
    return false;
}

/* "[17]\s*(\d{3})": the last model number in the order number field. */
static int series_of(const char *field, size_t n) {
    int series = -1;
    for (size_t i = 0; i < n; i++) {
        if (field[i] != '1' && field[i] != '7') continue;
        size_t j = i + 1;
        while (j < n && isspace((unsigned char)field[j])) j++;
        if (j + 3 <= n && isdigit((unsigned char)field[j]) && isdigit((unsigned char)field[j + 1]) &&
            isdigit((unsigned char)field[j + 2]))
            series = field[j] - '0';
    }
    return series;
}

int s7p_legit_mode_of(const char *paom) {
    const char *f1 = strchr(paom, ';');
    const char *last = strrchr(paom, ';');
    if (!f1 || last == f1) return -1;
    const char *f2 = strchr(f1 + 1, ';');
    /* firmware: [VS]major.minor, 1-2 and 1-4 digits, the whole last field */
    const char *fw = last + 1;
    if (*fw != 'V' && *fw != 'v' && *fw != 'S' && *fw != 's') return -1;
    int major = 0, minor = 0, nd = 0, nm = 0;
    const char *q = fw + 1;
    while (isdigit((unsigned char)*q) && nd < 3) major = major * 10 + (*q++ - '0'), nd++;
    if (nd < 1 || nd > 2 || *q++ != '.') return -1;
    while (isdigit((unsigned char)*q) && nm < 5) minor = minor * 10 + (*q++ - '0'), nm++;
    if (nm < 1 || nm > 4 || *q) return -1;
    int firmware = major * 100 + minor;
    size_t flen = (size_t)(f2 - f1 - 1);
    const char *field = f1 + 1;
    int series;
    if (flen >= 4 && !strncasecmp(field, "6FC5", 4)) {
        size_t j = 4;
        while (j < flen && isspace((unsigned char)field[j])) j++;
        series = j + 3 <= flen && field[j] == '5' && isdigit((unsigned char)field[j + 1]) && isdigit((unsigned char)field[j + 2])
                     ? 5
                     : series_of(field, flen);
    } else {
        series = series_of(field, flen);
    }
    if (series < 0) return -1;
    if (series == 5) return firmware < 209 ? S7P_LEGIT_NONE : firmware < 301 ? S7P_LEGIT_LEGACY : S7P_LEGIT_NEW;
    if (series == 2) {
        if (strcasestr(paom, "50-0XB0")) return S7P_LEGIT_NEW; /* S7-1200 G2 */
        return firmware < 403 ? S7P_LEGIT_NONE : firmware < 407 ? S7P_LEGIT_LEGACY : S7P_LEGIT_NEW;
    }
    if (series == 6) return firmware < 2109 ? S7P_LEGIT_NONE : S7P_LEGIT_LEGACY;
    return S7P_LEGIT_NONE;
}

static bool parse_items(s7p_rd *r, s7p_result *res, size_t nitems, const char **why) {
    while (s7p_left(r)) {
        uint32_t nr = s7p_get_vlq32(r);
        if (r->err) return *why = "a value list item is cut short", false;
        if (!nr) break;
        if (nr > nitems || res[nr - 1].ok) return *why = "the reply names an item twice or one not asked for", false;
        res[nr - 1].raw.n = 0;
        if (!s7p_pvalue_raw(r, &res[nr - 1].raw, 1u << 20, NULL, NULL)) return *why = "malformed value", false;
        res[nr - 1].ok = true;
    }
    while (s7p_left(r)) {
        uint32_t nr = s7p_get_vlq32(r);
        if (r->err) return *why = "an error list item is cut short", false;
        if (!nr) break;
        uint64_t e = s7p_get_vlq64(r);
        if (r->err) return *why = "an error list item is cut short", false;
        /* an empty value next to an error is how a PLC answers a missing data block */
        if (nr > nitems || res[nr - 1].error || (res[nr - 1].ok && res[nr - 1].raw.n))
            return *why = "the reply names an item twice or one not asked for", false;
        res[nr - 1].error = e ? e : 1;
        res[nr - 1].ok = false;
    }
    for (size_t i = 0; i < nitems; i++)
        if (!res[i].ok && !res[i].error) return *why = "the reply does not answer every item", false;
    return true;
}

static void reset_results(s7p_result *res, size_t n) {
    for (size_t i = 0; i < n; i++) {
        res[i].ok = false;
        res[i].error = 0;
        res[i].raw.n = 0;
    }
}

int s7p_parse_get_multi(const uint8_t *p, size_t n, s7p_result *res, size_t nitems, uint64_t *rv, const char **why) {
    reset_results(res, nitems);
    *rv = 0;
    /* an S7-1200 wraps a single BOOL or USINT as [value 00 | 00 04 00 00 00 00] */
    static const uint8_t SUFFIX[] = {0x00, 0x04, 0x00, 0x00, 0x00, 0x00};
    if (nitems == 1 && n == 8 && !memcmp(p + 2, SUFFIX, 6) && p[1] == 0) {
        s7p_put(&res[0].raw, p, 1);
        res[0].ok = true;
        return 0;
    }
    s7p_rd r = s7p_rd_init(p, n);
    *rv = s7p_get_vlq64(&r);
    if (r.err) return *why = "the reply is cut short", -2;
    if (!*rv) return parse_items(&r, res, nitems, why) ? 0 : -2;
    /* a failed ReturnValue with per-item answers that name a failed item is a partial result */
    const char *ignored;
    if (!parse_items(&r, res, nitems, &ignored)) {
        reset_results(res, nitems);
        return -1;
    }
    for (size_t i = 0; i < nitems; i++)
        if (res[i].error) return 0;
    reset_results(res, nitems);
    return -1;
}

int s7p_parse_set_multi(const uint8_t *p, size_t n, uint64_t *errors, size_t nitems, uint64_t *rv, const char **why) {
    memset(errors, 0, nitems * sizeof *errors);
    s7p_rd r = s7p_rd_init(p, n);
    *rv = s7p_get_vlq64(&r);
    if (r.err) return *why = "the reply is cut short", -2;
    s7p_rv d = s7p_return_value(*rv);
    if (*rv && (d.source || d.code != 19)) return -1; /* anything but "executed with partial error" */
    bool any = false;
    while (s7p_left(&r)) {
        uint32_t nr = s7p_get_vlq32(&r);
        if (!nr) break;
        uint64_t e = s7p_get_vlq64(&r);
        if (r.err) return *rv ? -1 : (*why = "an error list item is cut short", -2);
        if (nr > nitems || errors[nr - 1]) return *rv ? -1 : (*why = "the reply names an item twice or one not asked for", -2);
        errors[nr - 1] = e ? e : 1;
        any = true;
    }
    if (r.err) return *rv ? -1 : (*why = "the reply is cut short", -2);
    if (*rv && !any) return -1;
    return 0;
}

/* The PValue after the ReturnValue, where some firmware puts a 0 byte first. */
static bool gvs_value(s7p_rd *r, bool (*ok)(uint8_t, uint8_t)) {
    if (s7p_get_vlq64(r) != 0 || r->err) return false;
    if (s7p_left(r) >= 2 && ok(r->p[r->off], r->p[r->off + 1])) return true;
    if (s7p_left(r) && r->p[r->off] == 0) r->off++;
    return s7p_left(r) >= 2 && ok(r->p[r->off], r->p[r->off + 1]);
}
static bool is_udint(uint8_t f, uint8_t d) { return d == S7P_DT_UDINT && !(f & 0x70); }
static bool is_bytes(uint8_t f, uint8_t d) { return d == S7P_DT_BLOB || (d == S7P_DT_USINT && (f & 0x10)); }

bool s7p_parse_protection_level(const uint8_t *p, size_t n, uint32_t *level) {
    s7p_rd r = s7p_rd_init(p, n);
    if (!gvs_value(&r, is_udint)) return false;
    r.off += 2;
    *level = s7p_get_vlq32(&r);
    return !r.err;
}

bool s7p_parse_gvs_bytes(const uint8_t *p, size_t n, s7p_buf *out) {
    s7p_rd r = s7p_rd_init(p, n);
    if (!gvs_value(&r, is_bytes)) return false;
    return s7p_pvalue_raw(&r, out, 4096, NULL, NULL);
}
