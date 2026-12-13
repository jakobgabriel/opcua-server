#define _GNU_SOURCE
#include "gw_util.h"

#include <ctype.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ------------------------------------------------------------------ time */

int64_t gw_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

int64_t gw_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

const char *gw_ts_format(int64_t ms, char buf[32]) {
    /* RFC 3339 has four-digit years: clamp to 0001-01-01 .. 9999-12-31 (also keeps the arithmetic in range) */
    if (ms < -62135596800000LL) ms = -62135596800000LL;
    if (ms > 253402300799999LL) ms = 253402300799999LL;
    time_t secs = (time_t)(ms >= 0 ? ms / 1000 : (ms - 999) / 1000);
    int frac = (int)(ms - (int64_t)secs * 1000);
    struct tm tm;
    gmtime_r(&secs, &tm);
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, frac);
    memcpy(buf, tmp, 31);
    buf[31] = 0;
    return buf;
}

static int digits(const char **p, int n) {
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (!isdigit((unsigned char)**p)) return -1;
        v = v * 10 + (**p - '0');
        (*p)++;
    }
    return v;
}

bool gw_ts_parse_str(const char *s, int64_t *ms) {
    if (!s) return false;
    const char *p = s;
    int y = digits(&p, 4);
    if (y < 0 || *p++ != '-') return false;
    int mo = digits(&p, 2);
    if (mo < 1 || mo > 12 || *p++ != '-') return false;
    int d = digits(&p, 2);
    if (d < 1 || d > 31) return false;
    int h = 0, mi = 0, sec = 0;
    double frac = 0;
    int tz = 0;
    if (*p == 'T' || *p == 't' || *p == ' ') {
        p++;
        h = digits(&p, 2);
        if (h < 0 || h > 23 || *p++ != ':') return false;
        mi = digits(&p, 2);
        if (mi < 0 || mi > 59) return false;
        if (*p == ':') {
            p++;
            sec = digits(&p, 2);
            if (sec < 0 || sec > 60) return false;
            if (*p == '.' || *p == ',') {
                p++;
                double scale = 0.1;
                if (!isdigit((unsigned char)*p)) return false;
                while (isdigit((unsigned char)*p)) {
                    frac += (*p - '0') * scale;
                    scale /= 10;
                    p++;
                }
            }
        }
        if (*p == 'Z' || *p == 'z') {
            p++;
        } else if (*p == '+' || *p == '-') {
            int sign = *p == '-' ? -1 : 1;
            p++;
            int th = digits(&p, 2);
            if (th < 0) return false;
            int tm = 0;
            if (*p == ':') p++;
            if (*p) {
                tm = digits(&p, 2);
                if (tm < 0) return false;
            }
            tz = sign * (th * 60 + tm);
        }
    }
    if (*p) return false;
    /* days from civil (Howard Hinnant) */
    int yy = y - (mo <= 2);
    int era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = (int64_t)era * 146097 + (int64_t)doe - 719468;
    int64_t secs = days * 86400 + h * 3600 + mi * 60 + sec - (int64_t)tz * 60;
    *ms = secs * 1000 + (int64_t)llround(frac * 1000);
    return true;
}

bool gw_ts_parse(const cJSON *v, int64_t *ms) {
    if (!v) return false;
    if (cJSON_IsString(v)) return gw_ts_parse_str(v->valuestring, ms);
    if (cJSON_IsNumber(v)) {
        double x = v->valuedouble;
        if (!isfinite(x)) return false;
        if (!(x > 1e11)) x *= 1000.0; /* seconds */
        if (!gw_ts_ok(x)) return false;
        *ms = (int64_t)llround(x);
        return true;
    }
    return false;
}

/* --------------------------------------------------------------- strings */

char *gw_strdup(const char *s) { return s ? strdup(s) : NULL; }
char *gw_strndup(const char *s, size_t n) { return s ? strndup(s, n) : NULL; }

/* Bytes with a length (UA_String, MQTT/WebSocket payloads) as a C string: always allocated, "" for
   no bytes. Empty UA_Strings and empty MQTT payloads have a NULL pointer, and strndup(NULL, 0) is
   undefined behaviour. */
char *gw_bytes_str(const void *data, size_t len) {
    char *s = malloc(len + 1);
    if (!s) return NULL;
    if (data && len) memcpy(s, data, len);
    s[len] = 0;
    return s;
}

