/* Unit tests of the cip connector: addresses, values and frames. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_cip.h"
#include "gw_err.h"
#include "gw_test.h"
#include "gw_util.h"

static const cip_template *cip_test_lookup(void *ctx, bool by_handle, uint16_t key) {
    const cip_template *t = ctx;
    for (int i = 0; i < 2; i++)
        if (by_handle ? t[i].handle == key : t[i].instance == key) return &t[i];
    return NULL;
}

static char *cip_test_decode(const uint8_t *d, size_t n, int count, bool as_array, int bit, void *ctx) {
    uint16_t type = 0, handle = 0;
    char *why = NULL;
    cJSON *v = cip_decode(d, n, count, as_array, bit, cip_test_lookup, ctx, &type, &handle, &why);
    char *s = v ? cJSON_PrintUnformatted(v) : gw_printf("error: %s", why ? why : "?");
    cJSON_Delete(v);
    free(why);
    return s;
}

static void test_cip(void) {
    cip_addr a;
    char *why = NULL;
    /* addresses */
    CHECK(cip_parse_address("Speed", &a, &why) && a.eplen == 8 && !memcmp(a.epath, "\x91\x05Speed\x00", 8) &&
          a.bit == -1 && a.count == 1 && !a.has_count && !a.type);
    CHECK(cip_parse_address("Motor1.Speed:REAL", &a, &why) && a.type == CIP_REAL && a.eplen == 8 + 8);
    CHECK(cip_parse_address("Program:Main.Count", &a, &why) && a.program && a.epath[0] == 0x91 && a.epath[1] == 12 &&
          !memcmp(a.epath + 2, "Program:Main", 12));
    CHECK(cip_parse_address("Grid[1,2]", &a, &why) && a.eplen == 6 + 4 && a.epath[6] == 0x28 && a.epath[7] == 1 &&
          a.epath[8] == 0x28 && a.epath[9] == 2);
    CHECK(cip_parse_address("Trend[300]", &a, &why) && a.epath[8] == 0x29 && a.epath[10] == 0x2C && a.epath[11] == 1);
    CHECK(cip_parse_address("Big[70000]", &a, &why) && a.epath[6] == 0x2A);
    CHECK(cip_parse_address("Status.3", &a, &why) && a.bit == 3 && a.eplen == 8);
    CHECK(cip_parse_address("Speeds[0]{10}", &a, &why) && a.count == 10 && a.has_count);
    CHECK(cip_parse_address("Name:STRING", &a, &why) && a.type == CIP_TYPE_STRING);
    static const char *const BAD[] = {"", "Bad Name", "1abc", "A..B", "A[", "A[1,2,3,4]", "A{0}", "A{100000}", "A:FOO",
                                      "A[-1]", "A.", ".A", "Program:", "A.99", "A]", NULL};
    for (int i = 0; BAD[i]; i++) {
        if (cip_parse_address(BAD[i], &a, &why)) {
            fprintf(stderr, "cip address '%s' was accepted\n", BAD[i]);
            CHECK(!"a malformed CIP address is refused");
        }
        free(why);
        why = NULL;
    }
    char longname[600];
    memset(longname, 'a', sizeof longname - 1);
    longname[sizeof longname - 1] = 0;
    CHECK(!cip_parse_address(longname, &a, &why));
    free(why);
    why = NULL;

    /* route paths */
    uint8_t route[64];
    size_t rlen = 0;
    CHECK(cip_parse_route("1,0", route, sizeof route, &rlen, &why) && rlen == 2 && route[0] == 1 && route[1] == 0);
    CHECK(cip_parse_route("", route, sizeof route, &rlen, &why) && rlen == 0);
    CHECK(cip_parse_route("1,0,2,192.168.1.5,1,0", route, sizeof route, &rlen, &why) && route[2] == 0x12 &&
          route[3] == 11 && !memcmp(route + 4, "192.168.1.5", 11) && route[15] == 0 && rlen == 18);
    CHECK(!cip_parse_route("1", route, sizeof route, &rlen, &why));
    free(why);
    why = NULL;
    CHECK(!cip_parse_route("1,x", route, sizeof route, &rlen, &why));
    free(why);
    why = NULL;

    /* framing */
    uint8_t buf[600];
    size_t n = cip_encap_build(buf, sizeof buf, 0x65, 0, 0x1122334455667788ULL, (const uint8_t *)"\x01\x00\x00\x00", 4);
    CHECK(n == 28 && buf[0] == 0x65 && buf[2] == 4 && buf[12] == 0x88 && buf[19] == 0x11);
    cip_encap h;
    CHECK(cip_encap_parse(buf, &h) == NULL && h.command == 0x65 && h.length == 4 && h.context == 0x1122334455667788ULL);
    buf[2] = 0xFF, buf[3] = 0xFF;
    CHECK(cip_encap_parse(buf, &h) != NULL); /* longer than CIP_MAX_FRAME */
    n = cip_rr_build(buf, sizeof buf, 5, (const uint8_t *)"\x4c\x00", 2);
    CHECK(n == 16 + 2 && buf[6] == 2 && buf[12] == 0xB2 && buf[14] == 2);
    const uint8_t *msg = NULL;
    size_t mlen = 0;
    CHECK(cip_rr_parse(buf, n, &msg, &mlen) == NULL && mlen == 2 && msg[0] == 0x4c);
    CHECK(cip_rr_parse(buf, n - 1, &msg, &mlen) != NULL);
    uint8_t lp[12];
    CHECK(cip_logical_path(lp, 0x6B, 5, -1) == 4 && lp[0] == 0x20 && lp[1] == 0x6B && lp[2] == 0x24 && lp[3] == 5);
    CHECK(cip_logical_path(lp, 0x6B, 0x1234, 1) == 8 && lp[2] == 0x25 && lp[4] == 0x34 && lp[5] == 0x12);
    CHECK(cip_logical_path(lp, 0x6B, 0x12345, -1) == 8 && lp[2] == 0x26);
    uint8_t req[64];
    size_t qn = cip_request(req, sizeof req, 0x4C, a.epath, 0, (const uint8_t *)"\x01\x00", 2);
    CHECK(qn == 4 && req[0] == 0x4C && req[1] == 0);
    n = cip_unconnected_send(buf, sizeof buf, (const uint8_t *)"\x4c\x00\x01", 3, route, 2);
    CHECK(n > 0 && buf[0] == 0x52 && buf[1] == 2 && !memcmp(buf + 2, "\x20\x06\x24\x01", 4) && buf[8] == 3 &&
          buf[13] == 0 /* pad */ && buf[14] == 1 /* route words */ && buf[16] == 1 && buf[17] == 0);

    /* replies */
    cip_reply r;
    CHECK(cip_parse_reply((const uint8_t *)"\xCC\x00\x00\x00\xC4\x00\x2A\x00\x00\x00", 10, &r) && r.service == 0x4C &&
          r.status == 0 && r.len == 6);
    CHECK(cip_parse_reply((const uint8_t *)"\xCD\x00\xFF\x01\x07\x21", 6, &r) && r.status == 0xFF && r.ext == 0x2107);
    CHECK(!cip_parse_reply((const uint8_t *)"\x4C\x00\x00\x00", 4, &r)); /* no reply bit */
    CHECK(!cip_parse_reply((const uint8_t *)"\xCD\x00\xFF\x02\x07\x21", 6, &r)); /* extended status cut off */
    CHECK(strlen(cip_status_text(0x05, 0)) > 0 && strlen(cip_status_text(0x77, 0)) > 0);
    /* Multiple Service Packet */
    const uint8_t *reqs[2] = {(const uint8_t *)"\x4C\x00\x01\x00", (const uint8_t *)"\x4C\x00\x02\x00"};
    size_t lens[2] = {4, 4};
    n = cip_msp_build(buf, sizeof buf, reqs, lens, 2);
    CHECK(n > 0 && buf[0] == 0x0A && buf[6] == 2 && buf[8] == 6 && buf[10] == 10);
    CHECK(cip_msp_build(buf, 8, reqs, lens, 2) == 0);
    const uint8_t mrep[] = {0x8A, 0, 0x1E, 0, 2, 0, 6, 0, 16, 0, 0xCC, 0, 0, 0, 0xC4, 0, 1, 0, 0, 0, 0xCC, 0, 0x05, 0};
    cip_reply sub[2];
    const char *mwhy = NULL;
    CHECK(cip_parse_reply(mrep, sizeof mrep, &r) && cip_msp_parse(&r, sub, 2, &mwhy) && sub[0].status == 0 &&
          sub[0].len == 6 && sub[1].status == 5);
    CHECK(!cip_msp_parse(&r, sub, 3, &mwhy));
    uint8_t bad_off[sizeof mrep];
    memcpy(bad_off, mrep, sizeof mrep);
    bad_off[8] = 200;
    CHECK(cip_parse_reply(bad_off, sizeof bad_off, &r) && !cip_msp_parse(&r, sub, 2, &mwhy));

    /* identity */
    const uint8_t id[] = {1, 0, 14, 0, 166, 0, 33, 11, 0x60, 0x30, 0xEE, 0xFF, 0xC0, 0x00,
                          11, '1', '7', '5', '6', '-', 'L', '8', '3', 'E', '/', 'B'};
    cip_identity ident;
    CHECK(cip_identity_parse(id, sizeof id, &ident) && ident.vendor == 1 && ident.major == 33 && ident.minor == 11 &&
          ident.serial == 0x00C0FFEE && !strcmp(ident.name, "1756-L83E/B"));
    CHECK(!cip_identity_parse(id, sizeof id - 1, &ident));
    CHECK(cip_logix_program(1, 0x3060) == 0 && cip_logix_program(1, 0x3070) == 1 && cip_logix_program(2, 0x3070) == -1);
    CHECK(!cip_major_fault(0x3060) && cip_major_fault(0x3460) && cip_major_fault(0x3860));

    /* tag list */
    const uint8_t syms[] = {0x10, 0, 0, 0, 5, 0, 'S', 'p', 'e', 'e', 'd', 0xCA, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                            0x20, 0, 0, 0, 3, 0, '_', '_', 'X', 0xC4, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                            0x30, 0, 0, 0, 6, 0, 'M', 'o', 't', 'o', 'r', 's', 0x01, 0xA1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint32_t last = 0;
    const char *swhy = NULL;
    CHECK(cip_symbols_parse(syms, sizeof syms, NULL, NULL, &last, &swhy) == 3 && last == 0x30);
    CHECK(cip_symbols_parse(syms, sizeof syms - 1, NULL, NULL, &last, &swhy) == -1);
    CHECK(cip_symbol_struct(0xA101) && cip_symbol_dims(0xA101) == 1 && cip_symbol_template(0xA101) == 0x101 &&
          cip_symbol_system(0x10C4) && cip_symbol_atomic(0x00CA) == CIP_REAL);
    cip_symbol sy = {.name = "__X", .type = 0xC4};
    CHECK(!cip_symbol_user(&sy));
    snprintf(sy.name, sizeof sy.name, "Local:1:I");
    CHECK(!cip_symbol_user(&sy));
    snprintf(sy.name, sizeof sy.name, "Speed");
    CHECK(cip_symbol_user(&sy));
    sy.type = 0x10C4;
    CHECK(!cip_symbol_user(&sy));

    /* templates: Drive {Amps REAL @0, ZZZZZZZZZZDrive1 SINT @4, Fault BOOL bit 0 @4}, size 8 */
    cip_template tp[2];
    memset(tp, 0, sizeof tp);
    const uint8_t attrs[] = {4, 0, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(!cip_template_attrs(attrs, 4, &tp[0]));
    const uint8_t at2[] = {4, 0, 4, 0, 0, 0, 20, 0, 0, 0, 5, 0, 0, 0, 8, 0, 0, 0, 2, 0, 0, 0, 3, 0, 1, 0, 0, 0, 0x45, 0x23};
    CHECK(cip_template_attrs(at2, sizeof at2, &tp[0]) && tp[0].def_words == 20 && tp[0].size == 8 &&
          tp[0].nmembers == 3 && tp[0].handle == 0x2345);
    tp[0].instance = 0x102;
    gw_sb sb = {0};
    const uint8_t minfo[] = {0, 0, 0xCA, 0, 0, 0, 0, 0, 0, 0, 0xC2, 0, 4, 0, 0, 0, 0, 0, 0xC1, 0, 4, 0, 0, 0};
    gw_sb_addn(&sb, (const char *)minfo, sizeof minfo);
    gw_sb_addn(&sb, "Drive;n\0Amps\0ZZZZZZZZZZDrive1\0Fault\0", 37);
    const char *twhy = NULL;
    CHECK(cip_template_parse((const uint8_t *)sb.buf, sb.len, &tp[0], &twhy) && !strcmp(tp[0].name, "Drive") &&
          !strcmp(tp[0].members[2].name, "Fault") && tp[0].members[1].hidden && !tp[0].string);
    CHECK(!cip_template_parse((const uint8_t *)sb.buf, 20, &tp[0], &twhy)); /* shorter than its member list */
    CHECK(cip_template_parse((const uint8_t *)sb.buf, sb.len, &tp[0], &twhy));
    free(sb.buf);
    cip_template_string(&tp[1]);
    CHECK(tp[1].string && tp[1].handle == CIP_STRING_HANDLE && tp[1].strmax == 82);

    /* decode */
    char *s = cip_test_decode((const uint8_t *)"\xCA\x00\x00\x00\x48\x41", 6, 1, false, -1, tp);
    CHECK_STR(s, "12.5");
    free(s);
    s = cip_test_decode((const uint8_t *)"\xC4\x00\x11\x00\x00\x00", 6, 1, false, 4, tp);
    CHECK_STR(s, "true");
    free(s);
    s = cip_test_decode((const uint8_t *)"\xC3\x00\x01\x00\x02\x00\x03\x00", 8, 3, true, -1, tp);
    CHECK_STR(s, "[1,2,3]");
    free(s);
    s = cip_test_decode((const uint8_t *)"\xC3\x00\x01\x00\x02\x00", 6, 3, true, -1, tp);
    CHECK(!strncmp(s, "error", 5)); /* fewer elements than asked */
    free(s);
    s = cip_test_decode((const uint8_t *)"\xC9\x00\xCB\x04\xFB\x71\x1F\x01\x00\x00", 10, 1, false, -1, tp);
    CHECK_STR(s, "1234567890123");
    free(s);
    uint8_t drive[4 + 8] = {0xA0, 0x02, 0x45, 0x23, 0, 0, 0x60, 0x40, 0x01, 0, 0, 0};
    s = cip_test_decode(drive, sizeof drive, 1, false, -1, tp);
    CHECK_STR(s, "{\"Amps\":3.5,\"Fault\":true}");
    free(s);
    drive[3] = 0x99; /* an unknown handle */
    s = cip_test_decode(drive, sizeof drive, 1, false, -1, tp);
    CHECK(!strncmp(s, "error", 5));
    free(s);
    uint8_t str[4 + 88] = {0xA0, 0x02, 0xCE, 0x0F, 6, 0, 0, 0, 'L', 'i', 'n', 'e', ' ', '1'};
    s = cip_test_decode(str, sizeof str, 1, false, -1, tp);
    CHECK_STR(s, "\"Line 1\"");
    free(s);
    str[4] = 200; /* LEN beyond the 82 bytes: cut to them */
    s = cip_test_decode(str, sizeof str, 1, false, -1, tp);
    CHECK(!strncmp(s, "\"Line 1", 7));
    free(s);
    s = cip_test_decode((const uint8_t *)"\xC4", 1, 1, false, -1, tp);
    CHECK(!strncmp(s, "error", 5));
    free(s);

    /* encode */
    gw_err err = {0};
    size_t len = 0;
    cJSON *v = cJSON_CreateNumber(-12);
    CHECK(cip_encode(CIP_DINT, 0, NULL, 1, false, v, buf, sizeof buf, &len, &err) && len == 8 &&
          !memcmp(buf, "\xC4\x00\x01\x00\xF4\xFF\xFF\xFF", 8));
    cJSON_Delete(v);
    v = cJSON_CreateNumber(300);
    CHECK(!cip_encode(CIP_SINT, 0, NULL, 1, false, v, buf, sizeof buf, &len, &err) && err.status == 422);
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(1.5);
    CHECK(!cip_encode(CIP_DINT, 0, NULL, 1, false, v, buf, sizeof buf, &len, &err));
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_Parse("[7,8,9]");
    CHECK(cip_encode(CIP_INT, 0, NULL, 3, true, v, buf, sizeof buf, &len, &err) && len == 4 + 6 && buf[2] == 3 &&
          buf[4] == 7 && buf[8] == 9);
    CHECK(!cip_encode(CIP_INT, 0, NULL, 2, true, v, buf, sizeof buf, &len, &err)); /* 3 values for 2 elements */
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateString("Line 22");
    CHECK(cip_encode(CIP_STRUCT, CIP_STRING_HANDLE, &tp[1], 1, false, v, buf, sizeof buf, &len, &err) && len == 6 + 88 &&
          buf[2] == 0xCE && buf[3] == 0x0F && buf[6] == 7 && !memcmp(buf + 10, "Line 22", 7));
    cJSON_Delete(v);
    char big[100];
    memset(big, 'x', 99);
    big[99] = 0;
    v = cJSON_CreateString(big);
    CHECK(!cip_encode(CIP_STRUCT, CIP_STRING_HANDLE, &tp[1], 1, false, v, buf, sizeof buf, &len, &err));
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateTrue();
    CHECK(cip_encode(CIP_BOOL, 0, NULL, 1, false, v, buf, sizeof buf, &len, &err) && len == 5 && buf[4] == 1);
    cJSON_Delete(v);
    cip_template_free(&tp[0]);
    cip_template_free(&tp[1]);

    CHECK(cip_type_parse("dint") == CIP_DINT && cip_type_parse("STRING") == CIP_TYPE_STRING && !cip_type_parse("X"));
    CHECK(cip_type_size(CIP_LREAL) == 8 && cip_type_integer(CIP_UDINT) && !cip_type_integer(CIP_REAL));
    CHECK(!strcmp(cip_type_name(CIP_REAL), "REAL"));
}

int main(void) {
    RUN(test_cip);
    TEST_MAIN_END();
}
