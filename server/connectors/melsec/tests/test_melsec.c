/* Unit tests of the melsec connector: addresses, values and frames. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_err.h"
#include "gw_melsec.h"
#include "gw_test.h"
#include "gw_util.h"

/* ---------------------------------------------------------------- MELSEC MC protocol */

static bool mc_ok(const char *address, mc_series series, mc_addr *a) {
    char *why = NULL;
    bool ok = mc_parse_address(address, series, "cdab", a, &why);
    free(why);
    return ok;
}

/* Decode a (ql) from run data that starts at run_start. */
static char *mc_dec(const char *address, const uint8_t *run, uint32_t run_start) {
    mc_addr a;
    if (!mc_ok(address, MC_QL, &a)) return strdup("<invalid>");
    char *why = NULL;
    cJSON *j = mc_decode(&a, run, run_start, &why);
    char *s = j ? cJSON_PrintUnformatted(j) : gw_printf("<bad: %s>", why);
    cJSON_Delete(j);
    free(why);
    return s;
}

#define MC_DEC(addr, start, want, ...)                                    \
    do {                                                                   \
        char *s_ = mc_dec(addr, (const uint8_t[]){__VA_ARGS__}, start);    \
        CHECK_STR(s_, want);                                               \
        free(s_);                                                          \
    } while (0)

