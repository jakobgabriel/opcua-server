#define _DEFAULT_SOURCE
/* Unit tests for the gateway foundation: utilities, values, coercion, schema, loop. */
#include <cJSON.h>
#include <math.h>
#include <unistd.h>

#include <glob.h>
#include <stdlib.h>

#include "gw_nodesets.h"
#include "gw_cfgsrc.h"
#include "gw_config.h"
#include "gw_err.h"
#include "gw_conn.h"
#include "gw_loop.h"
#include "gw_modbus.h"
#include "gw_s7.h"
#include "gw_schema.h"
#include "gw_sp_codec.h"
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
    CHECK(glob(SOURCE_ROOT "/deploy/kubernetes/*/config.json", 0, NULL, &g) == 0);
    CHECK(glob(SOURCE_ROOT "/deploy/kubernetes/overlays/*/config.json", GLOB_APPEND, NULL, &g) == 0 && g.gl_pathc >= 3);
    for (size_t i = 0; i < g.gl_pathc; i++) CHECK(validate_file(g.gl_pathv[i], NULL) == 0);
    globfree(&g);
    CHECK(glob(SOURCE_ROOT "/examples/bridges/*.json", 0, NULL, &g) == 0 && g.gl_pathc >= 6);
    for (size_t i = 0; i < g.gl_pathc; i++) CHECK(validate_file(g.gl_pathv[i], gw_bridge_schema()) == 0);
    globfree(&g);
    /* the shipped conf.d layers, over every base config they can be combined with */
    static const char *const layer_dirs[] = {SOURCE_ROOT "/compose/conf.d",
                                             SOURCE_ROOT "/deploy/kubernetes/components/config-overrides"};
    CHECK(glob(SOURCE_ROOT "/config/*.json", 0, NULL, &g) == 0);
    CHECK(glob(SOURCE_ROOT "/deploy/kubernetes/overlays/*/config.json", GLOB_APPEND, NULL, &g) == 0);
    for (size_t d = 0; d < sizeof layer_dirs / sizeof *layer_dirs; d++)
        for (size_t i = 0; i < g.gl_pathc; i++) {
            gw_cfgsrc src = {0};
            gw_err err = {0};
            gw_strv_push(&src.files, g.gl_pathv[i]);
            src.files_required = true;
            src.dir = layer_dirs[d];
            cJSON *eff = gw_cfgsrc_build(&src, &err);
            cJSON *errs = eff ? gw_config_validate(eff) : NULL;
            bool ok = eff && cJSON_GetArraySize(errs) == 0;
            if (!ok) fprintf(stderr, "  %s + %s: %s\n", g.gl_pathv[i], layer_dirs[d], err.message ? err.message : "invalid");
            CHECK(ok);
            cJSON_Delete(errs);
            cJSON_Delete(eff);
            gw_err_clear(&err);
            gw_strv_free(&src.files);
        }
    globfree(&g);
    CHECK(cJSON_GetArraySize(gw_connector_kind_docs()) == 7);
    CHECK(gw_connector_kind_doc("websocket") != NULL);
    CHECK(strstr(gw_openapi_json(), "/api/v1/tags") != NULL);
}

/* Every ```json block after "<!-- example: name -->" (a bridge) or "<!-- config: name -->" (a whole
 * config file) in the Markdown files of docs/ validates. */
