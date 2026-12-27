/* Unit tests of the pccc connector: addresses, values and frames. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_err.h"
#include "gw_pccc.h"
#include "gw_test.h"

/* ---------------------------------------------------------------- PCCC */

static bool pc_ok(const char *address, pc_addr *a) {
    char *why = NULL;
    bool ok = pc_parse_address(address, a, &why);
    if (ok == !!why) CHECKM(false, "pccc address '%s': a reason exactly when it fails", address);
    free(why);
    return ok;
}

/* The JSON a decoded value prints as, or "ERR". */
static char *pc_dec(const char *address, uint16_t first, const uint8_t *d, size_t n) {
    pc_addr a;
    char *why = NULL;
    if (!pc_parse_address(address, &a, &why)) return why;
    cJSON *j = pc_decode(&a, d, n, first, &why);
    free(why);
    char *s = j ? cJSON_PrintUnformatted(j) : strdup("ERR");
    cJSON_Delete(j);
    return s;
}

#define PC_DEC(addr, first, want, ...)                                                                                \
    do {                                                                                                              \
        const uint8_t d_[] = {__VA_ARGS__};                                                                           \
        char *s_ = pc_dec(addr, first, d_, sizeof d_);                                                                \
        CHECKM(!strcmp(s_, want), "pccc %s decodes to %s, want %s", addr, s_, want);                                  \
        free(s_);                                                                                                     \
    } while (0)

