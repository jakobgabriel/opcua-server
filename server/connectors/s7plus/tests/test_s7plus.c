/* Unit tests of the s7plus connector: the S7CommPlus codec. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_err.h"
#include "gw_s7plus.h"
#include "gw_test.h"

/* Inputs the fuzzers (tests/fuzz) found that crashed or hit undefined behaviour. */
/* ------------------------------------------------------------------ s7plus */

static size_t unhex(const char *h, uint8_t *out) {
    size_t n = 0;
    for (; h[0] && h[1]; h += 2) {
        unsigned v;
        sscanf(h, "%2x", &v);
        out[n++] = (uint8_t)v;
    }
    return n;
}

static bool hex_is(const uint8_t *p, size_t n, const char *want) {
    char got[2 * 64 + 1] = {0};
    for (size_t i = 0; i < n && i < 64; i++) snprintf(got + 2 * i, 3, "%02x", p[i]);
    if (strcmp(got, want)) fprintf(stderr, "  got %s, want %s\n", got, want);
    return !strcmp(got, want);
}

/* VLQ vectors from the reference implementation (checked over 60000 values outside the tests) */
static bool s7p_vlq_is(char kind, int64_t sv, uint64_t uv, const char *want) {
    uint8_t b[16];
    int n;
    size_t used = 0;
    bool same;
    switch (kind) {
    case 'u': {
        uint32_t back = 0;
        n = s7p_vlq32_enc((uint32_t)uv, b);
        used = s7p_vlq32_dec(b, (size_t)n, &back);
        same = back == (uint32_t)uv;
        break;
    }
    case 's': {
        int32_t back = 0;
        n = s7p_svlq32_enc((int32_t)sv, b);
        used = s7p_svlq32_dec(b, (size_t)n, &back);
        same = back == (int32_t)sv;
        break;
    }
    case 'U': {
        uint64_t back = 0;
        n = s7p_vlq64_enc(uv, b);
        used = s7p_vlq64_dec(b, (size_t)n, &back);
        same = back == uv;
        break;
    }
    default: {
        int64_t back = 0;
        n = s7p_svlq64_enc(sv, b);
        used = s7p_svlq64_dec(b, (size_t)n, &back);
        same = back == sv;
        break;
    }
    }
    return hex_is(b, (size_t)n, want) && used == (size_t)n && same;
}

/* JSON -> the PValue a write sends -> raw bytes as a read returns them -> JSON */
static bool s7p_roundtrip(int sdt, int slen, const char *json, const char *pvalue_hex, const char *back) {
    cJSON *v = cJSON_Parse(json);
    s7p_buf pv = {0}, raw = {0};
    gw_err err = {0};
    bool ok = s7p_encode_value(sdt, slen, v, &pv, &err);
    if (!ok) fprintf(stderr, "  encode %s: %s\n", json, err.message ? err.message : "?");
    if (ok && pvalue_hex) ok = hex_is(pv.p, pv.n, pvalue_hex);
    s7p_rd r = s7p_rd_init(pv.p, pv.n);
    ok = ok && s7p_pvalue_raw(&r, &raw, 1024, NULL, NULL) && !s7p_left(&r);
    const char *why = NULL;
    cJSON *d = ok ? s7p_decode_value(sdt, raw.p, raw.n, &why) : NULL;
    char *got = d ? cJSON_PrintUnformatted(d) : NULL;
    if (ok && (!got || strcmp(got, back ? back : json)))
        fprintf(stderr, "  %s came back as %s (%s)\n", json, got ? got : "null", why ? why : "");
    ok = ok && got && !strcmp(got, back ? back : json);
    free(got);
    cJSON_Delete(d);
    cJSON_Delete(v);
    s7p_buf_free(&pv);
    s7p_buf_free(&raw);
    gw_err_clear(&err);
    return ok;
}

static bool s7p_rejects(int sdt, int slen, const char *json) {
    cJSON *v = cJSON_Parse(json);
    s7p_buf pv = {0};
    gw_err err = {0};
    bool ok = s7p_encode_value(sdt, slen, v, &pv, &err);
    bool has_msg = err.message != NULL;
    cJSON_Delete(v);
    s7p_buf_free(&pv);
    gw_err_clear(&err);
    return !ok && has_msg;
}