static void test_docs_examples_validate(void) {
    glob_t g;
    int examples = 0;
    CHECK(glob(SOURCE_ROOT "/docs/*.md", 0, NULL, &g) == 0);
    CHECK(glob(SOURCE_ROOT "/docs/*/*.md", GLOB_APPEND, NULL, &g) == 0);
    for (size_t i = 0; i < g.gl_pathc; i++) {
        FILE *f = fopen(g.gl_pathv[i], "r");
        char line[4096];
        int kind = 0; /* 1 bridge, 2 config */
        bool in_block = false;
        gw_sb sb = {0};
        while (f && fgets(line, sizeof line, f)) {
            if (!in_block) {
                if (strstr(line, "<!-- example:")) kind = 1;
                else if (strstr(line, "<!-- config:")) kind = 2;
                else if (kind && !strncmp(line, "```json", 7)) in_block = true;
                else if (kind && line[0] != '\n') kind = 0;
                continue;
            }
            if (strncmp(line, "```", 3)) {
                gw_sb_add(&sb, line);
                continue;
            }
            char *text = gw_sb_take(&sb);
            cJSON *doc = cJSON_Parse(text);
            cJSON *errs = !doc ? NULL : kind == 1 ? gw_schema_validate(gw_bridge_schema(), gw_bridge_schema(), doc, "")
                                                  : gw_config_validate(doc);
            bool ok = doc && cJSON_GetArraySize(errs) == 0;
            if (!ok) {
                char *e = errs ? gw_json_print(errs) : strdup("not JSON");
                fprintf(stderr, "  %s: example invalid: %s\n%s\n", g.gl_pathv[i], e, text);
                free(e);
            }
            CHECK(ok);
            examples++;
            cJSON_Delete(errs);
            cJSON_Delete(doc);
            free(text);
            in_block = false;
            kind = 0;
        }
        gw_sb_free(&sb);
        if (f) fclose(f);
    }
    globfree(&g);
    CHECK(examples >= 10);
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

/* Merge `over` (JSON text) into `base` (JSON text) and compare with `want`. */
static bool merged_is(const char *base, const char *over, const char *want) {
    cJSON *b = cJSON_Parse(base), *o = cJSON_Parse(over), *w = cJSON_Parse(want);
    cJSON *m = gw_cfg_merge(b, o);
    bool eq = gw_json_equal(m, w);
    if (!eq) {
        char *got = gw_json_print(m);
        fprintf(stderr, "    merged: %s\n    want:   %s\n", got, want);
        free(got);
    }
    cJSON_Delete(m);
    cJSON_Delete(o);
    cJSON_Delete(w);
    return eq;
}

static bool set_is(const char *base, const char *path, const char *sep, const char *value, const char *want) {
    cJSON *d = cJSON_Parse(base), *w = cJSON_Parse(want);
    gw_err err = {0};
    bool ok = gw_cfg_set(d, path, sep, gw_cfg_parse_value(value), &err);
    bool eq = ok && gw_json_equal(d, w);
    if (!eq) {
        char *got = gw_json_print(d);
        fprintf(stderr, "    set %s=%s: %s (%s)\n    want: %s\n", path, value, got, err.message ? err.message : "",
                want);
        free(got);
    }
    gw_err_clear(&err);
    cJSON_Delete(d);
    cJSON_Delete(w);
    return eq;
}

static void test_config_layering(void) {
    /* objects merge, null deletes */
    CHECK(merged_is("{\"a\":{\"x\":1,\"y\":2},\"b\":1}", "{\"a\":{\"y\":3,\"z\":4},\"b\":null}",
                    "{\"a\":{\"x\":1,\"y\":3,\"z\":4}}"));
    /* plain arrays replace; empty arrays replace */
    CHECK(merged_is("{\"p\":[\"None\"]}", "{\"p\":[\"Basic256Sha256\"]}", "{\"p\":[\"Basic256Sha256\"]}"));
    CHECK(merged_is("{\"t\":[{\"name\":\"a\"}]}", "{\"t\":[]}", "{\"t\":[]}"));
    /* keyed arrays merge by identity, append, delete */
    CHECK(merged_is("{\"c\":[{\"id\":\"a\",\"x\":1},{\"id\":\"b\",\"x\":1}]}",
                    "{\"c\":[{\"id\":\"b\",\"x\":2},{\"id\":\"n\",\"x\":3},{\"id\":\"a\",\"$delete\":true}]}",
                    "{\"c\":[{\"id\":\"b\",\"x\":2},{\"id\":\"n\",\"x\":3}]}"));
    CHECK(merged_is("{\"u\":[{\"user\":\"a\",\"password\":\"1\"}]}", "{\"u\":[{\"user\":\"a\",\"password\":\"2\"}]}",
                    "{\"u\":[{\"user\":\"a\",\"password\":\"2\"}]}"));
    /* $replace replaces a keyed array; directives disappear from new content */
    CHECK(merged_is("{\"c\":[{\"id\":\"a\"}]}", "{\"c\":{\"$replace\":[{\"id\":\"z\"}]}}", "{\"c\":[{\"id\":\"z\"}]}"));
    CHECK(merged_is("{}", "{\"c\":[{\"id\":\"a\",\"$delete\":true},{\"id\":\"b\",\"o\":{\"k\":null}}]}",
                    "{\"c\":[{\"id\":\"b\",\"o\":{}}]}"));
    /* mixed arrays (not all keyed) replace */
    CHECK(merged_is("{\"c\":[{\"id\":\"a\"},1]}", "{\"c\":[{\"id\":\"b\"}]}", "{\"c\":[{\"id\":\"b\"}]}"));

    /* typed values */
    cJSON *v = gw_cfg_parse_value("4841");
    CHECK(cJSON_IsNumber(v) && v->valueint == 4841);
    cJSON_Delete(v);
    v = gw_cfg_parse_value("mqtt://b:1883");
    CHECK(cJSON_IsString(v) && !strcmp(v->valuestring, "mqtt://b:1883"));
    cJSON_Delete(v);
    v = gw_cfg_parse_value("\"123\"");
    CHECK(cJSON_IsString(v) && !strcmp(v->valuestring, "123"));
    cJSON_Delete(v);

    /* paths: case-insensitive keys, created objects, identity, index, delete */
    CHECK(set_is("{\"endpoint\":{\"port\":4840}}", "ENDPOINT__PORT", "__", "4841", "{\"endpoint\":{\"port\":4841}}"));
    CHECK(set_is("{}", "log.level", ".", "debug", "{\"log\":{\"level\":\"debug\"}}"));
    CHECK(set_is("{\"hub\":{\"connectors\":[{\"id\":\"b1\",\"config\":{\"u\":\"x\"}}]}}",
                 "hub.connectors.b1.config.u", ".", "y",
                 "{\"hub\":{\"connectors\":[{\"id\":\"b1\",\"config\":{\"u\":\"y\"}}]}}"));
    CHECK(set_is("{\"auth\":{\"username_password\":[]}}", "auth.username_password.op.password", ".", "pw",
                 "{\"auth\":{\"username_password\":[{\"user\":\"op\",\"password\":\"pw\"}]}}"));
    CHECK(set_is("{\"s\":{\"policies\":[\"None\",\"Basic256\"]}}", "s.policies.1", ".", "Basic256Sha256",
                 "{\"s\":{\"policies\":[\"None\",\"Basic256Sha256\"]}}"));
    CHECK(set_is("{\"t\":[{\"name\":\"a\",\"x\":1}]}", "t.a", ".", "{\"y\":2}",
                 "{\"t\":[{\"name\":\"a\",\"x\":1,\"y\":2}]}"));
    CHECK(set_is("{\"t\":[{\"name\":\"a\"}],\"k\":1}", "t.a", ".", "null", "{\"t\":[],\"k\":1}"));
    CHECK(set_is("{\"k\":1}", "k", ".", "null", "{}"));
    cJSON *d = cJSON_Parse("{\"a\":1}");
    gw_err err = {0};
    CHECK(!gw_cfg_set(d, "a.b", ".", cJSON_CreateTrue(), &err));
    gw_err_clear(&err);
    CHECK(!gw_cfg_set(d, "x..y", ".", cJSON_CreateTrue(), &err));
    gw_err_clear(&err);
    cJSON_Delete(d);

    /* interpolation */
    setenv("GW_T_HOST", "mq", 1);
    unsetenv("GW_T_UNSET");
    d = cJSON_Parse("{\"a\":\"mqtt://${GW_T_HOST}:${GW_T_UNSET:-1883}\",\"b\":[\"$${literal}\"],\"n\":5}");
    CHECK(gw_cfg_interpolate(d, &err));
    CHECK_STR(gw_json_str(d, "a", NULL), "mqtt://mq:1883");
    CHECK_STR(cJSON_GetArrayItem(cJSON_GetObjectItem(d, "b"), 0)->valuestring, "${literal}");
    cJSON_Delete(d);
    d = cJSON_Parse("{\"x\":{\"y\":[\"ok\",\"${GW_T_UNSET}\"]}}");
    CHECK(!gw_cfg_interpolate(d, &err));
    CHECK(err.message && strstr(err.message, "GW_T_UNSET") && strstr(err.message, "/x/y/1"));
    gw_err_clear(&err);
    cJSON_Delete(d);
    unsetenv("GW_T_HOST");

    /* masking */
    d = cJSON_Parse("{\"auth\":{\"username_password\":[{\"user\":\"a\",\"password\":\"p\",\"password_env\":\"E\"}]},"
                    "\"hub\":{\"auth\":{\"tokens\":[{\"token\":\"t\"}]},\"connectors\":[{\"config\":"
                    "{\"inbound_token\":\"i\",\"auth\":{\"client_secret\":\"c\"}}}]}}");
    cJSON *m = gw_cfg_masked(d);
    char *txt = gw_json_print(m);
    CHECK(!strstr(txt, "\"p\"") && !strstr(txt, "\"t\"") && !strstr(txt, "\"i\"") && !strstr(txt, "\"c\""));
    CHECK(strstr(txt, "\"password_env\":\"E\"") && strstr(txt, "\"password\":\"***\""));
    free(txt);
    cJSON_Delete(m);
    cJSON_Delete(d);

    /* sources in order: files, directory (*.json only, name order), environment, --set */
    char *env[] = {"OPCUA__log__level=warning", "OPCUA__demo__events=false", "OTHER=1", NULL};
    gw_cfgsrc src = {0};
    gw_strv_push(&src.files, SOURCE_ROOT "/server/tests/fixtures/layering/base.json");
    src.files_required = true;
    src.dir = SOURCE_ROOT "/server/tests/fixtures/layering/conf.d";
    cJSON *eff = gw_cfgsrc_build(&src, &err);
    CHECK(eff && gw_json_num(cJSON_GetObjectItem(eff, "endpoint"), "port", 0) == 3);
    CHECK(eff && !strcmp(gw_json_str(cJSON_GetObjectItem(eff, "log"), "level", ""), "debug"));
    cJSON_Delete(eff);
    src.env = env;
    eff = gw_cfgsrc_build(&src, &err);
    CHECK(eff && !strcmp(gw_json_str(cJSON_GetObjectItem(eff, "log"), "level", ""), "warning"));
    CHECK(eff && cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetObjectItem(eff, "demo"), "events")));
    cJSON_Delete(eff);
    gw_strv_push(&src.sets, "log.level=error");
    eff = gw_cfgsrc_build(&src, &err);
    CHECK(eff && !strcmp(gw_json_str(cJSON_GetObjectItem(eff, "log"), "level", ""), "error"));
    cJSON_Delete(eff);
    gw_strv_free(&src.sets);
    gw_strv_push(&src.sets, "no-equals-sign");
    CHECK(gw_cfgsrc_build(&src, &err) == NULL);
    gw_err_clear(&err);
    gw_strv_free(&src.sets);
    /* an unreadable explicit file fails; the default file may be absent */
    gw_strv_free(&src.files);
    gw_strv_push(&src.files, "/nonexistent/config.json");
    src.dir = NULL;
    src.env = NULL;
    CHECK(gw_cfgsrc_build(&src, &err) == NULL);
    gw_err_clear(&err);
    src.files_required = false;
    eff = gw_cfgsrc_build(&src, &err);
    CHECK(eff && cJSON_GetArraySize(eff) == 0);
    cJSON_Delete(eff);
    src.dir = "/nonexistent/conf.d";
    CHECK(gw_cfgsrc_build(&src, &err) == NULL);
    gw_err_clear(&err);
    gw_strv_free(&src.files);
}

