/* Unit tests of the s7 connector: UDT layouts. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>

#include "gw_err.h"
#include "gw_s7.h"
#include "gw_test.h"
#include "gw_util.h"

/* S7 arrays and UDTs: TIA sources, explicit layouts, the S7 non-optimized offsets. */
static const char UDT_SRC[] =
    "TYPE \"UDT_Axis\"\n"
    "VERSION : 0.1\n"
    "   STRUCT\n"
    "      pos : LReal;   // 0\n"
    "      homed : Bool;  // 8.0\n"
    "   END_STRUCT;\n"
    "END_TYPE\n"
    "\n"
    "TYPE \"UDT_Motor\"\n"
    "TITLE = Motor data: STRUCT in a title\n"
    "{ S7_Optimized_Access := 'FALSE' }\n"
    "AUTHOR : me\n"
    "VERSION : 0.1\n"
    "   STRUCT\n"
    "      speed : Real;\n"
    "      running { ExternalAccessible := 'False'; S7_SetPoint := 'True'} : Bool;\n"
    "      fault : Bool := TRUE;\n"
    "      count : Int := 5;\n"
    "      name : String[16] := 'M;1';\n"
    "      mode : Byte;\n"
    "      flags : Array[0..9] of Bool;\n"
    "      vals : Array[1..3] of Int := [3(0)];\n"
    "      axis : \"UDT_Axis\";\n"
    "      (* an inline struct *)\n"
    "      st : Struct\n"
    "         a : Bool;\n"
    "         b : Int;\n"
    "      END_STRUCT;\n"
    "      grid : Array[0..1, 0..2] of Byte;\n"
    "      last : Char;\n"
    "   END_STRUCT;\n"
    "\n"
    "END_TYPE\n";

static s7_udts *udts_of(const char *src, const char *json, char **why) {
    s7_udts *u = s7_udts_new();
    *why = NULL;
    bool ok = !src || s7_udts_add_source(u, src, "t.udt", why);
    cJSON *j = json ? cJSON_Parse(json) : NULL, *it;
    cJSON_ArrayForEach(it, j) if (ok) ok = s7_udts_add_json(u, it->string, it, why);
    cJSON_Delete(j);
    if (ok) ok = s7_udts_finish(u, why);
    if (!ok) {
        s7_udts_free(u);
        return NULL;
    }
    return u;
}

/* The error a source or layout gives, contains `want`. */
static bool udt_error(const char *src, const char *json, const char *want) {
    char *why = NULL;
    s7_udts *u = udts_of(src, json, &why);
    bool ok = !u && why && strstr(why, want);
    if (!ok) fprintf(stderr, "  want error \"%s\", got \"%s\"\n", want, why ? why : "(none)");
    s7_udts_free(u);
    free(why);
    return ok;
}

static bool dec_is(const char *address, const s7_udts *u, const uint8_t *b, const char *json) {
    s7_addr a;
    char *why = NULL;
    if (!s7_parse_address_udt(address, u, &a, &why)) {
        fprintf(stderr, "  %s: %s\n", address, why);
        free(why);
        return false;
    }
    cJSON *v = s7_decode(&a, b), *want = cJSON_Parse(json);
    bool ok = v && cJSON_Compare(v, want, true);
    if (!ok) {
        char *o = v ? cJSON_PrintUnformatted(v) : strdup("NULL");
        fprintf(stderr, "  %s: %s, want %s\n", address, o, json);
        free(o);
    }
    cJSON_Delete(v);
    cJSON_Delete(want);
    return ok;
}

static bool s7_ok(const char *address, s7_addr *a) {
    char *why = NULL;
    bool ok = s7_parse_address(address, a, &why);
    free(why);
    return ok;
}