/* A PValue from hex: its raw bytes (hex) or NULL when malformed */
static bool s7p_pv_is(const char *in, const char *want) {
    uint8_t b[256];
    size_t n = unhex(in, b);
    s7p_buf raw = {0};
    s7p_rd r = s7p_rd_init(b, n);
    bool ok = s7p_pvalue_raw(&r, &raw, 64, NULL, NULL);
    bool res = want ? ok && hex_is(raw.p, raw.n, want) : !ok;
    s7p_buf_free(&raw);
    return res;
}

static s7p_unframe_rc s7p_unframe_hex(const char *in, size_t *used, s7p_buf *out) {
    uint8_t b[512];
    size_t n = unhex(in, b);
    int ver = 0;
    const char *why = NULL;
    return s7p_unframe(b, n, used, &ver, out, &why);
}

static int s7p_get_multi_hex(const char *in, size_t nitems, s7p_result *res) {
    uint8_t b[256];
    size_t n = unhex(in, b);
    uint64_t rv;
    const char *why = NULL;
    return s7p_parse_get_multi(b, n, res, nitems, &rv, &why);
}

static bool s7p_path_is(const char *in, const char *canon) {
    s7p_path p;
    char *why = NULL;
    if (!s7p_path_parse(in, &p, &why)) {
        if (canon) fprintf(stderr, "  %s: %s\n", in, why);
        free(why);
        return !canon;
    }
    char *f = s7p_path_format(&p, p.n);
    bool ok = canon && !strcmp(f, canon);
    if (canon && !ok) fprintf(stderr, "  %s formats as %s\n", in, f);
    free(f);
    s7p_path_free(&p);
    return ok;
}

