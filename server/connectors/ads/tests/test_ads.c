/* Unit tests of the ads connector: addresses, values and frames. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_ads.h"
#include "gw_err.h"
#include "gw_test.h"

static bool hex_is(const uint8_t *p, size_t n, const char *want) {
    char got[2 * 64 + 1] = {0};
    for (size_t i = 0; i < n && i < 64; i++) snprintf(got + 2 * i, 3, "%02x", p[i]);
    if (strcmp(got, want)) fprintf(stderr, "  got %s, want %s\n", got, want);
    return !strcmp(got, want);
}

static void ads_test_sample(void *ctx, int64_t ts, uint32_t handle, const uint8_t *data, uint32_t len) {
    struct {
        int n;
        int64_t ts;
        uint32_t h[2];
    } *s = ctx;
    (void)data;
    (void)len;
    if (s->n < 2) s->h[s->n] = handle;
    s->n++;
    s->ts = ts;
}

/* ------------------------------------------------------------------ ads */

/* Upload entries as TwinCAT writes them (the emulator builds the same bytes). */
static void ads_sym_entry(ads_buf *b, const char *name, uint32_t ig, uint32_t io, uint32_t size, uint32_t adst,
                          const char *type, const char *comment) {
    uint16_t nn = (uint16_t)strlen(name), nt = (uint16_t)strlen(type), nc = (uint16_t)strlen(comment);
    ads_put_u32(b, 30 + nn + nt + nc + 3);
    ads_put_u32(b, ig);
    ads_put_u32(b, io);
    ads_put_u32(b, size);
    ads_put_u32(b, adst);
    ads_put_u32(b, 0);
    ads_put_u16(b, nn);
    ads_put_u16(b, nt);
    ads_put_u16(b, nc);
    ads_put(b, name, nn + 1u);
    ads_put(b, type, nt + 1u);
    ads_put(b, comment, nc + 1u);
}

typedef struct {
    int32_t lo;
    uint32_t n;
} ads_tdim;

static void ads_dt_entry(ads_buf *b, const char *name, const char *type, uint32_t size, uint32_t offs, uint32_t adst,
                         const ads_tdim *dims, uint16_t ndims, const ads_buf *subs, uint16_t nsubs) {
    uint16_t nn = (uint16_t)strlen(name), nt = (uint16_t)strlen(type);
    size_t sublen = 0;
    for (uint16_t i = 0; i < nsubs; i++) sublen += subs[i].n;
    ads_put_u32(b, (uint32_t)(42 + nn + nt + 3 + 8u * ndims + sublen));
    ads_put_u32(b, 1);
    ads_put_u32(b, 0);
    ads_put_u32(b, 0);
    ads_put_u32(b, size);
    ads_put_u32(b, offs);
    ads_put_u32(b, adst);
    ads_put_u32(b, 0);
    ads_put_u16(b, nn);
    ads_put_u16(b, nt);
    ads_put_u16(b, 0);
    ads_put_u16(b, ndims);
    ads_put_u16(b, nsubs);
    ads_put(b, name, nn + 1u);
    ads_put(b, type, nt + 1u);
    ads_put_u8(b, 0);
    for (uint16_t i = 0; i < ndims; i++) {
        ads_put_u32(b, (uint32_t)dims[i].lo);
        ads_put_u32(b, dims[i].n);
    }
    for (uint16_t i = 0; i < nsubs; i++) ads_put(b, subs[i].p, subs[i].n);
}

static bool ads_json_is(cJSON *j, const char *want) {
    char *got = j ? cJSON_PrintUnformatted(j) : NULL;
    bool ok = got && !strcmp(got, want);
    if (!ok) fprintf(stderr, "  got %s, want %s\n", got ? got : "NULL", want);
    free(got);
    cJSON_Delete(j);
    return ok;
}