static int sp_lookup_int8(void *ctx, const char *name, bool has_alias, uint64_t alias) {
    (void)ctx;
    (void)name;
    return has_alias && alias == 1 ? GW_SP_INT8 : -1;
}

static gw_sp_metric *sp_find(gw_sp_payload *p, const char *name) {
    for (size_t i = 0; i < p->n; i++)
        if (p->m[i].name && !strcmp(p->m[i].name, name)) return &p->m[i];
    return NULL;
}

static void test_sparkplug_codec(void) {
    CHECK(gw_sp_type_code("Int32") == GW_SP_INT32);
    CHECK(gw_sp_type_code("Nope") == -1);
    CHECK_STR(gw_sp_tag_datatype(GW_SP_BOOLEANARRAY), "bool[]");
    CHECK(gw_sp_unsupported(GW_SP_FILE) && !gw_sp_unsupported(GW_SP_TEMPLATE));
    bool lossy;
    gw_datatype dt = {GW_DT_JSON, false};
    CHECK(gw_sp_type_for_tag(dt, &lossy) == GW_SP_STRING && lossy);
    dt = (gw_datatype){GW_DT_INT16, true};
    CHECK(gw_sp_type_for_tag(dt, &lossy) == GW_SP_INT16ARRAY && !lossy);
    CHECK(gw_sp_check_id("a/b") != NULL && gw_sp_check_id("") != NULL && gw_sp_check_id("Line1") == NULL);

    /* round trip of every value shape */
    cJSON *doc = cJSON_Parse("{\"i8\":-5,\"i32\":-100000,\"i64\":-9000000000,\"u32\":4000000000,\"f\":1.5,"
                             "\"d\":2.25,\"b\":true,\"s\":\"hi\",\"dt\":\"2025-12-11T10:00:00Z\",\"by\":\"AAEC\","
                             "\"ba\":[true,false,true,true,false,false,false,false,true],"
                             "\"sa\":[\"a\",\"\",\"c\"],\"ia\":[-1,2,-300],\"da\":[0.5,-1.25],"
                             "\"ds\":{\"columns\":[\"x\",\"y\"],\"types\":[\"Int32\",\"String\"],"
                             "\"rows\":[[1,\"a\"],[-2,\"b\"]]},\"tp\":{\"speed\":3,\"name\":\"m\"}}");
    struct { const char *k; int t; } spec[] = {
        {"i8", GW_SP_INT8}, {"i32", GW_SP_INT32}, {"i64", GW_SP_INT64}, {"u32", GW_SP_UINT32},
        {"f", GW_SP_FLOAT}, {"d", GW_SP_DOUBLE}, {"b", GW_SP_BOOLEAN}, {"s", GW_SP_STRING},
        {"dt", GW_SP_DATETIME}, {"by", GW_SP_BYTES}, {"ba", GW_SP_BOOLEANARRAY}, {"sa", GW_SP_STRINGARRAY},
        {"ia", GW_SP_INT16ARRAY}, {"da", GW_SP_DOUBLEARRAY}, {"ds", GW_SP_DATASET}, {"tp", GW_SP_TEMPLATE},
    };
    size_t n = sizeof spec / sizeof *spec;
    gw_sp_out out[20];
    memset(out, 0, sizeof out);
    cJSON *props = cJSON_Parse("{\"Quality\":500,\"unit\":\"m/s\",\"lim\":1.5,\"big\":5000000000,\"ro\":true}");
    for (size_t i = 0; i < n; i++)
        out[i] = (gw_sp_out){.name = spec[i].k, .datatype = spec[i].t, .value = cJSON_GetObjectItem(doc, spec[i].k),
                             .has_alias = true, .alias = i + 1};
    out[0].properties = props;
    out[n] = (gw_sp_out){.name = "nul", .datatype = GW_SP_INT32, .value = NULL};
    size_t len = 0;
    char *why = NULL;
    uint8_t *bytes = gw_sp_encode(out, n + 1, 7, 1765447200000, &len, &why);
    CHECK(bytes != NULL);
    CHECK(gw_sp_peek_seq(bytes, len) == 7);
    gw_sp_payload p;
    CHECK(gw_sp_decode(bytes, len, NULL, NULL, &p));
    CHECK(p.n == n + 1 && p.seq == 7 && p.ts == 1765447200000);
    for (size_t i = 0; i < n; i++) {
        gw_sp_metric *m = sp_find(&p, spec[i].k);
        CHECK(m && m->datatype == spec[i].t && m->has_alias && m->alias == i + 1);
        if (!m) continue;
        cJSON *want = cJSON_GetObjectItem(doc, spec[i].k);
        if (spec[i].t == GW_SP_DATETIME) CHECK_STR(m->value->valuestring, "2025-12-11T10:00:00.000Z");
        else if (!cJSON_Compare(m->value, want, true)) {
            char *a = gw_json_print(m->value), *b = gw_json_print(want);
            fprintf(stderr, "  %s: got %s want %s\n", spec[i].k, a, b);
            free(a);
            free(b);
            CHECK(false);
        }
    }
    gw_sp_metric *m0 = sp_find(&p, "i8");
    CHECK(m0 && gw_sp_quality(m0->properties, "Quality") == GW_Q_UNCERTAIN);
    CHECK(m0 && cJSON_Compare(m0->properties, props, true));
    gw_value rec;
    gw_sp_metric_record(m0, "Quality", &rec);
    CHECK(rec.quality == GW_Q_UNCERTAIN && rec.source_ts == 1765447200000);
    gw_value_clear(&rec);
    gw_sp_metric *mn = sp_find(&p, "nul");
    CHECK(mn && mn->is_null && cJSON_IsNull(mn->value));
    gw_sp_payload_clear(&p);
    free(bytes);

    /* DATA without datatypes: typed by the lookup (by alias) */
    out[0] = (gw_sp_out){.datatype = GW_SP_INT8, .value = cJSON_GetObjectItem(doc, "i8"), .has_alias = true,
                         .alias = 1, .without_type = true};
    bytes = gw_sp_encode(out, 1, 8, 0, &len, &why);
    CHECK(gw_sp_decode(bytes, len, NULL, NULL, &p) && p.n == 1 && p.m[0].datatype == -1 && cJSON_IsNull(p.m[0].value));
    gw_sp_payload_clear(&p);
    CHECK(gw_sp_decode(bytes, len, sp_lookup_int8, NULL, &p) && p.n == 1 && p.m[0].value->valuedouble == -5);
    gw_sp_payload_clear(&p);
    free(bytes);

    /* errors */
    cJSON *bad = cJSON_CreateString("x");
    out[0] = (gw_sp_out){.name = "a", .datatype = GW_SP_INT32, .value = bad};
    CHECK(!gw_sp_encode(out, 1, -1, 0, &len, &why) && why && strstr(why, "integer"));
    free(why);
    cJSON_Delete(bad);
    CHECK(!gw_sp_decode("\xff\xff\xff", 3, NULL, NULL, &p));

    /* topics and STATE */
    gw_sp_topic t;
    CHECK(gw_sp_parse_topic("spBv1.0/G/DDATA/N/D", &t) && !strcmp(t.type, "DDATA") && !strcmp(t.device, "D"));
    gw_sp_topic_clear(&t);
    CHECK(gw_sp_parse_topic("spBv1.0/STATE/host1", &t) && !strcmp(t.host_id, "host1"));
    gw_sp_topic_clear(&t);
    CHECK(!gw_sp_parse_topic("spBv1.0/G/DDATA/N", &t));
    CHECK(!gw_sp_parse_topic("spBv1.0/G/NDATA/N/D", &t));
    CHECK(!gw_sp_parse_topic("other/G/NDATA/N", &t));
    char *ts = gw_sp_topic_str("NCMD", "G", "N", NULL);
    CHECK_STR(ts, "spBv1.0/G/NCMD/N");
    free(ts);
    char *st = gw_sp_state_payload(true, 42);
    cJSON *sd = cJSON_Parse(st);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(sd, "online")) && gw_json_num(sd, "timestamp", 0) == 42);
    cJSON_Delete(sd);
    free(st);
    cJSON_Delete(props);
    cJSON_Delete(doc);
}