static void test_pccc(void) {
    pc_addr a;
    char buf[160];
    /* addresses */
    CHECK(pc_ok("N7:0", &a) && a.ftype == PC_FT_INTEGER && a.file == 7 && a.element == 0 && a.sub == -1 &&
          a.bit == -1 && a.esize == 2 && a.vtype == PC_INT16 && pc_writable(&a));
    CHECK(pc_ok("n7:2/15", &a) && a.bit == 15 && a.vtype == PC_BOOL && !strcmp(pc_datatype(&a), "bool"));
    CHECK(pc_ok("B3/28", &a) && a.ftype == PC_FT_BIT && a.element == 1 && a.bit == 12);
    CHECK(pc_ok("B3:1/12", &a) && a.element == 1 && a.bit == 12);
    CHECK(pc_ok("F8:2", &a) && a.ftype == PC_FT_FLOAT && a.esize == 4 && !strcmp(pc_datatype(&a), "float"));
    CHECK(pc_ok("L9:0", &a) && a.ftype == PC_FT_LONG && !strcmp(pc_datatype(&a), "int32"));
    CHECK(pc_ok("L9:0/31", &a) && a.bit == 31 && !pc_writable(&a) && !pc_ok("L9:0/32", &a));
    CHECK(pc_ok("ST10:1", &a) && a.ftype == PC_FT_STRING && a.esize == 84 && !strcmp(pc_datatype(&a), "string"));
    CHECK(pc_ok("A11:0", &a) && a.ftype == PC_FT_ASCII && a.vtype == PC_ASCII);
    CHECK(pc_ok("S:1", &a) && a.ftype == PC_FT_STATUS && a.file == 2 && !pc_writable(&a));
    CHECK(pc_ok("S2:1/13", &a) && a.file == 2 && a.bit == 13);
    CHECK(pc_ok("O:0/2", &a) && a.file == 0 && a.ftype == PC_FT_OUTPUT && pc_writable(&a));
    CHECK(pc_ok("I:1.2/3", &a) && a.file == 1 && a.element == 1 && a.sub == 2 && a.bit == 3 && !pc_writable(&a));
    CHECK(pc_ok("T4:0.ACC", &a) && a.ftype == PC_FT_TIMER && a.sub == 2 && a.bit == -1 && pc_writable(&a));
    CHECK(pc_ok("T4:0.PRE", &a) && a.sub == 1);
    CHECK(pc_ok("T4:0/DN", &a) && a.sub == 0 && a.bit == 13 && !pc_writable(&a) && pc_why_readonly(&a));
    CHECK(pc_ok("T4:0.dn", &a) && a.bit == 13);
    CHECK(pc_ok("C5:3.PRE", &a) && a.ftype == PC_FT_COUNTER && a.sub == 1 && pc_ok("C5:3/UA", &a) && a.bit == 10);
    CHECK(pc_ok("R6:0.POS", &a) && a.ftype == PC_FT_CONTROL && a.sub == 2 && pc_ok("R6:0/FD", &a) && a.bit == 8);
    CHECK(pc_ok("N255:999", &a) && a.file == 255 && a.element == 999);
    static const char *const BAD[] = {"",       "N7",      "N:0",     "N7:",     "N7:0/16", "N7:0.ACC", "X7:0",
                                      "T4:0",   "T4:0.XX", "R6:0.PRE", "F8:0/1", "ST10:0/1", "N1000:0", "N7:1000",
                                      "N7:0 ",  "N7:-1",   "B3/",     "I:1.x",   "T4:0.ACC.PRE", "C5:0/TT", "N7:0/1/2"};
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++)
        if (pc_ok(BAD[i], &a)) CHECKM(false, "pccc address '%s' was accepted", BAD[i]);
    CHECK(pc_ok("T4:5/DN", &a));
    pc_format_address(&a, buf, sizeof buf);
    CHECK_STR(buf, "T4:5/DN");
    CHECK(pc_ok("C5:1.ACC", &a));
    pc_format_address(&a, buf, sizeof buf);
    CHECK_STR(buf, "C5:1.ACC");
    CHECK(pc_ok("I:1.2/3", &a));
    pc_format_address(&a, buf, sizeof buf);
    CHECK_STR(buf, "I1:1.2/3");
    /* values: little-endian; elements from `first` */
    PC_DEC("N7:0", 0, "-2", 0xFE, 0xFF);
    PC_DEC("N7:3", 2, "5", 0, 0, 5, 0);
    PC_DEC("N7:2/4", 2, "true", 0x10, 0x00);
    PC_DEC("B3/28", 1, "true", 0x00, 0x10);
    PC_DEC("F8:1", 0, "12.5", 0, 0, 0, 0, 0x00, 0x00, 0x48, 0x41);
    PC_DEC("L9:0", 0, "-70000", 0x90, 0xEE, 0xFE, 0xFF);
    PC_DEC("L9:0/31", 0, "true", 0x90, 0xEE, 0xFE, 0xFF);
    PC_DEC("T4:1.ACC", 0, "25", 0, 0, 0, 0, 0, 0, 0x00, 0xC0, 100, 0, 25, 0);
    PC_DEC("T4:1/EN", 0, "true", 0, 0, 0, 0, 0, 0, 0x00, 0xC0, 100, 0, 25, 0);
    PC_DEC("A11:0", 0, "\"OK\"", 'K', 'O');
    PC_DEC("F8:0", 0, "ERR", 0x00, 0x00, 0xC0, 0x7F); /* NaN */
    PC_DEC("N7:5", 0, "ERR", 0, 0);                  /* not in the data */
    PC_DEC("N7:0", 1, "ERR", 0, 0);                  /* before the first element */
    uint8_t st[PC_STRING_SIZE] = {5, 0, 'e', 'H', 'l', 'l', 0, 'o'};
    char *s = pc_dec("ST10:0", 0, st, sizeof st);
    CHECK_STR(s, "\"Hello\"");
    free(s);
    st[0] = 83; /* a length beyond 82 */
    s = pc_dec("ST10:0", 0, st, sizeof st);
    CHECK_STR(s, "ERR");
    free(s);
    s = pc_dec("ST10:0", 0, st, 40);
    CHECK_STR(s, "ERR");
    free(s);
    /* encoding */
    pc_write w;
    gw_err err = {0};
    cJSON *v = cJSON_CreateNumber(-1234);
    CHECK(pc_ok("N7:5", &a) && pc_encode(&a, v, &w, &err) && w.fnc == PC_FNC_WRITE && w.size == 2 && w.len == 2 &&
          w.data[0] == 0x2E && w.data[1] == 0xFB);
    cJSON_SetNumberValue(v, 40000);
    CHECK(!pc_encode(&a, v, &w, &err) && err.status == 422);
    gw_err_clear(&err);
    cJSON_SetNumberValue(v, 1.5);
    CHECK(!pc_encode(&a, v, &w, &err));
    gw_err_clear(&err);
    CHECK(pc_ok("F8:0", &a) && pc_encode(&a, v, &w, &err) && w.size == 4 && w.data[3] == 0x3F && w.data[2] == 0xC0);
    cJSON_SetNumberValue(v, -70000);
    CHECK(pc_ok("L9:1", &a) && pc_encode(&a, v, &w, &err) && w.size == 4 && w.data[0] == 0x90 && w.data[3] == 0xFF);
    cJSON_Delete(v);
    v = cJSON_CreateTrue();
    CHECK(pc_ok("N7:2/4", &a) && pc_encode(&a, v, &w, &err) && w.fnc == PC_FNC_WRITE_MASK && w.size == 2 &&
          w.len == 4 && w.data[0] == 0x10 && w.data[1] == 0 && w.data[2] == 0x10 && w.data[3] == 0);
    CHECK(pc_ok("T4:0/DN", &a) && !pc_encode(&a, v, &w, &err));
    gw_err_clear(&err);
    CHECK(pc_ok("N7:0", &a) && !pc_encode(&a, v, &w, &err));
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateString("Hello");
    CHECK(pc_ok("ST10:1", &a) && pc_encode(&a, v, &w, &err) && w.size == 84 && w.len == 84 && w.data[0] == 5 &&
          w.data[2] == 'e' && w.data[3] == 'H' && w.data[6] == 0 && w.data[7] == 'o');
    CHECK(pc_ok("A11:0", &a) && !pc_encode(&a, v, &w, &err));
    gw_err_clear(&err);
    cJSON_SetValuestring(v, "line\n");
    CHECK(pc_ok("ST10:1", &a) && !pc_encode(&a, v, &w, &err));
    gw_err_clear(&err);
    cJSON_Delete(v);
    /* frames: address fields, numbers above 254 in three bytes */
    uint8_t f[16];
    CHECK(pc_address_fields(f, sizeof f, 2, PC_FT_INTEGER, 7, 5, 0) == 5 && f[0] == 2 && f[1] == 7 && f[2] == 0x89 &&
          f[3] == 5 && f[4] == 0);
    CHECK(pc_address_fields(f, sizeof f, 2, PC_FT_INTEGER, 300, 299, 1) == 9 && f[1] == 0xFF && f[2] == 0x2C &&
          f[3] == 1 && f[4] == 0x89 && f[5] == 0xFF && f[6] == 0x2B && f[7] == 1 && f[8] == 1);
    CHECK(pc_address_fields(f, 4, 2, PC_FT_INTEGER, 7, 5, 0) == 0);
    uint8_t m[64];
    size_t n = pc_execute(m, sizeof m, 0xFFFE, 0x01020304, 0x1234, PC_FNC_READ, f, 5);
    static const uint8_t EXE[] = {0x4B, 0x02, 0x20, 0x67, 0x24, 0x01, 0x07, 0xFE, 0xFF, 0x04, 0x03, 0x02,
                                  0x01, 0x0F, 0x00, 0x34, 0x12, 0xA2};
    CHECK(n == sizeof EXE + 5 && !memcmp(m, EXE, sizeof EXE));
    pc_reply r;
    const uint8_t ok_rep[] = {0xCB, 0, 0, 0, 0x07, 0xFE, 0xFF, 4, 3, 2, 1, 0x4F, 0x00, 0x34, 0x12, 0x7B, 0x00};
    CHECK(!pc_parse_execute_reply(ok_rep, sizeof ok_rep, &r) && !r.cip_status && !r.sts && r.tns == 0x1234 &&
          r.len == 2 && r.data[0] == 0x7B);
    const uint8_t ext_rep[] = {0xCB, 0, 0, 0, 0x07, 0xFE, 0xFF, 4, 3, 2, 1, 0x4F, 0xF0, 0x34, 0x12, 0x06};
    CHECK(!pc_parse_execute_reply(ext_rep, sizeof ext_rep, &r) && r.sts == 0xF0 && r.ext_sts == 6 && r.len == 0);
    CHECK(strstr(pc_sts_text(r.sts, r.ext_sts, buf, sizeof buf), "does not point to something usable"));
    CHECK(strstr(pc_sts_text(0x10, 0, buf, sizeof buf), "STS 10") && strstr(pc_sts_text(0x07, 0, buf, sizeof buf), "offline"));
    const uint8_t cip_err[] = {0xCB, 0, 0x08, 0};
    CHECK(!pc_parse_execute_reply(cip_err, sizeof cip_err, &r) && r.cip_status == 8);
    CHECK(strstr(pc_cip_status_text(1, 0x0113, buf, sizeof buf), "out of connections"));
    for (size_t cut = 0; cut < sizeof ok_rep - 2; cut++) /* every truncation is refused, never read past */
        if (!pc_parse_execute_reply(ok_rep, cut, &r)) CHECKM(false, "a PCCC reply cut at %zu bytes was accepted", cut);
    const uint8_t bad_rid[] = {0xCB, 0, 0, 0, 0x20, 1, 2, 3};
    CHECK(pc_parse_execute_reply(bad_rid, sizeof bad_rid, &r) != NULL);
    const uint8_t other[] = {0xCC, 0, 0, 0, 0x07, 0xFE, 0xFF, 4, 3, 2, 1, 0x4F, 0, 0, 0};
    CHECK(pc_parse_execute_reply(other, sizeof other, &r) != NULL);
    /* encapsulation and the common packet format */
    uint8_t e[64];
    CHECK(pc_encap_build(e, sizeof e, PC_ENC_RR_DATA, 0x11223344, 0x0102030405060708ULL, f, 5) == 29 && e[0] == 0x6F &&
          e[2] == 5 && e[4] == 0x44 && e[12] == 0x08 && e[19] == 0x01);
    pc_encap h;
    CHECK(!pc_encap_parse(e, &h) && h.command == 0x6F && h.length == 5 && h.session == 0x11223344 &&
          h.context == 0x0102030405060708ULL);
    e[2] = 0xFF, e[3] = 0xFF;
    CHECK(pc_encap_parse(e, &h) != NULL);
    uint8_t cpf[64];
    const uint8_t *msg;
    size_t ml;
    n = pc_rr_build(cpf, sizeof cpf, ok_rep, 4);
    CHECK(n == 20 && !pc_rr_parse(cpf, n, &msg, &ml) && ml == 4 && msg[0] == 0xCB);
    CHECK(pc_rr_parse(cpf, n - 1, &msg, &ml) != NULL && pc_rr_parse(cpf, 7, &msg, &ml) != NULL);
    uint32_t id;
    uint16_t seq;
    n = pc_unit_build(cpf, sizeof cpf, 0xAABBCCDD, 7, ok_rep, 4);
    CHECK(n == 26 && !pc_unit_parse(cpf, n, &id, &seq, &msg, &ml) && id == 0xAABBCCDD && seq == 7 && ml == 4);
    CHECK(pc_unit_parse(cpf, n - 1, &id, &seq, &msg, &ml) != NULL);
    n = pc_rr_build(cpf, sizeof cpf, ok_rep, 4);
    CHECK(pc_unit_parse(cpf, n, &id, &seq, &msg, &ml) != NULL); /* unconnected items in a connected reply */
    /* Forward Open */
    pc_conn c = {.to_id = 0x11111111, .serial = 5, .vendor = 0xFFFE, .orig_serial = 0x01020304};
    n = pc_forward_open(m, sizeof m, &c, 2000000, 504);
    CHECK(n == 46 && m[0] == 0x54 && m[2] == 0x20 && m[3] == 0x06 && m[42] == 0x20 && m[43] == 0x02);
    uint8_t fo[30] = {0xD4, 0, 0, 0, 0x78, 0x56, 0x34, 0x12, 0x11, 0x11, 0x11, 0x11, 5, 0, 0xFE, 0xFF, 4, 3, 2, 1};
    CHECK(!pc_forward_open_reply(fo, sizeof fo, &c, buf, sizeof buf) && c.ot_id == 0x12345678);
    fo[12] = 6; /* another connection serial */
    CHECK(pc_forward_open_reply(fo, sizeof fo, &c, buf, sizeof buf) != NULL);
    const uint8_t fo_err[] = {0xD4, 0, 0x01, 1, 0x13, 0x01};
    CHECK(strstr(pc_forward_open_reply(fo_err, sizeof fo_err, &c, buf, sizeof buf), "out of connections"));
    CHECK(pc_forward_open_reply(fo, 20, &c, buf, sizeof buf) != NULL);
    CHECK(pc_forward_close(m, sizeof m, &c) == 22 && m[0] == 0x4E);
    /* identity */
    const uint8_t idr[] = {0x81, 0, 0, 0, 1, 0, 0x0E, 0, 90, 0, 14, 3, 0x30, 0, 0x78, 0x56, 0x34, 0x12, 4, '1', '7', '6', '6'};
    char name[32];
    int maj, min;
    CHECK(pc_identity_parse(idr, sizeof idr, name, sizeof name, &maj, &min) && !strcmp(name, "1766") && maj == 14 && min == 3);
    CHECK(!pc_identity_parse(idr, 16, name, sizeof name, &maj, &min));
    CHECK(pc_identity_parse(idr, sizeof idr - 2, name, sizeof name, &maj, &min) && !strcmp(name, "17"));
    /* modes */
    CHECK(pc_mode_running(0x1E) && pc_mode_running(0x06) && !pc_mode_running(0x11) && !pc_mode_running(0x07));
    CHECK(pc_major_fault(0x201E) && !pc_major_fault(0x1E));
    CHECK(!strcmp(pc_mode_name(0x11, buf, sizeof buf), "program mode") && !strcmp(pc_mode_name(0x15, buf, sizeof buf), "mode 15"));
}

int main(void) {
    RUN(test_pccc);
    TEST_MAIN_END();
}
