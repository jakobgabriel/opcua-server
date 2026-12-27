/* Unit tests of the saia connector: addresses, values and telegrams. The telegrams marked "captured"
 * are from the documentation of an independent client, which took them from the wire. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_err.h"
#include "gw_saia.h"
#include "gw_test.h"
#include "gw_util.h"

static bool sb_ok(const char *address, sb_addr *a) {
    char *why = NULL;
    bool ok = sb_parse_address(address, a, &why);
    if (ok != !why) ok = false;
    free(why);
    return ok;
}

static size_t unhex(const char *s, uint8_t *b) {
    size_t n = 0;
    for (unsigned v; sscanf(s, "%2x", &v) == 1; s += 2) b[n++] = (uint8_t)v;
    return n;
}

static void is_hex(const uint8_t *b, size_t n, const char *want) {
    char s[2 * SB_MAX_REQUEST + 1] = "";
    for (size_t i = 0; i < n; i++) snprintf(s + 2 * i, 3, "%02x", b[i]);
    CHECK_STR(s, want);
}

static void dec(const char *addr, uint32_t raw, const char *want) {
    sb_addr a;
    CHECK(sb_ok(addr, &a));
    cJSON *j = sb_decode(&a, raw);
    char *s = cJSON_PrintUnformatted(j);
    CHECK_STR(s, want);
    free(s);
    cJSON_Delete(j);
}

/* The element a JSON value is written as; want_ok false: refused with 422. */
static void enc(const char *addr, const char *json, bool want_ok, uint32_t want) {
    sb_addr a;
    gw_err err = {0};
    uint32_t raw = 0xDEADBEEF;
    cJSON *v = cJSON_Parse(json);
    CHECK(v && sb_ok(addr, &a));
    bool ok = sb_encode(&a, v, &raw, &err);
    if (ok != want_ok || (ok && raw != want)) fprintf(stderr, "%s = %s: %d %08x\n", addr, json, ok, raw);
    CHECK(ok == want_ok && (ok ? raw == want : err.status == 422));
    gw_err_clear(&err);
    cJSON_Delete(v);
}

static void test_addresses(void) {
    sb_addr a, b;
    CHECK(sb_ok("R100", &a) && a.number == 100 && a.type == SB_I32 && !sb_why_readonly(&a) && sb_max_items(&a) == 32);
    CHECK(sb_ok("r100:ffp", &b) && b.type == SB_FFP && sb_same_area(&a, &b) && sb_ok("T3", &b) && b.type == SB_U32 && !sb_same_area(&a, &b));
    CHECK(sb_ok("F8191", &a) && a.type == SB_BOOL && sb_max_items(&a) == 128 && sb_ok("I31:bool", &a) && sb_why_readonly(&a) && sb_ok("O5", &a) && !sb_why_readonly(&a));
    CHECK(sb_ok("C1400:int32", &a) && sb_ok("DB10.5:float32", &a) && a.db == 10 && a.number == 5 && sb_why_readonly(&a) && sb_ok("db11.5", &b) && !sb_same_area(&a, &b));
    CHECK(sb_ok("R65535", &a) && a.number == 65535);
    static const char *const BAD[] = {"", ":", "R", "R-1", "R+1", "R 1", "R1.5", "R65536", "R99999", "R123456", "R1:", "R1:bool", "R1:int16", "R1:ffp:x", "F1:int32", "T1:ffp",
                                      "C1:float32", "X1", "D1", "DB1", "DB.1", "DB1.", "DB65536.1", "DB1.65536", "DB1.2.3", "DB1.2:bool", "1", "R1x"};
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++)
        if (sb_ok(BAD[i], &a)) {
            fprintf(stderr, "saia address '%s' was accepted\n", BAD[i]);
            CHECK(false);
        }
}

