#define _DEFAULT_SOURCE
/* Unit tests for the gateway foundation: utilities, values, coercion, schema, loop. */
#include <cJSON.h>
#include <math.h>
#include <unistd.h>

#include <glob.h>
#include <stdlib.h>

#include "gw_config.h"
#include "gw_err.h"
#include "gw_loop.h"
#include "gw_schema.h"
#include "gw_util.h"
#include "gw_value.h"
#include "gw_test.h"

static void test_timestamps(void) {
    char b[32];
    int64_t ms;
    CHECK_STR(gw_ts_format(1765447200000, b), "2025-12-11T10:00:00.000Z");
    CHECK(gw_ts_parse_str("2025-12-11T10:00:00Z", &ms) && ms == 1765447200000);
    CHECK(gw_ts_parse_str("2025-12-11T11:00:00.250+01:00", &ms) && ms == 1765447200250);
    CHECK(gw_ts_parse_str("2025-12-11", &ms) && ms == 1765411200000);
    CHECK(!gw_ts_parse_str("yesterday", &ms));
    cJSON *n = cJSON_CreateNumber(1765447200);
    CHECK(gw_ts_parse(n, &ms) && ms == 1765447200000);
    cJSON_SetNumberValue(n, 1765447200123.0);
    CHECK(gw_ts_parse(n, &ms) && ms == 1765447200123);
    cJSON_Delete(n);
}

static void test_strings_and_json(void) {
    gw_strv v = gw_split("a//b/", '/', true);
    CHECK(v.n == 2);
    char *j = gw_join(&v, ".");
    CHECK_STR(j, "a.b");
    free(j);
    gw_strv_free(&v);
    cJSON *doc = cJSON_Parse("{\"a\":{\"b/c\":[1,2,{\"d\":true}]},\"~\":5}");
    CHECK(gw_json_pointer(doc, "") == doc);
    CHECK(gw_json_pointer(doc, "/") == doc);
    CHECK(cJSON_IsTrue(gw_json_pointer(doc, "/a/b~1c/2/d")));
    CHECK(gw_json_pointer(doc, "/~0")->valuedouble == 5);
    CHECK(gw_json_pointer(doc, "/a/b~1c/x") == NULL);
    CHECK(gw_json_pointer(doc, "/a/b~1c/9") == NULL);
    CHECK(gw_json_pointer(doc, "a") == NULL);
    cJSON_Delete(doc);
}

static void test_matching(void) {
    CHECK(gw_glob("Line1/*", "Line1/a/b"));
    CHECK(!gw_glob("Line1/?", "Line1/ab"));
    CHECK(gw_topic_match("a/+/c", "a/b/c"));
    CHECK(!gw_topic_match("a/+/c", "a/b/d"));
    CHECK(gw_topic_match("a/#", "a"));
    CHECK(gw_topic_match("a/#", "a/b/c"));
    CHECK(gw_topic_match("#", "x/y"));
    CHECK(!gw_topic_match("#", "$SYS/x"));
    CHECK(gw_topic_match("a/b", "a/b"));
    char *r = gw_topic_wildcard_rest("plant/+/x/#", "plant/l1/x/y/z");
    CHECK_STR(r, "l1/y/z");
    free(r);
    cJSON *inc = cJSON_Parse("[\"Line1/*\"]"), *exc = cJSON_Parse("[\"*/Debug\"]");
    CHECK(gw_selected("Line1/Speed", inc, exc));
    CHECK(!gw_selected("Line1/Debug", inc, exc));
    CHECK(!gw_selected("Line2/Speed", inc, exc));
    CHECK(gw_selected("Line2/Speed", NULL, exc));
    cJSON_Delete(inc);
    cJSON_Delete(exc);
}

