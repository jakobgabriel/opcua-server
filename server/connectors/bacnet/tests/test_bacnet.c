/* Unit tests of the bacnet connector: addresses, values and frames. */
#define _GNU_SOURCE
#include <cJSON.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bacnet.h"
#include "gw_err.h"
#include "gw_test.h"
#include "gw_util.h"

/* ------------------------------------------------------------------ BACnet */

static bool bn_ok(const char *address, bn_addr *a) {
    char *why = NULL;
    bool ok = bn_parse_address(address, a, &why);
    free(why);
    return ok;
}

/* the JSON of the decoded values, or "<bad: why>" */
static char *bn_dec(const char *address, const uint8_t *p, size_t n) {
    bn_addr a;
    if (!bn_ok(address, &a)) return strdup("<invalid>");
    char *why = NULL;
    cJSON *j = bn_decode_values(p, n, &a, &why);
    char *s = j ? cJSON_PrintUnformatted(j) : gw_printf("<bad: %s>", why);
    cJSON_Delete(j);
    free(why);
    return s;
}

#define BN_DEC(addr, want, ...)                                                 \
    do {                                                                        \
        const uint8_t b_[] = {__VA_ARGS__};                                     \
        char *s_ = bn_dec(addr, b_, sizeof b_);                                 \
        CHECKM(!strncmp(s_, want, strlen(want)), "%s: %s, want %s", addr, s_, want); \
        free(s_);                                                               \
    } while (0)

/* the encoded request equals the bytes */
#define BN_BYTES(w, ...)                                                        \
    do {                                                                        \
        const uint8_t b_[] = {__VA_ARGS__};                                     \
        CHECKM(!(w).overflow && (w).len == sizeof b_ && !memcmp((w).b, b_, sizeof b_), "request bytes (%zu)", (w).len); \
    } while (0)

