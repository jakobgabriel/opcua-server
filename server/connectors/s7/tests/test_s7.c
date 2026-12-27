/* Unit tests of the s7 connector: S7 addresses and values. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_err.h"
#include "gw_s7.h"
#include "gw_test.h"
#include "gw_util.h"

/* Siemens S7 addresses and the S7 value encodings (big endian, BCD, Siemens dates). */
static bool s7_ok(const char *address, s7_addr *a) {
    char *why = NULL;
    bool ok = s7_parse_address(address, a, &why);
    free(why);
    return ok;
}

/* Encode `json`, compare the bytes with `want` (hex, NULL: skip), decode back to `back` (NULL: json). */
static bool s7_roundtrip(const char *address, const char *json, const char *want, const char *back) {
    s7_addr a;
    if (!s7_ok(address, &a)) {
        fprintf(stderr, "  %s does not parse\n", address);
        return false;
    }
    cJSON *in = cJSON_Parse(json), *exp = cJSON_Parse(back ? back : json);
    uint8_t b[1024] = {0};
    gw_err err = {0};
    bool ok = s7_encode(&a, in, b, &err);
    char hex[2100] = {0};
    for (int i = 0; ok && i < s7_size(&a) && i < 1000; i++) sprintf(hex + 2 * i, "%02x", b[i]);
    if (ok && want && strcmp(hex, want) != 0) {
        fprintf(stderr, "  %s %s: bytes %s, want %s\n", address, json, hex, want);
        ok = false;
    }
    cJSON *out = ok ? s7_decode(&a, b) : NULL;
    if (ok && !cJSON_Compare(out, exp, true)) {
        char *o = out ? cJSON_PrintUnformatted(out) : strdup("NULL");
        fprintf(stderr, "  %s %s: decoded %s\n", address, json, o);
        free(o);
        ok = false;
    }
    if (!ok && err.message) fprintf(stderr, "  %s %s: %s\n", address, json, err.message);
    cJSON_Delete(out);
    cJSON_Delete(in);
    cJSON_Delete(exp);
    gw_err_clear(&err);
    return ok;
}

static bool s7_rejects(const char *address, const char *json) {
    s7_addr a;
    if (!s7_ok(address, &a)) return false;
    cJSON *in = cJSON_Parse(json);
    uint8_t b[1024];
    gw_err err = {0};
    bool rejected = !s7_encode(&a, in, b, &err) && gw_str_eq(err.code, "invalid_request") && err.status == 422;
    cJSON_Delete(in);
    gw_err_clear(&err);
    return rejected;
}

static cJSON *s7_dec(const char *address, const uint8_t *b) {
    s7_addr a;
    return s7_ok(address, &a) ? s7_decode(&a, b) : NULL;
}