/* Modbus addresses, byte orders and value ranges (the kind's pure parts). */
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

static void test_modbus(void) {
    mb_addr a;
    CHECK(mb_ok("1/hr/100", NULL, &a) && a.unit == 1 && a.table == MB_HR && a.offset == 100 && a.type == MB_U16);
    CHECK(mb_ok("3/coil/7", NULL, &a) && a.unit == 3 && a.table == MB_COIL && a.type == MB_BOOL && mb_count(&a) == 1);
    CHECK(mb_ok("1/hr/100:float32:cdab", NULL, &a) && a.type == MB_F32 && a.word_swap && !a.byte_swap && mb_count(&a) == 2);
    CHECK(mb_ok("ir/0:float64:dcba", NULL, &a) && a.unit == 1 && a.word_swap && a.byte_swap && mb_count(&a) == 4);
    CHECK(mb_ok("hr/5:string5", NULL, &a) && a.type == MB_STRING && a.strlen == 5 && mb_count(&a) == 3);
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
    const gw_conn_kind *k = gw_conn_kind_get("modbus");
    CHECK(k != NULL && k->read && k->write && !k->subscribe);
    if (!k) return;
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
    CHECK(doc && cJSON_GetArraySize(cJSON_GetObjectItem(doc, "capabilities")) == 2);
    /* the schema refuses unknown settings */
    cJSON *full = gw_conn_full_schema("modbus");
    cJSON *bad = cJSON_Parse("{\"mode\":\"tcp\",\"host\":\"h\",\"bogus\":1}");
    cJSON *verrs = gw_schema_validate(full, full, bad, "");
    CHECK(cJSON_GetArraySize(verrs) == 1);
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

/* ---- NodeSet2 scanner */

static void test_nodeset_scan(void) {
    const char *xml =
        "<?xml version=\"1.0\"?>\n<UANodeSet xmlns=\"http://opcfoundation.org/UA/2011/03/UANodeSet.xsd\">"
        "<!-- <UAObject NodeId=\"ns=1;i=999\"/> is a comment -->"
        "<NamespaceUris><Uri> urn:a </Uri><Uri>urn:b&amp;c</Uri></NamespaceUris>"
        "<Aliases><Alias Alias=\"HasComponent\">i=47</Alias></Aliases>"
        "<UAObject NodeId=\"ns=1;i=1\" BrowseName=\"1:Machine\"/>"
        "<UAObjectType NodeId=\"ns=2;s=Type &quot;X&quot;\" BrowseName=\"2:T\"></UAObjectType>"
        "<UAVariable NodeId=\"i=5000\" BrowseName=\"Ns0Extension\"/>"
        "<UAMethod\n  BrowseName='1:Start' NodeId='ns=1;i=7' ParentNodeId=\"ns=1;i=1\">"
        "<DisplayName Locale=\"en\"> Start &lt;now&gt; </DisplayName></UAMethod>"
        "<UAMethod NodeId=\"ns=2;i=8\" BrowseName=\"Stop\"/>"
        "</UANodeSet>";
    gw_err err = {0};
    cJSON *o = gw_nodeset_scan(xml, strlen(xml), &err);
    CHECK(o != NULL);
    const cJSON *ns = cJSON_GetObjectItem(o, "namespaces"), *nodes = cJSON_GetObjectItem(o, "nodes");
    CHECK(cJSON_GetArraySize(ns) == 2 && !strcmp(cJSON_GetArrayItem(ns, 0)->valuestring, "urn:a") &&
          !strcmp(cJSON_GetArrayItem(ns, 1)->valuestring, "urn:b&c"));
    CHECK(cJSON_GetArraySize(nodes) == 4);
    CHECK(!strcmp(cJSON_GetArrayItem(nodes, 0)->valuestring, "nsu=urn:a;i=1"));
    CHECK(!strcmp(cJSON_GetArrayItem(nodes, 1)->valuestring, "nsu=urn:b&c;s=Type \"X\""));
    CHECK(gw_json_num(o, "ns0_nodes", 0) == 1);
    const cJSON *ms = cJSON_GetObjectItem(o, "methods");
    CHECK(cJSON_GetArraySize(ms) == 2);
    const cJSON *m = cJSON_GetArrayItem(ms, 0);
    CHECK(!strcmp(gw_json_str(m, "node_id", ""), "nsu=urn:a;i=7"));
    CHECK(!strcmp(gw_json_str(m, "browse_name", ""), "Start"));
    CHECK(!strcmp(gw_json_str(m, "display_name", ""), "Start <now>"));
    CHECK(!strcmp(gw_json_str(m, "parent", ""), "nsu=urn:a;i=1"));
    CHECK(!strcmp(gw_json_str(cJSON_GetArrayItem(ms, 1), "browse_name", ""), "Stop"));
    CHECK(!cJSON_GetObjectItem(cJSON_GetArrayItem(ms, 1), "display_name"));
    cJSON_Delete(o);

    CHECK(!gw_nodeset_scan("<html/>", 7, &err) && !strcmp(err.code, "invalid_nodeset"));
    gw_err_clear(&err);
    const char *outside = "<UANodeSet><NamespaceUris><Uri>urn:a</Uri></NamespaceUris><UAObject NodeId=\"ns=2;i=1\"/></UANodeSet>";
    CHECK(!gw_nodeset_scan(outside, strlen(outside), &err) && err.status == 422);
    gw_err_clear(&err);
    const char *only0 = "<UANodeSet><UAObject NodeId=\"i=1\"/></UANodeSet>";
    CHECK(!gw_nodeset_scan(only0, strlen(only0), &err));
    gw_err_clear(&err);
    const char *trunc = "<UANodeSet><NamespaceUris><Uri>urn:a</Uri></NamespaceUris><UAObject NodeId=\"ns=1;i=1";
    CHECK(!gw_nodeset_scan(trunc, strlen(trunc), &err));
    gw_err_clear(&err);
}

/* Inputs the fuzzers (tests/fuzz) found that crashed or hit undefined behaviour. */
static void test_fuzz_regressions(void) {
    char b[32];
    /* out-of-range timestamps (epoch numbers from outside) clamp instead of overflowing */
    CHECK_STR(gw_ts_format(INT64_MIN, b), "0001-01-01T00:00:00.000Z");
    CHECK_STR(gw_ts_format(INT64_MAX, b), "9999-12-31T23:59:59.999Z");
    /* NaN doubles (Sparkplug, OPC UA) become JSON numbers without undefined casts and print as null */
    cJSON *nan_num = gw_json_float(NAN);
    CHECK(nan_num && nan_num->valueint == 0);
    char *p = cJSON_PrintUnformatted(nan_num);
    CHECK_STR(p, "null");
    free(p);
    cJSON_Delete(nan_num);
    /* an overlay that "$replace"s an identified array element with a scalar, then merges again */
    cJSON *base = cJSON_Parse("{\"tags\":[{\"id\":\"a\",\"x\":1},{\"id\":\"b\"}]}");
    cJSON *over = cJSON_Parse("{\"tags\":[{\"id\":\"a\",\"$replace\":5},{\"id\":\"b\",\"y\":2}]}");
    cJSON *m = gw_cfg_merge(base, over);
    CHECK(cJSON_IsArray(cJSON_GetObjectItem(m, "tags")));
    cJSON *again = gw_cfg_merge(m, over);
    CHECK(again != NULL);
    cJSON_Delete(again);
    cJSON_Delete(over);
}

int main(void) {
    RUN(test_repo_configs_validate);
    RUN(test_docs_examples_validate);
    RUN(test_config_parse);
    RUN(test_config_layering);
    RUN(test_timestamps);
    RUN(test_strings_and_json);
    RUN(test_matching);
    RUN(test_hashing);
    RUN(test_coercion);
    RUN(test_envelope);
    RUN(test_schema);
    RUN(test_loop);
    RUN(test_sparkplug_codec);
    RUN(test_modbus);
    RUN(test_s7);
    RUN(test_nodeset_scan);
    RUN(test_fuzz_regressions);
    TEST_MAIN_END();
}