static void test_s7_udt(void) {
    s7_addr a;
    char *why = NULL;
    /* elementary arrays */
    CHECK(s7_ok("DB1.DBB0:real[10]", &a) && a.count == 10 && s7_size(&a) == 40 && !strcmp(s7_datatype(&a), "json"));
    CHECK(s7_ok("DB1.DBX0.3:bool[10]", &a) && a.count == 10 && s7_size(&a) == 2);
    CHECK(s7_ok("DB1.DBB0:string[4][2]", &a) && a.len == 4 && a.count == 2 && s7_size(&a) == 12);
    CHECK(s7_ok("DB1.DBB0:string[3][2]", &a) && s7_size(&a) == 11); /* odd elements start even */
    CHECK(s7_ok("MB0:byte[3]", &a) && s7_size(&a) == 3 && s7_not_writable(&a) && !s7_is_numeric(&a));
    CHECK(!s7_ok("DB1.DBW0:int[2]", &a));  /* arrays start at a byte address */
    CHECK(!s7_ok("DB1.DBB0:bool[2]", &a)); /* bool arrays at a bit address */
    CHECK(!s7_ok("DB1.DBB0:int[0]", &a) && !s7_ok("DB1.DBB0:int[65537]", &a) && !s7_ok("DB1.DBB0:int[2]x", &a));
    CHECK(!s7_ok("DB1.DBB65534:int[2]", &a));
    CHECK(!s7_ok("T1:s5time[2]", &a) && !s7_ok("DB1.DBB0:UDT_Motor", &a));
    CHECK(dec_is("DB1.DBB0:int[3]", NULL, (uint8_t[]){0, 1, 0xff, 0xfe, 0, 3}, "[1,-2,3]"));
    CHECK(dec_is("DB1.DBX0.6:bool[4]", NULL, (uint8_t[]){0x40, 0x02}, "[true,false,false,true]"));
    CHECK(dec_is("DB1.DBB0:string[3][2]", NULL, (uint8_t[]){3, 2, 'a', 'b', 0, 0, 3, 1, 'c', 0, 0}, "[\"ab\",\"c\"]"));
    CHECK(dec_is("DB1.DBB0:dt[1]", NULL, (uint8_t[8]){0}, "[null]")); /* an unset DT */

    /* a TIA source: the offsets TIA Portal shows for a block without optimized access */
    s7_udts *u = udts_of(UDT_SRC, NULL, &why);
    CHECK(u && s7_udts_count(u) == 2);
    if (!u) {
        fprintf(stderr, "  %s\n", why);
        free(why);
        return;
    }
    CHECK(s7_struct_size(s7_udts_find(u, "udt_axis")) == 10);
    CHECK(s7_struct_size(s7_udts_find(u, "UDT_Motor")) == 58);
    CHECK(s7_parse_address_udt("DB10.DBB0:UDT_Motor", u, &a, &why) && a.type == S7_UDT && s7_size(&a) == 58 &&
          !strcmp(s7_datatype(&a), "json") && s7_not_writable(&a));
    CHECK(s7_parse_address_udt("DB10.DBB100:\"UDT_Motor\"[4]", u, &a, &why) && a.count == 4 && s7_size(&a) == 232);
    CHECK(!s7_parse_address_udt("DB10.DBB0:UDT_Pump", u, &a, &why) && strstr(why, "UDT_Pump"));
    free(why);
    why = NULL;
    CHECK(s7_parse_address_udt("DB10.DBB0:UDT_Motor", u, &a, &why));
    cJSON *m = s7_struct_members(&a, 100);
    static const struct {
        const char *name, *addr;
    } WANT[] = {{"speed", "DB10.DBB0:real"},        {"running", "DB10.DBX4.0"},     {"fault", "DB10.DBX4.1"},
                {"count", "DB10.DBB6:int"},         {"name", "DB10.DBB8:string[16]"}, {"mode", "DB10.DBB26:byte"},
                {"flags[0]", "DB10.DBX28.0"},       {"flags[9]", "DB10.DBX29.1"},   {"vals[1]", "DB10.DBB30:int"},
                {"vals[3]", "DB10.DBB34:int"},      {"axis.pos", "DB10.DBB36:lreal"}, {"axis.homed", "DB10.DBX44.0"},
                {"st.a", "DB10.DBX46.0"},           {"st.b", "DB10.DBB48:int"},     {"grid[0,0]", "DB10.DBB50:byte"},
                {"grid[1,2]", "DB10.DBB55:byte"},   {"last", "DB10.DBB56:char"}};
    for (size_t i = 0; i < sizeof WANT / sizeof WANT[0]; i++) {
        bool found = false;
        cJSON *it;
        cJSON_ArrayForEach(it, m) if (!strcmp(gw_json_str(it, "name", ""), WANT[i].name)) found =
            !strcmp(gw_json_str(it, "address", ""), WANT[i].addr);
        if (!found) fprintf(stderr, "  member %s is not at %s\n", WANT[i].name, WANT[i].addr);
        CHECK(found);
    }
    CHECK(cJSON_GetArraySize(m) == 1 + 2 + 1 + 1 + 1 + 10 + 3 + 2 + 2 + 6 + 1);
    cJSON_Delete(m);
    m = s7_struct_members(&a, 5);
    CHECK(cJSON_GetArraySize(m) == 5);
    cJSON_Delete(m);

    uint8_t b[58] = {0x41, 0xac, 0, 0, 0x03, 0, 0, 7, 16, 2, 'M', '1'};
    b[26] = 9;
    b[28] = 0x81, b[29] = 0x02; /* flags 0, 7, 9 */
    b[31] = 1, b[33] = 2, b[35] = 3;
    b[36] = 0x40, b[37] = 0x09, b[38] = 0x21, b[39] = 0xfb, b[40] = 0x54, b[41] = 0x44, b[42] = 0x2d, b[43] = 0x18;
    b[44] = 1;
    b[46] = 0, b[48] = 0, b[49] = 42;
    for (int i = 0; i < 6; i++) b[50 + i] = (uint8_t)(i + 1);
    b[56] = 'x';
    CHECK(dec_is("DB10.DBB0:UDT_Motor", u, b,
                 "{\"speed\":21.5,\"running\":true,\"fault\":true,\"count\":7,\"name\":\"M1\",\"mode\":9,"
                 "\"flags\":[true,false,false,false,false,false,false,true,false,true],\"vals\":[1,2,3],"
                 "\"axis\":{\"pos\":3.141592653589793,\"homed\":true},\"st\":{\"a\":false,\"b\":42},"
                 "\"grid\":[[1,2,3],[4,5,6]],\"last\":\"x\"}"));
    uint8_t two[20] = {0x40, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0xc0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(dec_is("DB10.DBB0:UDT_Axis[2]", u, two, "[{\"pos\":2,\"homed\":true},{\"pos\":-2,\"homed\":false}]"));
    gw_err err = {0};
    s7_parse_address_udt("DB10.DBB0:UDT_Axis", u, &a, &why);
    cJSON *nul = cJSON_CreateNull();
    CHECK(!s7_encode(&a, nul, two, &err) && err.status == 422);
    cJSON_Delete(nul);
    gw_err_clear(&err);
    s7_udts_free(u);

    /* explicit layouts: by offsets, or laid out like a source; types refer to each other */
    u = udts_of(NULL,
                "{\"UDT_Valve\":{\"members\":[{\"name\":\"open\",\"type\":\"bool\",\"offset\":0.1},"
                "{\"name\":\"pos\",\"type\":\"int\",\"offset\":2},{\"name\":\"tag\",\"type\":\"string[4]\",\"offset\":\"4\"},"
                "{\"name\":\"hist\",\"type\":\"int[2]\",\"offset\":10}],\"size\":20},"
                "\"UDT_Line\":{\"members\":[{\"name\":\"on\",\"type\":\"bool\"},{\"name\":\"valves\",\"type\":\"UDT_Valve[2]\"}]}}",
                &why);
    CHECK(u && s7_struct_size(s7_udts_find(u, "UDT_Valve")) == 20 && s7_struct_size(s7_udts_find(u, "UDT_Line")) == 42);
    if (!u) fprintf(stderr, "  %s\n", why);
    free(why);
    why = NULL;
    uint8_t vb[20] = {0x02, 0, 0, 5, 4, 2, 'o', 'k', 0, 0, 0, 1, 0, 2};
    CHECK(dec_is("DB2.DBB0:UDT_Valve", u, vb, "{\"open\":true,\"pos\":5,\"tag\":\"ok\",\"hist\":[1,2]}"));
    s7_udts_free(u);

    /* mistakes */
    CHECK(udt_error("TYPE \"A\"\nSTRUCT\n x : Int;\n y : Foo;\nEND_STRUCT;\nEND_TYPE\n", NULL, "unknown type \"Foo\""));
    CHECK(udt_error("TYPE \"A\"\nSTRUCT\n x : \"A\";\nEND_STRUCT;\nEND_TYPE\n", NULL, "contains itself"));
    CHECK(udt_error("TYPE \"A\"\nSTRUCT\n x : Int\n y : Int;\nEND_STRUCT;\nEND_TYPE\n", NULL, "t.udt:4: expected ;"));
    CHECK(udt_error("TYPE \"A\"\nSTRUCT\n x : Int;\n", NULL, "END_STRUCT missing"));
    CHECK(udt_error("TYPE \"A\"\nSTRUCT\n x : Int;\n x : Int;\nEND_STRUCT;\nEND_TYPE\n", NULL, "declared twice"));
    CHECK(udt_error("TYPE \"A\"\nSTRUCT\n x : Array[0..N] of Int;\nEND_STRUCT;\nEND_TYPE\n", NULL, "constant"));
    CHECK(udt_error("TYPE \"A\"\nSTRUCT\n x : LTime;\nEND_STRUCT;\nEND_TYPE\n", NULL, "not supported"));
    CHECK(udt_error("DATA_BLOCK \"DB1\"\n", NULL, "expected TYPE"));
    CHECK(udt_error("", NULL, "no TYPE"));
    CHECK(udt_error("TYPE \"A\"\nSTRUCT\n (* open\n", NULL, "unterminated comment"));
    CHECK(udt_error("TYPE \"Int\"\nSTRUCT\n x : Int;\nEND_STRUCT;\nEND_TYPE\n", NULL, "name of an S7 type"));
    CHECK(udt_error(UDT_SRC, "{\"udt_axis\":{\"members\":[{\"name\":\"x\",\"type\":\"int\"}]}}", "also declared"));
    CHECK(udt_error(NULL, "{\"A\":{\"members\":[{\"name\":\"x\",\"type\":\"int\",\"offset\":0},{\"name\":\"y\",\"type\":\"int\"}]}}",
                    "every member an offset"));
    CHECK(udt_error(NULL, "{\"A\":{\"members\":[{\"name\":\"x\",\"type\":\"int\",\"offset\":0.3}]}}", "only a bool"));
    CHECK(udt_error(NULL, "{\"A\":{\"members\":[{\"name\":\"x\",\"type\":\"int\",\"offset\":1.9}]}}", "bit 0..7"));
    CHECK(udt_error(NULL, "{\"A\":{\"members\":[{\"name\":\"x\",\"type\":\"int\",\"offset\":4}],\"size\":4}}", "smaller"));
    CHECK(udt_error(NULL, "{\"A\":{\"members\":[]}}", "needs members"));
    CHECK(udt_error(NULL, "{\"A\":{\"members\":[{\"name\":\"x\",\"type\":\"B\"}]}}", "unknown type \"B\""));

    /* the config: files and types together; a missing file names its pointer */
    char path[] = "/tmp/claude-udt-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0 && write(fd, UDT_SRC, strlen(UDT_SRC)) == (ssize_t)strlen(UDT_SRC));
    close(fd);
    char *cfg = gw_printf("{\"files\":[\"%s\"],\"types\":{\"UDT_Pump\":{\"members\":[{\"name\":\"m\",\"type\":\"UDT_Motor\"}]}}}", path);
    cJSON *cj = cJSON_Parse(cfg);
    char *where = NULL;
    u = s7_udts_load(cj, &why, &where);
    CHECK(u && s7_udts_count(u) == 3 && s7_struct_size(s7_udts_find(u, "UDT_Pump")) == 58);
    s7_udts_free(u);
    cJSON_Delete(cj);
    free(cfg);
    unlink(path);
    cj = cJSON_Parse("{\"files\":[\"/nonexistent/x.udt\"]}");
    u = s7_udts_load(cj, &why, &where);
    CHECK(!u && why && strstr(why, "/nonexistent/x.udt") && where && !strcmp(where, "/udts/files/0"));
    free(why);
    free(where);
    cJSON_Delete(cj);
}

int main(void) {
    RUN(test_s7_udt);
    TEST_MAIN_END();
}
