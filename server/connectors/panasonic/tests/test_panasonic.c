/* Unit tests of the panasonic connector: addresses, values and frames. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_err.h"
#include "gw_panasonic.h"
#include "gw_test.h"
#include "gw_util.h"

static bool mw_ok(const char *address, mw_addr *a) {
    char *why = NULL;
    bool ok = mw_parse_address(address, "cdab", a, &why);
    if (ok != !why) ok = false;
    free(why);
    return ok;
}

/* The value of an address in a read that began at word start. */
#define MW_DEC_IS(addr, start, want, ...)                                                       \
    do {                                                                                        \
        mw_addr a_;                                                                             \
        char *why_ = NULL;                                                                      \
        CHECK(mw_ok(addr, &a_));                                                                \
        cJSON *j_ = mw_decode(&a_, (const uint16_t[]){__VA_ARGS__}, start, &why_);              \
        char *s_ = j_ ? cJSON_PrintUnformatted(j_) : gw_printf("<bad: %s>", why_);              \
        CHECK_STR(s_, want);                                                                    \
        free(s_);                                                                               \
        free(why_);                                                                             \
        cJSON_Delete(j_);                                                                       \
    } while (0)

/* The command that writes a JSON value; "" when it is refused. */
static void mw_wr(const char *addr, const char *json, const char *want) {
    mw_addr a;
    char buf[MW_STD_COMMAND + 1] = "";
    gw_err err = {0};
    cJSON *v = cJSON_Parse(json);
    CHECK(v && mw_ok(addr, &a));
    size_t n = mw_write_command(buf, sizeof buf, &a, v, &err);
    CHECK_STR(n ? buf : "", want);
    CHECK((n == 0) == (err.status == 422));
    gw_err_clear(&err);
    cJSON_Delete(v);
}

static void mw_rd(const char *addr, int count, const char *want) {
    mw_addr a;
    char buf[64];
    CHECK(mw_ok(addr, &a));
    CHECK(mw_read_command(buf, sizeof buf, &a, mw_start(&a), count) == strlen(want));
    CHECK_STR(buf, want);
    CHECK(!mw_read_command(buf, strlen(want), &a, mw_start(&a), count));
}

/* A reply line, its checksum added when it ends in "~~". */
static mw_result mw_rp(const char *line, int station, const char *cmd, mw_reply *r) {
    static char buf[256];
    size_t n = strlen(line);
    memcpy(buf, line, n + 1);
    if (n > 2 && !strcmp(line + n - 2, "~~")) {
        unsigned x = 0;
        for (size_t i = 0; i < n - 2; i++) x ^= (unsigned char)line[i];
        snprintf(buf + n - 2, 3, "%02X", x);
    }
    return mw_parse_reply(buf, n, station, cmd, r);
}