static void test_melsec(void) {
    mc_addr a;
    mc_series ser;
    CHECK(mc_parse_series("ql", &ser) && ser == MC_QL && mc_parse_series("iqr", &ser) && ser == MC_IQR);
    CHECK(mc_parse_series("fx5", &ser) && ser == MC_FX5 && !mc_parse_series("a", &ser));
    /* devices, numbers, units */
    CHECK(mc_ok("D100", MC_QL, &a) && a.dev->code == 0xA8 && a.number == 100 && a.type == MC_I16 && a.bit == -1);
    CHECK(!mc_bit_read(&a) && mc_read_start(&a) == 100 && mc_count(&a) == 1 && mc_writable(&a));
    CHECK(mc_ok("d100:float32", MC_QL, &a) && a.type == MC_F32 && mc_count(&a) == 2 && a.word_swap && !a.byte_swap);
    CHECK(mc_ok("M5", MC_QL, &a) && a.dev->code == 0x90 && a.type == MC_BOOL && mc_read_start(&a) == 0 && mc_count(&a) == 1);
    CHECK(mc_read_number(&a, 3) == 48);
    CHECK(mc_ok("X1F", MC_QL, &a) && a.dev->code == 0x9C && a.number == 31 && mc_read_start(&a) == 1);
    CHECK(mc_ok("X18", MC_QL, &a) && a.number == 24 && !mc_ok("X18", MC_FX5, &a));
    CHECK(mc_ok("X17", MC_FX5, &a) && a.number == 15 && a.dev->base == 8);
    CHECK(mc_ok("Y20:uint16", MC_FX5, &a) && a.number == 16);
    CHECK(mc_ok("BA0", MC_QL, &a) && a.dev->code == 0xA0 && a.number == 160);
    CHECK(mc_ok("DX10", MC_QL, &a) && a.dev->code == 0xA2 && a.number == 16);
    CHECK(mc_ok("SD203", MC_QL, &a) && a.dev->code == 0xA9 && !a.dev->bit);
    CHECK(mc_ok("SM400", MC_QL, &a) && a.dev->code == 0x91 && a.dev->bit);
    CHECK(mc_ok("SB1F", MC_QL, &a) && a.dev->code == 0xA1 && a.number == 31);
    CHECK(mc_ok("W1A:int32", MC_QL, &a) && a.dev->code == 0xB4 && a.number == 26);
    CHECK(mc_ok("ZR100", MC_QL, &a) && a.dev->code == 0xB0 && a.number == 256);
    CHECK(mc_ok("Z3", MC_QL, &a) && a.dev->code == 0xCC);
    CHECK(mc_ok("R5", MC_QL, &a) && a.dev->code == 0xAF);
    CHECK(mc_ok("TN5", MC_QL, &a) && a.dev->code == 0xC2 && !a.dev->bit && mc_writable(&a));
    CHECK(mc_ok("TS5", MC_QL, &a) && a.dev->code == 0xC1 && mc_bit_read(&a) && mc_read_start(&a) == 5 && !mc_writable(&a));
    CHECK(mc_ok("CC2", MC_QL, &a) && a.dev->code == 0xC3 && mc_read_number(&a, 2) == 2);
    CHECK(mc_ok("SS1", MC_QL, &a) && a.dev->code == 0xC7 && mc_ok("SN1", MC_QL, &a) && a.dev->code == 0xC8);
    CHECK(mc_ok("D10.A", MC_QL, &a) && a.bit == 10 && a.type == MC_BOOL && !mc_writable(&a) && mc_why_readonly(&a));
    CHECK(mc_ok("M16:uint16", MC_QL, &a) && mc_read_start(&a) == 1 && mc_count(&a) == 1);
    CHECK(mc_ok("D0:string6", MC_QL, &a) && a.type == MC_STRING && mc_count(&a) == 3);
    CHECK(mc_ok("D0:int32:abcd", MC_QL, &a) && !a.word_swap && !a.byte_swap);
    CHECK(mc_ok("D16777216", MC_IQR, &a) && !mc_ok("D16777216", MC_QL, &a));
    static const char *const BAD[] = {"",           "Q1",           "D",          "D-1",         "X1G",
                                      "D1.G",       "D1.10",        "M1.1",       "D1:bool",     "TS1:int16",
                                      "M10:uint16", "D1:foo",       "D1:string0", "D1:string251", "M1:bool:abcd",
                                      "D1:int32:x", "D16777215:int32", "D16777216", "D1:int16:abcd:x", "D 1"};
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++)
        if (mc_ok(BAD[i], MC_QL, &a)) {
            fprintf(stderr, "melsec address '%s' was accepted\n", BAD[i]);
            CHECK(false);
        }
    /* values: little-endian words, low word first (cdab) */
    MC_DEC("D100", 100, "-2", 0xFE, 0xFF);
    MC_DEC("D100:uint16", 100, "65534", 0xFE, 0xFF);
    MC_DEC("D100:float32", 100, "12.5", 0x00, 0x00, 0x48, 0x41);
    MC_DEC("D100:float32:abcd", 100, "12.5", 0x48, 0x41, 0x00, 0x00);
    MC_DEC("D100:float32:dcba", 100, "12.5", 0x00, 0x00, 0x41, 0x48);
    MC_DEC("D101:int32", 100, "-2", 0, 0, 0xFE, 0xFF, 0xFF, 0xFF); /* offset into the run */
    MC_DEC("D1:uint64", 1, "1", 1, 0, 0, 0, 0, 0, 0, 0);
    MC_DEC("D1:float64", 1, "1.5", 0, 0, 0, 0, 0, 0, 0xF8, 0x3F);
    MC_DEC("D300:bcd16", 300, "1234", 0x34, 0x12);
    MC_DEC("D300:bcd32", 300, "12345678", 0x78, 0x56, 0x34, 0x12);
    MC_DEC("D300:bcd16", 300, "<bad: 0x123A is not a BCD number>", 0x3A, 0x12);
    MC_DEC("D302:string6", 302, "\"Line 1\"", 'L', 'i', 'n', 'e', ' ', '1');
    MC_DEC("D302:string5", 302, "\"Line \"", 'L', 'i', 'n', 'e', ' ', '1');
    MC_DEC("D302:string6", 302, "\"Li\"", 'L', 'i', 0, 0, 0, 0);
    MC_DEC("M5", 0, "true", 0x20, 0x00);
    MC_DEC("M21", 0, "true", 0x00, 0x00, 0x20, 0x00);
    MC_DEC("M21", 0, "false", 0xFF, 0xFF, 0xDF, 0xFF);
    MC_DEC("X1F", 1, "true", 0x00, 0x80);
    MC_DEC("M16:uint16", 1, "513", 0x01, 0x02);
    MC_DEC("D10.A", 10, "true", 0x00, 0x04);
    MC_DEC("D10.0", 10, "false", 0xFE, 0xFF);
    MC_DEC("TS0", 0, "true", 0x10);
    MC_DEC("TS1", 0, "true", 0x01);
    MC_DEC("TS3", 0, "false", 0x11, 0x10);
    MC_DEC("TS2", 0, "true", 0x00, 0x10);

    /* encode */
    mc_write w;
    gw_err err = {0};
    cJSON *v = cJSON_CreateNumber(12.5);
    CHECK(mc_ok("D100:float32", MC_QL, &a) && mc_encode(&a, v, &w, &err));
    CHECK(!w.bits && w.code == 0xA8 && w.number == 100 && w.count == 2 && w.len == 4 &&
          !memcmp(w.data, (const uint8_t[]){0, 0, 0x48, 0x41}, 4));
    cJSON_Delete(v);
    v = cJSON_CreateTrue();
    CHECK(mc_ok("M3", MC_QL, &a) && mc_encode(&a, v, &w, &err));
    CHECK(w.bits && w.code == 0x90 && w.number == 3 && w.count == 1 && w.len == 1 && w.data[0] == 0x10);
    CHECK(mc_ok("TS0", MC_QL, &a) && !mc_encode(&a, v, &w, &err) && err.status == 422);
    gw_err_clear(&err);
    CHECK(mc_ok("D1.3", MC_QL, &a) && !mc_encode(&a, v, &w, &err) && err.status == 422);
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(0);
    CHECK(mc_ok("Y10", MC_QL, &a) && mc_encode(&a, v, &w, &err) && w.data[0] == 0x00 && w.number == 16);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(1234);
    CHECK(mc_ok("D1:bcd16", MC_QL, &a) && mc_encode(&a, v, &w, &err) && w.data[0] == 0x34 && w.data[1] == 0x12);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(10000);
    CHECK(!mc_encode(&a, v, &w, &err) && err.status == 422);
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(40000);
    CHECK(mc_ok("D1", MC_QL, &a) && !mc_encode(&a, v, &w, &err));
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(1.5);
    CHECK(mc_ok("D1:int32", MC_QL, &a) && !mc_encode(&a, v, &w, &err));
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateString("abc");
    CHECK(mc_ok("D1:string4", MC_QL, &a) && mc_encode(&a, v, &w, &err) && w.count == 2 && !memcmp(w.data, "abc\0", 4));
    cJSON_Delete(v);
    v = cJSON_CreateString("abcde");
    CHECK(!mc_encode(&a, v, &w, &err) && err.status == 422);
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(-2);
    CHECK(mc_ok("D1:int32", MC_QL, &a) && mc_encode(&a, v, &w, &err));
    char *s = mc_dec("D1:int32", w.data, 1);
    CHECK_STR(s, "-2");
    free(s);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(513);
    CHECK(mc_ok("M16:uint16", MC_QL, &a) && mc_encode(&a, v, &w, &err) && !w.bits && w.number == 16 && w.count == 1 &&
          w.data[0] == 1 && w.data[1] == 2);
    cJSON_Delete(v);

    /* frames (checked against the bytes pymcprotocol sends for the same reads) */
    mc_route r = {.frame4e = false, .network = 0, .pc = 0xFF, .module_io = 0x3FF, .module_station = 0};
    uint8_t spec[8], buf[64];
    size_t sl = mc_device_spec(spec, MC_QL, 0xA8, 100, 2);
    CHECK(sl == 6 && !memcmp(spec, (const uint8_t[]){0x64, 0, 0, 0xA8, 2, 0}, 6));
    size_t n = mc_request(buf, sizeof buf, &r, 0, 4, MC_BATCH_READ, mc_subcommand(MC_QL, false), spec, sl);
    const uint8_t want3[] = {0x50, 0, 0, 0xFF, 0xFF, 0x03, 0, 0x0C, 0, 4, 0, 0x01, 0x04, 0, 0, 0x64, 0, 0, 0xA8, 2, 0};
    CHECK(n == sizeof want3 && !memcmp(buf, want3, n));
    CHECK(!mc_request(buf, 10, &r, 0, 4, MC_BATCH_READ, 0, spec, sl));
    sl = mc_device_spec(spec, MC_IQR, 0xA8, 100, 2);
    CHECK(sl == 8 && !memcmp(spec, (const uint8_t[]){0x64, 0, 0, 0, 0xA8, 0, 2, 0}, 8));
    CHECK(mc_subcommand(MC_IQR, false) == 2 && mc_subcommand(MC_IQR, true) == 3 && mc_subcommand(MC_FX5, true) == 1);
    r.frame4e = true;
    n = mc_request(buf, sizeof buf, &r, 0x1234, 4, MC_CPU_MODEL, 0, NULL, 0);
    const uint8_t want4[] = {0x54, 0, 0x34, 0x12, 0, 0, 0, 0xFF, 0xFF, 0x03, 0, 6, 0, 4, 0, 0x01, 0x01, 0, 0};
    CHECK(n == sizeof want4 && !memcmp(buf, want4, n));
    mc_write mw = {.bits = true, .code = 0x90, .number = 3, .count = 1, .len = 1, .data = {0x10}};
    n = mc_write_data(buf, sizeof buf, MC_QL, &mw);
    CHECK(n == 7 && !memcmp(buf, (const uint8_t[]){3, 0, 0, 0x90, 1, 0, 0x10}, 7));
    CHECK(!mc_write_data(buf, 6, MC_QL, &mw));

    mc_response rs;
    uint16_t serial;
    size_t len;
    const uint8_t ok3[] = {0xD0, 0, 0, 0xFF, 0xFF, 0x03, 0, 6, 0, 0, 0, 0, 0, 0x48, 0x41};
    CHECK(!mc_response_header(ok3, false, &serial, &len) && len == 6);
    CHECK(mc_parse_response(ok3, sizeof ok3, false, &rs) && rs.end == 0 && rs.len == 4 && rs.data[3] == 0x41);
    CHECK(!mc_parse_response(ok3, sizeof ok3 - 1, false, &rs)); /* length mismatch */
    CHECK(!mc_parse_response(ok3, sizeof ok3, true, &rs));      /* a 3E answer to a 4E reader */
    CHECK(strstr(mc_response_header(ok3, true, &serial, &len), "3E") != NULL);
    const uint8_t err3[] = {0xD0, 0, 0, 0xFF, 0xFF, 0x03, 0, 0x0B, 0, 0x56, 0xC0, 0, 0xFF, 0xFF, 0x03, 0, 0x01, 0x04, 0, 0};
    CHECK(mc_parse_response(err3, sizeof err3, false, &rs) && rs.end == 0xC056 && rs.err_cmd == 0x0401 && rs.err_sub == 0);
    CHECK_STR(mc_end_text(rs.end), "the request runs past the last device number");
    CHECK_STR(mc_end_text(0x4031), "error detected by the CPU (see the CPU's error codes)");
    CHECK_STR(mc_end_text(0x7777), "unknown end code");
    const uint8_t ok4[] = {0xD4, 0, 0x34, 0x12, 0, 0, 0, 0xFF, 0xFF, 0x03, 0, 2, 0, 0, 0};
    CHECK(mc_parse_response(ok4, sizeof ok4, true, &rs) && rs.serial == 0x1234 && rs.len == 0);
    const uint8_t tiny[9] = {0xD0, 0, 0, 0xFF, 0xFF, 0x03, 0, 1, 0};
    CHECK(mc_response_header(tiny, false, &serial, &len) != NULL);
    const uint8_t huge[9] = {0xD0, 0, 0, 0xFF, 0xFF, 0x03, 0, 0x10, 0x20};
    CHECK(mc_response_header(huge, false, &serial, &len) != NULL);
    const uint8_t ascii[9] = {'D', '0', '0', '0', 'F', 'F', '0', '3', 'F'};
    CHECK(strstr(mc_response_header(ascii, false, &serial, &len), "binary") != NULL);
    const uint8_t model[] = {0xD0, 0, 0, 0xFF, 0xFF, 0x03, 0, 20, 0, 0, 0, 'Q', '0', '3', 'U', 'D', 'V', 'C', 'P', 'U',
                             ' ', ' ', ' ', ' ', ' ', ' ', ' ', 0x66, 0x03};
    char name[17];
    CHECK(mc_parse_response(model, sizeof model, false, &rs) && mc_cpu_model(&rs, name));
    CHECK_STR(name, "Q03UDVCPU");
    CHECK(mc_parse_response(ok4, sizeof ok4, true, &rs) && !mc_cpu_model(&rs, name));
    CHECK_STR(mc_mode_name(2), "STOP");
}

int main(void) {
    RUN(test_melsec);
    TEST_MAIN_END();
}