char *gw_printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *out = NULL;
    if (vasprintf(&out, fmt, ap) < 0) out = NULL;
    va_end(ap);
    return out;
}

bool gw_str_eq(const char *a, const char *b) {
    if (!a || !b) return a == b;
    return strcmp(a, b) == 0;
}

bool gw_starts_with(const char *s, const char *prefix) {
    return s && prefix && strncmp(s, prefix, strlen(prefix)) == 0;
}

bool gw_ends_with(const char *s, const char *suffix) {
    if (!s || !suffix) return false;
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && memcmp(s + a - b, suffix, b) == 0;
}

void gw_free_ptr(void *pp) {
    void **p = (void **)pp;
    free(*p);
    *p = NULL;
}

static void sb_grow(gw_sb *sb, size_t extra) {
    if (sb->len + extra + 1 <= sb->cap) return;
    size_t cap = sb->cap ? sb->cap : 64;
    while (cap < sb->len + extra + 1) cap *= 2;
    char *n = realloc(sb->buf, cap);
    if (!n) abort();
    sb->buf = n;
    sb->cap = cap;
}

void gw_sb_addn(gw_sb *sb, const char *s, size_t n) {
    sb_grow(sb, n);
    memcpy(sb->buf + sb->len, s, n);
    sb->len += n;
    sb->buf[sb->len] = 0;
}

void gw_sb_add(gw_sb *sb, const char *s) {
    if (s) gw_sb_addn(sb, s, strlen(s));
}

void gw_sb_addc(gw_sb *sb, char c) { gw_sb_addn(sb, &c, 1); }

void gw_sb_addf(gw_sb *sb, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n > 0) {
        sb_grow(sb, (size_t)n);
        vsnprintf(sb->buf + sb->len, (size_t)n + 1, fmt, ap2);
        sb->len += (size_t)n;
    }
    va_end(ap2);
}

char *gw_sb_take(gw_sb *sb) {
    char *out = sb->buf ? sb->buf : strdup("");
    sb->buf = NULL;
    sb->len = sb->cap = 0;
    return out;
}

void gw_sb_free(gw_sb *sb) {
    free(sb->buf);
    sb->buf = NULL;
    sb->len = sb->cap = 0;
}

void gw_strv_push(gw_strv *sv, const char *s) {
    char **n = realloc(sv->v, (sv->n + 1) * sizeof(char *));
    if (!n) abort();
    sv->v = n;
    sv->v[sv->n++] = strdup(s ? s : "");
}

void gw_strv_free(gw_strv *sv) {
    for (size_t i = 0; i < sv->n; i++) free(sv->v[i]);
    free(sv->v);
    sv->v = NULL;
    sv->n = 0;
}

gw_strv gw_split(const char *s, char sep, bool drop_empty) {
    gw_strv sv = {0};
    if (!s) return sv;
    const char *start = s;
    for (const char *p = s;; p++) {
        if (*p == sep || *p == 0) {
            if (!(drop_empty && p == start)) {
                char *seg = strndup(start, (size_t)(p - start));
                gw_strv_push(&sv, seg);
                free(seg);
            }
            if (*p == 0) break;
            start = p + 1;
        }
    }
    return sv;
}

char *gw_join(const gw_strv *sv, const char *sep) {
    gw_sb sb = {0};
    for (size_t i = 0; i < sv->n; i++) {
        if (i) gw_sb_add(&sb, sep);
        gw_sb_add(&sb, sv->v[i]);
    }
    return gw_sb_take(&sb);
}

/* ------------------------------------------------------------------ JSON */

cJSON *gw_json_pointer(cJSON *doc, const char *pointer) {
    if (!pointer || !*pointer || strcmp(pointer, "/") == 0) return doc;
    if (pointer[0] != '/') return NULL;
    cJSON *cur = doc;
    const char *p = pointer + 1;
    while (cur) {
        const char *end = strchr(p, '/');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        gw_sb key = {0};
        for (size_t i = 0; i < n; i++) {
            if (p[i] == '~' && i + 1 < n && p[i + 1] == '1') {
                gw_sb_addc(&key, '/');
                i++;
            } else if (p[i] == '~' && i + 1 < n && p[i + 1] == '0') {
                gw_sb_addc(&key, '~');
                i++;
            } else {
                gw_sb_addc(&key, p[i]);
            }
        }
        char *k = gw_sb_take(&key);
        if (cJSON_IsObject(cur)) {
            cur = cJSON_GetObjectItemCaseSensitive(cur, k);
        } else if (cJSON_IsArray(cur)) {
            char *endp = NULL;
            long idx = *k ? strtol(k, &endp, 10) : -1;
            cur = (*k && endp && *endp == 0 && idx >= 0 && isdigit((unsigned char)k[0])) ? cJSON_GetArrayItem(cur, (int)idx)
                                                                                         : NULL;
        } else {
            cur = NULL;
        }
        free(k);
        if (!end) break;
        p = end + 1;
    }
    return cur;
}