static void test_panasonic(void) {
    mw_addr a, b;
    CHECK(mw_ok("R10A", &a) && a.number == 170 && a.type == MW_BOOL && mw_start(&a) == 10 && mw_count(&a) == 1 && !mw_why_readonly(&a));
    CHECK(mw_ok("WR11", &b) && b.type == MW_U16 && mw_same_words(&a, &b) && mw_ok("WY11", &b) && !mw_same_words(&a, &b));
    CHECK(mw_ok("r5", &a) && a.number == 5 && mw_ok("X1F", &a) && a.number == 31 && mw_why_readonly(&a) && mw_ok("WX1", &a) && mw_why_readonly(&a));
    CHECK(mw_ok("LD5", &a) && a.dev->group == MW_DATA && mw_ok("L5", &a) && a.dev->bit && mw_ok("LD", &a) && a.dev->bit && a.number == 13);
    CHECK(mw_ok("DT100", &a) && a.type == MW_U16 && mw_ok("DT99999", &a) && mw_ok("FL7:float32", &a) && a.word_swap && mw_count(&a) == 2);
    CHECK(mw_ok("DT10.A", &a) && a.bit == 10 && a.type == MW_BOOL && mw_why_readonly(&a));
    CHECK(mw_ok("T5", &a) && a.dev->group == MW_CONTACT && mw_why_readonly(&a) && mw_ok("C1008", &a) && mw_ok("EV5:int16", &a) && mw_ok("SV5", &a) &&
          !mw_why_readonly(&a));
    CHECK(mw_ok("R999F", &a));
    static const char *const BAD[] = {"", "Q1", "DT", "DT-1", "DT 1", "D1", "R", "R1G", "RA1", "R1000F", "R100000", "X1.1", "WR1.1", "WR10000", "DT1.G", "DT1.10",
                                      "DT1:bool", "R1:uint16", "WR1:bool", "T1:int16", "EV1:float32", "EV1:int32", "EV1.0", "DT1:foo", "DT1:string", "DT1:string0",
                                      "DT1:string251", "DT1:string+5", "R1:bool:abcd", "DT1:int32:x", "DT99999:int32", "DT100000", "DT9999999999", "T10000",
                                      "WR9999:int32", "DT1:int16:abcd:x"};
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++)
        if (mw_ok(BAD[i], &a)) {
            fprintf(stderr, "panasonic address '%s' was accepted\n", BAD[i]);
            CHECK(false);
        }

    mw_rd("DT100", 10, "RDD0010000109");
    mw_rd("LD5", 1, "RDL0000500005");
    mw_rd("FL5", 2, "RDF0000500006");
    mw_rd("R10A", 2, "RCCR00100011");
    mw_rd("WX1", 1, "RCCX00010001");
    mw_rd("SV5", 1, "RS00050005");
    mw_rd("EV5", 3, "RK00050007");
    char buf[MW_EXT_COMMAND + 1];
    CHECK(mw_ok("T5", &a) && mw_ok("C1008", &b));
    CHECK(mw_contacts_command(buf, sizeof buf, (const mw_addr *const[]){&a}, 1) == 8 && !strcmp(buf, "RCST0005"));
    CHECK(mw_contacts_command(buf, sizeof buf, (const mw_addr *const[]){&a, &b}, 2) == 14 && !strcmp(buf, "RCP2T0005C1008"));
    CHECK(!mw_contacts_command(buf, sizeof buf, (const mw_addr *const[]){&a}, 9) && !mw_contacts_command(buf, 8, (const mw_addr *const[]){&a}, 1));

    MW_DEC_IS("DT100", 100, "65534", 65534);
    MW_DEC_IS("DT100:int16", 100, "-2", 65534);
    MW_DEC_IS("DT101:float32", 100, "12.5", 7, 0, 0x4148);
    MW_DEC_IS("DT100:float32:abcd", 100, "12.5", 0x4148, 0);
    MW_DEC_IS("DT100:float32:dcba", 100, "12.5", 0, 0x4841);
    MW_DEC_IS("DT100:int64", 100, "-2", 0xFFFE, 0xFFFF, 0xFFFF, 0xFFFF);
    MW_DEC_IS("DT100:bcd16", 100, "1234", 0x1234);
    MW_DEC_IS("DT100:bcd16", 100, "<bad: 0x123A is not a BCD number>", 0x123A);
    MW_DEC_IS("DT100:bcd32", 100, "12345678", 0x5678, 0x1234);
    MW_DEC_IS("DT302:string6", 302, "\"Line 1\"", 0x694C, 0x656E, 0x3120);
    MW_DEC_IS("DT302:string5", 302, "\"Line \"", 0x694C, 0x656E, 0x3120);
    MW_DEC_IS("DT302:string4:dcba", 302, "\"Line\"", 0x4C69, 0x6E65);
    MW_DEC_IS("R10F", 9, "true", 0, 0x8000);
    MW_DEC_IS("R10F", 9, "false", 0xFFFF, 0x7FFF);
    MW_DEC_IS("DT10.A", 10, "true", 0x400);
    MW_DEC_IS("EV5:int16", 4, "-1", 0, 0xFFFF);

    mw_wr("DT100", "4660", "WDD00100001003412");
    mw_wr("DT100:int16", "-2", "WDD0010000100FEFF");
    mw_wr("DT100:float32", "12.5", "WDD001000010100004841");
    mw_wr("DT100:bcd32", "12345678", "WDD001000010178563412");
    mw_wr("DT100:string5", "\"abc\"", "WDD0010000102616263000000");
    mw_wr("DT100:string2:badc", "\"ab\"", "WDD00100001006261");
    mw_wr("R10A", "true", "WCSR010A1");
    mw_wr("Y1F", "0", "WCSY001F0");
    mw_wr("WR10", "3", "WCCR001000100300");
    mw_wr("SV5", "250", "WS00050005FA00");
    mw_wr("EV5:int16", "-1", "WK00050005FFFF");
    static const char *const REFUSED[][2] = {{"DT1", "65536"},     {"DT1", "-1"},     {"DT1", "1.5"},         {"DT1", "\"1\""},         {"DT1:int32", "2147483648"},
                                             {"R1", "2"},          {"R1", "\"on\""},  {"R1", "null"},         {"DT1:bcd16", "10000"},   {"DT1:string2", "\"abc\""},
                                             {"DT1:string2", "1"}, {"T1", "true"},    {"X1", "1"},            {"WX1", "1"},             {"DT1.3", "true"},
                                             {"DT1:int64", "1e19"}, {"DT1:string50", "\"too long for a standard frame\""}};
    for (size_t i = 0; i < sizeof REFUSED / sizeof *REFUSED; i++) mw_wr(REFUSED[i][0], REFUSED[i][1], "");
    cJSON *v = cJSON_CreateString("x");
    gw_err err = {0};
    CHECK(mw_ok("DT0:string48", &a) && mw_write_command(buf, MW_STD_COMMAND + 1, &a, v, &err) == 109); /* 24 words fit */
    CHECK(mw_ok("DT0:string250", &a) && mw_write_command(buf, sizeof buf, &a, v, &err) == 513);
    cJSON_Delete(v);

    /* the checksum is the XOR of all characters before it */
    CHECK(mw_frame(buf, sizeof buf, false, 1, "RCSX0000") == 15 && !strcmp(buf, "%01#RCSX00001D\r"));
    CHECK(mw_frame(buf, sizeof buf, true, 0, "RT") == 9 && !memcmp(buf, "<EE#RT", 6) && !mw_frame(buf, 9, true, 0, "RT") && mw_frame(buf, 10, true, 0, "RT"));

    mw_reply r;
    uint16_t w[3];
    bool bit[3], run;
    uint32_t e;
    CHECK(mw_rp("%01$RD3412FEff~~", 1, "RDD", &r) == MW_OK && r.len == 8 && mw_words(r.data, r.len, w, 2) && w[0] == 0x1234 && w[1] == 0xFFFE);
    CHECK(!mw_words(r.data, r.len, w, 1) && !mw_words(r.data, r.len, w, 3) && !mw_words("12G4", 4, w, 1));
    CHECK(mw_rp("<01$RC101**", 1, "RCP", &r) == MW_OK && mw_bits(r.data, r.len, bit, 3) && bit[0] && !bit[1] && !mw_bits(r.data, r.len, bit, 2) &&
          !mw_bits("2", 1, bit, 1));
    CHECK(mw_rp("%01$WD~~", 1, "WDD", &r) == MW_OK && !r.len);
    CHECK(mw_rp("%01!61~~", 1, "RDD", &r) == MW_ERROR && r.error == 61);
    CHECK(mw_rp("%07$RD0100~~", 0, "RDD", &r) == MW_OK && mw_rp("%07$RD0100~~", 1, "RDD", &r) == MW_INVALID);
    static const char *const WRONG[] = {"", "%01$RD", "%01$RD010000", "%01$RC0100~~", "$01$RD0100~~", "%01#RD0100~~", "%01!6~~", "%01!611~~", "%01!6x~~", "%01$RD0100~~&"};
    for (size_t i = 0; i < sizeof WRONG / sizeof *WRONG; i++) CHECK(mw_rp(WRONG[i], 1, "RDD", &r) == MW_INVALID);
    CHECK(mw_status("2030320100010700", 16, &run, &e) && run && e == 7 && mw_status("2030328000000001", 16, &run, &e) && !run && e == 256);
    CHECK(!mw_status("203032010001070", 15, &run, &e) && !mw_status("203032x100010700", 16, &run, &e) && !mw_status("20303201000107x0", 16, &run, &e));
}

int main(void) {
    RUN(test_panasonic);
    TEST_MAIN_END();
}
