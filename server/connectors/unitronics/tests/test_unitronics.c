/* Unit tests of the unitronics connector: addresses, values and PCOM messages. The expected messages
 * were computed apart from the C code, from the description in gw_unitronics_frame.c. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_err.h"
#include "gw_test.h"
#include "gw_unitronics.h"
#include "gw_util.h"

static bool un_ok(const char *address, un_addr *a) {
    char *why = NULL;
    bool ok = un_parse_address(address, a, &why);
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
    char s[2 * UN_MAX_REQUEST + 1] = "";
    for (size_t i = 0; i < n; i++) snprintf(s + 2 * i, 3, "%02x", b[i]);
    CHECK_STR(s, want);
}

static void dec(const char *addr, uint32_t raw, const char *want) {
    un_addr a;
    CHECK(un_ok(addr, &a));
    cJSON *j = un_decode(&a, raw);
    char *s = cJSON_PrintUnformatted(j);
    CHECK_STR(s, want);
    free(s);
    cJSON_Delete(j);
}

/* The bits a JSON value is written as; want_ok false: refused with 422. */
static void enc(const char *addr, const char *json, bool want_ok, uint32_t want) {
    un_addr a;
    gw_err err = {0};
    uint32_t raw = 0xDEADBEEF;
    cJSON *v = cJSON_Parse(json);
    CHECK(v && un_ok(addr, &a));
    bool ok = un_encode(&a, v, &raw, &err);
    if (ok != want_ok || (ok && raw != want)) fprintf(stderr, "%s = %s: %d %08x\n", addr, json, ok, raw);
    CHECK(ok == want_ok && (ok ? raw == want : err.status == 422));
    gw_err_clear(&err);
    cJSON_Delete(v);
}

static void test_addresses(void) {
    un_addr a, b;
    CHECK(un_ok("MI10", &a) && a.number == 10 && a.type == UN_I16 && !un_why_readonly(&a) && un_units(&a) == 1);
    CHECK(un_ok("mi65535:uint16", &b) && b.number == 65535 && b.type == UN_U16 && un_same_area(&a, &b));
    CHECK(un_ok("ML1", &a) && a.type == UN_I32 && un_units(&a) == 2 && un_ok("SDW1", &b) && b.type == UN_U32 && !un_same_area(&a, &b));
    CHECK(un_ok("MF3", &a) && a.type == UN_F32 && !un_why_readonly(&a) && un_ok("SF3:float32", &a) && un_why_readonly(&a));
    CHECK(un_ok("MB5:bool", &a) && a.type == UN_BOOL && !un_units(&a) && un_ok("I5", &a) && un_why_readonly(&a) && un_ok("O5", &a) && !un_why_readonly(&a));
    CHECK(un_ok("T2", &a) && un_ok("T2.preset", &b) && b.preset && b.type == UN_U32 && !un_same_area(&a, &b) && un_why_readonly(&a));
    CHECK(un_ok("C1.PRESET:int16", &a) && a.preset && a.type == UN_I16 && un_why_readonly(&a));
    static const char *const BAD[] = {"", ":", "MI", "MI-1", "MI+1", "MI 1", "MI1.5", "MI65536", "MI123456", "MI1:", "MI1:int32", "MI1:bool", "MI1:float32", "MI1:int16:x", "ML1:int16",
                                      "ML1:float32", "MF1:int32", "MB1:int16", "X1", "M1", "MIX1", "1", "MI1.preset", "T1.now", "T1.", "T1.preset.x", "T1:uint16", "MI1x", "MI0x10"};
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++)
        if (un_ok(BAD[i], &a)) {
            fprintf(stderr, "unitronics address '%s' was accepted\n", BAD[i]);
            CHECK(false);
        }
}

static void test_values(void) {
    dec("MI1", 0xFFFB, "-5");
    dec("MI1:uint16", 0xFFFB, "65531");
    dec("ML1", 0xFFFFFFFB, "-5");
    dec("ML1:uint32", 0xFFFFFFFB, "4294967291");
    dec("DW1", 0xFFFFFFFF, "4294967295");
    dec("MF1", 0x41480000, "12.5");
    dec("MF1", 0x7FC00000, "null"); /* no number: null, not a crash */
    dec("MB1", 1, "true");
    dec("T1", 250, "250");

    enc("MI1", "-5", true, 0xFFFB);
    enc("MI1", "32767", true, 0x7FFF);
    enc("MI1", "32768", false, 0);
    enc("MI1", "1.5", false, 0);
    enc("MI1", "\"1\"", false, 0);
    enc("MI1", "null", false, 0);
    enc("MI1:uint16", "65535", true, 0xFFFF);
    enc("MI1:uint16", "-1", false, 0);
    enc("ML1", "-2147483648", true, 0x80000000);
    enc("ML1", "2147483648", false, 0);
    enc("DW1", "4294967295", true, 0xFFFFFFFF);
    enc("DW1", "4294967296", false, 0);
    enc("MF1", "12.5", true, 0x41480000);
    enc("MF1", "1e39", false, 0);
    enc("MB1", "true", true, 1);
    enc("MB1", "0", true, 0);
    enc("MB1", "2", false, 0);
    enc("I1", "true", false, 0);
    enc("SF1", "1", false, 0);
    enc("T1", "1", false, 0);
}

