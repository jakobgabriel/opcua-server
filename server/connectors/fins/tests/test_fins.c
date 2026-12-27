/* Unit tests of the fins connector: addresses, values and frames. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_err.h"
#include "gw_fins.h"
#include "gw_test.h"
#include "gw_util.h"

static bool fins_addr_ok(const char *address, fins_addr *a) {
    char *why = NULL;
    bool ok = fins_parse_address(address, "cdab", a, &why);
    free(why);
    return ok;
}

static char *fins_dec(const char *address, const uint8_t *data) {
    fins_addr a;
    if (!fins_addr_ok(address, &a)) return strdup("<invalid>");
    char *why = NULL;
    cJSON *j = fins_decode(&a, data, &why);
    char *s = j ? cJSON_PrintUnformatted(j) : gw_printf("<bad: %s>", why);
    cJSON_Delete(j);
    free(why);
    return s;
}

static void test_fins(void) {
    fins_addr a;
    /* areas, codes, protocol addresses */
    CHECK(fins_addr_ok("D100", &a) && a.area == FINS_DM && a.word == 100 && a.type == FINS_U16 && a.bit == -1);
    CHECK(fins_read_code(&a) == 0x82 && fins_read_word(&a) == 100 && fins_count(&a) == 1);
    CHECK(fins_addr_ok("dm7:float32", &a) && a.area == FINS_DM && a.type == FINS_F32 && fins_count(&a) == 2 && a.word_swap);
    CHECK(fins_addr_ok("CIO0.05", &a) && a.area == FINS_CIO && a.bit == 5 && a.type == FINS_BOOL && fins_read_code(&a) == 0xB0);
    CHECK(fins_addr_ok("W10.3", &a) && fins_read_code(&a) == 0xB1);
    CHECK(fins_addr_ok("H5", &a) && fins_read_code(&a) == 0xB2);
    CHECK(fins_addr_ok("A960", &a) && fins_read_code(&a) == 0xB3);
    CHECK(fins_addr_ok("E0_100", &a) && a.area == FINS_EM && a.bank == 0 && fins_read_code(&a) == 0xA0);
    CHECK(fins_addr_ok("EA_1", &a) && a.bank == 10 && fins_read_code(&a) == 0xAA);
    CHECK(fins_addr_ok("E18_0", &a) && a.bank == 0x18 && fins_read_code(&a) == 0x68 && fins_unit_size(0x68) == 2);
    CHECK(fins_addr_ok("T3", &a) && fins_read_code(&a) == 0x89 && fins_read_word(&a) == 3);
    CHECK(fins_addr_ok("C3:bcd16", &a) && fins_read_word(&a) == 0x8003);
    CHECK(fins_addr_ok("TF4", &a) && fins_read_code(&a) == 0x09 && fins_read_word(&a) == 4 && fins_unit_size(0x09) == 1);
    CHECK(fins_addr_ok("CF4", &a) && fins_read_word(&a) == 0x8004 && !fins_writable(&a));
    CHECK(fins_addr_ok("D0:int32:abcd", &a) && !a.word_swap && !a.byte_swap);
    CHECK(fins_addr_ok("D0:string6", &a) && a.type == FINS_STRING && fins_count(&a) == 3);
    /* refused */
    static const char *const BAD[] = {"", "X1", "D", "D-1", "D65536", "D1.16", "D1:bool", "CIO0.1:int16", "T4096",
                                      "T1.2", "T1:float32", "E19_0", "E_1", "EG_1", "E0", "D1:int24", "D1:string0",
                                      "D1:int32:xyzw", "D65535:int32", "D1.2:bool:abcd", "D1:a:b:c", "E+1_5", NULL};
    for (int i = 0; BAD[i]; i++)
        if (fins_addr_ok(BAD[i], &a)) {
            fprintf(stderr, "fins address '%s' was accepted\n", BAD[i]);
            CHECK(!"a malformed FINS address is refused");
        }

    /* decode */
    const uint8_t real[] = {0x00, 0x00, 0x41, 0x48}; /* 12.5, low word first */
    char *s = fins_dec("D100:float32", real);
    CHECK_STR(s, "12.5");
    free(s);
    s = fins_dec("D100:float32:abcd", (const uint8_t[]){0x41, 0x48, 0x00, 0x00});
    CHECK_STR(s, "12.5");
    free(s);
    s = fins_dec("D1:int16", (const uint8_t[]){0xFF, 0xFE});
    CHECK_STR(s, "-2");
    free(s);
    s = fins_dec("D1:int32", (const uint8_t[]){0x00, 0x01, 0x00, 0x02}); /* 0x00020001 */
    CHECK_STR(s, "131073");
    free(s);
    s = fins_dec("CIO0.05", (const uint8_t[]){0x00, 0x20});
    CHECK_STR(s, "true");
    free(s);
    s = fins_dec("CIO0.15", (const uint8_t[]){0x80, 0x00});
    CHECK_STR(s, "true");
    free(s);
    s = fins_dec("TF0", (const uint8_t[]){0x01});
    CHECK_STR(s, "true");
    free(s);
    s = fins_dec("D1:bcd16", (const uint8_t[]){0x12, 0x34});
    CHECK_STR(s, "1234");
    free(s);
    s = fins_dec("D1:bcd32", (const uint8_t[]){0x56, 0x78, 0x12, 0x34});
    CHECK_STR(s, "12345678");
    free(s);
    s = fins_dec("D1:bcd16", (const uint8_t[]){0x12, 0x3A});
    CHECK(gw_starts_with(s, "<bad: 0x123A is not a BCD number"));
    free(s);
    s = fins_dec("D1:string6", (const uint8_t[]){'L', 'i', 'n', 'e', ' ', '1'});
    CHECK_STR(s, "\"Line 1\"");
    free(s);
    s = fins_dec("D1:string4:badc", (const uint8_t[]){'i', 'L', 'e', 'n'});
    CHECK_STR(s, "\"Line\"");
    free(s);
    s = fins_dec("D1:uint64", (const uint8_t[]){0, 4, 0, 3, 0, 2, 0, 1}); /* low word first */
    CHECK_STR(s, "281483566841860");
    free(s);

    /* encode */
    fins_write w;
    gw_err err = {0};
    cJSON *v = cJSON_CreateNumber(12.5);
    CHECK(fins_addr_ok("D100:float32", &a) && fins_encode(&a, v, &w, &err));
    CHECK(w.code == 0x82 && w.word == 100 && w.count == 2 && w.len == 4 && !memcmp(w.data, real, 4));
    cJSON_Delete(v);
    v = cJSON_CreateTrue();
    CHECK(fins_addr_ok("W10.3", &a) && fins_encode(&a, v, &w, &err));
    CHECK(w.code == 0x31 && w.word == 10 && w.bit == 3 && w.count == 1 && w.len == 1 && w.data[0] == 1);
    CHECK(fins_addr_ok("E2_5.1", &a) && fins_encode(&a, v, &w, &err) && w.code == 0x22);
    CHECK(fins_addr_ok("E11_5.1", &a) && fins_encode(&a, v, &w, &err) && w.code == 0xE1);
    CHECK(fins_addr_ok("TF1", &a) && !fins_encode(&a, v, &w, &err) && err.status == 422);
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(1234);
    CHECK(fins_addr_ok("D1:bcd16", &a) && fins_encode(&a, v, &w, &err) && w.data[0] == 0x12 && w.data[1] == 0x34);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(10000);
    CHECK(!fins_encode(&a, v, &w, &err) && err.status == 422);
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(70000);
    CHECK(fins_addr_ok("D1:int16", &a) && !fins_encode(&a, v, &w, &err));
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateString("abc");
    CHECK(fins_addr_ok("D1:string4", &a) && fins_encode(&a, v, &w, &err) && w.count == 2 && !memcmp(w.data, "abc\0", 4));
    cJSON_Delete(v);
    v = cJSON_CreateNumber(-2);
    CHECK(fins_addr_ok("D1:int32", &a) && fins_encode(&a, v, &w, &err));
    char *back = fins_dec("D1:int32", w.data);
    CHECK_STR(back, "-2");
    free(back);
    cJSON_Delete(v);

    /* frames */
    fins_route r = {.dna = 0, .da1 = 1, .da2 = 0, .sna = 0, .sa1 = 239, .sa2 = 0};
    uint8_t p[6], buf[64];
    fins_read_params(p, 0x82, 100, 0, 2);
    size_t n = fins_command(buf, sizeof buf, &r, 7, FINS_MEM_READ, p, sizeof p);
    const uint8_t want[] = {0x80, 0, 2, 0, 1, 0, 0, 239, 0, 7, 0x01, 0x01, 0x82, 0x00, 0x64, 0x00, 0x00, 0x02};
    CHECK(n == sizeof want && !memcmp(buf, want, n));
    CHECK(!fins_command(buf, 10, &r, 7, FINS_MEM_READ, p, sizeof p));
    const uint8_t resp[] = {0xC0, 0, 2, 0, 239, 0, 0, 1, 0, 7, 0x01, 0x01, 0x80, 0x40, 0x00, 0x00, 0x41, 0x48};
    fins_response rs;
    CHECK(fins_parse_response(resp, sizeof resp, &rs) && rs.sid == 7 && rs.cmd == FINS_MEM_READ && rs.end == 0 &&
          rs.len == 4 && rs.data[2] == 0x41); /* relay and CPU error flags masked */
    CHECK(!fins_parse_response(want, sizeof want, &rs)); /* a command */
    CHECK(!fins_parse_response(resp, 13, &rs));
    const uint8_t refused[] = {0xC0, 0, 2, 0, 239, 0, 0, 1, 0, 7, 0x01, 0x01, 0x11, 0x03};
    CHECK(fins_parse_response(refused, sizeof refused, &rs) && rs.end == 0x1103 && rs.len == 0);
    CHECK_STR(fins_end_text(rs.end), "address range error");
    CHECK_STR(fins_end_text(0x7777), "unknown end code");
    uint8_t status[] = {0xC0, 0, 2, 0, 239, 0, 0, 1, 0, 7, 0x06, 0x01, 0, 0, 0x01, 0x04};
    CHECK(fins_parse_response(status, sizeof status, &rs) && fins_cpu_mode(&rs) == 4 && fins_cpu_fatal(&rs) == -1);
    uint8_t fatal[] = {0xC0, 0, 2, 0, 239, 0, 0, 1, 0, 7, 0x06, 0x01, 0, 0, 0x01, 0x04, 0x00, 0x40};
    CHECK(fins_parse_response(fatal, sizeof fatal, &rs) && fins_cpu_fatal(&rs) == 0x40);
    CHECK_STR(fins_mode_name(0), "PROGRAM");
    char model[21], version[21];
    CHECK(!fins_cpu_data(&rs, model, version));

    /* FINS/TCP */
    uint8_t tcp[64];
    n = fins_tcp_frame(tcp, sizeof tcp, FINS_TCP_NODE_REQ, 0, (const uint8_t[]){0, 0, 0, 0}, 4);
    const uint8_t hs[] = {'F', 'I', 'N', 'S', 0, 0, 0, 12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(n == sizeof hs && !memcmp(tcp, hs, n));
    uint32_t cmd, error;
    size_t blen;
    CHECK(!fins_tcp_header(tcp, &cmd, &error, &blen) && cmd == 0 && error == 0 && blen == 4);
    tcp[0] = 'X';
    CHECK(fins_tcp_header(tcp, &cmd, &error, &blen) != NULL);
    const uint8_t huge[16] = {'F', 'I', 'N', 'S', 0, 0, 0x10, 0, 0, 0, 0, 2, 0, 0, 0, 0};
    CHECK(fins_tcp_header(huge, &cmd, &error, &blen) != NULL);
    const uint8_t tiny[16] = {'F', 'I', 'N', 'S', 0, 0, 0, 7, 0, 0, 0, 2, 0, 0, 0, 0};
    CHECK(fins_tcp_header(tiny, &cmd, &error, &blen) != NULL);
    CHECK_STR(fins_tcp_error_text(0x20), "all FINS/TCP connections of the PLC are in use");
}

int main(void) {
    RUN(test_fins);
    TEST_MAIN_END();
}