char *gw_json_pointer_escape(const char *key) {
    gw_sb sb = {0};
    for (const char *p = key; *p; p++) {
        if (*p == '~') gw_sb_add(&sb, "~0");
        else if (*p == '/') gw_sb_add(&sb, "~1");
        else gw_sb_addc(&sb, *p);
    }
    return gw_sb_take(&sb);
}

const char *gw_json_str(const cJSON *obj, const char *key, const char *def) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsString(v) ? v->valuestring : def;
}

double gw_json_num(const cJSON *obj, const char *key, double def) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsNumber(v) ? v->valuedouble : def;
}

bool gw_json_bool(const cJSON *obj, const char *key, bool def) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return cJSON_IsBool(v) ? cJSON_IsTrue(v) : def;
}

bool gw_json_is_int(const cJSON *v) {
    return cJSON_IsNumber(v) && isfinite(v->valuedouble) && v->valuedouble == floor(v->valuedouble);
}

cJSON *gw_json_float(double d) {
    cJSON *n = cJSON_CreateNumber(d);
    if (n) n->type |= cJSON_FloatHint;
    return n;
}

bool gw_json_is_float(const cJSON *v) {
    return cJSON_IsNumber(v) && ((v->type & cJSON_FloatHint) || !gw_json_is_int(v));
}

char *gw_json_print(const cJSON *v) {
    if (!v) return strdup("null");
    char *s = cJSON_PrintUnformatted(v);
    return s ? s : strdup("null");
}

cJSON *gw_json_dup(const cJSON *v) { return v ? cJSON_Duplicate(v, true) : NULL; }

bool gw_json_equal(const cJSON *a, const cJSON *b) {
    if (!a || !b) return a == b;
    return cJSON_Compare(a, b, true);
}

cJSON *gw_json_merge(const cJSON *base, const cJSON *over) {
    cJSON *out = cJSON_IsObject(base) ? cJSON_Duplicate(base, true) : cJSON_CreateObject();
    const cJSON *it;
    cJSON_ArrayForEach(it, over) {
        cJSON_DeleteItemFromObjectCaseSensitive(out, it->string);
        cJSON_AddItemToObject(out, it->string, cJSON_Duplicate(it, true));
    }
    return out;
}

/* -------------------------------------------------------------- matching */

bool gw_glob(const char *pattern, const char *name) {
    return pattern && name && fnmatch(pattern, name, 0) == 0;
}

bool gw_glob_any(const cJSON *patterns, const char *name) {
    const cJSON *p;
    cJSON_ArrayForEach(p, patterns) {
        if (cJSON_IsString(p) && gw_glob(p->valuestring, name)) return true;
    }
    return false;
}

bool gw_selected(const char *name, const cJSON *include, const cJSON *exclude) {
    if (cJSON_GetArraySize(include) > 0 && !gw_glob_any(include, name)) return false;
    return !gw_glob_any(exclude, name);
}

bool gw_topic_has_wildcard(const char *t) { return t && (strchr(t, '+') || strchr(t, '#')); }

char *gw_topic_wildcard_rest(const char *filter, const char *topic) {
    gw_strv f = gw_split(filter, '/', false), t = gw_split(topic, '/', false);
    gw_strv rest = {0};
    bool ok = true;
    size_t i = 0;
    for (; i < f.n; i++) {
        if (strcmp(f.v[i], "#") == 0) {
            /* '#' matches the parent level too ("a/#" matches "a") */
            for (size_t j = i; j < t.n; j++) gw_strv_push(&rest, t.v[j]);
            i = f.n;
            goto done;
        }
        if (i >= t.n) {
            ok = false;
            goto done;
        }
        if (strcmp(f.v[i], "+") == 0) {
            gw_strv_push(&rest, t.v[i]);
        } else if (strcmp(f.v[i], t.v[i]) != 0) {
            ok = false;
            goto done;
        }
    }
    if (t.n != f.n) ok = false;
done:;
    char *out = ok ? gw_join(&rest, "/") : NULL;
    /* topics starting with '$' do not match filters starting with a wildcard */
    if (ok && topic[0] == '$' && (filter[0] == '+' || filter[0] == '#')) {
        free(out);
        out = NULL;
    }
    gw_strv_free(&f);
    gw_strv_free(&t);
    gw_strv_free(&rest);
    return out;
}