static void test_requests(void) {
    un_addr a;
    uint8_t b[UN_MAX_REQUEST];
    is_hex(b, un_id_request(b, 1, 0), "0100650008002f3030494445440d");
    CHECK(un_ok("MI10", &a));
    is_hex(b, un_read_request(b, 0x1234, 1, &a, 10, 3), "341265000e002f3031525730303041303333450d");
    CHECK(un_ok("ML0", &a));
    is_hex(b, un_read_request(b, 1, 0, &a, 0, 1), "010065000f002f3030524e4c30303030303136440d");
    CHECK(un_ok("MI100", &a));
    is_hex(b, un_write_request(b, 1, 0, &a, 0xFFFB), "0100650012002f303053573030363430314646464234390d");
    CHECK(un_ok("MF1", &a));
    is_hex(b, un_write_request(b, 1, 0, &a, 0x41480000), "0100650017002f3030534e46303030313031303030303431343846410d");
    CHECK(un_ok("MB5", &a));
    is_hex(b, un_write_request(b, 1, 127, &a, 1), "010065000f002f374653423030303530313136390d");
    CHECK(un_ok("MF0", &a));
    is_hex(b, un_read_request(b, 2, 0, &a, 0, 2), "0200660021002f5f4f504c4300fe010000004d000000000001000600f1fc020087ff000078fe5c");
    CHECK(un_ok("T2", &a));
    is_hex(b, un_read_request(b, 2, 0, &a, 2, 1), "0200660021002f5f4f504c4300fe010000004d000000000001000600f1fc010014ff0200eafe5c");
}

/* A reply in hex to a read of count elements of address. */
static bool answer(const char *address, uint16_t id, uint8_t unit, int count, const char *reply, uint32_t *v) {
    un_addr a;
    un_reply r;
    uint8_t q[UN_MAX_REQUEST], b[128];
    CHECK(un_ok(address, &a));
    un_read_request(q, id, unit, &a, a.number, count);
    return un_parse_reply(b, unhex(reply, b), q, &r) && un_elements(&a, &r, v, count);
}

static void test_replies(void) {
#define MI_REPLY "3412650015002f413031525730303041303030424646464243310d"
#define MF_REPLY "0200660023002f5f4f504c43fe0001000000cd00000000000000080070fc4841000080be000039fe5c"
    uint32_t v[8];
    CHECK(answer("MI10", 0x1234, 1, 3, MI_REPLY, v) && v[0] == 10 && v[1] == 11 && v[2] == 0xFFFB);
    CHECK(!answer("MI10", 0x1234, 1, 2, MI_REPLY, v) && !answer("MI10", 0x1234, 1, 4, MI_REPLY, v));
    CHECK(!answer("MI10", 0x1235, 1, 3, MI_REPLY, v) && !answer("MI10", 0x1234, 2, 3, MI_REPLY, v)); /* the id, the unit */
    CHECK(!answer("SI10", 0x1234, 1, 3, MI_REPLY, v));                                               /* the command */
    CHECK(answer("ML1", 1, 0, 1, "0100650011002f413030524e464646464646464232430d", v) && v[0] == 0xFFFFFFFB);
    CHECK(answer("MB0", 1, 0, 3, "010065000c002f413030524231303138360d", v) && v[0] == 1 && !v[1] && v[2] == 1);
    CHECK(!answer("MB0", 1, 0, 3, "010065000c002f413030524231303138370d", v)); /* the checksum */
    CHECK(!answer("MB0", 1, 0, 3, "010065000c002f413030524231303238370d", v)); /* a bit that is 2 */
    CHECK(answer("MF0", 2, 0, 2, MF_REPLY, v) && v[0] == 0x41480000 && v[1] == 0xBE800000);
    CHECK(!answer("MF0", 2, 0, 1, MF_REPLY, v) && !answer("MF0", 2, 1, 2, MF_REPLY, v) && !answer("MI0", 2, 0, 2, MF_REPLY, v));
    CHECK(answer("T2", 2, 0, 1, "020066001f002f5f4f504c43fe0001000000cd00000000000000040074fcfa00000006ff5c", v) && v[0] == 250);
    CHECK(!answer("T2", 2, 0, 1, "020066001f002f5f4f504c43fe0001000000cd00000000000000040074fcfa00000007ff5c", v));

    un_addr a;
    un_reply r;
    uint8_t q[UN_MAX_REQUEST], b[64];
    CHECK(un_ok("MI1", &a) && un_write_request(q, 1, 0, &a, 1));
    size_t n = unhex("0100650009002f413030535730410d", b); /* a write confirmed */
    CHECK(un_parse_reply(b, n, q, &r) && !r.len);
    for (size_t i = 0; i < n; i++) CHECK(!un_parse_reply(b, i, q, &r)); /* cut off anywhere */

    CHECK(un_payload_len(b) == 9 && un_message_id(b) == 1);
    CHECK(un_payload_len((const uint8_t *)"\1\0\x65\0\0\0") < 0 && un_payload_len((const uint8_t *)"\1\0\x65\1\5\0") < 0);
    CHECK(un_payload_len((const uint8_t *)"\1\0\x64\0\5\0") < 0 && un_payload_len((const uint8_t *)"\1\0\x65\0\xFF\xFF") < 0);
}

int main(void) {
    RUN(test_addresses);
    RUN(test_values);
    RUN(test_requests);
    RUN(test_replies);
    TEST_MAIN_END();
}