static void test_values(void) {
    dec("R1", 0xFFFFFFFB, "-5");
    dec("R1:uint32", 0xFFFFFFFB, "4294967291");
    dec("R1:float32", 0x41480000, "12.5");
    dec("R1:ffp", 0xC8000044, "12.5");
    dec("R1:ffp", 0xC80000C4, "-12.5");
    dec("R1:ffp", 0x80000041, "1.0");
    dec("R1:ffp", 0, "0.0");
    dec("F1", 1, "true");
    dec("T1", 0xFFFFFFFF, "4294967295");
    dec("R1:float32", 0x7FC00000, "null"); /* no number: null, not a crash */

    enc("R1", "-5", true, 0xFFFFFFFB);
    enc("R1", "2147483647", true, 0x7FFFFFFF);
    enc("R1", "2147483648", false, 0);
    enc("R1", "1.5", false, 0);
    enc("R1", "\"1\"", false, 0);
    enc("R1", "null", false, 0);
    enc("R1:uint32", "4294967295", true, 0xFFFFFFFF);
    enc("R1:uint32", "-1", false, 0);
    enc("R1:float32", "12.5", true, 0x41480000);
    enc("R1:float32", "1e39", false, 0);
    enc("R1:ffp", "12.5", true, 0xC8000044);
    enc("R1:ffp", "-12.5", true, 0xC80000C4);
    enc("R1:ffp", "1", true, 0x80000041);
    enc("R1:ffp", "0", true, 0);
    enc("R1:ffp", "0.1", true, 0xCCCCCD3D);
    enc("R1:ffp", "9.2e18", true, 0xFF59EF7F);
    enc("R1:ffp", "9.3e18", false, 0);
    enc("R1:ffp", "1e-30", true, 0); /* below ffp's range */
    enc("F1", "true", true, 1);
    enc("F1", "0", true, 0);
    enc("F1", "2", false, 0);
    enc("I1", "true", false, 0);
    enc("DB1.2", "1", false, 0);
}

static void test_requests(void) {
    sb_addr a;
    uint8_t b[SB_MAX_REQUEST];
    CHECK(sb_ok("R100", &a));
    is_hex(b, sb_read_request(b, 24, 50, &a, 100, 3), "0000001000000018003206020064dc5d"); /* captured */
    is_hex(b, sb_read_request(b, 0x1D4, 50, &a, 100, 1), "00000010000001d4003206000064d190"); /* captured */
    CHECK(sb_ok("R101", &a));
    is_hex(b, sb_write_request(b, 13, 50, &a, 24551), "000000140000000d00320e05006500005fe782a8"); /* captured */
    CHECK(sb_ok("F300", &a));
    CHECK(sb_write_request(b, 1, 10, &a, 1) == 18 && !memcmp(b + 9, "\x0A\x0B\x03\x01\x2C\x00\x01", 7));
    CHECK(sb_ok("DB10.5", &a) && sb_read_request(b, 1, 10, &a, 5, 32) == 18 && !memcmp(b + 9, "\x0A\x96\x1F\x00\x0A\x00\x05", 7));
    CHECK(sb_request(b, 1, SB_ANY_STATION, SB_CMD_STATION) == 13 && b[9] == 255 && b[10] == 0x1D);
}

static void test_replies(void) {
    sb_addr r, f;
    sb_reply rep;
    uint8_t b[64];
    uint32_t v[16];
    CHECK(sb_ok("R0", &r) && sb_ok("F0", &f));
    size_t n = unhex("0000001700000001010000000100000015000011c10929", b); /* captured: 1, 21, 4545 */
    CHECK(n == 23 && sb_parse_reply(b, n, 1, &rep) == SB_DATA && rep.len == 12 && sb_elements(&r, rep.data, rep.len, v, 3) && v[0] == 1 && v[1] == 21 && v[2] == 4545);
    CHECK(!sb_elements(&r, rep.data, rep.len, v, 2) && !sb_elements(&r, rep.data, rep.len, v, 4) && !sb_elements(&r, rep.data, 0, v, 0));
    CHECK(sb_parse_reply(b, n, 2, &rep) == SB_OTHER);
    CHECK(sb_parse_reply(b, n - 1, 1, &rep) == SB_INVALID && sb_parse_reply(b, 0, 1, &rep) == SB_INVALID);
    b[12] ^= 1;
    CHECK(sb_parse_reply(b, n, 1, &rep) == SB_INVALID); /* the checksum */
    n = unhex("0000000f0000000101000003edc090", b); /* captured: 1005 */
    CHECK(sb_parse_reply(b, n, 1, &rep) == SB_DATA && sb_elements(&r, rep.data, rep.len, v, 1) && v[0] == 1005);
    b[3] = 14;
    CHECK(sb_parse_reply(b, n, 1, &rep) == SB_INVALID); /* the length */
    CHECK(sb_elements(&f, (const uint8_t *)"\x21\x02", 2, v, 10) && v[0] == 1 && !v[1] && v[5] == 1 && !v[8] && v[9] == 1);
    CHECK(!sb_elements(&f, (const uint8_t *)"\x21\x02", 2, v, 8) && sb_elements(&f, (const uint8_t *)"\x80", 1, v, 8) && v[7] == 1);
    for (int c = -1; c < 7; c++) CHECK(*sb_error_text(c));
}

int main(void) {
    RUN(test_addresses);
    RUN(test_values);
    RUN(test_requests);
    RUN(test_replies);
    TEST_MAIN_END();
}