bool gw_topic_match(const char *filter, const char *topic) {
    if (!gw_topic_has_wildcard(filter)) return gw_str_eq(filter, topic);
    char *r = gw_topic_wildcard_rest(filter, topic);
    bool ok = r != NULL;
    free(r);
    return ok;
}

/* --------------------------------------------------------------- SHA-256 */

static const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(uint32_t h[8], const uint8_t *b) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)b[4 * i] << 24 | (uint32_t)b[4 * i + 1] << 16 | (uint32_t)b[4 * i + 2] << 8 | b[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = hh + S1 + ch + K[i] + w[i];
        uint32_t S0 = ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22);
        uint32_t mj = (a & bb) ^ (a & c) ^ (bb & c);
        uint32_t t2 = S0 + mj;
        hh = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = bb;
        bb = a;
        a = t1 + t2;
    }
    h[0] += a; h[1] += bb; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

void gw_sha256(const void *data, size_t len, uint8_t out[32]) {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    const uint8_t *p = data;
    size_t i = 0;
    for (; i + 64 <= len; i += 64) sha_block(h, p + i);
    uint8_t tail[128] = {0};
    size_t rem = len - i;
    memcpy(tail, p + i, rem);
    tail[rem] = 0x80;
    size_t tl = rem + 9 <= 64 ? 64 : 128;
    uint64_t bits = (uint64_t)len * 8;
    for (int k = 0; k < 8; k++) tail[tl - 1 - k] = (uint8_t)(bits >> (8 * k));
    sha_block(h, tail);
    if (tl == 128) sha_block(h, tail + 64);
    for (int k = 0; k < 8; k++) {
        out[4 * k] = (uint8_t)(h[k] >> 24);
        out[4 * k + 1] = (uint8_t)(h[k] >> 16);
        out[4 * k + 2] = (uint8_t)(h[k] >> 8);
        out[4 * k + 3] = (uint8_t)h[k];
    }
}

void gw_sha256_hex(const char *s, char out[65]) {
    uint8_t d[32];
    gw_sha256(s, strlen(s), d);
    for (int i = 0; i < 32; i++) sprintf(out + 2 * i, "%02x", d[i]);
    out[64] = 0;
}

bool gw_consttime_eq(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    unsigned char diff = (unsigned char)(la != lb);
    for (size_t i = 0; i < la && i < lb; i++) diff |= (unsigned char)(a[i] ^ b[i]);
    return diff == 0;
}

/* ---------------------------------------------------------------- base64 */

static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const char B64URL[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

char *gw_base64_encode(const uint8_t *data, size_t len, bool url) {
    const char *tab = url ? B64URL : B64;
    gw_sb sb = {0};
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = (uint32_t)data[i] << 16 | (i + 1 < len ? (uint32_t)data[i + 1] << 8 : 0) |
                     (i + 2 < len ? data[i + 2] : 0);
        gw_sb_addc(&sb, tab[(v >> 18) & 63]);
        gw_sb_addc(&sb, tab[(v >> 12) & 63]);
        gw_sb_addc(&sb, i + 1 < len ? tab[(v >> 6) & 63] : '=');
        gw_sb_addc(&sb, i + 2 < len ? tab[v & 63] : '=');
    }
    return gw_sb_take(&sb);
}

static int b64val(char c, bool url) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == (url ? '-' : '+')) return 62;
    if (c == (url ? '_' : '/')) return 63;
    return -1;
}

uint8_t *gw_base64_decode(const char *s, size_t *len, bool url) {
    size_t n = strlen(s);
    if (!url && n % 4) return NULL;
    uint8_t *out = malloc(n / 4 * 3 + 3);
    size_t o = 0;
    uint32_t acc = 0;
    int bits = 0, pad = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '=') {
            pad++;
            continue;
        }
        if (pad) goto bad; /* data after padding */
        int v = b64val(s[i], url);
        if (v < 0) goto bad;
        acc = acc << 6 | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (uint8_t)(acc >> bits);
        }
    }
    if (pad > 2) goto bad;
    *len = o;
    return out;