static void test_bacnet(void) {
    bn_addr a;
    /* addresses */
    CHECK(bn_ok("analog-input:3", &a) && a.type == 0 && a.instance == 3 && a.property == 85 && a.index == BN_NO_INDEX);
    CHECK(bn_ok("AV:12", &a) && a.type == 2 && a.instance == 12);
    CHECK(bn_ok("device:1234.object-name", &a) && a.type == 8 && a.property == 77);
    CHECK(bn_ok("msv:2.state-text[1]", &a) && a.type == 19 && a.property == 110 && a.index == 1);
    CHECK(bn_ok("130:1.512", &a) && a.type == 130 && a.property == 512);
    CHECK(bn_ok("ai:4194303", &a) && !bn_ok("ai:4194304", &a) && !bn_ok("1024:1", &a));
    CHECK(!bn_ok("ai", &a) && !bn_ok("ai:", &a) && !bn_ok("foo:1", &a) && !bn_ok("ai:1.foo", &a));
    CHECK(!bn_ok("ai:1[", &a) && !bn_ok("ai:1[x]", &a) && !bn_ok("ai:1[2]x", &a) && !bn_ok("", &a) && !bn_ok("ai:-1", &a));
    char *t = bn_object_text(2, 7);
    CHECK_STR(t, "analog-value:7");
    free(t);
    t = bn_object_text(130, 1);
    CHECK_STR(t, "130:1");
    free(t);
    /* what is written, and how */
    CHECK(bn_ok("av:1", &a) && bn_write_type(&a) == BN_W_REAL);
    CHECK(bn_ok("bo:1", &a) && bn_write_type(&a) == BN_W_BOOL_ENUM);
    CHECK(bn_ok("msv:1", &a) && bn_write_type(&a) == BN_W_UNSIGNED);
    CHECK(bn_ok("integer-value:1", &a) && bn_write_type(&a) == BN_W_SIGNED);
    CHECK(bn_ok("ai:1", &a) && bn_write_type(&a) == BN_W_NONE && strstr(bn_why_readonly(&a), "input"));
    CHECK(bn_ok("ai:1.object-name", &a) && bn_write_type(&a) == BN_W_STRING);
    CHECK(bn_ok("ai:1.out-of-service", &a) && bn_write_type(&a) == BN_W_BOOL);
    CHECK(bn_ok("ai:1.units", &a) && bn_write_type(&a) == BN_W_NONE);
    CHECK(bn_ok("msv:1.state-text[1]", &a) && bn_write_type(&a) == BN_W_NONE);

    /* tags: extended numbers and lengths, never past the end */
    bn_tag tg;
    CHECK(bn_tag_read((const uint8_t[]){0xF9, 0x20, 0x05}, 3, &tg) && tg.num == 32 && tg.ctx && tg.len == 1 && tg.hdr == 2);
    uint8_t big[260] = {0x75, 0xFE, 0x01, 0x00};
    CHECK(bn_tag_read(big, sizeof big, &tg) && tg.len == 256 && tg.hdr == 4);
    CHECK(!bn_tag_read(big, 259, &tg));
    CHECK(!bn_tag_read((const uint8_t[]){0x75, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}, 6, &tg)); /* 4 GiB claimed */
    CHECK(!bn_tag_read((const uint8_t[]){0x75}, 1, &tg) && !bn_tag_read((const uint8_t[]){0xF9}, 1, &tg));
    CHECK(!bn_tag_read((const uint8_t[]){0x46}, 1, &tg)); /* lvt 6 on an application tag */
    CHECK(bn_tag_read((const uint8_t[]){0x11}, 1, &tg) && !tg.ctx && tg.num == 1 && tg.lvt == 1 && tg.len == 0);
    size_t inner, total;
    CHECK(bn_constructed((const uint8_t[]){0x21, 0x01, 0x0E, 0x0F, 0x3F}, 5, 3, &inner, &total) && inner == 4 && total == 5);
    CHECK(!bn_constructed((const uint8_t[]){0x21, 0x01, 0x4F}, 3, 3, &inner, &total));
    CHECK(!bn_constructed((const uint8_t[]){0x21, 0x01}, 2, 3, &inner, &total));

    /* values */
    BN_DEC("ai:0", "21.5", 0x44, 0x41, 0xAC, 0x00, 0x00);
    BN_DEC("bv:0", "true", 0x91, 0x01);
    BN_DEC("av:0.event-state", "1", 0x91, 0x01);
    BN_DEC("msv:0", "2", 0x21, 0x02);
    BN_DEC("integer-value:0", "-5", 0x31, 0xFB);
    BN_DEC("integer-value:0", "-200", 0x32, 0xFF, 0x38);
    BN_DEC("large-analog-value:0", "1.5", 0x55, 0x08, 0x3F, 0xF8, 0, 0, 0, 0, 0, 0);
    BN_DEC("ai:0.object-name", "\"Line 2\"", 0x75, 0x07, 0x00, 'L', 'i', 'n', 'e', ' ', '2');
    BN_DEC("ai:0.object-name", "\"\xC3\xA9" "A\"", 0x73, 0x05, 0xE9, 'A');
    BN_DEC("ai:0.object-name", "\"A\xC3\xA9\"", 0x75, 0x05, 0x04, 0x00, 'A', 0x00, 0xE9);
    BN_DEC("ai:0.object-name", "<bad: the device sends a character set", 0x72, 0x03, 'A');
    BN_DEC("ai:0.object-name", "<bad: a UCS-2", 0x72, 0x04, 'A');
    BN_DEC("ai:0.status-flags", "[true,false,true,false]", 0x82, 0x04, 0xA0);
    BN_DEC("ai:0.status-flags", "<bad", 0x82, 0x08, 0xA0);
    BN_DEC("device:1.local-date", "\"2026-12-16\"", 0xA4, 126, 12, 16, 3);
    BN_DEC("device:1.local-date", "\"*-*-*\"", 0xA4, 0xFF, 0xFF, 0xFF, 0xFF);
    BN_DEC("device:1.local-time", "\"10:30:00.00\"", 0xB4, 10, 30, 0, 0);
    BN_DEC("device:1.object-list[1]", "\"analog-value:1\"", 0xC4, 0x00, 0x80, 0x00, 0x01);
    BN_DEC("device:1.object-list", "[\"device:1\",\"32:1\"]", 0xC4, 0x02, 0x00, 0x00, 0x01, 0xC4, 0x08, 0x00, 0x00, 0x01);
    BN_DEC("ai:0", "<bad: the device reports a value that is not a number", 0x44, 0x7F, 0xC0, 0x00, 0x00);
    BN_DEC("msv:0.state-text", "[\"Off\",\"Low\"]", 0x74, 0x00, 'O', 'f', 'f', 0x74, 0x00, 'L', 'o', 'w');
    BN_DEC("msv:0.state-text", "[]");
    BN_DEC("av:0.priority-array", "[null,2]", 0x00, 0x21, 0x02);
    BN_DEC("av:0", "null", 0x00);
    BN_DEC("av:0", "<bad: the device sent a malformed value (application tag 0", 0x01, 0x00);
    BN_DEC("av:0.description", "<bad: the device sent no value");
    BN_DEC("ai:0.units", "[[1],2]", 0x0E, 0x21, 0x01, 0x0F, 0x21, 0x02);
    BN_DEC("ai:0.units", "<bad: the property holds a context-tagged", 0x09, 0x01);
    BN_DEC("ai:0", "<bad: the device sent a malformed", 0x44, 0x41, 0xAC);
    BN_DEC("ai:0", "<bad: the device sent a reserved", 0xD1, 0x00);
    BN_DEC("ai:0", "<bad: the device sent a malformed", 0x0E, 0x21, 0x01);
    BN_DEC("ai:0", "<bad: the device sent a malformed value (application tag 2", 0x20);
    BN_DEC("ai:0", "<bad: the device sent a malformed value (application tag 2", 0x25, 0x09, 1, 2, 3, 4, 5, 6, 7, 8, 9);

    /* requests */
    uint8_t buf[256];
    bn_buf w = {buf, sizeof buf, 0, false};
    bn_ok("ai:3", &a);
    bn_req_read_property(&w, &a);
    BN_BYTES(w, 0x0C, 0, 0, 0, 3, 0x19, 0x55);
    w.len = 0;
    bn_ok("msv:2.state-text[1]", &a);
    bn_req_read_property(&w, &a);
    BN_BYTES(w, 0x0C, 0x04, 0xC0, 0, 2, 0x19, 0x6E, 0x29, 0x01);
    bn_addr l0, l1, l2;
    bn_ok("ai:0", &l0), bn_ok("ai:0.status-flags", &l1), bn_ok("av:1", &l2);
    const bn_addr *list[] = {&l0, &l1, &l2};
    w.len = 0;
    bn_req_rpm(&w, list, 3);
    BN_BYTES(w, 0x0C, 0, 0, 0, 0, 0x1E, 0x09, 0x55, 0x09, 0x6F, 0x1F, 0x0C, 0x00, 0x80, 0, 1, 0x1E, 0x09, 0x55, 0x1F);
    char *why = NULL;
    cJSON *v = cJSON_CreateNumber(33.5);
    w.len = 0;
    CHECK(bn_req_write_property(&w, &l2, v, 8, &why));
    BN_BYTES(w, 0x0C, 0x00, 0x80, 0, 1, 0x19, 0x55, 0x3E, 0x44, 0x42, 0x06, 0, 0, 0x3F, 0x49, 0x08);
    cJSON_Delete(v);
    bn_ok("bv:2", &a);
    v = cJSON_CreateTrue();
    w.len = 0;
    CHECK(bn_req_write_property(&w, &a, v, 16, &why));
    BN_BYTES(w, 0x0C, 0x01, 0x40, 0, 2, 0x19, 0x55, 0x3E, 0x91, 0x01, 0x3F, 0x49, 0x10);
    cJSON_Delete(v);
    w.len = 0;
    CHECK(bn_req_write_property(&w, &l2, NULL, 16, &why)); /* relinquish */
    BN_BYTES(w, 0x0C, 0x00, 0x80, 0, 1, 0x19, 0x55, 0x3E, 0x00, 0x3F, 0x49, 0x10);
    bn_ok("av:3.object-name", &a);
    v = cJSON_CreateString("AB");
    w.len = 0;
    CHECK(bn_req_write_property(&w, &a, v, 8, &why)); /* no priority off present-value */
    BN_BYTES(w, 0x0C, 0x00, 0x80, 0, 3, 0x19, 0x4D, 0x3E, 0x73, 0x00, 'A', 'B', 0x3F);
    CHECK(!bn_req_write_property(&w, &a, NULL, 8, &why) && strstr(why, "present-value"));
    free(why);
    cJSON_Delete(v);
    /* value checks */
    struct {
        const char *addr, *json;
        bool ok;
    } wc[] = {{"av:1", "1e39", false},    {"av:1", "\"x\"", false}, {"bv:1", "2", false},  {"bv:1", "1", true},
              {"msv:1", "0", false},      {"msv:1", "1.5", false},  {"msv:1", "3", true},  {"integer-value:1", "-2147483649", false},
              {"integer-value:1", "-7", true}, {"ai:1.out-of-service", "1", false}, {"ai:1", "1", false}};
    for (size_t i = 0; i < sizeof wc / sizeof *wc; i++) {
        bn_ok(wc[i].addr, &a);
        v = cJSON_Parse(wc[i].json);
        w.len = 0;
        bool ok = bn_encode_value(&w, &a, v, &why);
        CHECKM(ok == wc[i].ok, "write %s = %s: %s", wc[i].addr, wc[i].json, why ? why : "ok");
        free(why);
        cJSON_Delete(v);
    }
    uint8_t tiny[4];
    bn_buf tw = {tiny, sizeof tiny, 0, false};
    bn_ok("av:1", &l2);
    v = cJSON_CreateNumber(1);
    CHECK(!bn_req_write_property(&tw, &l2, v, 16, &why) && tw.overflow); /* never past the buffer */
    free(why);
    cJSON_Delete(v);
    w.len = 0;
    bn_req_who_is(&w, 1234);
    BN_BYTES(w, 0x10, 0x08, 0x0A, 0x04, 0xD2, 0x1A, 0x04, 0xD2);

    /* frames */
    uint8_t fr[64];
    const uint8_t whois[] = {0x10, 0x08};
    size_t fn = bn_frame(fr, sizeof fr, NULL, false, false, whois, 2);
    CHECK(fn == 8 && !memcmp(fr, (const uint8_t[]){0x81, 0x0A, 0, 8, 1, 0, 0x10, 0x08}, 8));
    bn_route rt = {.routed = true, .dnet = 5, .dlen = 1, .dadr = {0x0A}};
    const uint8_t rq[] = {0x00, 0x05, 0x07, 0x0C};
    fn = bn_frame(fr, sizeof fr, &rt, true, false, rq, 4);
    CHECK(fn == 15 && !memcmp(fr, (const uint8_t[]){0x81, 0x0A, 0, 15, 1, 0x24, 0, 5, 1, 0x0A, 0xFF, 0, 5, 7, 0x0C}, 15));
    CHECK(!bn_frame(fr, 10, &rt, true, false, rq, 4));
    const uint8_t *ap;
    size_t an;
    const uint8_t routed[] = {0x81, 0x0A, 0, 13, 1, 0x08, 0, 5, 1, 0x0A, 0x20, 0x07, 0x0F};
    CHECK(bn_parse_frame(routed, sizeof routed, &ap, &an) && an == 3 && ap[0] == 0x20);
    const uint8_t fwd[] = {0x81, 0x04, 0, 15, 192, 168, 0, 1, 0xBA, 0xC0, 1, 0, 0x20, 0x07, 0x0F};
    CHECK(bn_parse_frame(fwd, sizeof fwd, &ap, &an) && an == 3);
    CHECK(!bn_parse_frame(routed, 12, &ap, &an));                                                       /* shorter than BVLC says */
    CHECK(!bn_parse_frame((const uint8_t[]){0x81, 0x0A, 0, 7, 1, 0x80, 0x01}, 7, &ap, &an));            /* network message */
    CHECK(!bn_parse_frame((const uint8_t[]){0x81, 0x0A, 0, 9, 1, 0x08, 0, 5, 9}, 9, &ap, &an));          /* SADR past the end */
    CHECK(!bn_parse_frame((const uint8_t[]){0x81, 0x00, 0, 6, 0, 0}, 6, &ap, &an));                     /* BVLC result */
    CHECK(!bn_parse_frame((const uint8_t[]){0x82, 0x0A, 0, 6, 1, 0}, 6, &ap, &an));

    /* answers */
    bn_apdu p;
    CHECK(bn_parse_apdu((const uint8_t[]){0x50, 7, 0x0C, 0x91, 0x01, 0x91, 0x1F}, 7, &p) && p.type == BN_PDU_ERROR &&
          p.invoke == 7 && p.err_class == 1 && p.err_code == 31);
    char eb[96];
    CHECK(strstr(bn_error_text(p.err_class, p.err_code, eb, sizeof eb), "unknown object"));
    CHECK(strstr(bn_error_text(9, 999, eb, sizeof eb), "unknown error 999"));
    CHECK(bn_parse_apdu((const uint8_t[]){0x50, 7, 0x0C}, 3, &p) && p.err_class == 0xFFFFFFFF);
    CHECK(bn_parse_apdu((const uint8_t[]){0x60, 7, 9}, 3, &p) && p.type == BN_PDU_REJECT && p.reason == 9 &&
          !strcmp(bn_reject_text(p.reason), "unrecognized service"));
    CHECK(bn_parse_apdu((const uint8_t[]){0x71, 7, 4}, 3, &p) && p.type == BN_PDU_ABORT &&
          !strcmp(bn_abort_text(p.reason), "segmentation not supported") && !strcmp(bn_abort_text(200), "an unknown reason"));
    CHECK(bn_parse_apdu((const uint8_t[]){0x38, 7, 0, 1, 0x0C, 0x0C}, 6, &p) && p.segmented && p.service == 0x0C);
    CHECK(!bn_parse_apdu((const uint8_t[]){0x38, 7}, 2, &p) && !bn_parse_apdu((const uint8_t[]){0x20}, 1, &p));
    CHECK(!bn_parse_apdu((const uint8_t[]){0xF0, 0}, 2, &p));
    const uint8_t rpack[] = {0x30, 7, 0x0C, 0x0C, 0, 0, 0, 3, 0x19, 0x55, 0x3E, 0x44, 0x41, 0xAC, 0, 0, 0x3F};
    CHECK(bn_parse_apdu(rpack, sizeof rpack, &p) && p.type == BN_PDU_COMPLEX_ACK);
    bn_ok("ai:3", &a);
    v = bn_read_property_ack(&p, &a, &why);
    CHECK(cJSON_IsNumber(v) && v->valuedouble == 21.5);
    cJSON_Delete(v);
    bn_ok("ai:4", &a);
    CHECK(!bn_read_property_ack(&p, &a, &why) && strstr(why, "different property"));
    free(why);
    bn_ok("ai:3", &a);
    p.len -= 1; /* no closing tag */
    CHECK(!bn_read_property_ack(&p, &a, &why) && strstr(why, "malformed"));
    free(why);
    const uint8_t rpm[] = {0x30, 7,    0x0E, 0x0C, 0,    0,    0, 0,    0x1E, 0x29, 0x55, 0x4E, 0x44, 0x41, 0xAC,
                           0,    0,    0x4F, 0x29, 0x6F, 0x4E, 0x82, 0x04, 0x40, 0x4F, 0x29, 0x1C, 0x5E, 0x91, 0x02,
                           0x91, 0x20, 0x5F, 0x1F};
    CHECK(bn_parse_apdu(rpm, sizeof rpm, &p));
    bn_result res[4];
    size_t got;
    CHECK(bn_rpm_ack(&p, res, 4, &got, &why) && got == 3);
    CHECK(res[0].a.property == 85 && !res[0].error && res[0].vlen == 5 && res[1].a.property == 111);
    CHECK(res[2].error && res[2].err_class == 2 && res[2].err_code == 32 && res[2].a.property == 28);
    CHECK(!bn_rpm_ack(&p, res, 2, &got, &why) && strstr(why, "more results"));
    free(why);
    for (size_t cut = 1; cut < p.len; cut++) { /* every truncation is refused, never read past */
        bn_apdu q = p;
        q.len = cut;
        bool ok = bn_rpm_ack(&q, res, 4, &got, &why);
        free(why);
        why = NULL;
        if (ok) CHECKM(false, "a truncated RPM answer (%zu bytes) was accepted", cut);
    }
    uint32_t dev, maxa;
    uint16_t ven;
    const uint8_t iam[] = {0x10, 0x00, 0xC4, 0x02, 0x00, 0x04, 0xD2, 0x22, 0x05, 0xC4, 0x91, 0x03, 0x22, 0x03, 0xE7};
    CHECK(bn_parse_i_am(iam, sizeof iam, &dev, &maxa, &ven) && dev == 1234 && maxa == 1476 && ven == 999);
    CHECK(!bn_parse_i_am(iam, sizeof iam - 1, &dev, &maxa, &ven) && !bn_parse_i_am(whois, 2, &dev, &maxa, &ven));
    CHECK(!strcmp(bn_system_status_name(4), "non-operational") && !strcmp(bn_system_status_name(77), "an unknown state"));
}

int main(void) {
    RUN(test_bacnet);
    TEST_MAIN_END();
}
