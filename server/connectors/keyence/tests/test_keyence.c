/* Unit tests of the keyence connector: addresses, values and frames. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_err.h"
#include "gw_keyence.h"
#include "gw_test.h"
#include "gw_util.h"

static bool kv_ok(const char *address, kv_addr *a) {
    char *why = NULL;
    bool ok = kv_parse_address(address, "cdab", a, &why);
    if (ok != !why) ok = false;
    free(why);
    return ok;
}

/* The value of an address in a read that began at point start. */
#define KV_DEC_IS(addr, start, want, ...)                                                       \
    do {                                                                                        \
        kv_addr a_;                                                                             \
        char *why_ = NULL;                                                                      \
        CHECK(kv_ok(addr, &a_));                                                                \
        cJSON *j_ = kv_decode(&a_, (const uint32_t[]){__VA_ARGS__}, start, &why_);              \
        char *s_ = j_ ? cJSON_PrintUnformatted(j_) : gw_printf("<bad: %s>", why_);              \
        CHECK_STR(s_, want);                                                                    \
        free(s_);                                                                               \
        free(why_);                                                                             \
        cJSON_Delete(j_);                                                                       \
    } while (0)

/* The command that writes a JSON value; "" when it is refused. */
static void kv_wr(const char *addr, const char *json, const char *want) {
    kv_addr a;
    char buf[KV_MAX_COMMAND + 1];
    gw_err err = {0};
    cJSON *v = cJSON_Parse(json);
    CHECK(v && kv_ok(addr, &a));
    size_t n = kv_write_command(buf, KV_MAX_COMMAND, &a, v, &err);
    buf[n] = 0;
    CHECK_STR(buf, want);
    CHECK((n == 0) == (err.status == 422));
    gw_err_clear(&err);
    cJSON_Delete(v);
}

static void kv_rd(const char *addr, int count, const char *want) {
    kv_addr a;
    char buf[64];
    CHECK(kv_ok(addr, &a));
    CHECK(kv_read_command(buf, sizeof buf, &a, kv_start(&a), count) == strlen(want));
    CHECK_STR(buf, want);
    CHECK(!kv_read_command(buf, strlen(want), &a, kv_start(&a), count));
}