bad:
    free(out);
    return NULL;
}

bool gw_is_uuid(const char *s) {
    if (!s) return false;
    /* accepts 8-4-4-4-12 hex, optionally in braces or as urn:uuid: */
    int n = 0;
    const char *p = s;
    if (strncasecmp(p, "urn:uuid:", 9) == 0) p += 9;
    for (; *p; p++) {
        if (*p == '-' || *p == '{' || *p == '}') continue;
        if (!isxdigit((unsigned char)*p) || n >= 32) return false;
        n++;
    }
    return n == 32;
}

void gw_uuid_lower(const char *in, char out[37]) {
    char hex[33];
    int n = 0;
    const char *p = in;
    if (strncasecmp(p, "urn:uuid:", 9) == 0) p += 9;
    for (; *p && n < 32; p++)
        if (isxdigit((unsigned char)*p)) hex[n++] = (char)tolower((unsigned char)*p);
    hex[n] = 0;
    snprintf(out, 37, "%.8s-%.4s-%.4s-%.4s-%.12s", hex, hex + 8, hex + 12, hex + 16, hex + 20);
}

void gw_random_hex(char *out, size_t nbytes) {
    uint8_t buf[64];
    if (nbytes > sizeof buf) nbytes = sizeof buf;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, buf, nbytes) != (ssize_t)nbytes) {
        for (size_t i = 0; i < nbytes; i++) buf[i] = (uint8_t)rand();
    }
    if (fd >= 0) close(fd);
    for (size_t i = 0; i < nbytes; i++) sprintf(out + 2 * i, "%02x", buf[i]);
    out[2 * nbytes] = 0;
}

/* --------------------------------------------------------------- logging */

gw_limits_t gw_limits = {
    .http_max_body_bytes = 8u * 1024 * 1024,
    .ws_max_message_bytes = 8u * 1024 * 1024,
    .ws_client_queue = 1000,
    .route_queue = 1000,
    .bridge_max_inflight = 10000,
    .state_save_delay_ms = 1000,
};

static gw_log_level g_level = GW_LOG_INFO;
static bool g_json = false;
static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

void gw_log_set_level(gw_log_level l) { g_level = l; }
void gw_log_set_json(bool json) { g_json = json; }
bool gw_log_is_json(void) { return g_json; }

bool gw_log_level_parse(const char *s, gw_log_level *out) {
    if (!s) return false;
    if (!strcmp(s, "trace") || !strcmp(s, "debug")) *out = GW_LOG_DEBUG;
    else if (!strcmp(s, "info")) *out = GW_LOG_INFO;
    else if (!strcmp(s, "warning") || !strcmp(s, "warn")) *out = GW_LOG_WARN;
    else if (!strcmp(s, "error") || !strcmp(s, "fatal")) *out = GW_LOG_ERROR;
    else return false;
    return true;
}

static void json_escape_to(FILE *f, const char *s, size_t n) {
    fputc('"', f);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') fprintf(f, "\\%c", c);
        else if (c == '\n') fputs("\\n", f);
        else if (c == '\r') fputs("\\r", f);
        else if (c == '\t') fputs("\\t", f);
        else if (c < 0x20) fprintf(f, "\\u%04x", c);
        else fputc(c, f);
    }
    fputc('"', f);
}

void gw_log_write(const char *level, const char *source, const char *category, const char *msg) {
    char ts[32];
    gw_ts_format(gw_now_ms(), ts);
    size_t n = strlen(msg);
    while (n && (msg[n - 1] == '\n' || msg[n - 1] == '\r')) n--;
    pthread_mutex_lock(&g_log_lock);
    if (g_json) {
        fprintf(stderr, "{\"ts\":\"%s\",\"level\":\"%s\",\"source\":\"%s\"", ts, level, source);
        if (category && *category) fprintf(stderr, ",\"category\":\"%s\"", category);
        fputs(",\"msg\":", stderr);
        json_escape_to(stderr, msg, n);
        fputs("}\n", stderr);
    } else if (category && *category) {
        fprintf(stderr, "[%s] %s/%s\t%.*s\n", ts, level, category, (int)n, msg);
    } else {
        fprintf(stderr, "[%s] %s/%s\t%.*s\n", ts, level, source, (int)n, msg);
    }
    fflush(stderr);
    pthread_mutex_unlock(&g_log_lock);
}