static void test_s7(void) {
    s7_addr a;
    CHECK(s7_ok("DB1.DBX0.3", &a) && a.area == S7_DB && a.db == 1 && a.start == 0 && a.bit == 3 && a.type == S7_BOOL);
    CHECK(s7_ok("db10.dbw4", &a) && a.db == 10 && a.start == 4 && a.type == S7_WORD && s7_size(&a) == 2);
    CHECK(s7_ok("DB1.DBD8:real", &a) && a.type == S7_REAL && !strcmp(s7_datatype(&a), "float"));
    CHECK(s7_ok("DB1.DBB20:string[16]", &a) && a.type == S7_STRING && a.len == 16 && s7_size(&a) == 18);
    CHECK(s7_ok("DB1.DBB20:STRING", &a) && a.len == 254 && s7_size(&a) == 256);
    CHECK(s7_ok("DB1.DBB0:wstring[10]", &a) && s7_size(&a) == 24);
    CHECK(s7_ok("DB1.DBB0:dtl", &a) && s7_size(&a) == 12 && !strcmp(s7_datatype(&a), "datetime"));
    CHECK(s7_ok("DB1.DBB0:lreal", &a) && s7_size(&a) == 8);
    CHECK(s7_ok("M10.7", &a) && a.area == S7_M && a.start == 10 && a.bit == 7 && a.type == S7_BOOL);
    CHECK(s7_ok("I0.1", &a) && a.area == S7_I && s7_not_writable(&a));
    CHECK(s7_ok("E0.1", &a) && a.area == S7_I);  /* German mnemonics */
    CHECK(s7_ok("AW4:int", &a) && a.area == S7_Q && a.type == S7_INT);
    CHECK(s7_ok("QX1.0", &a) && a.area == S7_Q && a.bit == 0);
    CHECK(s7_ok("MD100:dint", &a) && a.type == S7_DINT);
    CHECK(s7_ok("MB5:char", &a) && a.type == S7_CHAR);
    CHECK(s7_ok("T5", &a) && a.area == S7_T && a.start == 5 && a.type == S7_S5TIME);
    CHECK(s7_ok("Z3", &a) && a.area == S7_C && a.type == S7_COUNTER);
    CHECK(s7_ok("C3:counter", &a));
    CHECK(s7_ok("DB65535.DBB65535", &a));
    CHECK(!s7_ok("DB0.DBB0", &a));
    CHECK(!s7_ok("DB65536.DBB0", &a));
    CHECK(!s7_ok("DB1.DBX0", &a));        /* bit missing */
    CHECK(!s7_ok("DB1.DBX0.8", &a));
    CHECK(!s7_ok("DB1.DBB0.1", &a));
    CHECK(!s7_ok("DB1.DBW0:real", &a));   /* 4 bytes in a word */
    CHECK(!s7_ok("DB1.DBD0:int", &a));
    CHECK(!s7_ok("DB1.DBB0:bool", &a));
    CHECK(!s7_ok("DB1.DBX0.0:int", &a));
    CHECK(!s7_ok("DB1.DBB65535:int", &a)); /* runs past the end */
    CHECK(!s7_ok("DB1.DBB0:string[0]", &a));
    CHECK(!s7_ok("DB1.DBB0:string[255]", &a));
    CHECK(!s7_ok("DB1.DBB0:string[4", &a));
    CHECK(!s7_ok("DB1.DBB0:foo", &a));
    CHECK(!s7_ok("T5:int", &a));
    CHECK(!s7_ok("X1", &a));
    CHECK(!s7_ok("DB1", &a));
    CHECK(!s7_ok("", &a));
    CHECK(!s7_ok("MW", &a));

    CHECK(s7_roundtrip("DB1.DBX0.0", "true", "01", NULL));
    CHECK(s7_roundtrip("DB1.DBW0:int", "-2", "fffe", NULL));
    CHECK(s7_roundtrip("DB1.DBW0", "4660", "1234", NULL));
    CHECK(s7_roundtrip("DB1.DBD0:real", "21.5", "41ac0000", NULL));
    CHECK(s7_roundtrip("DB1.DBD0:dint", "-5", "fffffffb", NULL));
    CHECK(s7_roundtrip("DB1.DBD0:udint", "305419896", "12345678", NULL));
    CHECK(s7_roundtrip("DB1.DBB0:lreal", "1.5", "3ff8000000000000", NULL));
    CHECK(s7_roundtrip("DB1.DBB0:lint", "-1", "ffffffffffffffff", NULL));
    CHECK(s7_roundtrip("DB1.DBB0:sint", "-128", "80", NULL));
    CHECK(s7_roundtrip("DB1.DBB0:char", "\"\xc3\xa4\"", "e4", NULL)); /* ä in Latin-1 */
    CHECK(s7_roundtrip("DB1.DBB0:string[6]", "\"Pump 1\"", "060650756d702031", NULL));
    CHECK(s7_roundtrip("DB1.DBB0:string[4]", "\"ab\"", "040261620000", NULL));
    CHECK(s7_roundtrip("DB1.DBB0:wstring[3]", "\"a\xe2\x82\xac\"", "00030002006120ac0000", NULL)); /* a€ */
    CHECK(s7_roundtrip("DB1.DBB0:wstring[2]", "\"\xf0\x9f\x98\x80\"", "00020002d83dde00", NULL)); /* surrogate pair */
    CHECK(s7_roundtrip("DB1.DBD0:time", "-1500", "fffffa24", NULL));
    CHECK(s7_roundtrip("DB1.DBD0:tod", "45296789", "02b32c95", NULL)); /* 12:34:56.789 */
    CHECK(s7_roundtrip("DB1.DBW0:date", "\"2024-02-29T00:00:00.000Z\"", "30bd", NULL));
    CHECK(s7_roundtrip("DB1.DBW0:date", "\"1990-01-01T00:00:00.000Z\"", "0000", NULL));
    CHECK(s7_roundtrip("DB1.DBB0:dt", "\"2024-02-29T13:45:30.123Z\"", "2402291345301235", NULL)); /* a Thursday: 5 */
    CHECK(s7_roundtrip("DB1.DBB0:dt", "\"1999-12-31T23:59:59.999Z\"", "991231235959999" "6", NULL));
    CHECK(s7_roundtrip("DB1.DBB0:dtl", "\"2024-02-29T13:45:30.123Z\"", "07e8021d050d2d1e0754d4c0", NULL));
    CHECK(s7_roundtrip("DB1.DBW0:s5time", "2500", "0250", NULL));   /* 250 x 10 ms */
    CHECK(s7_roundtrip("DB1.DBW0:s5time", "9990000", "3999", NULL)); /* 999 x 10 s */
    CHECK(s7_roundtrip("DB1.DBW0:s5time", "12345", "1123", "12300")); /* 123 x 100 ms (truncated) */
    CHECK(s7_roundtrip("T1", "100", "0010", NULL));
    CHECK(s7_roundtrip("C1", "123", "0123", NULL));
    CHECK(s7_rejects("DB1.DBW0:int", "32768"));
    CHECK(s7_rejects("DB1.DBW0:int", "1.5"));
    CHECK(s7_rejects("DB1.DBW0", "-1"));
    CHECK(s7_rejects("DB1.DBB0", "256"));
    CHECK(s7_rejects("DB1.DBW0", "\"x\""));
    CHECK(s7_rejects("DB1.DBD0:tod", "86400000"));
    CHECK(s7_rejects("DB1.DBB0:string[2]", "\"abc\""));
    CHECK(s7_rejects("DB1.DBB0:string[4]", "\"\xe2\x82\xac\"")); /* € is not Latin-1 */
    CHECK(s7_rejects("DB1.DBB0:string[4]", "\"\xff\""));        /* not UTF-8 */
    CHECK(s7_rejects("DB1.DBB0:wstring[1]", "\"\xf0\x9f\x98\x80\""));
    CHECK(s7_rejects("DB1.DBW0:date", "\"1989-12-31T00:00:00Z\""));
    CHECK(s7_rejects("DB1.DBW0:date", "\"2024-01-01T12:00:00Z\""));
    CHECK(s7_rejects("DB1.DBB0:dt", "\"2090-01-01T00:00:00Z\""));
    CHECK(s7_rejects("DB1.DBB0:dtl", "\"1969-12-31T23:59:59Z\""));
    CHECK(s7_rejects("DB1.DBW0:s5time", "9990001"));
    CHECK(s7_rejects("C1", "1000"));
    CHECK(s7_rejects("DB1.DBB0:dt", "\"yesterday\""));
    CHECK(s7_rejects("DB1.DBB0:dt", "-9223372036854775808"));    /* fuzz: negating INT64_MIN */
    CHECK(s7_rejects("DB1.DBB0:dtl", "\"10000-01-01T00:00:00Z\""));

    /* values the PLC may hold that the type cannot represent decode to NULL (a bad value) */
    cJSON *v;
    CHECK((v = s7_dec("DB1.DBW0:s5time", (uint8_t[]){0x00, 0xA0})) == NULL);
    CHECK((v = s7_dec("C1", (uint8_t[]){0x0F, 0x00})) == NULL);
    CHECK((v = s7_dec("DB1.DBB0:dt", (uint8_t[]){0x24, 0x13, 0x01, 0, 0, 0, 0, 0})) == NULL); /* month 13 */
    CHECK((v = s7_dec("DB1.DBB0:dt", (uint8_t[]){0x23, 0x02, 0x29, 0, 0, 0, 0, 0})) == NULL); /* 2023-02-29 */
    CHECK((v = s7_dec("DB1.DBB0:dtl", (uint8_t[12]){0x07, 0xe8, 2, 30})) == NULL);
    CHECK((v = s7_dec("DB1.DBD0:tod", (uint8_t[]){0xff, 0xff, 0xff, 0xff})) == NULL);
    /* a STRING header longer than the field or than its own maximum is clamped */
    v = s7_dec("DB1.DBB0:string[2]", (uint8_t[]){2, 200, 'a', 'b'});
    CHECK(v && !strcmp(v->valuestring, "ab"));
    cJSON_Delete(v);
    v = s7_dec("DB1.DBB0:string[4]", (uint8_t[]){1, 3, 'a', 'b', 'c', 'd'});
    CHECK(v && !strcmp(v->valuestring, "a"));
    cJSON_Delete(v);
    v = s7_dec("DB1.DBB0:wstring[2]", (uint8_t[]){0, 2, 0, 1, 0xdc, 0x00, 0, 0}); /* lone low surrogate */
    CHECK(v && !strcmp(v->valuestring, "\xef\xbf\xbd"));
    cJSON_Delete(v);
    v = s7_dec("DB1.DBD0:real", (uint8_t[]){0x41, 0xac, 0, 0});
    CHECK(gw_json_is_float(v) && v->valuedouble == 21.5);
    cJSON_Delete(v);
}

int main(void) {
    RUN(test_s7);
    TEST_MAIN_END();
}