static void test_ads(void) {
    /* NetIds */
    ads_netid id;
    char nb[24];
    CHECK(ads_netid_parse("5.12.34.56.1.1", &id) && !strcmp(ads_netid_format(&id, nb), "5.12.34.56.1.1"));
    CHECK(!ads_netid_parse("5.12.34.56.1", &id) && !ads_netid_parse("5.12.34.56.1.256", &id) &&
          !ads_netid_parse("5.12.34.56.1.1.1", &id) && !ads_netid_parse("a.b.c.d.e.f", &id));

    /* frames: build, measure, parse; a stream that is not AMS/TCP; a frame too large */
    ads_hdr h = {.target_port = 851, .source_port = 32905, .cmd = ADS_CMD_READ, .flags = ADS_FLAG_COMMAND, .invoke = 7};
    ads_netid_parse("1.2.3.4.1.1", &h.target);
    ads_netid_parse("10.0.0.1.1.1", &h.source);
    ads_buf f = {0};
    ads_frame(&f, &h, "\x20\x40\0\0\0\0\0\0\4\0\0\0", 12);
    CHECK(f.n == ADS_HDR + 12 && ads_frame_size(f.p, f.n) == f.n && ads_frame_size(f.p, f.n - 1) == 0 &&
          ads_frame_size(f.p, 3) == 0);
    ads_hdr g;
    const uint8_t *d;
    size_t dn;
    CHECK(ads_parse_frame(f.p, f.n, &g, &d, &dn) && g.cmd == ADS_CMD_READ && g.invoke == 7 && g.target_port == 851 &&
          dn == 12 && ads_u32(d) == 0x4020 && ads_u32(d + 8) == 4);
    f.p[0] = 1;
    CHECK(ads_frame_size(f.p, f.n) == SIZE_MAX);
    f.p[0] = 0;
    f.p[2] = f.p[3] = f.p[4] = f.p[5] = 0xFF; /* 4 GiB */
    CHECK(ads_frame_size(f.p, f.n) == SIZE_MAX);
    ads_buf_free(&f);
    CHECK(strstr(ads_error_text(ADSERR_SYMBOL_NOT_FOUND), "symbol") != NULL && ads_error_text(0x12345) != NULL);

    /* sum read: 3 items; the reply holds 3 codes, then each item's data at its length */
    ads_item items[3] = {{0x4020, 0, 4}, {0x4020, 8, 2}, {0x4020, 16, 1}};
    ads_buf q = {0};
    ads_sum_read_req(&q, items, 3);
    CHECK(q.n == 36 && ads_u32(q.p + 12) == 0x4020 && ads_u32(q.p + 16) == 8 && ads_u32(q.p + 20) == 2);
    CHECK(ads_sum_read_reply_len(items, 3) == 12 + 7);
    ads_buf_free(&q);
    uint8_t rep[19] = {0, 0, 0, 0, 0x10, 0x07, 0, 0, 0, 0, 0, 0, 0x2a, 0, 0, 0, 0xff, 0xff, 1};
    uint32_t errs[3];
    const uint8_t *data[3];
    CHECK(ads_sum_read_parse(rep, sizeof rep, items, 3, errs, data) && errs[0] == 0 && ads_u32(data[0]) == 42 &&
          errs[1] == ADSERR_SYMBOL_NOT_FOUND && !data[1] && errs[2] == 0 && data[2][0] == 1);
    CHECK(!ads_sum_read_parse(rep, 11, items, 3, errs, data));
    CHECK(ads_sum_codes_parse(rep, 12, 3, errs) && errs[1] == 0x710 && !ads_sum_codes_parse(rep, 11, 3, errs));
    /* sum readwrite (INFOBYNAMEEX): per name a code and a length, then the data */
    uint8_t rw[] = {0, 0, 0, 0, 3, 0, 0, 0, 0x10, 7, 0, 0, 0, 0, 0, 0, 'a', 'b', 'c'};
    uint32_t lens[2];
    const uint8_t *rdata[2];
    CHECK(ads_sum_rw_parse(rw, sizeof rw, 2, errs, rdata, lens) && !errs[0] && lens[0] == 3 && !memcmp(rdata[0], "abc", 3) &&
          errs[1] == 0x710);
    rw[4] = 9; /* longer than the reply */
    CHECK(!ads_sum_rw_parse(rw, sizeof rw, 2, errs, rdata, lens));
    const char *names[] = {"MAIN.a", "GVL.b"};
    ads_sum_info_req(&q, names, 2);
    CHECK(q.n == 32 + 7 + 6 && ads_u32(q.p) == ADSIG_SYM_INFOBYNAMEEX && ads_u32(q.p + 12) == 7 && !memcmp(q.p + 32, "MAIN.a", 7));
    ads_buf_free(&q);

    /* the symbol table: sorted case-insensitively, found in any case, ranges by prefix */
    ads_buf st = {0};
    ads_sym_entry(&st, "MAIN.temp", 0x4020, 4, 4, ADST_REAL32, "REAL", "degC");
    ads_sym_entry(&st, "GVL.motor", 0x4020, 100, 12, ADST_BIGTYPE, "ST_Motor", "");
    ads_sym_entry(&st, "main.Counter", 0x4020, 0, 4, ADST_INT32, "DINT", "");
    ads_sym_entry(&st, "GVL.grid", 0x4020, 200, 24, ADST_REAL32, "ARRAY [0..1,0..2] OF REAL", "");
    ads_sym_entry(&st, "GVL.levels", 0x4020, 300, 6, ADST_INT16, "ARRAY [1..3] OF INT", "");
    ads_sym_entry(&st, "MAIN.name", 0x4020, 400, 11, ADST_STRING, "STRING(10)", "");
    ads_sym_entry(&st, "MAIN.w", 0x4020, 500, 10, ADST_WSTRING, "WSTRING(4)", "");
    ads_sym_entry(&st, "MAIN.mode", 0x4020, 600, 2, ADST_INT16, "E_Mode", "");
    ads_symbols syms = {0};
    char *why = NULL;
    CHECK(ads_parse_symbols(st.p, st.n, &syms, &why) && syms.n == 8);
    CHECK(!strcmp(syms.s[0].name, "GVL.grid") && !strcmp(syms.s[3].name, "main.Counter"));
    const ads_symbol *sy = ads_symbols_find(&syms, "MAIN.TEMP");
    CHECK(sy && sy->io == 4 && sy->adst == ADST_REAL32 && !strcmp(sy->comment, "degC"));
    CHECK(ads_symbols_find(&syms, "MAIN.counter") && !ads_symbols_find(&syms, "MAIN.temp2"));
    CHECK(ads_symbols_lower(&syms, "main.", 5) == 3 && ads_symbols_lower(&syms, "GVL.", 4) == 0 &&
          ads_symbols_lower(&syms, "zz", 2) == syms.n);
    ads_symbol one;
    size_t used = 0;
    CHECK(ads_parse_symbol(st.p, st.n, &one, &used) && !strcmp(one.name, "MAIN.temp") && used == ads_u32(st.p));
    ads_symbol_free(&one);
    st.p[0] = 200; /* an entry longer than the data */
    CHECK(!ads_parse_symbol(st.p, 40, &one, &used));
    ads_symbols empty = {0};
    free(why);
    why = NULL;
    CHECK(!ads_parse_symbols(st.p, 40, &empty, &why) && why);
    free(why);
    why = NULL;
    ads_buf_free(&st);

    /* datatypes: a structure with a nested array member, an enum, an alias */
    ads_buf subs[4] = {{0}};
    ads_dt_entry(&subs[0], "speed", "REAL", 4, 0, ADST_REAL32, NULL, 0, NULL, 0);
    ads_dt_entry(&subs[1], "running", "BOOL", 1, 4, ADST_BIT, NULL, 0, NULL, 0);
    ads_dt_entry(&subs[2], "count", "INT", 2, 6, ADST_INT16, NULL, 0, NULL, 0);
    ads_dt_entry(&subs[3], "pos", "ARRAY [1..2] OF INT", 4, 8, ADST_INT16, (ads_tdim[]){{1, 2}}, 1, NULL, 0);
    ads_buf dt = {0};
    ads_dt_entry(&dt, "ST_Motor", "", 12, 0, ADST_BIGTYPE, NULL, 0, subs, 4);
    ads_dt_entry(&dt, "E_Mode", "INT", 2, 0, ADST_INT16, NULL, 0, NULL, 0);
    ads_dt_entry(&dt, "T_Speed", "LREAL", 8, 0, ADST_REAL64, NULL, 0, NULL, 0);
    for (int i = 0; i < 4; i++) ads_buf_free(&subs[i]);
    ads_dtypes types = {0};
    CHECK(ads_parse_dtypes(dt.p, dt.n, &types, &why) && types.n == 3);
    const ads_dtype *motor = ads_dtypes_find(&types, "st_motor");
    CHECK(motor && motor->nsub == 4 && !strcmp(motor->sub[3].name, "pos") && motor->sub[3].ndims == 1 &&
          motor->sub[3].dims[0].lower == 1 && motor->sub[3].offs == 8);
    ads_buf_free(&dt);

    /* datatypes from a hostile PLC: an array whose inner dimension is 0 (every element
     * "fits" in no bytes), and zero-size structures that fan out 64 ways per level. Both
     * must fail or stay small instead of building millions of JSON nodes (fuzz_ads OOM). */
    {
        ads_buf h = {0};
        ads_dt_entry(&h, "T_Zero", "INT", 0, 0, ADST_INT16, (ads_tdim[]){{0, 0x7FFFFFFF}, {0, 0}}, 2, NULL, 0);
        const char *names[4] = {"ST_L0", "ST_L1", "ST_L2", "ST_L3"};
        for (int l = 3; l >= 0; l--) {
            ads_buf ms[64] = {{0}};
            for (int i = 0; i < 64; i++) {
                char mn[8];
                snprintf(mn, sizeof mn, "m%d", i);
                if (l == 3) ads_dt_entry(&ms[i], mn, "BYTE", 1, 0, ADST_UINT8, NULL, 0, NULL, 0);
                else ads_dt_entry(&ms[i], mn, names[l + 1], 0, 0, ADST_BIGTYPE, NULL, 0, NULL, 0);
            }
            ads_dt_entry(&h, names[l], "", l ? 0 : 1, 0, ADST_BIGTYPE, NULL, 0, ms, 64);
            for (int i = 0; i < 64; i++) ads_buf_free(&ms[i]);
        }
        ads_dtypes ht = {0};
        CHECK(ads_parse_dtypes(h.p, h.n, &ht, &why));
        free(why);
        why = NULL;
        uint8_t v16[16] = {0};
        char *dw = NULL;
        cJSON *j = ads_decode(&ht, "T_Zero", ADST_INT16, v16, sizeof v16, &dw);
        CHECK(!j && dw);
        free(dw);
        dw = NULL;
        j = ads_decode(&ht, "ST_L0", ADST_BIGTYPE, v16, 1, &dw);
        int nodes = 0;
        for (cJSON *a1 = j ? j->child : NULL; a1; a1 = a1->next)
            for (cJSON *a2 = a1->child; a2; a2 = a2->next) nodes++;
        CHECK(nodes < 1000);
        cJSON_Delete(j);
        free(dw);
        ads_dtypes_free(&ht);
        ads_buf_free(&h);
    }

    /* types: elementary names, strings, arrays; the tag datatype of each */
    uint32_t len = 0;
    CHECK(ads_base_parse("STRING(20)", &len) == ADS_T_STRING && len == 20 && ads_base_size(ADS_T_STRING, len) == 21);
    CHECK(ads_base_parse("WSTRING", &len) == ADS_T_WSTRING && len == 80 && ads_base_size(ADS_T_WSTRING, 80) == 162);
    CHECK(ads_base_parse("TIME_OF_DAY", &len) == ADS_T_TOD && ads_base_parse("ST_Motor", &len) == ADS_T_NONE);
    CHECK(ads_base_of_adst(ADST_INT32, 4) == ADS_T_DINT && ads_base_of_adst(ADST_BIT, 1) == ADS_T_BOOL);
    ads_dim dims[6];
    uint16_t nd = 0;
    char *elem = NULL;
    CHECK(ads_parse_array_type("ARRAY [1..3,-1..0] OF INT", dims, &nd, 6, &elem) && nd == 2 && dims[0].lower == 1 &&
          dims[0].count == 3 && dims[1].lower == -1 && dims[1].count == 2 && !strcmp(elem, "INT"));
    free(elem);
    elem = NULL;
    CHECK(!ads_parse_array_type("ARRAY [3..1] OF INT", dims, &nd, 6, &elem) && !ads_parse_array_type("INT", dims, &nd, 6, &elem));
    free(elem);
    ads_typeinfo ti = ads_type_info(&types, "REAL", ADST_REAL32, 4);
    CHECK(!strcmp(ti.datatype, "float") && ti.numeric && ti.writable);
    ti = ads_type_info(&types, "E_Mode", ADST_INT16, 2);
    CHECK(!strcmp(ti.datatype, "int16") && ti.integral && ti.writable);
    ti = ads_type_info(&types, "T_Speed", ADST_REAL64, 8);
    CHECK(!strcmp(ti.datatype, "double"));
    ti = ads_type_info(&types, "ST_Motor", ADST_BIGTYPE, 12);
    CHECK(!strcmp(ti.datatype, "json") && !ti.writable);
    ti = ads_type_info(&types, "DT", ADST_UINT32, 4);
    CHECK(!strcmp(ti.datatype, "datetime"));
    ti = ads_type_info(&types, "TIME", ADST_UINT32, 4);
    CHECK(!strcmp(ti.datatype, "uint32") && ti.numeric);

    /* decode */
    uint8_t mb[12] = {0, 0, 0x48, 0x41, 1, 0, 0xF9, 0xFF, 1, 0, 2, 0}; /* 12.5, true, -7, [1,2] */
    CHECK(ads_json_is(ads_decode(&types, "ST_Motor", ADST_BIGTYPE, mb, 12, NULL),
                      "{\"speed\":12.5,\"running\":true,\"count\":-7,\"pos\":[1,2]}"));
    char *dwhy = NULL;
    CHECK(!ads_decode(&types, "ST_Motor", ADST_BIGTYPE, mb, 11, &dwhy) && dwhy);
    free(dwhy);
    float grid[6] = {0, 1, 2, 10, 11, 12};
    CHECK(ads_json_is(ads_decode(&types, "ARRAY [0..1,0..2] OF REAL", ADST_REAL32, (uint8_t *)grid, 24, NULL),
                      "[[0,1,2],[10,11,12]]"));
    CHECK(ads_json_is(ads_decode(&types, "STRING(10)", ADST_STRING, (const uint8_t *)"Gr\xFC\xDF" "e\0xxxxx", 11, NULL),
                      "\"Grüße\""));
    CHECK(ads_json_is(ads_decode(&types, "WSTRING(4)", ADST_WSTRING, (const uint8_t *)"\xAC\x20\x61\0\0\0\0\0\0\0", 10, NULL),
                      "\"€a\""));
    CHECK(ads_json_is(ads_decode(&types, "LINT", ADST_INT64, (const uint8_t *)"\0\x0e\xfa\xd5\xfe\xff\xff\xff", 8, NULL),
                      "-5000000000"));
    CHECK(ads_json_is(ads_decode(&types, "DT", ADST_UINT32, (const uint8_t *)"\x7a\x8a\xe0\x65", 4, NULL),
                      "\"2024-02-29T13:45:30.000Z\""));
    CHECK(ads_json_is(ads_decode(&types, "LTIME", ADST_UINT64, (const uint8_t *)"\x40\x42\x0f\0\0\0\0\0", 8, NULL), "1"));

    /* encode: range checks, strings, enums; structures are refused */
    uint8_t out[16] = {0};
    char *ewhy = NULL;
    cJSON *v = cJSON_CreateNumber(-300);
    CHECK(ads_encode(&types, "INT", ADST_INT16, 2, v, out, &ewhy) && hex_is(out, 2, "d4fe"));
    cJSON_SetNumberValue(v, 40000);
    CHECK(!ads_encode(&types, "INT", ADST_INT16, 2, v, out, &ewhy) && ewhy && strstr(ewhy, "range"));
    free(ewhy);
    ewhy = NULL;
    cJSON_SetNumberValue(v, 1.5);
    CHECK(!ads_encode(&types, "DINT", ADST_INT32, 4, v, out, &ewhy));
    free(ewhy);
    ewhy = NULL;
    cJSON_SetNumberValue(v, 3);
    CHECK(ads_encode(&types, "E_Mode", ADST_INT16, 2, v, out, &ewhy) && hex_is(out, 2, "0300"));
    CHECK(!ads_encode(&types, "ST_Motor", ADST_BIGTYPE, 12, v, out, &ewhy));
    free(ewhy);
    ewhy = NULL;
    cJSON_Delete(v);
    v = cJSON_CreateString("Grüße");
    memset(out, 0xEE, sizeof out);
    CHECK(ads_encode(&types, "STRING(10)", ADST_STRING, 11, v, out, &ewhy) && hex_is(out, 11, "4772fcdf650000000000" "00"));
    cJSON_Delete(v);
    v = cJSON_CreateString("this is too long");
    CHECK(!ads_encode(&types, "STRING(10)", ADST_STRING, 11, v, out, &ewhy));
    free(ewhy);
    ewhy = NULL;
    cJSON_Delete(v);
    v = cJSON_CreateString("€a");
    CHECK(ads_encode(&types, "WSTRING(4)", ADST_WSTRING, 10, v, out, &ewhy) && hex_is(out, 10, "ac206100000000000000"));
    cJSON_Delete(v);
    v = cJSON_CreateTrue();
    CHECK(ads_encode(&types, "BOOL", ADST_BIT, 1, v, out, &ewhy) && out[0] == 1);
    cJSON_Delete(v);
    ads_dtypes_free(&types);
    ads_symbols_free(&syms);

    /* addresses */
    ads_addr a;
    CHECK(ads_parse_address(" GVL.grid[1, 2] ", &a, &why) && !a.raw && !strcmp(a.name, "GVL.grid[1, 2]"));
    ads_addr_free(&a);
    CHECK(ads_parse_address("ig=0x4020,io=16:LREAL", &a, &why) && a.raw && a.ig == 0x4020 && a.io == 16 && a.size == 8);
    ads_addr_free(&a);
    CHECK(ads_parse_address("ig=16416,io=0:STRING(20)", &a, &why) && a.raw && a.size == 21);
    ads_addr_free(&a);
    const char *badaddr[] = {"", "MAIN..x", "MAIN.", ".", "GVL.a[", "GVL.a[1,]", "GVL.a[x]", "ig=1:INT", "ig=x,io=0:INT",
                             "ig=1,io=0:ST_Motor", "ig=1,io=0", NULL};
    for (int i = 0; badaddr[i]; i++) {
        why = NULL;
        bool ok = ads_parse_address(badaddr[i], &a, &why);
        if (ok) {
            fprintf(stderr, "  accepted %s\n", badaddr[i]);
            ads_addr_free(&a);
        }
        CHECK(!ok && why);
        free(why);
    }
    why = NULL;
    ads_path path;
    CHECK(ads_path_parse("GVL.motors[2].pos[1]", &path, &why) && path.n == 3 && !strcmp(path.p[1].name, "motors") &&
          path.p[1].nidx == 1 && path.p[1].idx[0] == 2 && path.p[2].nidx == 1 && path.p[2].idx[0] == 1);
    ads_path_free(&path);
    CHECK(ads_path_parse(".TC2global", &path, &why) && path.n >= 1);
    ads_path_free(&path);

    /* notifications: one stamp with two samples */
    uint8_t nb2[64];
    size_t nn = 0;
    uint64_t ft = (uint64_t)(1709214330000LL + 11644473600000LL) * 10000;
    uint32_t u;
    u = 0; memcpy(nb2 + nn, &u, 4); nn += 4; /* the length, set below */
    u = 1; memcpy(nb2 + nn, &u, 4); nn += 4; /* stamps */
    memcpy(nb2 + nn, &ft, 8); nn += 8;
    u = 2; memcpy(nb2 + nn, &u, 4); nn += 4;
    u = 11; memcpy(nb2 + nn, &u, 4); nn += 4;
    u = 4; memcpy(nb2 + nn, &u, 4); nn += 4;
    u = 77; memcpy(nb2 + nn, &u, 4); nn += 4;
    u = 12; memcpy(nb2 + nn, &u, 4); nn += 4;
    u = 1; memcpy(nb2 + nn, &u, 4); nn += 4;
    nb2[nn++] = 1;
    u = (uint32_t)(nn - 4);
    memcpy(nb2, &u, 4); /* the length: what follows it */
    struct {
        int n;
        int64_t ts;
        uint32_t h[2];
    } seen = {0};
    CHECK(ads_parse_notification(nb2, nn, (ads_sample_cb)ads_test_sample, &seen) && seen.n == 2 &&
          seen.ts == 1709214330000LL && seen.h[0] == 11 && seen.h[1] == 12);
    CHECK(!ads_parse_notification(nb2, nn - 1, (ads_sample_cb)ads_test_sample, &seen));
    memset(nb2, 0, 4); /* a length of 0 */
    CHECK(!ads_parse_notification(nb2, nn, (ads_sample_cb)ads_test_sample, &seen));
    CHECK(ads_filetime_ms(ft) == 1709214330000LL);
    ads_addnote_req(&q, 0x4020, 4, 4, ADS_TRANS_ONCHANGE, 0, 100);
    CHECK(q.n == 40 && ads_u32(q.p + 12) == ADS_TRANS_ONCHANGE && ads_u32(q.p + 20) == 1000000);
    ads_buf_free(&q);

    /* route registration */
    ads_netid ours;
    ads_netid_parse("192.168.0.9.1.1", &ours);
    ads_route_req(&q, 99, &ours, "gw", "192.168.0.9", "Administrator", "1", true);
    CHECK(q.n > 24 && !memcmp(q.p, "\x03\x66\x14\x71", 4) && ads_u32(q.p + 4) == 99 && ads_u32(q.p + 8) == 6 &&
          ads_u32(q.p + 20) == 6);
    ads_buf_free(&q);
    uint8_t rr[32] = {0x03, 0x66, 0x14, 0x71, 99, 0, 0, 0, 6, 0, 0, 0x80};
    rr[20] = 1;                         /* one tag */
    rr[24] = 1, rr[26] = 4, rr[28] = 4; /* error 4 */
    uint32_t code = 0;
    CHECK(ads_route_reply(rr, sizeof rr, 99, &code) && code == 4);
    CHECK(!ads_route_reply(rr, sizeof rr, 98, &code) && !ads_route_reply(rr, 20, 99, &code));
}

int main(void) {
    RUN(test_ads);
    TEST_MAIN_END();
}