static void test_s7plus(void) {
    /* VLQ edges: group boundaries, sign bit, the 9th byte of the 64-bit forms */
    CHECK(s7p_vlq_is('u', 0, 0, "00"));
    CHECK(s7p_vlq_is('u', 0, 127, "7f"));
    CHECK(s7p_vlq_is('u', 0, 128, "8100"));
    CHECK(s7p_vlq_is('u', 0, 16383, "ff7f"));
    CHECK(s7p_vlq_is('u', 0, 16384, "818000"));
    CHECK(s7p_vlq_is('u', 0, 0xFFFFFFFFu, "8fffffff7f"));
    CHECK(s7p_vlq_is('s', 0, 0, "00"));
    CHECK(s7p_vlq_is('s', -1, 0, "7f"));
    CHECK(s7p_vlq_is('s', 63, 0, "3f"));
    CHECK(s7p_vlq_is('s', 64, 0, "8040"));
    CHECK(s7p_vlq_is('s', -64, 0, "40"));
    CHECK(s7p_vlq_is('s', -65, 0, "ff3f"));
    CHECK(s7p_vlq_is('s', INT32_MAX, 0, "87ffffff7f"));
    CHECK(s7p_vlq_is('s', INT32_MIN, 0, "f880808000"));
    CHECK(s7p_vlq_is('U', 0, (1ull << 56) - 1, "ffffffffffffff7f"));
    CHECK(s7p_vlq_is('U', 0, 1ull << 56, "80c080808080808000"));
    CHECK(s7p_vlq_is('U', 0, UINT64_MAX, "ffffffffffffffffff"));
    CHECK(s7p_vlq_is('S', -1, 0, "7f"));
    CHECK(s7p_vlq_is('S', (1ll << 55) - 1, 0, "bfffffffffffff7f"));
    CHECK(s7p_vlq_is('S', 1ll << 55, 0, "80a080808080808000"));
    CHECK(s7p_vlq_is('S', -(1ll << 55), 0, "c080808080808000"));
    CHECK(s7p_vlq_is('S', -(1ll << 55) - 1, 0, "ffdfffffffffffffff"));
    CHECK(s7p_vlq_is('S', INT64_MAX, 0, "bfffffffffffffffff"));
    CHECK(s7p_vlq_is('S', INT64_MIN, 0, "c08080808080808000"));
    /* truncated, too long and out-of-range VLQs are refused */
    uint32_t u32;
    int32_t s32;
    uint64_t u64;
    int64_t s64;
    CHECK(s7p_vlq32_dec((const uint8_t *)"\x81", 1, &u32) == 0);
    CHECK(s7p_vlq32_dec((const uint8_t *)"\x81\x80", 2, &u32) == 0);
    CHECK(s7p_vlq32_dec((const uint8_t *)"", 0, &u32) == 0);
    CHECK(s7p_vlq32_dec((const uint8_t *)"\x90\x80\x80\x80\x00", 5, &u32) == 0); /* 2^32 */
    CHECK(s7p_vlq32_dec((const uint8_t *)"\x80\x80\x80\x80\x80\x00", 6, &u32) == 0);
    CHECK(s7p_vlq32_dec((const uint8_t *)"\x81\x00\xff", 3, &u32) == 2 && u32 == 128);
    CHECK(s7p_svlq32_dec((const uint8_t *)"\xc0", 1, &s32) == 0);
    CHECK(s7p_vlq64_dec((const uint8_t *)"\xff\xff\xff\xff\xff\xff\xff\xff", 8, &u64) == 0);
    CHECK(s7p_svlq64_dec((const uint8_t *)"\xff\xff\xff", 3, &s64) == 0);
    s7p_rd rd = s7p_rd_init((const uint8_t *)"\x81", 1);
    CHECK(s7p_get_vlq32(&rd) == 0 && rd.err && s7p_left(&rd) == 0);
    CHECK(s7p_get_u32(&rd) == 0 && rd.err);

    /* PValues */
    CHECK(s7p_pv_is("000e41ac0000", "41ac0000"));             /* REAL */
    CHECK(s7p_pv_is("00048fffffff7f", "ffffffff"));           /* UDINT as a VLQ */
    CHECK(s7p_pv_is("00087f", "ffffffff"));                   /* DINT -1 */
    CHECK(s7p_pv_is("0009c08080808080808000", "8000000000000000")); /* LINT min */
    CHECK(s7p_pv_is("1002020304", "0304"));                   /* a USINT array */
    CHECK(s7p_pv_is("001400020102", "0102"));                 /* a BLOB: root id, length */
    CHECK(s7p_pv_is("001503616263", "616263"));               /* a WSTRING (UTF-8) */
    CHECK(s7p_pv_is("001700000123" "01" "000205" "02" "000b0103" "00", "050103")); /* a struct */
    CHECK(s7p_pv_is("0000", ""));
    CHECK(s7p_pv_is("000e41ac00", NULL));                     /* cut short */
    CHECK(s7p_pv_is("0004ff", NULL));
    CHECK(s7p_pv_is("0010ff7f01", NULL));                     /* a count beyond what is there */
    CHECK(s7p_pv_is("00108fffffff7f00", NULL));
    CHECK(s7p_pv_is("00140f0102", NULL));                     /* blob longer than the data */
    CHECK(s7p_pv_is("0016", NULL));                           /* VARIANT: size unknown */
    CHECK(s7p_pv_is("00ff00", NULL));                         /* unknown type */
    CHECK(s7p_pv_is("3002", NULL));                           /* two array kinds */
    CHECK(s7p_pv_is("4002", NULL));                           /* sparse array of USINT */
    CHECK(s7p_pv_is("00140001ab" "ff", "ab"));                /* trailing bytes are the caller's */
    CHECK(s7p_pv_is("1002024142434445", "4142"));
    /* a value longer than allowed, and a struct nested beyond the depth limit */
    {
        char big[2 * 72] = "0014" "00" "41";
        for (int i = 0; i < 65; i++) strcat(big, "00");
        CHECK(s7p_pv_is(big, NULL)); /* 65 bytes where 64 are allowed */
    }
    {
        uint8_t deep[400];
        size_t n = 0;
        for (int i = 0; i < 40; i++) {
            memcpy(deep + n, "\x00\x17\x00\x00\x01\x23\x01", 7);
            n += 7;
        }
        deep[n++] = 0;
        deep[n++] = 0x02;
        deep[n++] = 0x05;
        s7p_rd dr = s7p_rd_init(deep, n);
        s7p_buf raw = {0};
        CHECK(!s7p_pvalue_raw(&dr, &raw, 64, NULL, NULL));
        s7p_buf_free(&raw);
    }

    /* values both ways, with the PValue a write sends */
    CHECK(s7p_roundtrip(S7P_SDT_BOOL, 0, "true", "000101", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_BOOL, 0, "false", "000100", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_BYTE, 0, "171", "000aab", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_CHAR, 0, "\"A\"", "000241", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_WORD, 0, "4660", "000b1234", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_INT, 0, "-2", "0007fffe", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_DWORD, 0, "305419896", "000c12345678", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_DINT, 0, "-5", "00087b", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_DINT, 0, "2147483647", "000887ffffff7f", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_REAL, 0, "21.5", "000e41ac0000", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_LREAL, 0, "1.5", "000f3ff8000000000000", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_USINT, 0, "200", "0002c8", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_SINT, 0, "-128", "000680", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_UINT, 0, "65535", "0003ffff", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_UDINT, 0, "4294967295", "00048fffffff7f", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_LINT, 0, "-1", "00097f", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_ULINT, 0, "1000", "00058768", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_LWORD, 0, "1", "000d0000000000000001", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_TIME, 0, "-1500", NULL, NULL));
    CHECK(s7p_roundtrip(S7P_SDT_TOD, 0, "45296789", NULL, NULL));
    CHECK(s7p_roundtrip(S7P_SDT_DATE, 0, "\"2024-02-29T00:00:00.000Z\"", "000330bd", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_DT, 0, "\"2024-02-29T13:45:30.123Z\"", "1002082402291345301235", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_S5TIME, 0, "2500", "000b0250", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_STRING, 4, "\"ab\"", "100206" "040261620000", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_WSTRING, 2, "\"a\xe2\x82\xac\"", "100304" "0002000200612" "0ac", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_WCHAR, 0, "\"\xe2\x82\xac\"", "000320ac", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_LTIME, 0, "-1000000", NULL, NULL));
    CHECK(s7p_roundtrip(S7P_SDT_LTOD, 0, "86399999999999", NULL, NULL));
    CHECK(s7p_roundtrip(S7P_SDT_LDT, 0, "\"2024-02-29T13:45:30.123Z\"", NULL, NULL));
    CHECK(s7p_rejects(S7P_SDT_INT, 0, "32768"));
    CHECK(s7p_rejects(S7P_SDT_INT, 0, "1.5"));
    CHECK(s7p_rejects(S7P_SDT_USINT, 0, "-1"));
    CHECK(s7p_rejects(S7P_SDT_BOOL, 0, "\"x\""));
    CHECK(s7p_rejects(S7P_SDT_STRING, 2, "\"abc\""));
    CHECK(s7p_rejects(S7P_SDT_STRING, 0, "\"a\""));   /* declared length unknown */
    CHECK(s7p_rejects(S7P_SDT_WCHAR, 0, "\"ab\""));
    CHECK(s7p_rejects(S7P_SDT_LTOD, 0, "86400000000000"));
    CHECK(s7p_rejects(S7P_SDT_LTIME, 0, "1e300"));
    CHECK(s7p_rejects(S7P_SDT_LDT, 0, "\"1969-12-31T23:59:59Z\""));
    CHECK(s7p_rejects(S7P_SDT_STRUCT, 0, "1"));
    CHECK(s7p_rejects(S7P_SDT_DTL, 0, "\"2024-01-01T00:00:00Z\""));
    CHECK(s7p_rejects(S7P_SDT_REAL, 0, NULL));
    /* what a PLC holds that is not a value of the type */
    const char *why;
    CHECK(s7p_decode_value(S7P_SDT_REAL, (const uint8_t *)"\x41\xac\x00", 3, &why) == NULL);
    CHECK(s7p_decode_value(S7P_SDT_STRING, (const uint8_t *)"\x04\x05" "abcd", 6, &why) == NULL);  /* len > max */
    CHECK(s7p_decode_value(S7P_SDT_STRING, (const uint8_t *)"\x04\x03" "ab", 4, &why) == NULL);    /* cut short */
    CHECK(s7p_decode_value(S7P_SDT_WSTRING, (const uint8_t *)"\x00\x02\x00\x03\x00\x61", 6, &why) == NULL);
    CHECK(s7p_decode_value(S7P_SDT_WCHAR, (const uint8_t *)"\xd8\x00", 2, &why) == NULL);
    CHECK(s7p_decode_value(S7P_SDT_LTOD, (const uint8_t *)"\xff\xff\xff\xff\xff\xff\xff\xff", 8, &why) == NULL);
    CHECK(s7p_decode_value(S7P_SDT_LDT, (const uint8_t *)"\xff\xff\xff\xff\xff\xff\xff\xff", 8, &why) == NULL);
    CHECK(s7p_decode_value(S7P_SDT_BOOL, NULL, 0, &why) == NULL);
    CHECK(s7p_decode_value(99, (const uint8_t *)"\x00", 1, &why) == NULL);
    /* a DTL: eight members */
    {
        s7p_buf pv[8] = {{0}}, raw[8] = {{0}};
        cJSON *v = cJSON_CreateString("2024-02-29T13:45:30.123Z");
        gw_err err = {0};
        bool ok = s7p_dtl_encode(v, pv, &err);
        for (int i = 0; ok && i < 8; i++) {
            s7p_rd r = s7p_rd_init(pv[i].p, pv[i].n);
            ok = s7p_pvalue_raw(&r, &raw[i], 16, NULL, NULL);
        }
        CHECK(ok && hex_is(pv[0].p, pv[0].n, "000307e8") && hex_is(pv[7].p, pv[7].n, "0004bad3a940"));
        cJSON *d = ok ? s7p_dtl_decode(raw, &why) : NULL;
        CHECK(d && cJSON_IsString(d) && !strcmp(d->valuestring, "2024-02-29T13:45:30.123Z"));
        cJSON_Delete(d);
        raw[3].n = 0; /* a member missing */
        CHECK(s7p_dtl_decode(raw, &why) == NULL);
        for (int i = 0; i < 8; i++) s7p_buf_free(&pv[i]), s7p_buf_free(&raw[i]);
        cJSON_Delete(v);
        gw_err_clear(&err);
    }

    /* frames: a request with the integrity id spliced in comes back through the unframer */
    {
        s7p_buf req = {0}, out = {0};
        const uint8_t payload[] = {0xAA, 0xBB, 0, 0, 0, 0};
        s7p_request(&req, S7P_V2, S7P_FN_GET_MULTI, 7, 0x123, 0x34, payload, sizeof payload, 300, 4);
        /* 22 bytes: the 14-byte header, the payload with the id (300) before its last 4 bytes */
        CHECK(hex_is(req.p, req.n, "72020016" "310000054c0000000700000123" "34" "aabb" "822c" "00000000" "72020000"));
        size_t used = 0;
        int ver = 0;
        const char *w = NULL;
        CHECK(s7p_unframe(req.p, req.n, &used, &ver, &out, &w) == S7P_PDU && used == req.n && ver == S7P_V2 &&
              out.n == req.n - 8);
        for (size_t cut = 0; cut < req.n; cut++)
            CHECK(s7p_unframe(req.p, cut, &used, &ver, &out, &w) == S7P_NEED_MORE);
        s7p_buf_free(&req);
        s7p_buf_free(&out);
    }
    {
        s7p_buf out = {0};
        size_t used = 0;
        /* two fragments, then the trailer */
        CHECK(s7p_unframe_hex("72020002aabb" "72020001cc" "72020000", &used, &out) == S7P_PDU && used == 15 &&
              hex_is(out.p, out.n, "aabbcc"));
        /* a confirmation SystemEvent between the fragments is skipped */
        CHECK(s7p_unframe_hex("72020002aabb" "72fe0010" "00000000000000000000000000000000" "72020001cc" "72020000", &used,
                              &out) == S7P_PDU &&
              hex_is(out.p, out.n, "aabbcc"));
        CHECK(s7p_unframe_hex("72fe0010" "00000000000000000000000000000000", &used, &out) == S7P_EVENT && used == 20);
        CHECK(s7p_unframe_hex("73020001aa72020000", &used, &out) == S7P_BAD);  /* no magic */
        CHECK(s7p_unframe_hex("72090001aa72090000", &used, &out) == S7P_BAD);  /* unknown version */
        CHECK(s7p_unframe_hex("72020000", &used, &out) == S7P_BAD);            /* empty */
        CHECK(s7p_unframe_hex("72020001aa72030001bb72030000", &used, &out) == S7P_BAD); /* version changes */
        CHECK(s7p_unframe_hex("72020005aabb", &used, &out) == S7P_NEED_MORE);
        CHECK(s7p_unframe_hex("72fe0004aabbccdd" "72020001aa72020000", &used, &out) == S7P_EVENT); /* its own */
        CHECK(s7p_unframe_hex("72020001aa" "72fe0004aabbccdd" "72020000", &used, &out) == S7P_BAD); /* malformed event */
        s7p_buf_free(&out);
    }
    {
        int64_t rv = 0;
        uint8_t ev[64] = {0};
        CHECK(s7p_system_event(ev, 16, &rv) == 0);
        CHECK(s7p_system_event(ev, 15, &rv) == -1);
        /* a Struct with ReturnValue (40305) negative: fatal */
        size_t n = unhex("00000000000000000000000000000000" "00000017" "00000000" "00009d71" "00000009"
                         "8000000000000001" "00000000",
                         ev);
        CHECK(s7p_system_event(ev, n, &rv) == 1 && rv < 0);
        CHECK(s7p_system_event(ev, n - 6, &rv) == -1);
        /* fuzz: a type word with the top bit set (was a signed shift) */
        memset(ev, 0xff, 20);
        CHECK(s7p_system_event(ev, 20, &rv) == 0);
    }

    /* GetMulti replies */
    {
        s7p_result res[3] = {{0}};
        /* rv 0; item 1 a REAL, item 2 an error, end markers */
        CHECK(s7p_get_multi_hex("00" "01000e41ac0000" "00" "02" "8204" "00", 2, res) == 0 && res[0].ok &&
              hex_is(res[0].raw.p, res[0].raw.n, "41ac0000") && !res[1].ok && res[1].error == 0x104);
        CHECK(s7p_get_multi_hex("00" "01000e41ac0000" "00" "00", 2, res) == -2);        /* item 2 unanswered */
        CHECK(s7p_get_multi_hex("00" "03000e41ac0000" "00" "00", 2, res) == -2);        /* not asked for */
        CHECK(s7p_get_multi_hex("00" "01000e41ac0000" "01000e41ac0000" "00" "00", 2, res) == -2); /* twice */
        CHECK(s7p_get_multi_hex("00" "01000e41ac", 1, res) == -2);                     /* cut short */
        CHECK(s7p_get_multi_hex("", 1, res) == -2);
        CHECK(s7p_get_multi_hex("ff" "00" "00", 1, res) <= -1);                         /* failed as a whole */
        CHECK(s7p_get_multi_hex("0500" "000400000000", 1, res) == 0 && res[0].ok && hex_is(res[0].raw.p, 1, "05"));
        for (int i = 0; i < 3; i++) s7p_buf_free(&res[i].raw);
        uint64_t errs[2], rv;
        uint8_t b[16];
        size_t n = unhex("00" "028204" "00", b);
        CHECK(s7p_parse_set_multi(b, n, errs, 2, &rv, &why) == 0 && errs[0] == 0 && errs[1] == 0x104);
        n = unhex("00" "038204" "00", b);
        CHECK(s7p_parse_set_multi(b, n, errs, 2, &rv, &why) == -2);
        n = unhex("00" "0281", b);
        CHECK(s7p_parse_set_multi(b, n, errs, 2, &rv, &why) == -2);
    }

    /* garbage the catalog parsers must refuse without crashing */
    {
        const char *junk[] = {"", "00", "ff", "00a1", "00a100000000", "0000a1ffffffff", "00a10000021000000000"};
        for (size_t i = 0; i < sizeof junk / sizeof *junk; i++) {
            uint8_t b[64];
            size_t n = unhex(junk[i], b);
            s7p_db *dbs = NULL;
            size_t ndbs = 0;
            s7p_types t = {0};
            const char *w = NULL;
            if (s7p_parse_program(b, n, &dbs, &ndbs, &w)) s7p_dbs_free(dbs, ndbs);
            if (s7p_parse_types(b, n, &t, &w)) s7p_types_free(&t);
            s7p_created c = {0};
            if (s7p_parse_create_object(b, n, &c, &w)) s7p_created_free(&c);
            uint32_t level;
            s7p_buf ch = {0};
            (void)s7p_parse_protection_level(b, n, &level);
            (void)s7p_parse_gvs_bytes(b, n, &ch);
            s7p_buf_free(&ch);
        }
        CHECK(true);
    }

    /* firmware -> legitimation */
    CHECK(s7p_legit_mode_of("1;6ES7 511-1AK02-0AB0 ;V2.8") == S7P_LEGIT_NONE);
    CHECK(s7p_legit_mode_of("1;6ES7 511-1AK02-0AB0 ;V2.9") == S7P_LEGIT_LEGACY);
    CHECK(s7p_legit_mode_of("1;6ES7 511-1AK02-0AB0 ;V3.1") == S7P_LEGIT_NEW);
    CHECK(s7p_legit_mode_of("1;6ES7 214-1AG40-0XB0 ;V4.2") == S7P_LEGIT_NONE);
    CHECK(s7p_legit_mode_of("1;6ES7 214-1AG40-0XB0 ;V4.5") == S7P_LEGIT_LEGACY);
    CHECK(s7p_legit_mode_of("1;6ES7 214-1AG40-0XB0 ;V4.7") == S7P_LEGIT_NEW);
    CHECK(s7p_legit_mode_of("garbage") == -1);
    {
        uint8_t out[20], ch[20] = {0};
        CHECK(s7p_legit_legacy("secret", ch, 20, out));
        /* SHA-1("secret") XOR zeros */
        CHECK(hex_is(out, 20, "e5e9fa1ba31ecd1ae84f75caaa474f3a663f05f4"));
        CHECK(!s7p_legit_legacy("secret", ch, 19, out));
    }

    /* symbol names */
    CHECK(s7p_path_is("\"Data\".temperature", "\"Data\".temperature"));
    CHECK(s7p_path_is("Data.temperature", "\"Data\".temperature"));
    CHECK(s7p_path_is("\"Motor_DB\".speed[2]", "\"Motor_DB\".speed[2]"));
    CHECK(s7p_path_is("DB.s[1, -2].\"a.b\"", "\"DB\".s[1,-2].\"a.b\""));
    CHECK(s7p_path_is("\"My \"\"DB\"\"\".x", "\"My \"\"DB\"\"\".x"));
    CHECK(s7p_path_is("Data", "\"Data\""));
    CHECK(s7p_path_is("", NULL));
    CHECK(s7p_path_is("[1]", NULL));
    CHECK(s7p_path_is("Data.", NULL));
    CHECK(s7p_path_is("Data..x", NULL));
    CHECK(s7p_path_is("Data.x[", NULL));
    CHECK(s7p_path_is("Data.x[1", NULL));
    CHECK(s7p_path_is("Data.x[a]", NULL));
    CHECK(s7p_path_is("Data.x[1,2,3,4,5,6,7]", NULL));
    CHECK(s7p_path_is("Data.x[99999999999]", NULL));
    CHECK(s7p_path_is("\"Data", NULL));
    CHECK(s7p_path_is("\"Data\"x", NULL));
    CHECK(s7p_path_is("Data.x]", NULL));

    /* array element ids: 1-dim with a lower bound, 2-dim (stored backwards), padded Bool rows */
    {
        const char *w = NULL;
        s7p_member a = {.ndims = 1, .lower = {1}, .count = {10}, .total = 10, .sdt = S7P_SDT_INT};
        CHECK(s7p_element_id(&a, (int32_t[]){1}, 1, &w) == 0);
        CHECK(s7p_element_id(&a, (int32_t[]){10}, 1, &w) == 9);
        CHECK(s7p_element_id(&a, (int32_t[]){11}, 1, &w) == -1);
        CHECK(s7p_element_id(&a, (int32_t[]){0}, 1, &w) == -1);
        CHECK(s7p_element_id(&a, (int32_t[]){1, 1}, 2, &w) == -1);
        /* Array[0..1, 0..2]: stored as [0] = the last dimension (3), [1] = the first (2) */
        s7p_member m = {.ndims = 2, .mdim = true, .lower = {0, 0}, .count = {3, 2}, .total = 6, .sdt = S7P_SDT_INT};
        CHECK(s7p_element_id(&m, (int32_t[]){0, 0}, 2, &w) == 0);
        CHECK(s7p_element_id(&m, (int32_t[]){0, 2}, 2, &w) == 2);
        CHECK(s7p_element_id(&m, (int32_t[]){1, 0}, 2, &w) == 3);
        CHECK(s7p_element_id(&m, (int32_t[]){1, 3}, 2, &w) == -1);
        m.sdt = S7P_SDT_BOOL;
        CHECK(s7p_element_id(&m, (int32_t[]){1, 0}, 2, &w) == 8);
        CHECK(s7p_element_id(&a, (int32_t[]){INT32_MIN}, 1, &w) == -1);
    }
}

int main(void) {
    RUN(test_s7plus);
    TEST_MAIN_END();
}