static void test_keyence(void) {
    kv_addr a;
    /* relays: channel and two digits, words of 16 */
    CHECK(kv_ok("MR1015", &a) && a.number == 175 && a.type == KV_BOOL && kv_start(&a) == 10 && kv_count(&a) == 1);
    CHECK(kv_ok("r5", &a) && a.number == 5 && !strcmp(a.dev->name, "R"));
    CHECK(kv_ok("X1F", &a) && a.number == 31 && kv_ok("X10A", &a) && a.number == 170);
    CHECK(kv_ok("BA0", &a) && a.number == 160 && kv_ok("VB1F", &a) && a.number == 31);
    CHECK(kv_ok("M21", &a) && a.number == 21 && kv_start(&a) == 1);
    CHECK(kv_ok("CR2002", &a) && a.dev->bit && kv_ok("C2", &a) && a.dev->unit == KV_TIMER && kv_values(&a) == 3);
    CHECK(kv_ok("DM100", &a) && a.type == KV_U16 && !a.dev->bit && kv_ok("D100", &a) && !strcmp(a.dev->name, "D"));
    CHECK(kv_ok("W1F:float32", &a) && a.number == 31 && kv_count(&a) == 2 && a.word_swap && !a.byte_swap);
    CHECK(kv_ok("DM10.A", &a) && a.bit == 10 && a.type == KV_BOOL && kv_why_readonly(&a));
    CHECK(kv_ok("TC5", &a) && a.type == KV_U32 && kv_count(&a) == 1 && kv_values(&a) == 1 && !kv_why_readonly(&a));
    CHECK(kv_ok("T5", &a) && kv_why_readonly(&a) && kv_ok("AT0", &a) && kv_why_readonly(&a) && kv_ok("Z1:int32", &a));
    CHECK(kv_ok("MR100:uint32", &a) && kv_start(&a) == 1 && kv_count(&a) == 2);
    static const char *const BAD[] = {"", "Q1", "DM", "DM-1", "DM 1", "MR16", "MR1099", "XA0", "X1G", "W1G", "DM1.G", "DM1.10", "DM1.U", "MR1.1",
                                      "DM1:bool", "T1:int16", "TC1:float32", "TC1.0", "MR105:uint16", "DM1:foo", "DM1:string", "DM1:string0",
                                      "DM1:string251", "DM1:string+5", "MR1:bool:abcd", "TC1:uint32:abcd", "DM1:int32:x", "DM16777215:int32",
                                      "DM16777216", "DM9999999999", "DM1:int16:abcd:x"};
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++)
        if (kv_ok(BAD[i], &a)) {
            fprintf(stderr, "keyence address '%s' was accepted\n", BAD[i]);
            CHECK(false);
        }

    kv_rd("DM100", 10, "RDS DM100.U 10\r");
    kv_rd("MR1015", 2, "RDS MR1000.U 2\r");
    kv_rd("X1F", 1, "RDS X10.U 1\r");
    kv_rd("B1F", 1, "RDS B10.U 1\r");
    kv_rd("M21", 1, "RDS M16.U 1\r");
    kv_rd("TC5", 3, "RDS TC5.D 3\r");
    kv_rd("T5", 1, "RDS T5.D 1\r");

    KV_DEC_IS("DM100", 100, "65534", 65534);
    KV_DEC_IS("DM100:int16", 100, "-2", 65534);
    KV_DEC_IS("DM101:float32", 100, "12.5", 7, 0, 0x4148);
    KV_DEC_IS("DM100:float32:abcd", 100, "12.5", 0x4148, 0);
    KV_DEC_IS("DM100:float32:dcba", 100, "12.5", 0, 0x4841);
    KV_DEC_IS("DM100:int64", 100, "-2", 0xFFFE, 0xFFFF, 0xFFFF, 0xFFFF);
    KV_DEC_IS("DM100:bcd16", 100, "1234", 0x1234);
    KV_DEC_IS("DM100:bcd16", 100, "<bad: 0x123A is not a BCD number>", 0x123A);
    KV_DEC_IS("DM100:bcd32", 100, "12345678", 0x5678, 0x1234);
    KV_DEC_IS("DM302:string6", 302, "\"Line 1\"", 0x4C69, 0x6E65, 0x2031);
    KV_DEC_IS("DM302:string5", 302, "\"Line \"", 0x4C69, 0x6E65, 0x2031);
    KV_DEC_IS("DM302:string4:dcba", 302, "\"Line\"", 0x694C, 0x656E);
    KV_DEC_IS("MR1015", 9, "true", 0, 0x8000);
    KV_DEC_IS("MR1015", 9, "false", 0xFFFF, 0x7FFF);
    KV_DEC_IS("MR100:uint32", 1, "65537", 1, 1);
    KV_DEC_IS("DM10.A", 10, "true", 0x400);
    KV_DEC_IS("TC5:int32", 4, "-1", 0, 0xFFFFFFFFu);
    KV_DEC_IS("T5", 4, "true", 0, 0, 0, 1, 100, 250);
    KV_DEC_IS("T4", 4, "false", 0, 1, 1, 1, 100, 250);

    kv_wr("DM100", "65535", "WRS DM100.U 1 65535\r");
    kv_wr("DM100:int16", "-2", "WRS DM100.U 1 65534\r");
    kv_wr("DM100:float32", "12.5", "WRS DM100.U 2 0 16712\r");
    kv_wr("DM100:bcd32", "12345678", "WRS DM100.U 2 22136 4660\r");
    kv_wr("DM100:string5", "\"abc\"", "WRS DM100.U 3 24930 25344 0\r");
    kv_wr("DM100:string2:badc", "\"ab\"", "WRS DM100.U 1 25185\r");
    kv_wr("MR1015", "true", "WR MR1015 1\r");
    kv_wr("X1F", "0", "WR X1F 0\r");
    kv_wr("MR100:uint16", "3", "WRS MR100.U 1 3\r");
    kv_wr("TS5", "250", "WR TS5.D 250\r");
    kv_wr("Z1:int32", "-1", "WR Z1.D 4294967295\r");
    static const char *const REFUSED[][2] = {{"DM1", "65536"},  {"DM1", "-1"},          {"DM1", "1.5"},    {"DM1", "\"1\""},         {"DM1:int32", "2147483648"},
                                             {"MR1", "2"},      {"MR1", "\"on\""},      {"MR1", "null"},   {"DM1:bcd16", "10000"},   {"DM1:string2", "\"abc\""},
                                             {"DM1:string2", "1"}, {"T1", "true"},      {"AT0", "1"},      {"DM1.3", "true"},        {"DM1:int64", "1e19"}};
    for (size_t i = 0; i < sizeof REFUSED / sizeof *REFUSED; i++) kv_wr(REFUSED[i][0], REFUSED[i][1], "");
    char *longest = gw_printf("\"%0250d\"", 1);
    CHECK(kv_ok("ZF16777000:string250", &a));
    cJSON *v = cJSON_Parse(longest);
    char buf[KV_MAX_COMMAND];
    gw_err err = {0};
    CHECK(kv_write_command(buf, sizeof buf, &a, v, &err) > 700 && !kv_write_command(buf, 100, &a, v, &err) && err.status == 422);
    gw_err_clear(&err);
    cJSON_Delete(v);
    free(longest);

    uint32_t n[4] = {0};
    CHECK(kv_numbers("00001 65535", 11, 0xFFFF, n, 2) && n[0] == 1 && n[1] == 65535);
    CHECK(kv_numbers(" 1,0000000100,4294967295 ", 25, UINT32_MAX, n, 3) && n[1] == 100 && n[2] == UINT32_MAX);
    CHECK(!kv_numbers("1 2", 3, 9, n, 1) && !kv_numbers("1 2", 3, 9, n, 3) && !kv_numbers("", 0, 9, n, 1) && !kv_numbers("65536", 5, 0xFFFF, n, 1));
    CHECK(!kv_numbers("4294967296", 10, UINT32_MAX, n, 1) && !kv_numbers("00000000001", 11, 9, n, 1) && !kv_numbers("+1", 2, 9, n, 1) &&
          !kv_numbers("1A", 2, 99, n, 1));
    CHECK(kv_error("E1", 2) == 1 && kv_error("E10", 3) == -1 && kv_error("OK", 2) == -1 && kv_error("E", 1) == -1);
    CHECK_STR(kv_error_text(4), "the PLC is write-protected");
    CHECK_STR(kv_model(57), "KV-8000");
    CHECK(!kv_model(1));
}

int main(void) {
    RUN(test_keyence);
    TEST_MAIN_END();
}
