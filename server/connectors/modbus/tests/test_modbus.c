/* Unit tests of the modbus connector: Modbus addresses and values, and the ranges a device refused. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_err.h"
#include "gw_kind_modbus_holes.h"
#include "gw_modbus.h"
#include "gw_test.h"
#include "gw_test_kind.h"
#include "gw_util.h"

/* Modbus addresses, byte orders and value ranges (the kind's pure parts). */
extern const gw_conn_kind gw_kind_modbus;

static bool mb_ok(const char *address, const mb_defaults *d, mb_addr *a) {
    char *why = NULL;
    bool ok = mb_parse_address(address, d, a, &why);
    free(why);
    return ok;
}

static bool mb_roundtrip(const char *address, const char *json, const uint16_t *want) {
    mb_addr a;
    if (!mb_ok(address, NULL, &a)) return false;
    cJSON *in = cJSON_Parse(json);
    uint16_t regs[128] = {0};
    gw_err err = {0};
    bool ok = mb_encode(&a, in, regs, &err);
    for (int i = 0; ok && want && i < mb_count(&a); i++) ok = regs[i] == want[i];
    cJSON *back = ok ? mb_decode(&a, regs) : NULL;
    ok = ok && cJSON_Compare(back, in, true);
    if (!ok) fprintf(stderr, "  %s %s: %s\n", address, json, err.message ? err.message : "mismatch");
    cJSON_Delete(back);
    cJSON_Delete(in);
    gw_err_clear(&err);
    return ok;
}

static bool mb_rejects(const char *address, const char *json) {
    mb_addr a;
    if (!mb_ok(address, NULL, &a)) return false;
    cJSON *in = cJSON_Parse(json);
    uint16_t regs[128];
    gw_err err = {0};
    bool rejected = !mb_encode(&a, in, regs, &err) && gw_str_eq(err.code, "invalid_request") && err.status == 422;
    cJSON_Delete(in);
    gw_err_clear(&err);
    return rejected;
}