void gw_log(gw_log_level l, const char *fmt, ...) {
    if (l < g_level) return;
    static const char *names[] = {"debug", "info", "warn", "error"};
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    gw_log_write(names[l], "gateway", NULL, buf);
}

/* ---------------------------------------------------------------- hash map */

typedef struct {
    char *key; /* NULL: empty; GW_MAP_TOMB: deleted */
    void *value;
} gw_map_slot;

static char gw_map_tomb_c;
#define GW_MAP_TOMB (&gw_map_tomb_c)

struct gw_map {
    gw_map_slot *s;
    size_t cap, n, used; /* used counts tombstones too */
};

static uint64_t map_hash(const char *k) {
    uint64_t h = 1469598103934665603ULL;
    for (; *k; k++) h = (h ^ (uint8_t)*k) * 1099511628211ULL;
    return h;
}

gw_map *gw_map_new(void) {
    gw_map *m = calloc(1, sizeof *m);
    m->cap = 16;
    m->s = calloc(m->cap, sizeof *m->s);
    return m;
}

void gw_map_free(gw_map *m) {
    if (!m) return;
    for (size_t i = 0; i < m->cap; i++)
        if (m->s[i].key && m->s[i].key != GW_MAP_TOMB) free(m->s[i].key);
    free(m->s);
    free(m);
}

static gw_map_slot *map_find(const gw_map *m, const char *key) {
    size_t i = map_hash(key) & (m->cap - 1);
    for (;;) {
        gw_map_slot *sl = &m->s[i];
        if (!sl->key) return NULL;
        if (sl->key != GW_MAP_TOMB && !strcmp(sl->key, key)) return sl;
        i = (i + 1) & (m->cap - 1);
    }
}

static void map_grow(gw_map *m) {
    gw_map_slot *old = m->s;
    size_t oc = m->cap;
    m->cap = m->n * 4 > 16 ? m->n * 4 : 16;
    size_t c = 16;
    while (c < m->cap) c <<= 1;
    m->cap = c;
    m->s = calloc(m->cap, sizeof *m->s);
    m->used = m->n;
    for (size_t i = 0; i < oc; i++) {
        if (!old[i].key || old[i].key == GW_MAP_TOMB) continue;
        size_t j = map_hash(old[i].key) & (m->cap - 1);
        while (m->s[j].key) j = (j + 1) & (m->cap - 1);
        m->s[j] = old[i];
    }
    free(old);
}

void *gw_map_get(const gw_map *m, const char *key) {
    gw_map_slot *sl = m && key ? map_find(m, key) : NULL;
    return sl ? sl->value : NULL;
}

bool gw_map_has(const gw_map *m, const char *key) { return m && key && map_find(m, key) != NULL; }

void gw_map_set(gw_map *m, const char *key, void *value) {
    gw_map_slot *sl = map_find(m, key);
    if (sl) {
        sl->value = value;
        return;
    }
    if ((m->used + 1) * 4 >= m->cap * 3) map_grow(m);
    size_t i = map_hash(key) & (m->cap - 1);
    while (m->s[i].key && m->s[i].key != GW_MAP_TOMB) i = (i + 1) & (m->cap - 1);
    if (!m->s[i].key) m->used++;
    m->s[i].key = strdup(key);
    m->s[i].value = value;
    m->n++;
}

void *gw_map_del(gw_map *m, const char *key) {
    gw_map_slot *sl = m && key ? map_find(m, key) : NULL;
    if (!sl) return NULL;
    void *v = sl->value;
    free(sl->key);
    sl->key = GW_MAP_TOMB;
    sl->value = NULL;
    m->n--;
    return v;
}

size_t gw_map_count(const gw_map *m) { return m ? m->n : 0; }

bool gw_map_next(const gw_map *m, size_t *it, const char **key, void **value) {
    for (; m && *it < m->cap; (*it)++) {
        gw_map_slot *sl = &m->s[*it];
        if (!sl->key || sl->key == GW_MAP_TOMB) continue;
        if (key) *key = sl->key;
        if (value) *value = sl->value;
        (*it)++;
        return true;
    }
    return false;
}

static int map_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

gw_strv gw_map_keys_sorted(const gw_map *m) {
    gw_strv v = {0};
    const char *k;
    for (size_t it = 0; gw_map_next(m, &it, &k, NULL);) gw_strv_push(&v, k);
    if (v.n > 1) qsort(v.v, v.n, sizeof *v.v, map_cmp);
    return v;
}