static void test_hashing(void) {
    char hex[65];
    gw_sha256_hex("", hex);
    CHECK_STR(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    gw_sha256_hex("abc", hex);
    CHECK_STR(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    gw_sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", hex);
    CHECK_STR(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    char *e = gw_base64_encode((const uint8_t *)"\x00\x01", 2, false);
    CHECK_STR(e, "AAE=");
    size_t n;
    uint8_t *d = gw_base64_decode(e, &n, false);
    CHECK(d && n == 2 && d[1] == 1);
    free(d);
    free(e);
    CHECK(gw_base64_decode("@@", &n, false) == NULL);
    e = gw_base64_encode((const uint8_t *)"t249", 4, true);
    d = gw_base64_decode(e, &n, true);
    CHECK(d && n == 4 && !memcmp(d, "t249", 4));
    free(d);
    free(e);
    CHECK(gw_consttime_eq("abc", "abc") && !gw_consttime_eq("abc", "abd") && !gw_consttime_eq("ab", "abc"));
    CHECK(gw_is_uuid("12345678-1234-5678-1234-567812345678") && !gw_is_uuid("nope"));
}

static bool coerces_to(const char *dt, const char *in, const char *expected) {
    gw_datatype t;
    if (!gw_datatype_parse(dt, &t)) return false;
    cJSON *v = cJSON_Parse(in), *exp = cJSON_Parse(expected);
    gw_err err = {0};
    cJSON *out = gw_coerce(v, t, &err);
    bool ok = out && gw_json_equal(out, exp);
    if (!ok) {
        char *s = gw_json_print(out);
        fprintf(stderr, "  coerce(%s, %s) = %s (%s)\n", in, dt, s, err.message ? err.message : "");
        free(s);
    }
    cJSON_Delete(v);
    cJSON_Delete(exp);
    cJSON_Delete(out);
    gw_err_clear(&err);
    return ok;
}

static bool rejects(const char *dt, const char *in) {
    gw_datatype t;
    if (!gw_datatype_parse(dt, &t)) return false;
    cJSON *v = cJSON_Parse(in);
    gw_err err = {0};
    cJSON *out = gw_coerce(v, t, &err);
    bool ok = !out && gw_str_eq(err.code, "type_mismatch") && err.status == 422;
    cJSON_Delete(v);
    cJSON_Delete(out);
    gw_err_clear(&err);
    return ok;
}

static void test_coercion(void) {
    CHECK(coerces_to("int32", "4.0", "4"));
    CHECK(coerces_to("int16", "\"7\"", "7"));
    CHECK(coerces_to("uint8", "255", "255"));
    CHECK(coerces_to("float", "3", "3.0"));
    CHECK(coerces_to("bool", "\"true\"", "true"));
    CHECK(coerces_to("bool", "0", "false"));
    CHECK(coerces_to("string", "5", "\"5\""));
    CHECK(coerces_to("int16[]", "[1, \"2\", 3.0]", "[1,2,3]"));
    CHECK(coerces_to("guid", "\"12345678-1234-5678-1234-567812345678\"", "\"12345678-1234-5678-1234-567812345678\""));
    CHECK(coerces_to("guid", "\"{12345678-1234-5678-1234-56781234567A}\"", "\"12345678-1234-5678-1234-56781234567a\""));
    CHECK(coerces_to("datetime", "1765447200000", "\"2025-12-11T10:00:00.000Z\""));
    CHECK(coerces_to("json", "{\"a\":[1]}", "{\"a\":[1]}"));
    CHECK(coerces_to("bytes", "\"AAE=\"", "\"AAE=\""));
    CHECK(coerces_to("double", "\"12.5\"", "12.5"));
    CHECK(coerces_to("int64", "\" 1_000 \"", "1000"));
    CHECK(coerces_to("int32", "\"1e3\"", "1000"));
    CHECK(coerces_to("double", "null", "null"));
    CHECK(rejects("int32", "4.5"));
    CHECK(rejects("uint8", "256"));
    CHECK(rejects("int8", "-129"));
    CHECK(rejects("int32", "true"));
    CHECK(rejects("bool", "2"));
    CHECK(rejects("double", "\"x\""));
    CHECK(rejects("int16[]", "5"));
    CHECK(rejects("guid", "\"nope\""));
    CHECK(rejects("bytes", "\"@@\""));
    CHECK(rejects("string", "{\"a\":1}"));
    CHECK(rejects("int32", "\"abc\""));
    gw_datatype t;
    CHECK(!gw_datatype_parse("decimal", &t) && !gw_datatype_parse("[]", &t) && gw_datatype_parse("json[]", &t));
    cJSON *v = cJSON_Parse("[true, 3, 3.5, \"s\", {}]");
    CHECK(gw_infer_datatype(cJSON_GetArrayItem(v, 0)).scalar == GW_DT_BOOL);
    CHECK(gw_infer_datatype(cJSON_GetArrayItem(v, 1)).scalar == GW_DT_INT64);
    CHECK(gw_infer_datatype(cJSON_GetArrayItem(v, 2)).scalar == GW_DT_DOUBLE);
    CHECK(gw_infer_datatype(cJSON_GetArrayItem(v, 3)).scalar == GW_DT_STRING);
    CHECK(gw_infer_datatype(cJSON_GetArrayItem(v, 4)).scalar == GW_DT_JSON);
    cJSON_Delete(v);
}

static void test_envelope(void) {
    gw_value v;
    gw_err err = {0};
    CHECK(gw_value_from_json(cJSON_Parse("{\"value\":3,\"quality\":\"bad\",\"timestamp\":\"2025-12-11T10:00:00Z\"}"), &v,
                             &err));
    CHECK(v.value->valuedouble == 3 && v.quality == GW_Q_BAD && v.source_ts == 1765447200000);
    gw_value_stamp(&v);
    CHECK(v.server_ts > 0 && v.source_ts == 1765447200000);
    cJSON *j = gw_value_to_json(&v);
    CHECK_STR(gw_json_str(j, "source_ts", NULL), "2025-12-11T10:00:00.000Z");
    CHECK_STR(gw_json_str(j, "quality", NULL), "bad");
    CHECK(!cJSON_GetObjectItem(j, "status_detail"));
    cJSON_Delete(j);
    gw_value_clear(&v);
    CHECK(!gw_value_from_json(cJSON_Parse("{\"value\":3,\"quality\":\"meh\"}"), &v, &err));
    CHECK(!gw_value_from_json(cJSON_Parse("{\"value\":3,\"timestamp\":\"later\"}"), &v, &err));
    gw_err_clear(&err);
    CHECK(gw_value_from_json(cJSON_Parse("{\"v\":3}"), &v, &err) && cJSON_IsObject(v.value) && v.quality == GW_Q_GOOD);
    gw_value_clear(&v);
    gw_err e2 = {0};
    gw_fail_ptr(&e2, "invalid_name", 422, "/name", "invalid tag name", "bad %s", "name");
    cJSON *p = gw_err_problem(&e2);
    CHECK_STR(gw_json_str(p, "type", NULL), "https://github.com/jakobgabriel/opcua-server/blob/main/docs/rest-api.md#invalid_name");
    CHECK(gw_json_num(p, "status", 0) == 422);
    CHECK_STR(gw_json_str(cJSON_GetArrayItem(cJSON_GetObjectItem(p, "errors"), 0), "pointer", NULL), "/name");
    cJSON_Delete(p);
    gw_err_clear(&e2);
}

static int count_errors(const char *schema, const char *inst, const char *first_ptr) {
    cJSON *s = cJSON_Parse(schema), *i = cJSON_Parse(inst);
    cJSON *errs = gw_schema_validate(s, s, i, "");
    int n = cJSON_GetArraySize(errs);
    if (first_ptr && n > 0) {
        const char *p = gw_json_str(cJSON_GetArrayItem(errs, 0), "pointer", "");
        if (strcmp(p, first_ptr) != 0) {
            fprintf(stderr, "  first pointer %s, expected %s\n", p, first_ptr);
            n = -1;
        }
    }
    cJSON_Delete(s);
    cJSON_Delete(i);
    cJSON_Delete(errs);
    return n;
}

static void test_schema(void) {
    const char *s = "{\"type\":\"object\",\"additionalProperties\":false,\"required\":[\"id\",\"kind\"],"
                    "\"properties\":{\"id\":{\"type\":\"string\",\"pattern\":\"^[a-z0-9][a-z0-9\\\\-_]{0,62}$\"},"
                    "\"kind\":{\"enum\":[\"a\",\"b\"]},\"n\":{\"type\":\"integer\",\"minimum\":1},"
                    "\"list\":{\"type\":\"array\",\"minItems\":1,\"items\":{\"$ref\":\"#/$defs/x\"}}},"
                    "\"$defs\":{\"x\":{\"type\":\"string\",\"minLength\":1}},"
                    "\"if\":{\"properties\":{\"kind\":{\"const\":\"b\"}}},\"then\":{\"required\":[\"n\"]}}";
    CHECK(count_errors(s, "{\"id\":\"ok-1_x\",\"kind\":\"a\"}", NULL) == 0);
    CHECK(count_errors(s, "{\"kind\":\"a\"}", "/id") == 1);
    CHECK(count_errors(s, "{}", "/id") == 3); /* "if" holds vacuously, so "then" requires n */
    CHECK(count_errors(s, "{\"id\":\"Bad\",\"kind\":\"a\"}", "/id") == 1);
    CHECK(count_errors(s, "{\"id\":\"a\\\\b\",\"kind\":\"a\"}", "/id") == 1);
    CHECK(count_errors(s, "{\"id\":\"a\",\"kind\":\"c\"}", "/kind") == 1);
    CHECK(count_errors(s, "{\"id\":\"a\",\"kind\":\"b\"}", "/n") == 1);
    CHECK(count_errors(s, "{\"id\":\"a\",\"kind\":\"b\",\"n\":0}", "/n") == 1);
    CHECK(count_errors(s, "{\"id\":\"a\",\"kind\":\"b\",\"n\":1.5}", "/n") == 1);
    CHECK(count_errors(s, "{\"id\":\"a\",\"kind\":\"a\",\"x\":1}", "") == 1);
    CHECK(count_errors(s, "{\"id\":\"a\",\"kind\":\"a\",\"list\":[]}", "/list") == 1);
    CHECK(count_errors(s, "{\"id\":\"a\",\"kind\":\"a\",\"list\":[\"\"]}", "/list/0") == 1);
    CHECK(count_errors("{\"oneOf\":[{\"type\":\"string\"},{\"type\":\"integer\"}]}", "1", NULL) == 0);
    CHECK(count_errors("{\"oneOf\":[{\"type\":\"number\"},{\"type\":\"integer\"}]}", "1", "") == 1);
    CHECK(count_errors("{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"integer\"}]}", "true", "") == 1);

    cJSON *sch = cJSON_Parse("{\"properties\":{\"password\":{\"type\":\"string\",\"x-secret\":true},"
                             "\"tls\":{\"type\":\"object\",\"properties\":{\"key\":{\"x-secret\":true}}},"
                             "\"user\":{\"type\":\"string\"}}}");
    cJSON *cfg = cJSON_Parse("{\"password\":\"p\",\"tls\":{\"key\":\"k\"},\"user\":\"u\"}");
    cJSON *masked = gw_schema_mask_secrets(cfg, sch);
    CHECK_STR(gw_json_str(masked, "password", NULL), "***");
    CHECK_STR(gw_json_str(cJSON_GetObjectItem(masked, "tls"), "key", NULL), "***");
    CHECK_STR(gw_json_str(masked, "user", NULL), "u");
    cJSON *merged = gw_schema_merge_secrets(masked, cfg, sch);
    CHECK(gw_json_equal(merged, cfg));
    cJSON *vals = gw_schema_secret_values(cfg, sch);
    CHECK(cJSON_GetArraySize(vals) == 2);
    cJSON_Delete(sch);
    cJSON_Delete(cfg);
    cJSON_Delete(masked);
    cJSON_Delete(merged);
    cJSON_Delete(vals);
}

static int g_count;
static void incr(void *arg) { __atomic_add_fetch((int *)arg, 1, __ATOMIC_SEQ_CST); }
static uint64_t g_self;
static gw_loop *g_loop;
static void self_cancel(void *arg) {
    if (++*(int *)arg == 3) gw_loop_cancel(g_loop, g_self);
}

static void test_loop(void) {
    gw_loop *l = gw_loop_new();
    g_loop = l;
    CHECK(gw_loop_start(l));
    for (int i = 0; i < 100; i++) gw_loop_post(l, incr, &g_count);
    gw_loop_call(l, incr, &g_count);
    CHECK(g_count == 101);
    int ticks = 0, oneshot = 0, cancelled = 0;
    g_self = gw_loop_timer(l, 5, 5, self_cancel, &ticks, NULL);
    gw_loop_timer(l, 10, 0, incr, &oneshot, NULL);
    uint64_t c = gw_loop_timer(l, 200, 0, incr, &cancelled, NULL);
    gw_loop_cancel(l, c);
    usleep(120 * 1000);
    CHECK(ticks == 3);
    CHECK(oneshot == 1);
    CHECK(cancelled == 0);
    gw_loop_free(l);
}

static int validate_file(const char *path, const cJSON *schema) {
    cJSON *doc = NULL;
    gw_err err = {0};
    if (!gw_config_load_file(path, &doc, &err)) {
        fprintf(stderr, "  %s: %s\n", path, err.message);
        gw_err_clear(&err);
        return -1;
    }
    cJSON *errs = schema ? gw_schema_validate(schema, schema, doc, "") : gw_config_validate(doc);
    int n = cJSON_GetArraySize(errs);
    if (n) {
        char *s = gw_json_print(errs);
        fprintf(stderr, "  %s: %s\n", path, s);
        free(s);
    }
    cJSON_Delete(errs);
    cJSON_Delete(doc);
    return n;
}

static void test_repo_configs_validate(void) {
    glob_t g;
    CHECK(glob(SOURCE_ROOT "/config/*.json", 0, NULL, &g) == 0 && g.gl_pathc >= 3);
    for (size_t i = 0; i < g.gl_pathc; i++) CHECK(validate_file(g.gl_pathv[i], NULL) == 0);
    globfree(&g);
    CHECK(glob(SOURCE_ROOT "/examples/bridges/*.json", 0, NULL, &g) == 0 && g.gl_pathc >= 4);
    for (size_t i = 0; i < g.gl_pathc; i++) CHECK(validate_file(g.gl_pathv[i], gw_bridge_schema()) == 0);
    globfree(&g);
    CHECK(cJSON_GetArraySize(gw_connector_kind_docs()) == 5);
    CHECK(gw_connector_kind_doc("websocket") != NULL);
    CHECK(strstr(gw_openapi_json(), "/api/v1/tags") != NULL);
}

static void test_config_parse(void) {
    setenv("GW_TEST_TOKEN", "s3cret", 1);
    cJSON *doc = cJSON_Parse("{\"hub\":{\"listen\":\"127.0.0.1:9000\",\"server\":{\"write_batch_ms\":7},"
                             "\"auth\":{\"tokens\":[{\"name\":\"a\",\"role\":\"admin\",\"token_env\":\"GW_TEST_TOKEN\"},"
                             "{\"name\":\"v\",\"role\":\"viewer\",\"token\":\"abc\"}]},"
                             "\"connectors\":[{\"id\":\"b1\",\"kind\":\"mqtt\",\"config\":{}}]},"
                             "\"historizing\":{\"enabled\":true}}");
    gw_config c;
    gw_err err = {0};
    CHECK(!gw_config_parse(doc, NULL, &c, &err));
    CHECK_STR(err.code, "invalid_config");
    CHECK_STR(gw_json_str(cJSON_GetArrayItem(err.errors, 0), "pointer", NULL), "/hub/connectors/0/config/broker_url");
    gw_err_clear(&err);
    cJSON_ReplaceItemInObject(cJSON_GetArrayItem(cJSON_GetObjectItem(cJSON_GetObjectItem(doc, "hub"), "connectors"), 0),
                              "config", cJSON_Parse("{\"broker_url\":\"mqtt://localhost:1883\"}"));
    CHECK(gw_config_parse(doc, "x.json", &c, &err));
    CHECK_STR(c.host, "127.0.0.1");
    CHECK(c.port == 9000 && c.write_batch_ms == 7 && c.historizing && c.ntokens == 2);
    char hex[65];
    gw_sha256_hex("s3cret", hex);
    CHECK_STR(c.tokens[0].sha256, hex);
    CHECK(c.tokens[0].role == GW_ROLE_ADMIN && c.tokens[1].role == GW_ROLE_VIEWER);
    gw_config_clear(&c);
    unsetenv("GW_TEST_TOKEN");
    CHECK(!gw_config_parse(doc, NULL, &c, &err));
    CHECK_STR(gw_json_str(cJSON_GetArrayItem(err.errors, 0), "pointer", NULL), "/hub/auth/tokens/0/token_env");
    gw_err_clear(&err);
    cJSON_Delete(doc);
    doc = cJSON_Parse("{\"hub\":{\"connectors\":[{\"id\":\"w\",\"kind\":\"websocket\",\"config\":{\"mode\":\"server\"}},"
                      "{\"id\":\"w2\",\"kind\":\"websocket\",\"config\":{}},{\"id\":\"z\",\"kind\":\"zz\"}]}}");
    cJSON *errs = gw_config_validate(doc);
    CHECK(cJSON_GetArraySize(errs) == 3);
    CHECK_STR(gw_json_str(cJSON_GetArrayItem(errs, 0), "pointer", NULL), "/hub/connectors/0/config/inbound_token");
    CHECK_STR(gw_json_str(cJSON_GetArrayItem(errs, 1), "pointer", NULL), "/hub/connectors/1/config/url");
    CHECK_STR(gw_json_str(cJSON_GetArrayItem(errs, 2), "pointer", NULL), "/hub/connectors/2/kind");
    cJSON_Delete(errs);
    cJSON_Delete(doc);
}

int main(void) {
    RUN(test_repo_configs_validate);
    RUN(test_config_parse);
    RUN(test_timestamps);
    RUN(test_strings_and_json);
    RUN(test_matching);
    RUN(test_hashing);
    RUN(test_coercion);
    RUN(test_envelope);
    RUN(test_schema);
    RUN(test_loop);
    TEST_MAIN_END();
}