static void test_modbus(void) {
    mb_addr a;
    CHECK(mb_ok("1/hr/100", NULL, &a) && a.unit == 1 && a.table == MB_HR && a.offset == 100 && a.type == MB_U16);
    CHECK(mb_ok("3/coil/7", NULL, &a) && a.unit == 3 && a.table == MB_COIL && a.type == MB_BOOL && mb_count(&a) == 1);
    CHECK(mb_ok("1/hr/100:float32:cdab", NULL, &a) && a.type == MB_F32 && a.word_swap && !a.byte_swap && mb_count(&a) == 2);
    CHECK(mb_ok("ir/0:float64:dcba", NULL, &a) && a.unit == 1 && a.word_swap && a.byte_swap && mb_count(&a) == 4);
    CHECK(mb_ok("hr/5:string5", NULL, &a) && a.type == MB_STRING && a.strlen == 5 && mb_count(&a) == 3);
    /* a bit of a register */
    CHECK(mb_ok("hr/40.3", NULL, &a) && a.has_bit && a.bit == 3 && a.type == MB_BOOL && a.offset == 40 && mb_count(&a) == 1);
    CHECK(mb_ok("2/ir/7.15:bool", NULL, &a) && a.has_bit && a.bit == 15 && a.unit == 2);
    CHECK(mb_ok("hr/1.0", &(mb_defaults){.unit = 1, .base = 1}, &a) && a.offset == 0 && a.bit == 0);
    CHECK(!mb_ok("hr/40.16", NULL, &a) && !mb_ok("hr/40.", NULL, &a) && !mb_ok("hr/40.3:int16", NULL, &a) &&
          !mb_ok("coil/4.1", NULL, &a) && !mb_ok("hr/40.3:bool:abcd", NULL, &a) && !mb_ok("hr/40.x", NULL, &a));
    {
        mb_ok("hr/40.3", NULL, &a);
        cJSON *v = mb_decode(&a, (uint16_t[]){0x0008});
        CHECK(cJSON_IsTrue(v));
        cJSON_Delete(v);
        v = mb_decode(&a, (uint16_t[]){0xFFF7});
        CHECK(cJSON_IsFalse(v));
        cJSON_Delete(v);
    }
    CHECK(mb_ok("1/hr/65535", NULL, &a) && a.offset == 65535);
    mb_defaults d = {.unit = 7, .base = 1, .order = "badc"};
    CHECK(mb_ok("hr/1:int32", &d, &a) && a.unit == 7 && a.offset == 0 && a.byte_swap && !a.word_swap);
    CHECK(!mb_ok("hr/0", &d, &a)); /* below address_base 1 */
    CHECK(!mb_ok("1/xx/1", NULL, &a));
    CHECK(!mb_ok("256/hr/1", NULL, &a));
    CHECK(!mb_ok("1/hr/65536", NULL, &a));
    CHECK(!mb_ok("1/hr/65535:int32", NULL, &a)); /* runs past the end */
    CHECK(!mb_ok("1/hr/-1", NULL, &a));
    CHECK(!mb_ok("1/coil/1:int16", NULL, &a));
    CHECK(!mb_ok("1/hr/1:bool", NULL, &a));
    CHECK(!mb_ok("1/hr/1:float32:xyzw", NULL, &a));
    CHECK(!mb_ok("1/coil/1:bool:abcd", NULL, &a));
    CHECK(!mb_ok("1/hr/1:string0", NULL, &a));
    CHECK(!mb_ok("1/hr/1:string251", NULL, &a));
    CHECK(!mb_ok("1/hr", NULL, &a));
    CHECK(!mb_ok("1/2/hr/1", NULL, &a));

    /* 0x41AC0000 = 21.5f; 0x12345678 = 305419896 */
    CHECK(mb_roundtrip("1/hr/0:float32", "21.5", (uint16_t[]){0x41AC, 0x0000}));
    CHECK(mb_roundtrip("1/hr/0:float32:cdab", "21.5", (uint16_t[]){0x0000, 0x41AC}));
    CHECK(mb_roundtrip("1/hr/0:uint32", "305419896", (uint16_t[]){0x1234, 0x5678}));
    CHECK(mb_roundtrip("1/hr/0:uint32:cdab", "305419896", (uint16_t[]){0x5678, 0x1234}));
    CHECK(mb_roundtrip("1/hr/0:uint32:badc", "305419896", (uint16_t[]){0x3412, 0x7856}));
    CHECK(mb_roundtrip("1/hr/0:uint32:dcba", "305419896", (uint16_t[]){0x7856, 0x3412}));
    CHECK(mb_roundtrip("1/hr/0:uint16:badc", "4660", (uint16_t[]){0x3412}));
    CHECK(mb_roundtrip("1/hr/0:int16", "-2", (uint16_t[]){0xFFFE}));
    CHECK(mb_roundtrip("1/hr/0:int32", "-5", (uint16_t[]){0xFFFF, 0xFFFB}));
    CHECK(mb_roundtrip("1/hr/0:int64", "-1", (uint16_t[]){0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF}));
    CHECK(mb_roundtrip("1/hr/0:uint64:cdab", "4294967296", (uint16_t[]){0x0000, 0x0000, 0x0001, 0x0000}));
    CHECK(mb_roundtrip("1/hr/0:float64", "1.5", (uint16_t[]){0x3FF8, 0, 0, 0}));
    CHECK(mb_roundtrip("1/hr/0:string5", "\"ABCDE\"", (uint16_t[]){0x4142, 0x4344, 0x4500}));
    CHECK(mb_roundtrip("1/hr/0:string4:badc", "\"AB\"", (uint16_t[]){0x4241, 0x0000}));
    CHECK(mb_roundtrip("1/hr/0:string4:cdab", "\"ABCD\"", (uint16_t[]){0x4142, 0x4344})); /* strings keep word order */
    CHECK(mb_roundtrip("1/coil/0", "true", (uint16_t[]){1}));
    {
        mb_addr b;
        mb_ok("1/hr/0:float32", NULL, &b);
        cJSON *v = mb_decode(&b, (uint16_t[]){0x41AC, 0});
        CHECK(gw_json_is_float(v) && v->valuedouble == 21.5); /* stays a float for OPC UA */
        cJSON_Delete(v);
        mb_ok("1/hr/0:uint16", NULL, &b);
        uint16_t r[1];
        gw_err e = {0};
        cJSON *t = cJSON_CreateTrue();
        CHECK(mb_encode(&b, t, r, &e) && r[0] == 1); /* bool -> 1 */
        cJSON_Delete(t);
    }
    CHECK(mb_rejects("1/hr/0:uint16", "65536"));
    CHECK(mb_rejects("1/hr/0:uint16", "-1"));
    CHECK(mb_rejects("1/hr/0:int16", "32768"));
    CHECK(mb_rejects("1/hr/0:int32", "1.5"));
    CHECK(mb_rejects("1/hr/0:uint64", "18446744073709551616"));
    CHECK(mb_rejects("1/hr/0:int64", "9223372036854775808"));
    CHECK(mb_rejects("1/hr/0:uint16", "\"12\""));
    CHECK(mb_rejects("1/hr/0:string3", "\"ABCD\""));
    CHECK(mb_rejects("1/hr/0:string3", "12"));

    /* the kind: config checks and address roles */
    const gw_conn_kind *k = &gw_kind_modbus;
    CHECK(k->read && k->write && !k->subscribe);
    cJSON *cfg = cJSON_Parse("{\"mode\":\"tcp\",\"host\":\"10.0.0.5\",\"unit_id\":2}");
    gw_err err = {0};
    CHECK(k->validate_address(cfg, "ir/3:float32", GW_ADDR_SOURCE, &err));
    CHECK(!k->validate_address(cfg, "ir/3", GW_ADDR_TARGET, &err) && gw_str_eq(err.code, "invalid_address"));
    gw_err_clear(&err);
    CHECK(!k->validate_address(cfg, "di/3", GW_ADDR_TARGET, &err));
    gw_err_clear(&err);
    CHECK(k->validate_address(cfg, "coil/3", GW_ADDR_TARGET, &err));
    cJSON *errs = k->check_config(cfg);
    CHECK(cJSON_GetArraySize(errs) == 0);
    cJSON_Delete(errs);
    CHECK(!k->validate_address(cfg, "248/hr/0", GW_ADDR_SOURCE, &err)); /* tcp: 0..247 or 255 */
    gw_err_clear(&err);
    CHECK(k->validate_address(cfg, "255/hr/0", GW_ADDR_SOURCE, &err) && k->validate_address(cfg, "0/hr/0", GW_ADDR_SOURCE, &err));
    cJSON *rtu = cJSON_Parse("{\"mode\":\"rtu\"}");
    CHECK(!k->validate_address(rtu, "0/hr/0", GW_ADDR_SOURCE, &err)); /* rtu broadcast: write only */
    gw_err_clear(&err);
    CHECK(k->validate_address(rtu, "0/hr/0", GW_ADDR_TARGET, &err));
    CHECK(!k->validate_address(rtu, "255/hr/0", GW_ADDR_TARGET, &err));
    gw_err_clear(&err);
    errs = k->check_config(rtu);
    CHECK(cJSON_GetArraySize(errs) == 1 && gw_str_eq(gw_json_str(cJSON_GetArrayItem(errs, 0), "pointer", ""), "/device"));
    cJSON_Delete(errs);
    cJSON_Delete(rtu);
    cJSON_Delete(cfg);
    const cJSON *doc = gw_connector_kind_doc("modbus");
    CHECK(doc && cJSON_GetArraySize(cJSON_GetObjectItem(doc, "capabilities")) == 3); /* read, write, call */
    /* the schema refuses unknown settings */
    cJSON *full = gw_conn_full_schema("modbus");
    cJSON *bad = cJSON_Parse("{\"mode\":\"tcp\",\"host\":\"h\",\"bogus\":1}");
    cJSON *verrs = gw_schema_validate(full, full, bad, "");
    CHECK(cJSON_GetArraySize(verrs) == 1);
    {
        cJSON *au = cJSON_Parse("{\"mode\":\"tcp\",\"host\":\"h\",\"max_in_flight\":\"auto\",\"rts\":\"high\"}");
        cJSON *ae = gw_schema_validate(full, full, au, "");
        CHECK(cJSON_GetArraySize(ae) == 0);
        cJSON_Delete(ae);
        cJSON_Delete(au);
        au = cJSON_Parse("{\"mode\":\"tcp\",\"host\":\"h\",\"max_in_flight\":\"fast\"}");
        ae = gw_schema_validate(full, full, au, "");
        CHECK(cJSON_GetArraySize(ae) >= 1);
        cJSON_Delete(ae);
        cJSON_Delete(au);
    }
    cJSON_Delete(verrs);
    cJSON_Delete(bad);
    bad = cJSON_Parse("{\"mode\":\"rtu\",\"baud\":9600}"); /* rtu needs a device, tcp a host */
    verrs = gw_schema_validate(full, full, bad, "");
    CHECK(cJSON_GetArraySize(verrs) == 1 && gw_str_eq(gw_json_str(cJSON_GetArrayItem(verrs, 0), "pointer", ""), "/device"));
    cJSON_Delete(verrs);
    cJSON_Delete(bad);
    bad = cJSON_Parse("{\"port\":1502}");
    verrs = gw_schema_validate(full, full, bad, "");
    CHECK(cJSON_GetArraySize(verrs) == 1 && gw_str_eq(gw_json_str(cJSON_GetArrayItem(verrs, 0), "pointer", ""), "/host"));
    cJSON_Delete(verrs);
    cJSON_Delete(bad);
    cJSON_Delete(full);
}

static void test_modbus_holes(void) {
    mbh_holes h = {0};
    CHECK(!mbh_hit(&h, 1, 0, 65536));
    mbh_add(&h, 1, 100, 102);
    mbh_add(&h, 1, 50, 51);
    mbh_add(&h, 2, 7, 9);
    mbh_add(&h, 1, 5, 5); /* empty: nothing */
    CHECK(h.n == 3);
    CHECK(mbh_hit(&h, 1, 101, 110) && mbh_hit(&h, 1, 0, 101) && mbh_hit(&h, 1, 50, 51));
    CHECK(!mbh_hit(&h, 1, 102, 200) && !mbh_hit(&h, 1, 51, 100) && !mbh_hit(&h, 2, 50, 51) && !mbh_hit(&h, 1, 100, 100));
    mbh_add(&h, 1, 51, 100); /* joins its neighbours */
    CHECK(h.n == 2 && mbh_hit(&h, 1, 75, 76) && !mbh_hit(&h, 1, 102, 103) && !mbh_hit(&h, 1, 49, 50));
    mbh_free(&h);
    /* against a plain bitmap */
    bool map[3][400] = {{0}};
    unsigned r = 12345;
    bool same = true;
    for (int i = 0; i < 3000; i++) {
        r = r * 1103515245u + 12345u;
        int sp = (int)(r >> 16) % 3, s = (int)(r >> 8) % 390, e = s + 1 + (int)(r >> 20) % 9;
        if (i % 10 == 0) {
            mbh_add(&h, sp, s, e);
            for (int k = s; k < e; k++) map[sp][k] = true;
        }
        bool want = false;
        for (int k = s; k < e; k++) want |= map[sp][k];
        same = same && mbh_hit(&h, sp, s, e) == want;
        for (size_t k = 1; k < h.n; k++)
            same = same && (h.v[k - 1].space < h.v[k].space || h.v[k - 1].end < h.v[k].start);
        if (i % 1000 == 999) {
            mbh_free(&h);
            memset(map, 0, sizeof map);
        }
    }
    CHECK(same);
    for (int i = 0; i < 2 * MBH_MAX; i++) mbh_add(&h, 1, 3 * i, 3 * i + 1);
    CHECK(h.n <= MBH_MAX && mbh_hit(&h, 1, 3 * (2 * MBH_MAX - 1), 3 * (2 * MBH_MAX - 1) + 1));
    mbh_free(&h);
}

int main(void) {
    RUN(test_modbus);
    RUN(test_modbus_holes);
    TEST_MAIN_END();
}
