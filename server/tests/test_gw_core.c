#define _DEFAULT_SOURCE
/* Unit tests for the gateway foundation: utilities, values, coercion, schema, loop. */
#include <ctype.h>
#include <cJSON.h>
#include <math.h>
#include <unistd.h>
#include <sys/socket.h>
#include <pthread.h>
#include <poll.h>
#include <arpa/inet.h>
#include <netinet/in.h>

#include <glob.h>
#include <stdlib.h>

#include "gw_nodesets.h"
#include "gw_cfgsrc.h"
#include "gw_config.h"
#include "gw_err.h"
#include "gw_conn.h"
#include "gw_loop.h"
#include "gw_mbclient.h"
#include "gw_modbus.h"
#include "gw_s7.h"
#include "gw_s7comm.h"
#include "gw_s7plus.h"
#include "gw_ads.h"
#include "gw_fins.h"
#include "gw_keyence.h"
#include "gw_melsec.h"
#include "gw_panasonic.h"
#include "gw_bacnet.h"
#include "gw_pccc.h"
#include "gw_cip.h"
#include "gw_edge.h"
#include "gw_fleet.h"
#include "gw_sign.h"
#include "gw_fleet_deploy.h"
#include "gw_schema.h"
#include "gw_sp_codec.h"
#include "gw_mqtt_pkt.h"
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
    /* out of years 1..9999: refused, never an overflowed integer */
    cJSON_SetNumberValue(n, 1e300);
    CHECK(!gw_ts_parse(n, &ms));
    cJSON_SetNumberValue(n, -1e300);
    CHECK(!gw_ts_parse(n, &ms));
    cJSON_SetNumberValue(n, 9.3e18);
    CHECK(!gw_ts_parse(n, &ms));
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

static int count_undescribed(const char *kind, const cJSON *schema, const char *prefix) {
    int n = 0;
    const cJSON *p;
    cJSON_ArrayForEach(p, cJSON_GetObjectItem(schema, "properties")) {
        char key[256];
        snprintf(key, sizeof key, "%s%s", prefix, p->string);
        if (!*gw_json_str(p, "description", "")) {
            fprintf(stderr, "  connector kind %s: setting %s has no description\n", kind, key);
            n++;
        }
        if (cJSON_GetObjectItem(p, "properties")) {
            char sub[260];
            snprintf(sub, sizeof sub, "%s.", key);
            n += count_undescribed(kind, p, sub);
        }
    }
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
    CHECK(cJSON_GetArraySize(gw_connector_kind_docs()) == 16);
    CHECK(gw_connector_kind_doc("websocket") != NULL);
    /* every setting of every kind is described (docs/connector-reference.md is generated from them) */
    const cJSON *kd;
    cJSON_ArrayForEach(kd, gw_connector_kind_docs()) {
        int undescribed = count_undescribed(gw_json_str(kd, "id", "?"), cJSON_GetObjectItem(kd, "config_schema"), "");
        CHECK(undescribed == 0);
        CHECK(*gw_json_str(kd, "title", "") && *gw_json_str(kd, "address_syntax", ""));
    }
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

/* The protobuf wire rules of the own Sparkplug codec (gw_sp_pb.c, gw_sp_msg.c). */
static bool sp_dec(const char *bytes, size_t len, gw_sp_payload *p) {
    return gw_sp_decode(bytes, len, NULL, NULL, p);
}

static void test_sparkplug_wire(void) {
    gw_sp_payload p;
    /* metric {name "a", datatype Int32, int_value 7}: 12 09 0a 01 61 20 03 50 07 + seq 3 */
    CHECK(sp_dec("\x12\x07\x0a\x01" "a" "\x20\x03\x50\x07\x18\x03", 11, &p) && p.n == 1 && p.seq == 3 &&
          p.m[0].value->valuedouble == 7);
    gw_sp_payload_clear(&p);
    /* a known field with the wrong wire type is skipped, as in Google's protobuf: is_null (7) as fixed32 */
    CHECK(sp_dec("\x12\x0c\x0a\x01" "a" "\x20\x03\x3d\x01\x00\x00\x00\x50\x07", 14, &p) && p.n == 1 && !p.m[0].is_null &&
          p.m[0].value->valuedouble == 7);
    gw_sp_payload_clear(&p);
    /* the value oneof sent with the wrong wire type is skipped too: int_value (10) as length-delimited */
    CHECK(sp_dec("\x12\x07\x0a\x01" "a" "\x20\x03\x52\x00", 9, &p) && p.n == 1 && cJSON_IsNull(p.m[0].value));
    gw_sp_payload_clear(&p);
    /* unknown fields of every wire type are skipped */
    CHECK(sp_dec("\xa8\x1f\x05\xb1\x1f\x01\x02\x03\x04\x05\x06\x07\x08\xba\x1f\x01\x00\xc5\x1f\x01\x02\x03\x04\x18\x09", 25, &p) &&
          p.seq == 9 && p.n == 0);
    gw_sp_payload_clear(&p);
    /* a 10-byte varint drops bits past 64 (as protobuf); 11 bytes are refused */
    CHECK(sp_dec("\x08\xff\xff\xff\xff\xff\xff\xff\xff\xff\x7f", 11, &p));
    gw_sp_payload_clear(&p);
    CHECK(!sp_dec("\x08\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\x01", 12, &p));
    /* keys: field 0, group wire types and keys longer than 5 bytes or 32 bits are refused */
    CHECK(!sp_dec("\x00\x01", 2, &p));
    CHECK(!sp_dec("\x0b\x0c", 2, &p));
    CHECK(!sp_dec("\x88\x80\x80\x80\x80\x00\x01", 7, &p));
    CHECK(!sp_dec("\xf8\xff\xff\xff\x7f\x01", 6, &p));
    CHECK(sp_dec("\xf8\xff\xff\xff\x0f\x01", 6, &p)); /* field 2^29-1 */
    gw_sp_payload_clear(&p);
    /* lengths never run past the input */
    CHECK(!sp_dec("\x12\x05\x0a\x01" "a", 5, &p));
    CHECK(!sp_dec("\x12\xff\xff\xff\xff\x0f", 6, &p));
    CHECK(!sp_dec("\x19\x01\x02\x03", 4, &p)); /* fixed64 cut short */
    /* DataSet types packed or not; rows of DataSetValues */
    static const char ds[] = "\x12\x1e\x0a\x01" "d" "\x20\x10\x8a\x01\x16\x08\x02\x12\x01" "x" "\x12\x01" "y"
                             "\x1a\x02\x03\x0c\x22\x08\x0a\x02\x08\x05\x0a\x02\x32\x00";
    CHECK(sp_dec(ds, sizeof ds - 1, &p) && p.n == 1);
    if (p.n == 1) {
        char *js = cJSON_PrintUnformatted(p.m[0].value);
        CHECK_STR(js, "{\"columns\":[\"x\",\"y\"],\"types\":[\"Int32\",\"String\"],\"rows\":[[5,\"\"]]}");
        free(js);
    }
    gw_sp_payload_clear(&p);
    /* nesting is limited: templates 40 deep are refused, 10 deep are fine */
    for (int depth = 10; depth <= 40; depth += 30) {
        uint8_t buf[512];
        size_t n = 0;
        uint8_t body[512];
        size_t bn = 0; /* innermost metric: name "x", Int32, 1 */
        memcpy(body, "\x0a\x01x\x20\x03\x50\x01", 7);
        bn = 7;
        for (int i = 0; i < depth; i++) { /* metric { datatype Template, template_value { metrics [body] } } */
            uint8_t t[512];
            size_t tn = 0;
            t[tn++] = 0x12, t[tn++] = (uint8_t)bn;
            memcpy(t + tn, body, bn), tn += bn;
            bn = 0;
            body[bn++] = 0x20, body[bn++] = 0x13, body[bn++] = 0x92, body[bn++] = 0x01, body[bn++] = (uint8_t)tn;
            memcpy(body + bn, t, tn), bn += tn;
        }
        buf[n++] = 0x12, buf[n++] = (uint8_t)bn;
        memcpy(buf + n, body, bn), n += bn;
        bool ok = gw_sp_decode(buf, n, NULL, NULL, &p);
        CHECK(depth == 10 ? ok && p.n == 1 && cJSON_IsObject(p.m[0].value) : !ok);
        gw_sp_payload_clear(&p);
    }
    /* encoding refuses integers that do not fit 64 bits instead of casting them */
    cJSON *big = cJSON_CreateNumber(1e30);
    gw_sp_out o = {.name = "a", .datatype = GW_SP_INT8, .value = big};
    size_t len;
    char *why = NULL;
    CHECK(!gw_sp_encode(&o, 1, -1, 0, &len, &why) && why && strstr(why, "out of range"));
    free(why);
    cJSON_Delete(big);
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

/* ---- S7comm client (gw_s7comm.h): parsers on exact bytes, the client against a peer thread */

static size_t s7t_ack(uint8_t *b, uint16_t ref, uint8_t ec, uint8_t ecode, const uint8_t *par, size_t plen,
                      const uint8_t *data, size_t dlen) {
    b[0] = 0x32, b[1] = 3, b[2] = 0, b[3] = 0, b[4] = (uint8_t)(ref >> 8), b[5] = (uint8_t)ref;
    b[6] = (uint8_t)(plen >> 8), b[7] = (uint8_t)plen, b[8] = (uint8_t)(dlen >> 8), b[9] = (uint8_t)dlen;
    b[10] = ec, b[11] = ecode;
    if (plen) memcpy(b + 12, par, plen);
    if (dlen) memcpy(b + 12 + plen, data, dlen);
    return 12 + plen + dlen;
}

/* A tiny S7 PLC on one end of a socket pair: DB1 of 4096 bytes where byte a holds a * 7; reads and
 * writes. It gathers the requests that arrive together, sends one reply with a reference nobody
 * waits for, then answers the gathered requests in reverse order. */
typedef struct {
    int fd;
    uint8_t db1[4096];
    int requests, max_batch;
    const uint8_t *image; /* uploaded in slices of 100 bytes */
    size_t image_len, up_at;
    uint8_t down[4096]; /* what a download brought */
    size_t down_len;
    bool download, stopped;
    char inserted[8], deleted[8];
} s7t_peer;

static bool s7t_recv(int fd, uint8_t *b, size_t n, int ms) {
    for (size_t got = 0; got < n;) {
        struct pollfd p = {.fd = fd, .events = POLLIN};
        if (poll(&p, 1, ms) <= 0) return false;
        ssize_t r = recv(fd, b + got, n - got, 0);
        if (r <= 0) return false;
        got += (size_t)r;
    }
    return true;
}

static void s7t_send(int fd, const uint8_t *s7, size_t n) {
    uint8_t b[4096];
    b[0] = 3, b[1] = 0, b[2] = (uint8_t)((n + 7) >> 8), b[3] = (uint8_t)(n + 7), b[4] = 2, b[5] = 0xF0, b[6] = 0x80;
    memcpy(b + 7, s7, n);
    if (send(fd, b, n + 7, MSG_NOSIGNAL) < 0) return;
}

static size_t s7t_answer(s7t_peer *p, const uint8_t *q, uint8_t *out) {
    uint16_t ref = (uint16_t)(q[4] << 8 | q[5]);
    const uint8_t *par = q + 10;
    uint8_t d[2048], rp[2] = {par[0], par[1]};
    size_t dl = 0;
    if (par[0] == 0x04) {
        for (int i = 0; i < par[1]; i++) {
            const uint8_t *it = par + 2 + 12 * i;
            int amount = it[4] << 8 | it[5], addr = (it[9] << 16 | it[10] << 8 | it[11]) / 8;
            if (addr + amount > 4096) {
                memcpy(d + dl, (uint8_t[]){0x05, 0, 0, 0}, 4), dl += 4;
                continue;
            }
            d[dl] = 0xFF, d[dl + 1] = 0x04, d[dl + 2] = (uint8_t)((amount * 8) >> 8), d[dl + 3] = (uint8_t)(amount * 8);
            memcpy(d + dl + 4, p->db1 + addr, (size_t)amount);
            dl += 4 + (size_t)amount;
            if (amount % 2 && i + 1 < par[1]) d[dl++] = 0;
        }
    } else if (par[0] == 0x05) { /* write var: byte, bit or octet items */
        const uint8_t *data = par + 2 + 12 * par[1];
        for (int i = 0; i < par[1]; i++) {
            const uint8_t *it = par + 2 + 12 * i;
            int addr = (it[9] << 16 | it[10] << 8 | it[11]) / 8;
            int len = data[2] << 8 | data[3], bytes = data[1] == 0x04 ? len / 8 : len;
            bool ok = addr + bytes <= 4096;
            if (ok) memcpy(p->db1 + addr, data + 4, (size_t)bytes);
            d[dl++] = ok ? 0xFF : 0x05;
            data += 4 + bytes + (bytes % 2 && i + 1 < par[1]);
        }
    } else if (par[0] == 0x1D || par[0] == 0x1F) { /* start and end upload: id 7 */
        uint8_t up[] = {par[0], 0, 0, 0, 0, 0, 0, 7};
        p->up_at = 0;
        return s7t_ack(out, ref, 0, 0, up, sizeof up, NULL, 0);
    } else if (par[0] == 0x1E) {
        size_t k = p->image_len - p->up_at < 100 ? p->image_len - p->up_at : 100;
        d[0] = (uint8_t)((k + 4) >> 8), d[1] = (uint8_t)(k + 4), d[2] = 0, d[3] = 0xFB;
        memcpy(d + 4, p->image + p->up_at, k);
        p->up_at += k;
        rp[1] = p->up_at < p->image_len;
        return s7t_ack(out, ref, 0, 0, rp, 2, d, 4 + k);
    } else if (par[0] == 0x1A) { /* request download: then the PLC asks for the image */
        p->download = true;
        return s7t_ack(out, ref, 0, 0, rp, 1, NULL, 0);
    } else if (par[0] == 0x28 || par[0] == 0x29) { /* PLC services; insert and delete name a block */
        size_t plen = (size_t)(q[6] << 8 | q[7]);
        if (plen == 26) memcpy(par[19] == 0x50 ? p->inserted : p->deleted, par + 13, 6);
        bool stop = par[0] == 0x29, run = stop || plen == 20 || plen == 22; /* stop, hot or cold start */
        bool already = run && stop == p->stopped;
        if (run && !already) p->stopped = stop;
        rp[1] = already ? (stop ? 0x07 : 0x03) : 0;
        return s7t_ack(out, ref, already ? 0x84 : 0, already ? 0x04 : 0, rp, 2, NULL, 0);
    }
    return s7t_ack(out, ref, 0, 0, rp, 2, d, dl);
}

/* The PLC side of a download: ask for the image (job 0x1B) until it is complete, then 0x1C. */
static void s7t_download(s7t_peer *p) {
    p->download = false;
    p->down_len = 0;
    for (int step = 0; step < 100; step++) {
        uint8_t job[] = {0x32, 1, 0, 0, 0x55, (uint8_t)step, 0, 2, 0, 0, 0x1B, 0};
        s7t_send(p->fd, job, sizeof job);
        uint8_t h[4], b[2048];
        if (!s7t_recv(p->fd, h, 4, 2000)) return;
        size_t len = (size_t)(h[2] << 8 | h[3]) - 4;
        if (len > sizeof b || !s7t_recv(p->fd, b, len, 1000)) return;
        const uint8_t *a = b + 3; /* after COTP */
        size_t k = (size_t)(a[12 + 2] << 8 | a[12 + 3]);
        if (a[1] != 3 || a[5] != step || p->down_len + k > sizeof p->down) return;
        memcpy(p->down + p->down_len, a + 12 + 6, k);
        p->down_len += k;
        if (!a[13]) break;
    }
    uint8_t end[] = {0x32, 1, 0, 0, 0x56, 0, 0, 1, 0, 0, 0x1C};
    s7t_send(p->fd, end, sizeof end);
    uint8_t h[4], b[64];
    if (s7t_recv(p->fd, h, 4, 2000)) s7t_recv(p->fd, b, (size_t)(h[2] << 8 | h[3]) - 4, 1000);
}

static void *s7t_run(void *arg) {
    s7t_peer *p = arg;
    for (;;) {
        uint8_t reqs[8][1100];
        int n = 0;
        while (n < 8) {
            uint8_t h[4];
            if (!s7t_recv(p->fd, h, 4, n ? 20 : 3000)) break;
            size_t len = (size_t)(h[2] << 8 | h[3]) - 4;
            if (len > sizeof reqs[0] || !s7t_recv(p->fd, reqs[n], len, 1000)) return NULL;
            n++;
        }
        if (!n) return NULL;
        p->requests += n;
        if (n > p->max_batch) p->max_batch = n;
        uint8_t out[2048];
        s7t_send(p->fd, out, s7t_ack(out, 0xEEEE, 0, 0, (uint8_t[]){0x04, 0}, 2, NULL, 0)); /* nobody waits for it */
        for (int i = n - 1; i >= 0; i--) s7t_send(p->fd, out, s7t_answer(p, reqs[i] + 3, out));
        if (p->download) s7t_download(p);
    }
}

/* ---- the own Modbus client (gw_mbclient.h) */

#define CHECKM(cond, ...)                                              \
    do {                                                               \
        gw_t_checks++;                                                 \
        if (!(cond)) {                                                 \
            gw_t_failed++;                                             \
            fprintf(stderr, "%s:%d: CHECK failed: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                              \
            fputc('\n', stderr);                                       \
        }                                                              \
    } while (0)

static void mbt_put16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

/* A Modbus TCP server on a socket pair: holding register i holds 1000 + i. It reads what
 * requests come within 30 ms and answers them in reverse order. A request for address 500 is
 * not answered in time: its reply goes out just before the answer to a request for address 40
 * (a late reply). Address 999 draws exception 2. */
typedef struct {
    int fd;
    int served;
} mbt_tcp_peer;

static void *mbt_tcp_run(void *arg) {
    mbt_tcp_peer *p = arg;
    uint8_t late[16];
    size_t nlate = 0;
    for (;;) {
        uint8_t q[MBCL_MAX_IN_FLIGHT][12];
        size_t nq = 0;
        while (nq < MBCL_MAX_IN_FLIGHT) {
            struct pollfd pf = {p->fd, POLLIN, 0};
            if (poll(&pf, 1, nq ? 30 : 2000) <= 0) break;
            if (recv(p->fd, q[nq], 12, MSG_WAITALL) != 12) return NULL;
            nq++;
        }
        if (!nq) return NULL;
        if (nlate && q[0][9] == 40) { /* the next run: long after the client gave up on it */
            send(p->fd, late, nlate, 0);
            nlate = 0;
        }
        for (size_t k = nq; k-- > 0;) {
            const uint8_t *r = q[k];
            uint16_t addr = (uint16_t)(r[8] << 8 | r[9]), cnt = (uint16_t)(r[10] << 8 | r[11]);
            uint8_t a[7 + 2 + 250];
            memcpy(a, r, 4);
            a[6] = r[6];
            size_t n;
            if (addr == 999) {
                a[7] = 0x83;
                a[8] = 2;
                n = 2;
            } else {
                a[7] = 3;
                a[8] = (uint8_t)(2 * cnt);
                for (int i = 0; i < cnt; i++) mbt_put16(a + 9 + 2 * i, (uint16_t)(1000 + addr + i));
                n = 2 + 2 * (size_t)cnt;
            }
            mbt_put16(a + 4, (uint16_t)(n + 1));
            if (addr == 500) {
                memcpy(late, a, 7 + n);
                nlate = 7 + n;
                continue;
            }
            send(p->fd, a, 7 + n, 0);
            p->served++;
        }
    }
}

/* An RTU device on a socket pair, unit 1: register i holds 2000 + i. Address 1 answers with a
 * bad CRC, 2 from unit 9, 3 with exception 2, 4 not at all. Unit 0 (broadcast) is not answered. */
static void *mbt_rtu_run(void *arg) {
    int fd = *(int *)arg;
    uint8_t q[8];
    while (recv(fd, q, 8, MSG_WAITALL) == 8) {
        if (mbcl_crc16(q, 6) != (uint16_t)(q[6] | q[7] << 8) || q[0] == 0) continue;
        uint16_t addr = (uint16_t)(q[2] << 8 | q[3]);
        uint8_t a[8] = {1, 3, 2, 0, 0};
        size_t n = 5;
        mbt_put16(a + 3, (uint16_t)(2000 + addr));
        if (addr == 3) {
            a[1] = 0x83;
            a[2] = 2;
            n = 3;
        }
        if (addr == 2) a[0] = 9;
        uint16_t crc = mbcl_crc16(a, n);
        if (addr == 1) crc ^= 1;
        a[n] = (uint8_t)crc;
        a[n + 1] = (uint8_t)(crc >> 8);
        if (addr != 4) send(fd, a, n + 2, 0);
    }
    return NULL;
}

static void test_mbclient(void) {
    /* CRC: the specification's example frame 01 03 00 00 00 0A C5 CD */
    CHECK(mbcl_crc16((uint8_t[]){1, 3, 0, 0, 0, 10}, 6) == 0xCDC5);

    /* requests */
    uint8_t pdu[MBCL_MAX_PDU];
    uint16_t regs[200] = {0x1234, 0xABCD};
    mbcl_req r = {.unit = 1, .fc = MBCL_FC_READ_HR, .addr = 0x10, .count = 2, .regs = regs};
    CHECK(mbcl_pdu_build(&r, pdu) == 5 && !memcmp(pdu, (uint8_t[]){3, 0, 0x10, 0, 2}, 5));
    r.fc = MBCL_FC_WRITE_REGS;
    CHECK(mbcl_pdu_build(&r, pdu) == 10 && !memcmp(pdu, (uint8_t[]){16, 0, 0x10, 0, 2, 4, 0x12, 0x34, 0xAB, 0xCD}, 10));
    uint16_t coils[10] = {1, 0, 1, 1, 0, 0, 0, 0, 1, 1};
    mbcl_req w = {.unit = 1, .fc = MBCL_FC_WRITE_COILS, .addr = 19, .count = 10, .regs = coils};
    CHECK(mbcl_pdu_build(&w, pdu) == 8 && !memcmp(pdu, (uint8_t[]){15, 0, 19, 0, 10, 2, 0x0D, 0x03}, 8));
    w = (mbcl_req){.unit = 1, .fc = MBCL_FC_WRITE_COIL, .addr = 172, .count = 1, .regs = coils};
    CHECK(mbcl_pdu_build(&w, pdu) == 5 && !memcmp(pdu, (uint8_t[]){5, 0, 172, 0xFF, 0}, 5));
    r = (mbcl_req){.fc = MBCL_FC_READ_HR, .count = 126, .regs = regs};
    CHECK(mbcl_pdu_build(&r, pdu) == 0); /* more than 125 registers */
    r = (mbcl_req){.fc = MBCL_FC_READ_HR, .addr = 65535, .count = 2, .regs = regs};
    CHECK(mbcl_pdu_build(&r, pdu) == 0); /* past the last address */
    r = (mbcl_req){.fc = 7, .count = 1, .regs = regs};
    CHECK(mbcl_pdu_build(&r, pdu) == 1 && pdu[0] == 7); /* any other function: raw, its data only */
    r = (mbcl_req){.fc = MBCL_FC_WRITE_REGS, .count = 124, .regs = regs};
    CHECK(mbcl_pdu_build(&r, pdu) == 0);

    /* responses */
    r = (mbcl_req){.fc = MBCL_FC_READ_HR, .addr = 0, .count = 2, .regs = regs};
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){3, 4, 0, 1, 0xFF, 0xFE}, 6) == 0 && regs[0] == 1 && regs[1] == 0xFFFE);
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){3, 6, 0, 1, 0xFF, 0xFE}, 6) == MBCL_E_BADDATA); /* byte count lies */
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){3, 4, 0, 1, 0xFF}, 5) == MBCL_E_BADDATA);       /* short */
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){3, 2, 0, 1}, 4) == MBCL_E_BADDATA);             /* fewer registers */
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){4, 4, 0, 1, 0, 2}, 6) == MBCL_E_BADDATA);       /* another function */
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){0x83, 2}, 2) == MBCL_E_EXCEPTION(2));
    CHECK(MBCL_IS_EXCEPTION(MBCL_E_EXCEPTION(2)) && !MBCL_IS_EXCEPTION(MBCL_E_TIMEOUT));
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){0x83, 0}, 2) == MBCL_E_BADDATA);
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){0x83, 2, 0}, 3) == MBCL_E_BADDATA);
    CHECK(mbcl_pdu_parse(&r, NULL, 0) == MBCL_E_BADDATA);
    r = (mbcl_req){.fc = MBCL_FC_READ_COILS, .count = 10, .regs = regs};
    CHECK(mbcl_pdu_parse(&r, (uint8_t[]){1, 2, 0x0D, 0x03}, 4) == 0 && regs[0] == 1 && regs[1] == 0 && regs[2] == 1 &&
          regs[3] == 1 && regs[4] == 0 && regs[8] == 1 && regs[9] == 1);
    w = (mbcl_req){.fc = MBCL_FC_WRITE_COIL, .addr = 172, .count = 1, .regs = coils};
    CHECK(mbcl_pdu_parse(&w, (uint8_t[]){5, 0, 172, 0xFF, 0}, 5) == 0);
    CHECK(mbcl_pdu_parse(&w, (uint8_t[]){5, 0, 172, 0, 0}, 5) == MBCL_E_BADDATA); /* not the value written */
    w = (mbcl_req){.fc = MBCL_FC_WRITE_COILS, .addr = 19, .count = 10, .regs = coils};
    CHECK(mbcl_pdu_parse(&w, (uint8_t[]){15, 0, 19, 0, 10}, 5) == 0);
    CHECK(mbcl_pdu_parse(&w, (uint8_t[]){15, 0, 19, 0, 9}, 5) == MBCL_E_BADDATA);
    CHECK(mbcl_pdu_parse(&w, (uint8_t[]){15, 0, 20, 0, 10}, 5) == MBCL_E_BADDATA);

    /* framing */
    CHECK(mbcl_rtu_frame_len(3, (uint8_t[]){1}, 1) == 0);
    CHECK(mbcl_rtu_frame_len(3, (uint8_t[]){1, 3}, 2) == 0);
    CHECK(mbcl_rtu_frame_len(3, (uint8_t[]){1, 3, 4}, 3) == 9);
    CHECK(mbcl_rtu_frame_len(3, (uint8_t[]){1, 0x83}, 2) == 5);
    CHECK(mbcl_rtu_frame_len(3, (uint8_t[]){1, 4}, 2) == -1);
    CHECK(mbcl_rtu_frame_len(3, (uint8_t[]){1, 3, 252}, 3) == -1);
    CHECK(mbcl_rtu_frame_len(16, (uint8_t[]){1, 16}, 2) == 8);
    uint16_t tid;
    uint8_t unit;
    CHECK(mbcl_mbap_parse((uint8_t[]){0, 7, 0, 0, 0, 6, 1}, &tid, &unit) == 5 && tid == 7 && unit == 1);
    CHECK(mbcl_mbap_parse((uint8_t[]){0, 7, 0, 1, 0, 6, 1}, &tid, &unit) == -1); /* protocol id */
    CHECK(mbcl_mbap_parse((uint8_t[]){0, 7, 0, 0, 0, 1, 1}, &tid, &unit) == -1); /* no function code */
    CHECK(mbcl_mbap_parse((uint8_t[]){0, 7, 0, 0, 0, 255, 1}, &tid, &unit) == -1);
    CHECK(mbcl_mbap_parse((uint8_t[]){0, 7, 0, 0, 0xFF, 0xFF, 1}, &tid, &unit) == -1);
    char eb[128];
    CHECK(strstr(mbcl_strerror(MBCL_E_EXCEPTION(2), eb, sizeof eb), "illegal data address") != NULL);
    CHECK(mbcl_baud_supported(19200) && mbcl_baud_supported(115200) && !mbcl_baud_supported(12345));

    /* TCP: pipelined, replies out of order, an exception, a timeout and its late reply */
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    mbt_tcp_peer peer = {.fd = sv[1]};
    pthread_t th;
    pthread_create(&th, NULL, mbt_tcp_run, &peer);
    mbcli *c = mbcl_on_fd(sv[0], &(mbcl_opts){.max_in_flight = 4, .timeout_ms = 200});
    uint16_t out[6][4];
    int addrs[6] = {0, 10, 20, 500, 999, 30};
    mbcl_req rq[6];
    for (int i = 0; i < 6; i++)
        rq[i] = (mbcl_req){.unit = 1, .fc = MBCL_FC_READ_HR, .addr = (uint16_t)addrs[i], .count = 3, .regs = out[i]};
    CHECK(mbcl_run(c, rq, 6) == 0);
    CHECK(!rq[0].result && out[0][0] == 1000 && out[0][2] == 1002);
    CHECK(!rq[1].result && out[1][0] == 1010 && !rq[2].result && out[2][1] == 1021);
    CHECKM(rq[3].result == MBCL_E_TIMEOUT, "unanswered request times out (%d)", rq[3].result);
    CHECK(rq[4].result == MBCL_E_EXCEPTION(2));
    CHECK(!rq[5].result && out[5][0] == 1030);
    mbcl_req one = {.unit = 1, .fc = MBCL_FC_READ_HR, .addr = 40, .count = 1, .regs = out[0]};
    CHECKM(mbcl_run(c, &one, 1) == 0 && !one.result && out[0][0] == 1040, "the late reply is dropped (%d, %u)",
           one.result, out[0][0]);
    mbcl_close(c);
    pthread_join(th, NULL);
    close(sv[1]);

    /* RTU: CRC, unit, exception, timeout, broadcast */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pthread_create(&th, NULL, mbt_rtu_run, &sv[1]);
    c = mbcl_on_fd(sv[0], &(mbcl_opts){.rtu = true, .baud = 115200, .timeout_ms = 150, .byte_timeout_ms = 20,
                                       .broadcast_delay_ms = 5});
    int want[6] = {0, MBCL_E_CRC, MBCL_E_BADDATA, MBCL_E_EXCEPTION(2), MBCL_E_TIMEOUT, 0};
    uint16_t at[6] = {0, 1, 2, 3, 4, 5};
    for (int i = 0; i < 6; i++) {
        uint16_t v = 0;
        mbcl_req q = {.unit = 1, .fc = MBCL_FC_READ_HR, .addr = at[i], .count = 1, .regs = &v};
        int rc = mbcl_run(c, &q, 1);
        CHECKM(rc == 0 && q.result == want[i] && (want[i] || v == 2000 + at[i]), "RTU address %u: %d (%u)", at[i],
               q.result, v);
    }
    uint16_t val = 42;
    mbcl_req bc = {.unit = 0, .fc = MBCL_FC_WRITE_REG, .addr = 5, .count = 1, .regs = &val};
    CHECK(mbcl_run(c, &bc, 1) == 0 && bc.result == 0);
    mbcl_req bcr = {.unit = 0, .fc = MBCL_FC_READ_HR, .addr = 5, .count = 1, .regs = &val};
    CHECK(mbcl_run(c, &bcr, 1) == 0 && bcr.result == MBCL_E_REQUEST); /* nobody answers a broadcast read */
    mbcl_close(c);
    pthread_join(th, NULL);
    close(sv[1]);

    /* a lost connection fails the requests not answered */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    close(sv[1]);
    c = mbcl_on_fd(sv[0], &(mbcl_opts){.timeout_ms = 100});
    mbcl_req lost = {.unit = 1, .fc = MBCL_FC_READ_HR, .count = 1, .regs = &val};
    int rc = mbcl_run(c, &lost, 1);
    CHECKM(rc < 0 && lost.result == rc, "lost connection: %d", rc);
    mbcl_close(c);
}

/* A model device for the functions beyond reads and writes: holding registers 0..99, a server
 * id, and device identification objects 0..6 of which a reply carries three at most. */
typedef struct {
    uint16_t hr[100];
} mbt_dev;

static size_t mbt_model(mbt_dev *d, const uint8_t *q, size_t n, uint8_t *a) {
    a[0] = q[0];
    uint16_t addr = n >= 3 ? (uint16_t)(q[1] << 8 | q[2]) : 0, cnt = n >= 5 ? (uint16_t)(q[3] << 8 | q[4]) : 0;
    switch (q[0]) {
    case 3:
        if (addr + cnt > 100) break;
        a[1] = (uint8_t)(2 * cnt);
        for (int i = 0; i < cnt; i++) mbt_put16(a + 2 + 2 * i, d->hr[addr + i]);
        return 2 + 2 * (size_t)cnt;
    case 22: {
        if (addr >= 100) break;
        uint16_t and_ = cnt, or_ = (uint16_t)(q[5] << 8 | q[6]);
        d->hr[addr] = (uint16_t)((d->hr[addr] & and_) | (or_ & ~and_));
        memcpy(a, q, 7);
        return 7;
    }
    case 23: {
        uint16_t wa = (uint16_t)(q[5] << 8 | q[6]), wc = (uint16_t)(q[7] << 8 | q[8]);
        if (addr + cnt > 100 || wa + wc > 100) break;
        for (int i = 0; i < wc; i++) d->hr[wa + i] = (uint16_t)(q[10 + 2 * i] << 8 | q[11 + 2 * i]);
        a[1] = (uint8_t)(2 * cnt);
        for (int i = 0; i < cnt; i++) mbt_put16(a + 2 + 2 * i, d->hr[addr + i]);
        return 2 + 2 * (size_t)cnt;
    }
    case 17:
        memcpy(a + 1, "\x05" "OWN\xFF\x01", 6);
        return 7;
    case 8: /* diagnostics: echo */
        memcpy(a, q, n);
        return n;
    case 43: {
        static const char *obj[7] = {"Vendor", "Product", "1.0", "https://example.invalid", "Model", "User app", "x"};
        if (n != 4 || q[1] != 0x0E || q[2] < 1 || q[2] > 3) break;
        int first = q[3], last = q[2] == 1 ? 2 : q[2] == 2 ? 6 : 6, k = 0;
        size_t at = 7;
        for (int i = first; i <= last && k < 3; i++, k++) {
            a[at] = (uint8_t)i;
            a[at + 1] = (uint8_t)strlen(obj[i]);
            memcpy(a + at + 2, obj[i], strlen(obj[i]));
            at += 2 + strlen(obj[i]);
        }
        bool more = first + k <= last;
        memcpy(a + 1, (uint8_t[]){0x0E, q[2], 0x82, more ? 0xFF : 0, more ? (uint8_t)(first + k) : 0, (uint8_t)k}, 6);
        return at;
    }
    }
    a[0] = q[0] | 0x80;
    a[1] = q[0] == 3 || q[0] == 22 || q[0] == 23 ? 2 : 1;
    return 2;
}

/* TCP: answers each request as it comes. flaky: a request that arrives while another is still
 * being answered is lost (a device that takes one request at a time). */
typedef struct {
    int fd;
    bool flaky;
    mbt_dev dev;
} mbt_model_peer;

static void *mbt_model_tcp(void *arg) {
    mbt_model_peer *p = arg;
    uint8_t h[7], q[260], a[7 + 260];
    while (recv(p->fd, h, 7, MSG_WAITALL) == 7) {
        size_t n = (size_t)(h[4] << 8 | h[5]) - 1;
        if (n > 253 || recv(p->fd, q, n, MSG_WAITALL) != (ssize_t)n) return NULL;
        if (p->flaky) { /* busy for 3 ms; whatever arrives meanwhile is lost */
            struct pollfd pf = {p->fd, POLLIN, 0};
            uint8_t junk[1024];
            while (poll(&pf, 1, 3) > 0)
                if (recv(p->fd, junk, sizeof junk, 0) <= 0) return NULL;
        }
        size_t m = mbt_model(&p->dev, q, n, a + 7);
        memcpy(a, h, 4);
        mbt_put16(a + 4, (uint16_t)(m + 1));
        a[6] = h[6];
        send(p->fd, a, 7 + m, 0);
    }
    return NULL;
}

/* RTU: requests end with 10 ms of silence (the client waits that long between frames at most) */
static void *mbt_model_rtu(void *arg) {
    mbt_model_peer *p = arg;
    uint8_t q[260], a[260];
    for (;;) {
        size_t n = 0;
        struct pollfd pf = {p->fd, POLLIN, 0};
        if (poll(&pf, 1, 2000) <= 0) return NULL;
        while (n < sizeof q && poll(&pf, 1, 10) > 0) {
            ssize_t got = recv(p->fd, q + n, sizeof q - n, 0);
            if (got <= 0) return NULL;
            n += (size_t)got;
        }
        if (n < 4 || mbcl_crc16(q, n - 2) != (uint16_t)(q[n - 2] | q[n - 1] << 8) || q[0] != 1) continue;
        a[0] = 1;
        size_t m = 1 + mbt_model(&p->dev, q + 1, n - 3, a + 1);
        uint16_t crc = mbcl_crc16(a, m);
        a[m] = (uint8_t)crc;
        a[m + 1] = (uint8_t)(crc >> 8);
        for (size_t i = 0; i < m + 2; i += 5) /* in pieces, as a serial line delivers them */
            send(p->fd, a + i, m + 2 - i < 5 ? m + 2 - i : 5, 0);
    }
}

static int mbt_traced;
static void mbt_trace(void *ctx, bool sent, const uint8_t *f, size_t n) {
    (void)ctx;
    (void)sent;
    if (n) mbt_traced++;
    (void)f;
}

static void test_mbclient_functions(void) {
    uint8_t pdu[MBCL_MAX_PDU];
    uint16_t regs[8] = {0x00F2, 0x0025}, wr[3] = {1, 2, 3};
    /* 22: the example of the specification */
    mbcl_req m = {.unit = 1, .fc = MBCL_FC_MASK_WRITE, .addr = 4, .count = 1, .regs = regs};
    CHECK(mbcl_pdu_build(&m, pdu) == 7 && !memcmp(pdu, (uint8_t[]){22, 0, 4, 0, 0xF2, 0, 0x25}, 7));
    CHECK(mbcl_pdu_parse(&m, (uint8_t[]){22, 0, 4, 0, 0xF2, 0, 0x25}, 7) == 0);
    CHECK(mbcl_pdu_parse(&m, (uint8_t[]){22, 0, 4, 0, 0xF2, 0, 0x24}, 7) == MBCL_E_BADDATA);
    /* 23 */
    mbcl_req rw = {.fc = MBCL_FC_READ_WRITE, .addr = 3, .count = 2, .regs = regs, .waddr = 14, .wcount = 3, .wregs = wr};
    CHECK(mbcl_pdu_build(&rw, pdu) == 16 && !memcmp(pdu, (uint8_t[]){23, 0, 3, 0, 2, 0, 14, 0, 3, 6, 0, 1, 0, 2, 0, 3}, 16));
    CHECK(mbcl_pdu_parse(&rw, (uint8_t[]){23, 4, 0, 9, 0xAB, 0xCD}, 6) == 0 && regs[0] == 9 && regs[1] == 0xABCD);
    CHECK(mbcl_pdu_parse(&rw, (uint8_t[]){23, 2, 0, 9}, 4) == MBCL_E_BADDATA);
    rw.wcount = 122;
    CHECK(mbcl_pdu_build(&rw, pdu) == 0); /* more than 121 written */
    rw.wcount = 0;
    CHECK(mbcl_pdu_build(&rw, pdu) == 0);
    /* 17 and raw */
    uint8_t out[8];
    mbcl_req id = {.fc = MBCL_FC_REPORT_ID, .out = out, .out_cap = sizeof out};
    CHECK(mbcl_pdu_build(&id, pdu) == 1 && pdu[0] == 17);
    CHECK(mbcl_pdu_parse(&id, (uint8_t[]){17, 3, 'A', 'B', 0xFF}, 5) == 0 && id.out_len == 4 && out[1] == 'A');
    CHECK(mbcl_pdu_parse(&id, (uint8_t[]){17, 4, 'A', 'B', 0xFF}, 5) == MBCL_E_BADDATA); /* count lies */
    id.out_cap = 2;
    CHECK(mbcl_pdu_parse(&id, (uint8_t[]){17, 3, 'A', 'B', 0xFF}, 5) == MBCL_E_BADDATA); /* no room */
    mbcl_req raw = {.fc = 8, .data = (uint8_t[]){0, 0, 0x12, 0x34}, .data_len = 4, .out = out, .out_cap = sizeof out};
    CHECK(mbcl_pdu_build(&raw, pdu) == 5 && !memcmp(pdu, (uint8_t[]){8, 0, 0, 0x12, 0x34}, 5));
    CHECK(mbcl_pdu_parse(&raw, (uint8_t[]){0x88, 1}, 2) == MBCL_E_EXCEPTION(1));
    raw.fc = 0x88;
    CHECK(mbcl_pdu_build(&raw, pdu) == 0); /* not a function code */
    raw = (mbcl_req){.fc = 8, .data_len = 1};
    CHECK(mbcl_pdu_build(&raw, pdu) == 0); /* a length without data */
    /* RTU reply lengths */
    CHECK(mbcl_rtu_frame_len(22, (uint8_t[]){1, 22}, 2) == 10 && mbcl_rtu_frame_len(7, (uint8_t[]){1, 7}, 2) == 5);
    CHECK(mbcl_rtu_frame_len(8, (uint8_t[]){1, 8}, 2) == 8 && mbcl_rtu_frame_len(17, (uint8_t[]){1, 17, 6}, 3) == 11);
    CHECK(mbcl_rtu_frame_len(24, (uint8_t[]){1, 24, 0}, 3) == 0 && mbcl_rtu_frame_len(24, (uint8_t[]){1, 24, 0, 6}, 4) == 12);
    CHECK(mbcl_rtu_frame_len(24, (uint8_t[]){1, 24, 1, 0}, 4) == -1);
    uint8_t mei[] = {1, 43, 14, 1, 0x81, 0, 0, 2, 0, 1, 'V', 1, 2, 'P', 'Q'};
    CHECK(mbcl_rtu_frame_len(43, mei, 10) == 0 && mbcl_rtu_frame_len(43, mei, sizeof mei) == (int)sizeof mei + 2);
    mei[2] = 13;
    CHECK(mbcl_rtu_frame_len(43, mei, sizeof mei) == -1);
    CHECK(mbcl_rtu_frame_len(99, (uint8_t[]){1, 99}, 2) == -1 && mbcl_rtu_len_known(8) && !mbcl_rtu_len_known(99) &&
          mbcl_rtu_len_known(43) && !mbcl_rtu_len_known(0x83));
    /* device identification */
    static mbcl_device_id dev;
    bool more;
    uint8_t next;
    uint8_t one[] = {14, 1, 0x81, 0xFF, 2, 2, 0, 1, 'V', 1, 2, 'P', 'Q'};
    CHECK(mbcl_parse_device_id(one, sizeof one, &dev, &more, &next) == 0 && dev.n == 2 && more && next == 2 &&
          !strcmp(dev.obj[1].value, "PQ") && dev.conformity == 0x81);
    CHECK(mbcl_parse_device_id(one, sizeof one - 1, &dev, &more, &next) == MBCL_E_BADDATA); /* an object cut off */
    one[3] = 7;
    CHECK(mbcl_parse_device_id(one, sizeof one, &dev, &more, &next) == MBCL_E_BADDATA); /* more follows: 0 or FF */

    /* over TCP: the functions against the model device, traced */
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    static mbt_model_peer peer;
    memset(&peer, 0, sizeof peer);
    peer.fd = sv[1];
    for (int i = 0; i < 100; i++) peer.dev.hr[i] = (uint16_t)i;
    pthread_t th;
    pthread_create(&th, NULL, mbt_model_tcp, &peer);
    mbt_traced = 0;
    mbcli *c = mbcl_on_fd(sv[0], &(mbcl_opts){.max_in_flight = 4, .timeout_ms = 300, .trace = mbt_trace});
    regs[0] = 0xFF00;
    regs[1] = 0x0005;
    peer.dev.hr[4] = 0x1234;
    m = (mbcl_req){.unit = 1, .fc = MBCL_FC_MASK_WRITE, .addr = 4, .count = 1, .regs = regs};
    CHECK(mbcl_run(c, &m, 1) == 0 && !m.result && peer.dev.hr[4] == 0x1205);
    rw = (mbcl_req){.unit = 1, .fc = MBCL_FC_READ_WRITE, .addr = 10, .count = 3, .regs = regs, .waddr = 11, .wcount = 1, .wregs = wr};
    CHECK(mbcl_run(c, &rw, 1) == 0 && !rw.result && regs[0] == 10 && regs[1] == 1 && regs[2] == 12);
    uint8_t big[MBCL_MAX_PDU];
    id = (mbcl_req){.unit = 1, .fc = MBCL_FC_REPORT_ID, .out = big, .out_cap = sizeof big};
    CHECK(mbcl_run(c, &id, 1) == 0 && !id.result && id.out_len == 6 && !memcmp(big + 1, "OWN", 3));
    CHECK(mbcl_read_device_id(c, 1, 2, &dev) == 0 && dev.n == 7 && !strcmp(dev.obj[0].value, "Vendor") &&
          !strcmp(dev.obj[6].value, "x") && dev.obj[3].id == 3);
    CHECK(mbcl_read_device_id(c, 1, 1, &dev) == 0 && dev.n == 3);
    CHECK(mbcl_read_device_id(c, 1, 4, &dev) == MBCL_E_REQUEST);
    raw = (mbcl_req){.unit = 1, .fc = 8, .data = (uint8_t[]){0, 0, 0xAB, 0xCD}, .data_len = 4, .out = big, .out_cap = sizeof big};
    CHECK(mbcl_run(c, &raw, 1) == 0 && !raw.result && raw.out_len == 4 && big[2] == 0xAB);
    raw.fc = 65;
    CHECK(mbcl_run(c, &raw, 1) == 0 && raw.result == MBCL_E_EXCEPTION(1));
    CHECKM(mbt_traced >= 2 * 9, "every frame traced (%d)", mbt_traced);
    mbcl_close(c);
    pthread_join(th, NULL);
    close(sv[1]);

    /* RTU: the same functions, the replies in pieces */
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    peer.fd = sv[1];
    pthread_create(&th, NULL, mbt_model_rtu, &peer);
    c = mbcl_on_fd(sv[0], &(mbcl_opts){.rtu = true, .baud = 115200, .timeout_ms = 300, .byte_timeout_ms = 50});
    CHECK(mbcl_read_device_id(c, 1, 3, &dev) == 0 && dev.n == 7 && !strcmp(dev.obj[4].value, "Model"));
    m.unit = 1;
    regs[0] = 0;
    regs[1] = 0x00FF;
    CHECK(mbcl_run(c, &m, 1) == 0 && !m.result && peer.dev.hr[4] == 0x00FF);
    raw.fc = 8;
    CHECK(mbcl_run(c, &raw, 1) == 0 && !raw.result && raw.out_len == 4);
    raw.fc = 99; /* no reply length known on RTU: not sent */
    CHECK(mbcl_run(c, &raw, 1) == 0 && raw.result == MBCL_E_REQUEST);
    id.unit = 0; /* nobody answers a broadcast */
    CHECK(mbcl_run(c, &id, 1) == 0 && id.result == MBCL_E_REQUEST);
    mbcl_close(c);
    pthread_join(th, NULL);
    close(sv[1]);
}

/* Auto in flight: up while the device copes, back to one with a lower ceiling when it does not */
static void test_mbclient_auto(void) {
    for (int flaky = 0; flaky < 2; flaky++) {
        int sv[2];
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
        static mbt_model_peer peer;
        memset(&peer, 0, sizeof peer);
        peer.fd = sv[1];
        peer.flaky = flaky;
        pthread_t th;
        pthread_create(&th, NULL, mbt_model_tcp, &peer);
        mbcli *c = mbcl_on_fd(sv[0], &(mbcl_opts){.max_in_flight = 8, .auto_in_flight = true, .timeout_ms = 60});
        int level = 0, ceiling = 0, top = 1, bad = 0;
        uint16_t v[16];
        for (int b = 0; b < 40; b++) {
            mbcl_req q[16];
            for (int i = 0; i < 16; i++) q[i] = (mbcl_req){.unit = 1, .fc = 3, .addr = (uint16_t)i, .count = 1, .regs = &v[i]};
            if (mbcl_run(c, q, 16) < 0) break;
            for (int i = 0; i < 16; i++) bad += q[i].result != 0;
            mbcl_in_flight(c, &level, &ceiling);
            if (level > top) top = level;
        }
        if (!flaky)
            CHECKM(level == 8 && ceiling == 8 && !bad, "auto climbs to the top (%d/%d, %d bad)", level, ceiling, bad);
        else
            CHECKM(level == 1 && ceiling == 1 && top == 2 && bad > 0, "auto falls back to one and stays (%d/%d, top %d)",
                   level, ceiling, top);
        mbcl_close(c);
        pthread_join(th, NULL);
        close(sv[1]);
    }
    /* a ceiling learned before holds */
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    mbcli *c = mbcl_on_fd(sv[0], &(mbcl_opts){.max_in_flight = 8, .auto_in_flight = true, .auto_ceiling = 2});
    int level, ceiling;
    mbcl_in_flight(c, &level, &ceiling);
    CHECK(level == 1 && ceiling == 2);
    mbcl_close(c);
    close(sv[1]);
}

static void test_s7comm(void) {
    CHECK(s7c_tsap(S7C_CONN_PG, 0, 1) == 0x0101 && s7c_tsap(S7C_CONN_OP, 0, 2) == 0x0202 &&
          s7c_tsap(S7C_CONN_BASIC, 1, 3) == 0x0323);

    /* COTP data units */
    const uint8_t *s7;
    size_t n;
    bool eot;
    CHECK(s7c_parse_cotp_dt((uint8_t[]){2, 0xF0, 0x80, 0x32}, 4, &s7, &n, &eot) == 0 && eot && n == 1 && s7[0] == 0x32);
    CHECK(s7c_parse_cotp_dt((uint8_t[]){2, 0xF0, 0x00, 0x32}, 4, &s7, &n, &eot) == 0 && !eot);
    CHECK(s7c_parse_cotp_dt((uint8_t[]){9, 0xF0, 0x80, 0x32}, 4, &s7, &n, &eot) == S7C_E_PROTO); /* LI past the end */
    CHECK(s7c_parse_cotp_dt((uint8_t[]){2, 0x80, 0x80, 0x32}, 4, &s7, &n, &eot) == S7C_E_PROTO); /* a disconnect */

    /* setup communication */
    uint8_t b[1024];
    int pdu, jobs;
    size_t len = s7t_ack(b, 1, 0, 0, (uint8_t[]){0xF0, 0, 0, 3, 0, 3, 0x01, 0xE0}, 8, NULL, 0);
    CHECK(s7c_parse_setup(b, len, 1, &pdu, &jobs) == 0 && pdu == 480 && jobs == 3);
    len = s7t_ack(b, 1, 0, 0, (uint8_t[]){0xF0, 0, 0, 0, 0xFF, 0xFF, 0x00, 0xF0}, 8, NULL, 0);
    CHECK(s7c_parse_setup(b, len, 1, &pdu, &jobs) == 0 && pdu == 240 && jobs == 1);
    CHECK(s7c_parse_setup(b, len, 2, &pdu, &jobs) == S7C_E_PROTO); /* another reference */
    len = s7t_ack(b, 1, 0x81, 0x04, NULL, 0, NULL, 0);
    CHECK(s7c_parse_setup(b, len, 1, &pdu, &jobs) == S7C_E_PROTO);

    /* read var: 3 bytes (with a fill byte after them), 2 bytes of a timer, a refused item, a bit */
    uint8_t d1[3], d2[2], d3[4], d4[1];
    s7c_part parts[4] = {{.data = d1, .bytes = 3}, {.data = d2, .bytes = 2}, {.data = d3, .bytes = 4},
                         {.data = d4, .bytes = 1, .bit = true}};
    uint8_t data[] = {0xFF, 0x04, 0, 24, 1, 2, 3, 0, 0xFF, 0x09, 0, 2, 9, 8, 0x05, 0, 0, 0, 0xFF, 0x03, 0, 1, 1};
    len = s7t_ack(b, 7, 0, 0, (uint8_t[]){0x04, 4}, 2, data, sizeof data);
    CHECK(s7c_parse_read(b, len, 7, parts, 4) == 0 && d1[0] == 1 && d1[2] == 3 && d2[0] == 9 && d2[1] == 8 &&
          !parts[0].result && !parts[1].result && parts[2].result == S7C_R_RANGE && !parts[3].result && d4[0] == 1);
    CHECK(s7c_parse_read(b, len, 7, parts, 3) == S7C_E_PROTO); /* the item count differs */
    CHECK(s7c_parse_read(b, len - 1, 7, parts, 4) == S7C_E_PROTO); /* the bytes the header claims are missing */
    uint8_t longer[] = {0xFF, 0x04, 0, 32, 1, 2, 3, 4}; /* 4 bytes for 3 asked */
    len = s7t_ack(b, 7, 0, 0, (uint8_t[]){0x04, 1}, 2, longer, sizeof longer);
    CHECK(s7c_parse_read(b, len, 7, parts, 1) == S7C_E_PROTO);
    uint8_t past[] = {0xFF, 0x09, 0xFF, 0xFF, 1, 2, 3}; /* 65535 bytes claimed */
    len = s7t_ack(b, 7, 0, 0, (uint8_t[]){0x04, 1}, 2, past, sizeof past);
    parts[0].bytes = 65535;
    CHECK(s7c_parse_read(b, len, 7, parts, 1) == S7C_E_PROTO);
    parts[0].bytes = 3;
    uint8_t odd[] = {0xFF, 0x04, 0, 13, 1, 2}; /* a length in bits that is no whole byte */
    len = s7t_ack(b, 7, 0, 0, (uint8_t[]){0x04, 1}, 2, odd, sizeof odd);
    CHECK(s7c_parse_read(b, len, 7, parts, 1) == S7C_E_PROTO);
    len = s7t_ack(b, 7, 0xD2, 0x41, NULL, 0, NULL, 0); /* a header error: every part refused */
    CHECK(s7c_parse_read(b, len, 7, parts, 2) == 0 && parts[0].result == (S7C_HDR | 0xD241) &&
          parts[1].result == parts[0].result);

    /* write var */
    len = s7t_ack(b, 3, 0, 0, (uint8_t[]){0x05, 1}, 2, (uint8_t[]){0xFF}, 1);
    CHECK(s7c_parse_write(b, len, 3, 1) == 0);
    len = s7t_ack(b, 3, 0, 0, (uint8_t[]){0x05, 1}, 2, (uint8_t[]){0x03}, 1);
    CHECK(s7c_parse_write(b, len, 3, 1) == S7C_R_ACCESS);
    len = s7t_ack(b, 3, 0, 0, (uint8_t[]){0x05, 1}, 2, NULL, 0);
    CHECK(s7c_parse_write(b, len, 3, 1) == S7C_E_PROTO);

    /* user data: a system status list in two parts */
    uint8_t ud[] = {0x32, 7, 0, 0, 0, 9, 0, 12, 0, 8, 0, 1, 0x12, 8, 0x12, 0x84, 1, 5, 0, 1, 0, 0,
                    0xFF, 0x09, 0, 4, 0x04, 0x24, 0, 0};
    const uint8_t *pl;
    size_t pn;
    bool more;
    uint8_t seq;
    CHECK(s7c_parse_userdata(ud, sizeof ud, 9, 4, 1, &pl, &pn, &more, &seq) == 0 && pn == 4 && more && seq == 5 &&
          pl[0] == 0x04);
    CHECK(s7c_parse_userdata(ud, sizeof ud, 9, 3, 1, &pl, &pn, &more, &seq) == S7C_E_PROTO); /* another group */
    ud[25] = 40; /* a payload longer than the data */
    CHECK(s7c_parse_userdata(ud, sizeof ud, 9, 4, 1, &pl, &pn, &more, &seq) == S7C_E_PROTO);
    ud[25] = 4, ud[20] = 0xD6, ud[21] = 0x02; /* an error code */
    CHECK(s7c_parse_userdata(ud, sizeof ud, 9, 4, 1, &pl, &pn, &more, &seq) == (S7C_HDR | 0xD602));

    /* CPU state (SZL 0x0424) and identity (0x001C, 0x0011) */
    uint8_t st[] = {0x04, 0x24, 0, 0, 0, 20, 0, 1, 0x51, 0x44, 0xFF, 0x08};
    CHECK(s7c_parse_cpu_state(st, sizeof st) == S7C_CPU_RUN);
    st[11] = 0x03;
    CHECK(s7c_parse_cpu_state(st, sizeof st) == S7C_CPU_STOP);
    CHECK(s7c_parse_cpu_state(st, 9) == S7C_CPU_UNKNOWN);
    uint8_t s1c[8 + 2 * 34] = {0, 0x1C, 0, 0, 0, 34, 0, 2};
    s1c[9] = 2, memcpy(s1c + 10, "CPU 1516-3 PN/DP", 16);
    s1c[8 + 34 + 1] = 7, memcpy(s1c + 8 + 34 + 2, "CPU 1516\xff", 9);
    uint8_t s11[8 + 2 * 28] = {0, 0x11, 0, 0, 0, 28, 0, 2};
    memcpy(s11 + 10, "6ES7 516-3AN01-0AB0 ", 20);
    s11[sizeof s11 - 3] = 2, s11[sizeof s11 - 2] = 9, s11[sizeof s11 - 1] = 4;
    s7c_cpu_info ci;
    s7c_parse_cpu_info(s1c, sizeof s1c, s11, sizeof s11, &ci);
    CHECK(!strcmp(ci.module_name, "CPU 1516-3 PN/DP") && !strcmp(ci.module_type, "CPU 1516 ") &&
          !strncmp(ci.order_code, "6ES7 516-3AN01-0AB0", 19) && ci.fw[0] == 2 && ci.fw[1] == 9 && ci.fw[2] == 4);
    s7c_parse_cpu_info(s1c, 20, NULL, 0, &ci); /* records cut short: nothing past the end */
    CHECK(!ci.module_type[0] && ci.fw[0] == -1);

    /* the parsers of the services snap7 had: block lists, block info, clock, PLC services, images */
    uint8_t cnt[28] = {0x30, 0x38, 0, 3, 0x30, 0x41, 0, 12, 0x30, 0x43, 0, 5, 0x30, 0x45, 0, 2,
                       0x30, 0x42, 0, 1, 0x30, 0x44, 0, 9, 0x30, 0x46, 0, 4};
    s7c_block_counts bc;
    CHECK(s7c_parse_block_counts(cnt, sizeof cnt, &bc) == 0 && bc.ob == 3 && bc.db == 12 && bc.fc == 5 && bc.fb == 2 &&
          bc.sdb == 1 && bc.sfc == 9 && bc.sfb == 4);
    CHECK(s7c_parse_block_counts(cnt, 27, &bc) == S7C_E_PROTO);
    uint8_t binfo[78] = {0x30, 0x41};
    binfo[10] = 5, binfo[11] = 0x0A, binfo[12] = 0, binfo[13] = 7, binfo[17] = 200; /* DB7, 200 bytes load memory */
    binfo[26] = 0x0F, binfo[27] = 0x00;                                                /* day 3840: 1994-07-07 */
    binfo[41] = 100, memcpy(binfo + 42, "ME\0\0\0\0\0\0FAMILY  BLOCKNAM", 24), binfo[68] = 0xAB, binfo[69] = 0xCD;
    s7c_block_info bi;
    CHECK(s7c_parse_block_info(binfo, sizeof binfo, &bi) == 0 && bi.type == S7C_BLK_DB && bi.number == 7 &&
          bi.load_size == 200 && bi.mc7_size == 100 && bi.lang == 5 && !strcmp(bi.author, "ME") &&
          !strcmp(bi.family, "FAMILY") && !strcmp(bi.name, "BLOCKNAM") && bi.checksum == 0xABCD &&
          bi.code_time == (441763200LL + 3840 * 86400LL) * 1000);
    CHECK(s7c_parse_block_info(binfo, 42, &bi) == 0 && bi.mc7_size == 100 && !bi.author[0]); /* sizes only */
    CHECK(s7c_parse_block_info(binfo, 41, &bi) == S7C_E_PROTO);
    uint8_t clk[10] = {0, 0x19, 0x24, 0x12, 0x13, 0x09, 0x30, 0x15, 0x12, 0x35};
    s7c_time tm;
    CHECK(s7c_parse_clock(clk, sizeof clk, &tm) == 0 && tm.year == 2024 && tm.month == 12 && tm.day == 13 &&
          tm.hour == 9 && tm.minute == 30 && tm.second == 15 && tm.ms == 123 && tm.weekday == 5);
    clk[2] = 0x95;
    CHECK(s7c_parse_clock(clk, sizeof clk, &tm) == 0 && tm.year == 1995);
    clk[3] = 0x1A; /* no BCD */
    CHECK(s7c_parse_clock(clk, sizeof clk, &tm) == S7C_E_PROTO);
    CHECK(s7c_parse_clock(clk, 9, &tm) == S7C_E_PROTO);
    len = s7t_ack(b, 4, 0, 0, (uint8_t[]){0x29, 0}, 2, NULL, 0);
    CHECK(s7c_parse_control(b, len, 4, 0x29) == 0);
    CHECK(s7c_parse_control(b, len, 4, 0x28) == S7C_E_PROTO); /* another service answered */
    len = s7t_ack(b, 4, 0x84, 0x04, (uint8_t[]){0x29, 0x07}, 2, NULL, 0);
    CHECK(s7c_parse_control(b, len, 4, 0x29) == S7C_ALREADY);
    len = s7t_ack(b, 4, 0xD2, 0x41, (uint8_t[]){0x28, 0x02}, 2, NULL, 0);
    CHECK(s7c_parse_control(b, len, 4, 0x28) == (S7C_HDR | 0xD241));
    int wres[3];
    len = s7t_ack(b, 5, 0, 0, (uint8_t[]){0x05, 3}, 2, (uint8_t[]){0xFF, 0x05, 0xFF}, 3);
    CHECK(s7c_parse_write_items(b, len, 5, wres, 3) == 0 && !wres[0] && wres[1] == S7C_R_RANGE && !wres[2]);
    CHECK(s7c_parse_write_items(b, len - 1, 5, wres, 3) == S7C_E_PROTO);
    /* a block image: header, 250 bytes of MC7 code, footer */
    uint8_t img[36 + 250 + 56] = {0x70, 0x70, 1, 0, 5, 0x0A, 0, 5, 0, 0, 1, 0x56};
    img[35] = 250;
    for (int i = 0; i < 250; i++) img[36 + i] = (uint8_t)(i ^ 0x5A);
    memcpy(img + 36 + 250 + 20, "AUTHOR  FAMILY  NAME    ", 24);
    img[sizeof img - 10] = 0x12, img[sizeof img - 9] = 0x34;
    CHECK(s7c_parse_block(img, sizeof img, &bi) == 0 && bi.type == S7C_BLK_DB && bi.number == 5 && bi.mc7_size == 250 &&
          !strcmp(bi.author, "AUTHOR") && !strcmp(bi.name, "NAME") && bi.checksum == 0x1234);
    CHECK(s7c_parse_block(img, sizeof img - 1, &bi) == S7C_E_BLOCK); /* not the size the header says */
    CHECK(s7c_parse_block(img, 60, &bi) == S7C_E_BLOCK);             /* no room for the footer */

    /* the client: a read larger than one reply, split and pipelined; a write, pipelined too */
    int sv[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    s7t_peer *peer = calloc(1, sizeof *peer);
    peer->fd = sv[1];
    for (int i = 0; i < 4096; i++) peer->db1[i] = (uint8_t)(i * 7);
    pthread_t th;
    pthread_create(&th, NULL, s7t_run, peer);
    s7cli *c = s7c_on_fd(sv[0], 240, 4, 2000);
    uint8_t big[3000], small[5];
    s7c_item items[3] = {
        {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 100, .amount = 3000, .data = big},
        {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 7, .amount = 5, .data = small},
        {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 4094, .amount = 5, .data = small}};
    int rc = s7c_read(c, items, 3);
    bool same = true;
    for (int i = 0; i < 3000; i++) same = same && big[i] == (uint8_t)((100 + i) * 7);
    CHECK(rc == 0 && same && !items[0].result && !items[1].result && items[2].result == S7C_R_RANGE);
    CHECK(peer->requests >= 14 && peer->max_batch > 1); /* 3000 bytes at PDU 240: 14 parts, several in flight */
    uint8_t w[600];
    for (int i = 0; i < 600; i++) w[i] = (uint8_t)(255 - i);
    s7c_item wi = {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 1000, .amount = 600, .data = w};
    peer->max_batch = 0;
    CHECK(s7c_write(c, &wi) == 0 && !memcmp(peer->db1 + 1000, w, 600)); /* in parts of PDU size */
    CHECK(peer->max_batch > 1); /* the parts pipelined, answered in reverse order */
    wi.start = 4000;
    CHECK(s7c_write(c, &wi) == S7C_R_RANGE);
    /* several items in one request: two small ones, one out of range, one larger than a request */
    uint8_t m1[3] = {1, 2, 3}, m2[2] = {9, 8}, m3[2] = {7, 7}, m4[500];
    memset(m4, 0x44, sizeof m4);
    s7c_item mi[4] = {{.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 10, .amount = 3, .data = m1},
                      {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 20, .amount = 2, .data = m2},
                      {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 4095, .amount = 2, .data = m3},
                      {.area = S7C_AREA_DB, .wordlen = S7C_WL_BYTE, .db = 1, .start = 2000, .amount = 500, .data = m4}};
    CHECK(s7c_write_multi(c, mi, 4) == 0 && !mi[0].result && !mi[1].result && mi[2].result == S7C_R_RANGE &&
          !mi[3].result && !memcmp(peer->db1 + 10, m1, 3) && !memcmp(peer->db1 + 20, m2, 2) &&
          !memcmp(peer->db1 + 2000, m4, 500));
    /* any PDU, its reference replaced */
    uint8_t raw[] = {0x32, 1, 0, 0, 0xAA, 0xAA, 0, 14, 0, 0, 0x04, 1, 0x12, 0x0A, 0x10, 2, 0, 3, 0, 1, 0x84, 0, 0, 80};
    uint8_t rr[256];
    size_t rn;
    CHECK(s7c_exchange(c, raw, sizeof raw, rr, sizeof rr, &rn) == 0 && rn == 12 + 2 + 4 + 3 && rr[18] == 1 &&
          rr[19] == 2 && rr[20] == 3);
    CHECK(s7c_exchange(c, raw, sizeof raw, rr, 10, &rn) == S7C_E_ROOM);
    /* upload in slices: the MC7 code, or the whole image */
    peer->image = img, peer->image_len = sizeof img;
    uint8_t up[400];
    size_t un;
    CHECK(s7c_upload(c, S7C_BLK_DB, 5, false, up, sizeof up, &un) == 0 && un == 250 && !memcmp(up, img + 36, 250));
    CHECK(s7c_upload(c, S7C_BLK_DB, 5, true, up, sizeof up, &un) == 0 && un == sizeof img && !memcmp(up, img, un));
    CHECK(s7c_upload(c, S7C_BLK_DB, 5, true, up, 100, &un) == S7C_E_ROOM && un == 0);
    CHECK(s7c_upload(c, 0x99, 5, true, up, sizeof up, &un) == S7C_R_RANGE);
    /* download: the PLC asks for the image in parts, then the block is inserted under the new number */
    CHECK(s7c_download(c, 7, img, sizeof img) == 0 && peer->down_len == sizeof img && peer->down[7] == 7 &&
          !memcmp(peer->down + 8, img + 8, 250) && !peer->down[sizeof img - 10] && !strcmp(peer->inserted, "A00007"));
    CHECK(s7c_download(c, 7, img, sizeof img - 1) == S7C_E_BLOCK);
    CHECK(s7c_delete_block(c, S7C_BLK_FC, 9) == 0 && !strcmp(peer->deleted, "C00009"));
    /* PLC services */
    CHECK(s7c_plc_hot_start(c) == S7C_ALREADY && s7c_plc_stop(c) == 0 && peer->stopped && s7c_plc_stop(c) == S7C_ALREADY);
    CHECK(s7c_plc_cold_start(c) == 0 && !peer->stopped && s7c_copy_ram_to_rom(c, 5000) == 0 && s7c_compress(c, 5000) == 0);
    s7c_close(c);
    pthread_join(th, NULL);
    close(sv[1]);
    free(peer);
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
/* ------------------------------------------------------------------ s7plus */

static size_t unhex(const char *h, uint8_t *out) {
    size_t n = 0;
    for (; h[0] && h[1]; h += 2) {
        unsigned v;
        sscanf(h, "%2x", &v);
        out[n++] = (uint8_t)v;
    }
    return n;
}

static bool hex_is(const uint8_t *p, size_t n, const char *want) {
    char got[2 * 64 + 1] = {0};
    for (size_t i = 0; i < n && i < 64; i++) snprintf(got + 2 * i, 3, "%02x", p[i]);
    if (strcmp(got, want)) fprintf(stderr, "  got %s, want %s\n", got, want);
    return !strcmp(got, want);
}

/* VLQ vectors from the reference implementation (checked over 60000 values outside the tests) */
static bool s7p_vlq_is(char kind, int64_t sv, uint64_t uv, const char *want) {
    uint8_t b[16];
    int n;
    size_t used = 0;
    bool same;
    switch (kind) {
    case 'u': {
        uint32_t back = 0;
        n = s7p_vlq32_enc((uint32_t)uv, b);
        used = s7p_vlq32_dec(b, (size_t)n, &back);
        same = back == (uint32_t)uv;
        break;
    }
    case 's': {
        int32_t back = 0;
        n = s7p_svlq32_enc((int32_t)sv, b);
        used = s7p_svlq32_dec(b, (size_t)n, &back);
        same = back == (int32_t)sv;
        break;
    }
    case 'U': {
        uint64_t back = 0;
        n = s7p_vlq64_enc(uv, b);
        used = s7p_vlq64_dec(b, (size_t)n, &back);
        same = back == uv;
        break;
    }
    default: {
        int64_t back = 0;
        n = s7p_svlq64_enc(sv, b);
        used = s7p_svlq64_dec(b, (size_t)n, &back);
        same = back == sv;
        break;
    }
    }
    return hex_is(b, (size_t)n, want) && used == (size_t)n && same;
}

/* JSON -> the PValue a write sends -> raw bytes as a read returns them -> JSON */
static bool s7p_roundtrip(int sdt, int slen, const char *json, const char *pvalue_hex, const char *back) {
    cJSON *v = cJSON_Parse(json);
    s7p_buf pv = {0}, raw = {0};
    gw_err err = {0};
    bool ok = s7p_encode_value(sdt, slen, v, &pv, &err);
    if (!ok) fprintf(stderr, "  encode %s: %s\n", json, err.message ? err.message : "?");
    if (ok && pvalue_hex) ok = hex_is(pv.p, pv.n, pvalue_hex);
    s7p_rd r = s7p_rd_init(pv.p, pv.n);
    ok = ok && s7p_pvalue_raw(&r, &raw, 1024, NULL, NULL) && !s7p_left(&r);
    const char *why = NULL;
    cJSON *d = ok ? s7p_decode_value(sdt, raw.p, raw.n, &why) : NULL;
    char *got = d ? cJSON_PrintUnformatted(d) : NULL;
    if (ok && (!got || strcmp(got, back ? back : json)))
        fprintf(stderr, "  %s came back as %s (%s)\n", json, got ? got : "null", why ? why : "");
    ok = ok && got && !strcmp(got, back ? back : json);
    free(got);
    cJSON_Delete(d);
    cJSON_Delete(v);
    s7p_buf_free(&pv);
    s7p_buf_free(&raw);
    gw_err_clear(&err);
    return ok;
}

static bool s7p_rejects(int sdt, int slen, const char *json) {
    cJSON *v = cJSON_Parse(json);
    s7p_buf pv = {0};
    gw_err err = {0};
    bool ok = s7p_encode_value(sdt, slen, v, &pv, &err);
    bool has_msg = err.message != NULL;
    cJSON_Delete(v);
    s7p_buf_free(&pv);
    gw_err_clear(&err);
    return !ok && has_msg;
}

/* A PValue from hex: its raw bytes (hex) or NULL when malformed */
static bool s7p_pv_is(const char *in, const char *want) {
    uint8_t b[256];
    size_t n = unhex(in, b);
    s7p_buf raw = {0};
    s7p_rd r = s7p_rd_init(b, n);
    bool ok = s7p_pvalue_raw(&r, &raw, 64, NULL, NULL);
    bool res = want ? ok && hex_is(raw.p, raw.n, want) : !ok;
    s7p_buf_free(&raw);
    return res;
}

static s7p_unframe_rc s7p_unframe_hex(const char *in, size_t *used, s7p_buf *out) {
    uint8_t b[512];
    size_t n = unhex(in, b);
    int ver = 0;
    const char *why = NULL;
    return s7p_unframe(b, n, used, &ver, out, &why);
}

static int s7p_get_multi_hex(const char *in, size_t nitems, s7p_result *res) {
    uint8_t b[256];
    size_t n = unhex(in, b);
    uint64_t rv;
    const char *why = NULL;
    return s7p_parse_get_multi(b, n, res, nitems, &rv, &why);
}

static bool s7p_path_is(const char *in, const char *canon) {
    s7p_path p;
    char *why = NULL;
    if (!s7p_path_parse(in, &p, &why)) {
        if (canon) fprintf(stderr, "  %s: %s\n", in, why);
        free(why);
        return !canon;
    }
    char *f = s7p_path_format(&p, p.n);
    bool ok = canon && !strcmp(f, canon);
    if (canon && !ok) fprintf(stderr, "  %s formats as %s\n", in, f);
    free(f);
    s7p_path_free(&p);
    return ok;
}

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

static void test_s7plus(void) {
    /* VLQ edges: group boundaries, sign bit, the 9th byte of the 64-bit forms */
    CHECK(s7p_vlq_is('u', 0, 0, "00"));
    CHECK(s7p_vlq_is('u', 0, 127, "7f"));
    CHECK(s7p_vlq_is('u', 0, 128, "8100"));
    CHECK(s7p_vlq_is('u', 0, 16383, "ff7f"));
    CHECK(s7p_vlq_is('u', 0, 16384, "818000"));
    CHECK(s7p_vlq_is('u', 0, 0xFFFFFFFFu, "8fffffff7f"));
    CHECK(s7p_vlq_is('s', 0, 0, "00"));
    CHECK(s7p_vlq_is('s', -1, 0, "7f"));
    CHECK(s7p_vlq_is('s', 63, 0, "3f"));
    CHECK(s7p_vlq_is('s', 64, 0, "8040"));
    CHECK(s7p_vlq_is('s', -64, 0, "40"));
    CHECK(s7p_vlq_is('s', -65, 0, "ff3f"));
    CHECK(s7p_vlq_is('s', INT32_MAX, 0, "87ffffff7f"));
    CHECK(s7p_vlq_is('s', INT32_MIN, 0, "f880808000"));
    CHECK(s7p_vlq_is('U', 0, (1ull << 56) - 1, "ffffffffffffff7f"));
    CHECK(s7p_vlq_is('U', 0, 1ull << 56, "80c080808080808000"));
    CHECK(s7p_vlq_is('U', 0, UINT64_MAX, "ffffffffffffffffff"));
    CHECK(s7p_vlq_is('S', -1, 0, "7f"));
    CHECK(s7p_vlq_is('S', (1ll << 55) - 1, 0, "bfffffffffffff7f"));
    CHECK(s7p_vlq_is('S', 1ll << 55, 0, "80a080808080808000"));
    CHECK(s7p_vlq_is('S', -(1ll << 55), 0, "c080808080808000"));
    CHECK(s7p_vlq_is('S', -(1ll << 55) - 1, 0, "ffdfffffffffffffff"));
    CHECK(s7p_vlq_is('S', INT64_MAX, 0, "bfffffffffffffffff"));
    CHECK(s7p_vlq_is('S', INT64_MIN, 0, "c08080808080808000"));
    /* truncated, too long and out-of-range VLQs are refused */
    uint32_t u32;
    int32_t s32;
    uint64_t u64;
    int64_t s64;
    CHECK(s7p_vlq32_dec((const uint8_t *)"\x81", 1, &u32) == 0);
    CHECK(s7p_vlq32_dec((const uint8_t *)"\x81\x80", 2, &u32) == 0);
    CHECK(s7p_vlq32_dec((const uint8_t *)"", 0, &u32) == 0);
    CHECK(s7p_vlq32_dec((const uint8_t *)"\x90\x80\x80\x80\x00", 5, &u32) == 0); /* 2^32 */
    CHECK(s7p_vlq32_dec((const uint8_t *)"\x80\x80\x80\x80\x80\x00", 6, &u32) == 0);
    CHECK(s7p_vlq32_dec((const uint8_t *)"\x81\x00\xff", 3, &u32) == 2 && u32 == 128);
    CHECK(s7p_svlq32_dec((const uint8_t *)"\xc0", 1, &s32) == 0);
    CHECK(s7p_vlq64_dec((const uint8_t *)"\xff\xff\xff\xff\xff\xff\xff\xff", 8, &u64) == 0);
    CHECK(s7p_svlq64_dec((const uint8_t *)"\xff\xff\xff", 3, &s64) == 0);
    s7p_rd rd = s7p_rd_init((const uint8_t *)"\x81", 1);
    CHECK(s7p_get_vlq32(&rd) == 0 && rd.err && s7p_left(&rd) == 0);
    CHECK(s7p_get_u32(&rd) == 0 && rd.err);

    /* PValues */
    CHECK(s7p_pv_is("000e41ac0000", "41ac0000"));             /* REAL */
    CHECK(s7p_pv_is("00048fffffff7f", "ffffffff"));           /* UDINT as a VLQ */
    CHECK(s7p_pv_is("00087f", "ffffffff"));                   /* DINT -1 */
    CHECK(s7p_pv_is("0009c08080808080808000", "8000000000000000")); /* LINT min */
    CHECK(s7p_pv_is("1002020304", "0304"));                   /* a USINT array */
    CHECK(s7p_pv_is("001400020102", "0102"));                 /* a BLOB: root id, length */
    CHECK(s7p_pv_is("001503616263", "616263"));               /* a WSTRING (UTF-8) */
    CHECK(s7p_pv_is("001700000123" "01" "000205" "02" "000b0103" "00", "050103")); /* a struct */
    CHECK(s7p_pv_is("0000", ""));
    CHECK(s7p_pv_is("000e41ac00", NULL));                     /* cut short */
    CHECK(s7p_pv_is("0004ff", NULL));
    CHECK(s7p_pv_is("0010ff7f01", NULL));                     /* a count beyond what is there */
    CHECK(s7p_pv_is("00108fffffff7f00", NULL));
    CHECK(s7p_pv_is("00140f0102", NULL));                     /* blob longer than the data */
    CHECK(s7p_pv_is("0016", NULL));                           /* VARIANT: size unknown */
    CHECK(s7p_pv_is("00ff00", NULL));                         /* unknown type */
    CHECK(s7p_pv_is("3002", NULL));                           /* two array kinds */
    CHECK(s7p_pv_is("4002", NULL));                           /* sparse array of USINT */
    CHECK(s7p_pv_is("00140001ab" "ff", "ab"));                /* trailing bytes are the caller's */
    CHECK(s7p_pv_is("1002024142434445", "4142"));
    /* a value longer than allowed, and a struct nested beyond the depth limit */
    {
        char big[2 * 72] = "0014" "00" "41";
        for (int i = 0; i < 65; i++) strcat(big, "00");
        CHECK(s7p_pv_is(big, NULL)); /* 65 bytes where 64 are allowed */
    }
    {
        uint8_t deep[400];
        size_t n = 0;
        for (int i = 0; i < 40; i++) {
            memcpy(deep + n, "\x00\x17\x00\x00\x01\x23\x01", 7);
            n += 7;
        }
        deep[n++] = 0;
        deep[n++] = 0x02;
        deep[n++] = 0x05;
        s7p_rd dr = s7p_rd_init(deep, n);
        s7p_buf raw = {0};
        CHECK(!s7p_pvalue_raw(&dr, &raw, 64, NULL, NULL));
        s7p_buf_free(&raw);
    }

    /* values both ways, with the PValue a write sends */
    CHECK(s7p_roundtrip(S7P_SDT_BOOL, 0, "true", "000101", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_BOOL, 0, "false", "000100", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_BYTE, 0, "171", "000aab", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_CHAR, 0, "\"A\"", "000241", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_WORD, 0, "4660", "000b1234", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_INT, 0, "-2", "0007fffe", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_DWORD, 0, "305419896", "000c12345678", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_DINT, 0, "-5", "00087b", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_DINT, 0, "2147483647", "000887ffffff7f", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_REAL, 0, "21.5", "000e41ac0000", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_LREAL, 0, "1.5", "000f3ff8000000000000", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_USINT, 0, "200", "0002c8", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_SINT, 0, "-128", "000680", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_UINT, 0, "65535", "0003ffff", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_UDINT, 0, "4294967295", "00048fffffff7f", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_LINT, 0, "-1", "00097f", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_ULINT, 0, "1000", "00058768", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_LWORD, 0, "1", "000d0000000000000001", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_TIME, 0, "-1500", NULL, NULL));
    CHECK(s7p_roundtrip(S7P_SDT_TOD, 0, "45296789", NULL, NULL));
    CHECK(s7p_roundtrip(S7P_SDT_DATE, 0, "\"2024-02-29T00:00:00.000Z\"", "000330bd", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_DT, 0, "\"2024-02-29T13:45:30.123Z\"", "1002082402291345301235", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_S5TIME, 0, "2500", "000b0250", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_STRING, 4, "\"ab\"", "100206" "040261620000", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_WSTRING, 2, "\"a\xe2\x82\xac\"", "100304" "0002000200612" "0ac", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_WCHAR, 0, "\"\xe2\x82\xac\"", "000320ac", NULL));
    CHECK(s7p_roundtrip(S7P_SDT_LTIME, 0, "-1000000", NULL, NULL));
    CHECK(s7p_roundtrip(S7P_SDT_LTOD, 0, "86399999999999", NULL, NULL));
    CHECK(s7p_roundtrip(S7P_SDT_LDT, 0, "\"2024-02-29T13:45:30.123Z\"", NULL, NULL));
    CHECK(s7p_rejects(S7P_SDT_INT, 0, "32768"));
    CHECK(s7p_rejects(S7P_SDT_INT, 0, "1.5"));
    CHECK(s7p_rejects(S7P_SDT_USINT, 0, "-1"));
    CHECK(s7p_rejects(S7P_SDT_BOOL, 0, "\"x\""));
    CHECK(s7p_rejects(S7P_SDT_STRING, 2, "\"abc\""));
    CHECK(s7p_rejects(S7P_SDT_STRING, 0, "\"a\""));   /* declared length unknown */
    CHECK(s7p_rejects(S7P_SDT_WCHAR, 0, "\"ab\""));
    CHECK(s7p_rejects(S7P_SDT_LTOD, 0, "86400000000000"));
    CHECK(s7p_rejects(S7P_SDT_LTIME, 0, "1e300"));
    CHECK(s7p_rejects(S7P_SDT_LDT, 0, "\"1969-12-31T23:59:59Z\""));
    CHECK(s7p_rejects(S7P_SDT_STRUCT, 0, "1"));
    CHECK(s7p_rejects(S7P_SDT_DTL, 0, "\"2024-01-01T00:00:00Z\""));
    CHECK(s7p_rejects(S7P_SDT_REAL, 0, NULL));
    /* what a PLC holds that is not a value of the type */
    const char *why;
    CHECK(s7p_decode_value(S7P_SDT_REAL, (const uint8_t *)"\x41\xac\x00", 3, &why) == NULL);
    CHECK(s7p_decode_value(S7P_SDT_STRING, (const uint8_t *)"\x04\x05" "abcd", 6, &why) == NULL);  /* len > max */
    CHECK(s7p_decode_value(S7P_SDT_STRING, (const uint8_t *)"\x04\x03" "ab", 4, &why) == NULL);    /* cut short */
    CHECK(s7p_decode_value(S7P_SDT_WSTRING, (const uint8_t *)"\x00\x02\x00\x03\x00\x61", 6, &why) == NULL);
    CHECK(s7p_decode_value(S7P_SDT_WCHAR, (const uint8_t *)"\xd8\x00", 2, &why) == NULL);
    CHECK(s7p_decode_value(S7P_SDT_LTOD, (const uint8_t *)"\xff\xff\xff\xff\xff\xff\xff\xff", 8, &why) == NULL);
    CHECK(s7p_decode_value(S7P_SDT_LDT, (const uint8_t *)"\xff\xff\xff\xff\xff\xff\xff\xff", 8, &why) == NULL);
    CHECK(s7p_decode_value(S7P_SDT_BOOL, NULL, 0, &why) == NULL);
    CHECK(s7p_decode_value(99, (const uint8_t *)"\x00", 1, &why) == NULL);
    /* a DTL: eight members */
    {
        s7p_buf pv[8] = {{0}}, raw[8] = {{0}};
        cJSON *v = cJSON_CreateString("2024-02-29T13:45:30.123Z");
        gw_err err = {0};
        bool ok = s7p_dtl_encode(v, pv, &err);
        for (int i = 0; ok && i < 8; i++) {
            s7p_rd r = s7p_rd_init(pv[i].p, pv[i].n);
            ok = s7p_pvalue_raw(&r, &raw[i], 16, NULL, NULL);
        }
        CHECK(ok && hex_is(pv[0].p, pv[0].n, "000307e8") && hex_is(pv[7].p, pv[7].n, "0004bad3a940"));
        cJSON *d = ok ? s7p_dtl_decode(raw, &why) : NULL;
        CHECK(d && cJSON_IsString(d) && !strcmp(d->valuestring, "2024-02-29T13:45:30.123Z"));
        cJSON_Delete(d);
        raw[3].n = 0; /* a member missing */
        CHECK(s7p_dtl_decode(raw, &why) == NULL);
        for (int i = 0; i < 8; i++) s7p_buf_free(&pv[i]), s7p_buf_free(&raw[i]);
        cJSON_Delete(v);
        gw_err_clear(&err);
    }

    /* frames: a request with the integrity id spliced in comes back through the unframer */
    {
        s7p_buf req = {0}, out = {0};
        const uint8_t payload[] = {0xAA, 0xBB, 0, 0, 0, 0};
        s7p_request(&req, S7P_V2, S7P_FN_GET_MULTI, 7, 0x123, 0x34, payload, sizeof payload, 300, 4);
        /* 22 bytes: the 14-byte header, the payload with the id (300) before its last 4 bytes */
        CHECK(hex_is(req.p, req.n, "72020016" "310000054c0000000700000123" "34" "aabb" "822c" "00000000" "72020000"));
        size_t used = 0;
        int ver = 0;
        const char *w = NULL;
        CHECK(s7p_unframe(req.p, req.n, &used, &ver, &out, &w) == S7P_PDU && used == req.n && ver == S7P_V2 &&
              out.n == req.n - 8);
        for (size_t cut = 0; cut < req.n; cut++)
            CHECK(s7p_unframe(req.p, cut, &used, &ver, &out, &w) == S7P_NEED_MORE);
        s7p_buf_free(&req);
        s7p_buf_free(&out);
    }
    {
        s7p_buf out = {0};
        size_t used = 0;
        /* two fragments, then the trailer */
        CHECK(s7p_unframe_hex("72020002aabb" "72020001cc" "72020000", &used, &out) == S7P_PDU && used == 15 &&
              hex_is(out.p, out.n, "aabbcc"));
        /* a confirmation SystemEvent between the fragments is skipped */
        CHECK(s7p_unframe_hex("72020002aabb" "72fe0010" "00000000000000000000000000000000" "72020001cc" "72020000", &used,
                              &out) == S7P_PDU &&
              hex_is(out.p, out.n, "aabbcc"));
        CHECK(s7p_unframe_hex("72fe0010" "00000000000000000000000000000000", &used, &out) == S7P_EVENT && used == 20);
        CHECK(s7p_unframe_hex("73020001aa72020000", &used, &out) == S7P_BAD);  /* no magic */
        CHECK(s7p_unframe_hex("72090001aa72090000", &used, &out) == S7P_BAD);  /* unknown version */
        CHECK(s7p_unframe_hex("72020000", &used, &out) == S7P_BAD);            /* empty */
        CHECK(s7p_unframe_hex("72020001aa72030001bb72030000", &used, &out) == S7P_BAD); /* version changes */
        CHECK(s7p_unframe_hex("72020005aabb", &used, &out) == S7P_NEED_MORE);
        CHECK(s7p_unframe_hex("72fe0004aabbccdd" "72020001aa72020000", &used, &out) == S7P_EVENT); /* its own */
        CHECK(s7p_unframe_hex("72020001aa" "72fe0004aabbccdd" "72020000", &used, &out) == S7P_BAD); /* malformed event */
        s7p_buf_free(&out);
    }
    {
        int64_t rv = 0;
        uint8_t ev[64] = {0};
        CHECK(s7p_system_event(ev, 16, &rv) == 0);
        CHECK(s7p_system_event(ev, 15, &rv) == -1);
        /* a Struct with ReturnValue (40305) negative: fatal */
        size_t n = unhex("00000000000000000000000000000000" "00000017" "00000000" "00009d71" "00000009"
                         "8000000000000001" "00000000",
                         ev);
        CHECK(s7p_system_event(ev, n, &rv) == 1 && rv < 0);
        CHECK(s7p_system_event(ev, n - 6, &rv) == -1);
        /* fuzz: a type word with the top bit set (was a signed shift) */
        memset(ev, 0xff, 20);
        CHECK(s7p_system_event(ev, 20, &rv) == 0);
    }

    /* GetMulti replies */
    {
        s7p_result res[3] = {{0}};
        /* rv 0; item 1 a REAL, item 2 an error, end markers */
        CHECK(s7p_get_multi_hex("00" "01000e41ac0000" "00" "02" "8204" "00", 2, res) == 0 && res[0].ok &&
              hex_is(res[0].raw.p, res[0].raw.n, "41ac0000") && !res[1].ok && res[1].error == 0x104);
        CHECK(s7p_get_multi_hex("00" "01000e41ac0000" "00" "00", 2, res) == -2);        /* item 2 unanswered */
        CHECK(s7p_get_multi_hex("00" "03000e41ac0000" "00" "00", 2, res) == -2);        /* not asked for */
        CHECK(s7p_get_multi_hex("00" "01000e41ac0000" "01000e41ac0000" "00" "00", 2, res) == -2); /* twice */
        CHECK(s7p_get_multi_hex("00" "01000e41ac", 1, res) == -2);                     /* cut short */
        CHECK(s7p_get_multi_hex("", 1, res) == -2);
        CHECK(s7p_get_multi_hex("ff" "00" "00", 1, res) <= -1);                         /* failed as a whole */
        CHECK(s7p_get_multi_hex("0500" "000400000000", 1, res) == 0 && res[0].ok && hex_is(res[0].raw.p, 1, "05"));
        for (int i = 0; i < 3; i++) s7p_buf_free(&res[i].raw);
        uint64_t errs[2], rv;
        uint8_t b[16];
        size_t n = unhex("00" "028204" "00", b);
        CHECK(s7p_parse_set_multi(b, n, errs, 2, &rv, &why) == 0 && errs[0] == 0 && errs[1] == 0x104);
        n = unhex("00" "038204" "00", b);
        CHECK(s7p_parse_set_multi(b, n, errs, 2, &rv, &why) == -2);
        n = unhex("00" "0281", b);
        CHECK(s7p_parse_set_multi(b, n, errs, 2, &rv, &why) == -2);
    }

    /* garbage the catalog parsers must refuse without crashing */
    {
        const char *junk[] = {"", "00", "ff", "00a1", "00a100000000", "0000a1ffffffff", "00a10000021000000000"};
        for (size_t i = 0; i < sizeof junk / sizeof *junk; i++) {
            uint8_t b[64];
            size_t n = unhex(junk[i], b);
            s7p_db *dbs = NULL;
            size_t ndbs = 0;
            s7p_types t = {0};
            const char *w = NULL;
            if (s7p_parse_program(b, n, &dbs, &ndbs, &w)) s7p_dbs_free(dbs, ndbs);
            if (s7p_parse_types(b, n, &t, &w)) s7p_types_free(&t);
            s7p_created c = {0};
            if (s7p_parse_create_object(b, n, &c, &w)) s7p_created_free(&c);
            uint32_t level;
            s7p_buf ch = {0};
            (void)s7p_parse_protection_level(b, n, &level);
            (void)s7p_parse_gvs_bytes(b, n, &ch);
            s7p_buf_free(&ch);
        }
        CHECK(true);
    }

    /* firmware -> legitimation */
    CHECK(s7p_legit_mode_of("1;6ES7 511-1AK02-0AB0 ;V2.8") == S7P_LEGIT_NONE);
    CHECK(s7p_legit_mode_of("1;6ES7 511-1AK02-0AB0 ;V2.9") == S7P_LEGIT_LEGACY);
    CHECK(s7p_legit_mode_of("1;6ES7 511-1AK02-0AB0 ;V3.1") == S7P_LEGIT_NEW);
    CHECK(s7p_legit_mode_of("1;6ES7 214-1AG40-0XB0 ;V4.2") == S7P_LEGIT_NONE);
    CHECK(s7p_legit_mode_of("1;6ES7 214-1AG40-0XB0 ;V4.5") == S7P_LEGIT_LEGACY);
    CHECK(s7p_legit_mode_of("1;6ES7 214-1AG40-0XB0 ;V4.7") == S7P_LEGIT_NEW);
    CHECK(s7p_legit_mode_of("garbage") == -1);
    {
        uint8_t out[20], ch[20] = {0};
        CHECK(s7p_legit_legacy("secret", ch, 20, out));
        /* SHA-1("secret") XOR zeros */
        CHECK(hex_is(out, 20, "e5e9fa1ba31ecd1ae84f75caaa474f3a663f05f4"));
        CHECK(!s7p_legit_legacy("secret", ch, 19, out));
    }

    /* symbol names */
    CHECK(s7p_path_is("\"Data\".temperature", "\"Data\".temperature"));
    CHECK(s7p_path_is("Data.temperature", "\"Data\".temperature"));
    CHECK(s7p_path_is("\"Motor_DB\".speed[2]", "\"Motor_DB\".speed[2]"));
    CHECK(s7p_path_is("DB.s[1, -2].\"a.b\"", "\"DB\".s[1,-2].\"a.b\""));
    CHECK(s7p_path_is("\"My \"\"DB\"\"\".x", "\"My \"\"DB\"\"\".x"));
    CHECK(s7p_path_is("Data", "\"Data\""));
    CHECK(s7p_path_is("", NULL));
    CHECK(s7p_path_is("[1]", NULL));
    CHECK(s7p_path_is("Data.", NULL));
    CHECK(s7p_path_is("Data..x", NULL));
    CHECK(s7p_path_is("Data.x[", NULL));
    CHECK(s7p_path_is("Data.x[1", NULL));
    CHECK(s7p_path_is("Data.x[a]", NULL));
    CHECK(s7p_path_is("Data.x[1,2,3,4,5,6,7]", NULL));
    CHECK(s7p_path_is("Data.x[99999999999]", NULL));
    CHECK(s7p_path_is("\"Data", NULL));
    CHECK(s7p_path_is("\"Data\"x", NULL));
    CHECK(s7p_path_is("Data.x]", NULL));

    /* array element ids: 1-dim with a lower bound, 2-dim (stored backwards), padded Bool rows */
    {
        const char *w = NULL;
        s7p_member a = {.ndims = 1, .lower = {1}, .count = {10}, .total = 10, .sdt = S7P_SDT_INT};
        CHECK(s7p_element_id(&a, (int32_t[]){1}, 1, &w) == 0);
        CHECK(s7p_element_id(&a, (int32_t[]){10}, 1, &w) == 9);
        CHECK(s7p_element_id(&a, (int32_t[]){11}, 1, &w) == -1);
        CHECK(s7p_element_id(&a, (int32_t[]){0}, 1, &w) == -1);
        CHECK(s7p_element_id(&a, (int32_t[]){1, 1}, 2, &w) == -1);
        /* Array[0..1, 0..2]: stored as [0] = the last dimension (3), [1] = the first (2) */
        s7p_member m = {.ndims = 2, .mdim = true, .lower = {0, 0}, .count = {3, 2}, .total = 6, .sdt = S7P_SDT_INT};
        CHECK(s7p_element_id(&m, (int32_t[]){0, 0}, 2, &w) == 0);
        CHECK(s7p_element_id(&m, (int32_t[]){0, 2}, 2, &w) == 2);
        CHECK(s7p_element_id(&m, (int32_t[]){1, 0}, 2, &w) == 3);
        CHECK(s7p_element_id(&m, (int32_t[]){1, 3}, 2, &w) == -1);
        m.sdt = S7P_SDT_BOOL;
        CHECK(s7p_element_id(&m, (int32_t[]){1, 0}, 2, &w) == 8);
        CHECK(s7p_element_id(&a, (int32_t[]){INT32_MIN}, 1, &w) == -1);
    }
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

/* ---- edge fleet: signatures, config envelopes, secrets, status messages */
static const cJSON *find_kind(const cJSON *list, const char *kind) {
    const cJSON *o;
    cJSON_ArrayForEach(o, list) if (gw_str_eq(gw_json_str(o, "kind", ""), kind)) return o;
    return NULL;
}

static void test_edge_deploy(void) {
    /* names: DNS-1123 labels, unique */
    char *n1 = gw_fleet_kube_name("cell1-ads"), *n2 = gw_fleet_kube_name("Cell1_ADS"), *n3 = gw_fleet_kube_name("cell1.ads");
    CHECK_STR(n1, "opcua-edge-cell1-ads");
    CHECK(gw_starts_with(n2, "opcua-edge-cell1-ads-") && strlen(n2) == strlen("opcua-edge-cell1-ads-") + 8);
    CHECK(strcmp(n2, n3) && strcmp(n1, n3));
    char longid[129];
    memset(longid, 'a', 128);
    longid[128] = 0;
    char *n4 = gw_fleet_kube_name(longid), *n5 = gw_fleet_kube_name("x-");
    CHECK(strlen(n4) <= 63 && n5[strlen(n5) - 1] != '-');
    for (const char *c = n4; *c; c++) CHECK(islower((unsigned char)*c) || isdigit((unsigned char)*c) || *c == '-');
    free(n1);
    free(n2);
    free(n3);
    free(n4);
    free(n5);
    char *fid = gw_fleet_kube_fleet_id("ed25519:A6EHv/POEL4dcN0Y50vAmWfk1jCbpQ1fHdyGZBJVMbg=");
    CHECK(strlen(fid) == 12);
    char *sel = gw_fleet_kube_selector(fid);
    CHECK(strstr(sel, "app.kubernetes.io%2Fmanaged-by%3Dopcua-server-fleet%2C") && strstr(sel, fid));
    free(sel);

    /* manifests: secrets only as references */
    cJSON *entry = cJSON_Parse("{\"id\":\"cell1-ads\",\"group_id\":\"G\",\"connector\":{\"kind\":\"ads\",\"config\":{\"host\":\"h\","
                               "\"route\":{\"password\":\"${secret:plc_password}\",\"username\":\"${secret:plc_user}\"}}},"
                               "\"points\":[],\"deploy\":{\"enabled\":true,\"secret\":\"cell1\",\"node_selector\":{\"zone\":\"a\"}}}");
    cJSON *kcfg = cJSON_Parse("{\"image\":\"img:1\",\"broker_secret\":\"brk\",\"storage\":{\"size\":\"10Mi\"},\"labels\":{\"team\":\"ot\"}}");
    gw_fleet_kube_in in = {"cell1-ads", entry, kcfg, "plant1", "ed25519:KEY", "central", "mqtt://b:1883", fid};
    char *hash = NULL, *why = NULL;
    cJSON *list = gw_fleet_kube_manifests(&in, &hash, &why);
    CHECK(list && hash && strlen(hash) == 16 && cJSON_GetArraySize(list) == 3);
    CHECK(gw_str_eq(gw_json_str(cJSON_GetArrayItem(list, 0), "kind", ""), "PersistentVolumeClaim"));
    char *text = gw_json_print(list);
    CHECK(text && !strstr(text, "${secret:") && strstr(text, "\"secretKeyRef\"") && strstr(text, "\"team\":\"ot\""));
    free(text);
    const cJSON *cm = find_kind(list, "ConfigMap"), *dep = find_kind(list, "Deployment");
    CHECK(cm && dep);
    cJSON *boot = cJSON_Parse(gw_json_str(cJSON_GetObjectItem(cm, "data"), "config.json", ""));
    cJSON *errs = cJSON_IsObject(boot) ? gw_config_validate(boot) : NULL;
    CHECK(errs && cJSON_GetArraySize(errs) == 0);
    if (cJSON_GetArraySize(errs)) {
        char *e = gw_json_print(errs);
        fprintf(stderr, "  bootstrap: %s\n", e);
        free(e);
    }
    cJSON_Delete(errs);
    cJSON *edge = gw_json_pointer(boot, "/hub/edge");
    CHECK_STR(gw_json_str(edge, "id", ""), "cell1-ads");
    CHECK_STR(gw_json_str(cJSON_GetObjectItem(edge, "secrets"), "plc_password", ""), "${EDGE_SECRET_0}");
    CHECK_STR(gw_json_str(cJSON_GetObjectItem(edge, "secrets"), "plc_user", ""), "${EDGE_SECRET_1}");
    CHECK_STR(gw_json_str(cJSON_GetObjectItem(edge, "broker"), "password", ""), "${EDGE_BROKER_PASSWORD}");
    CHECK_STR(gw_json_str(cJSON_GetObjectItem(edge, "central"), "host_id", ""), "central");
    CHECK_STR(gw_json_str(gw_json_pointer(boot, "/hub"), "listen", ""), "127.0.0.1:8080");
    cJSON_Delete(boot);
    const cJSON *ctr = gw_json_pointer((cJSON *)dep, "/spec/template/spec/containers/0");
    CHECK_STR(gw_json_str(ctr, "image", ""), "img:1");
    const cJSON *env0 = gw_json_pointer((cJSON *)ctr, "/env/0");
    CHECK_STR(gw_json_str(env0, "name", ""), "EDGE_SECRET_0");
    CHECK_STR(gw_json_str(gw_json_pointer((cJSON *)env0, "/valueFrom/secretKeyRef"), "key", ""), "plc_password");
    CHECK_STR(gw_json_str(gw_json_pointer((cJSON *)env0, "/valueFrom/secretKeyRef"), "name", ""), "cell1");
    CHECK_STR(gw_json_str(gw_json_pointer((cJSON *)dep, "/spec/template/spec/nodeSelector"), "zone", ""), "a");
    CHECK_STR(gw_json_str(gw_json_pointer((cJSON *)dep, "/metadata/annotations"), GW_KUBE_ANN_EDGE_ID, ""), "cell1-ads");
    CHECK_STR(gw_json_str(gw_json_pointer((cJSON *)dep, "/metadata"), "namespace", ""), "plant1");
    CHECK(cJSON_IsTrue(gw_json_pointer((cJSON *)ctr, "/securityContext/readOnlyRootFilesystem")));
    CHECK_STR(gw_json_str(gw_json_pointer((cJSON *)dep, "/spec/template/spec/volumes/1/persistentVolumeClaim"), "claimName", ""),
              "opcua-edge-cell1-ads");
    /* the same input, the same hash; a change, another */
    char *h2 = NULL;
    cJSON *again = gw_fleet_kube_manifests(&in, &h2, &why);
    CHECK_STR(h2, hash);
    cJSON_Delete(again);
    free(h2);
    cJSON_ReplaceItemInObject(kcfg, "image", cJSON_CreateString("img:2"));
    again = gw_fleet_kube_manifests(&in, &h2, &why);
    CHECK(h2 && strcmp(h2, hash));
    cJSON_Delete(again);
    free(h2);
    cJSON_Delete(list);
    free(hash);
    /* a secret without deploy.secret; no image */
    cJSON_DeleteItemFromObject(cJSON_GetObjectItem(entry, "deploy"), "secret");
    CHECK(!gw_fleet_kube_manifests(&in, &hash, &why) && why && strstr(why, "deploy.secret"));
    free(why);
    why = NULL;
    cJSON_DeleteItemFromObject(kcfg, "image");
    CHECK(!gw_fleet_kube_manifests(&in, &hash, &why) && why);
    free(why);
    cJSON_Delete(entry);
    cJSON_Delete(kcfg);

    /* states from the API's lists */
    cJSON *deps = cJSON_Parse(
        "{\"items\":[{\"metadata\":{\"name\":\"a\",\"annotations\":{\"opcua-server.io/edge-id\":\"e1\"}},\"status\":{\"readyReplicas\":1}},"
        "{\"metadata\":{\"name\":\"b\",\"annotations\":{\"opcua-server.io/edge-id\":\"e2\"}},\"status\":{}},"
        "{\"metadata\":{\"name\":\"c\",\"annotations\":{\"opcua-server.io/edge-id\":\"e3\"}},\"status\":{\"conditions\":"
        "[{\"type\":\"Progressing\",\"status\":\"False\",\"reason\":\"ProgressDeadlineExceeded\"}]}},"
        "{\"metadata\":{\"name\":\"x\"}}, 7, {\"metadata\":{\"annotations\":{\"opcua-server.io/edge-id\":5}}}]}");
    cJSON *pods = cJSON_Parse(
        "{\"items\":[{\"metadata\":{\"name\":\"b-1\",\"annotations\":{\"opcua-server.io/edge-id\":\"e2\"}},\"status\":{\"phase\":\"Pending\","
        "\"containerStatuses\":[{\"restartCount\":3,\"state\":{\"waiting\":{\"reason\":\"ImagePullBackOff\",\"message\":\"no\"}}}]}},"
        "{\"metadata\":{\"name\":\"zz\",\"annotations\":{\"opcua-server.io/edge-id\":\"nope\"}}}]}");
    cJSON *st = gw_fleet_kube_states(deps, pods);
    CHECK_STR(gw_json_str(cJSON_GetObjectItem(st, "e1"), "state", ""), "running");
    CHECK_STR(gw_json_str(cJSON_GetObjectItem(st, "e2"), "state", ""), "failed");
    CHECK_STR(gw_json_str(cJSON_GetObjectItem(st, "e2"), "reason", ""), "ImagePullBackOff");
    CHECK(gw_json_num(cJSON_GetObjectItem(st, "e2"), "restarts", 0) == 3);
    CHECK_STR(gw_json_str(cJSON_GetObjectItem(st, "e3"), "reason", ""), "ProgressDeadlineExceeded");
    CHECK(cJSON_GetArraySize(st) == 3);
    cJSON_Delete(st);
    st = gw_fleet_kube_states(NULL, cJSON_GetObjectItem(pods, "nope"));
    CHECK(cJSON_IsObject(st) && cJSON_GetArraySize(st) == 0);
    cJSON_Delete(st);
    cJSON_Delete(deps);
    cJSON_Delete(pods);
    free(fid);
}

static void test_edge_fleet(void) {
    char *priv = gw_sign_keygen(), *other = gw_sign_keygen();
    CHECK(gw_sign_is_key(priv) && strcmp(priv, other));
    char *pub = gw_sign_public(priv), *opub = gw_sign_public(other);
    CHECK(gw_sign_is_key(pub) && !gw_sign_public("ed25519:AAAA") && !gw_sign_public("rsa:x") && !gw_sign_public(NULL));
    char *sig = gw_sign(priv, "hello", 5);
    CHECK(sig && gw_sign_verify(pub, "hello", 5, sig));
    CHECK(!gw_sign_verify(pub, "hellp", 5, sig) && !gw_sign_verify(opub, "hello", 5, sig));
    CHECK(!gw_sign_verify(pub, "hello", 5, "ed25519:AAAA") && !gw_sign_verify("ed25519:", "hello", 5, sig) &&
          !gw_sign_verify(pub, "hello", 5, "") && !gw_sign_verify(NULL, "hello", 5, sig) && !gw_sign_verify(pub, "hello", 5, NULL));
    /* RFC 8032 test vector 1: the empty message */
    char *vec = gw_sign_public("ed25519:nWGxne/9WmC6hEr0kuwsxERJxWl7MmkZcDusAxyuf2A=");
    CHECK_STR(vec, "ed25519:11qYAYKxCrfVS/7TyWQHOg7hcvPapiMlrwIaaPcHURo=");
    free(vec);

    cJSON *doc = cJSON_Parse("{\"edge_id\":\"e1\",\"version\":7,\"points\":[]}");
    char *msg = gw_edge_seal(doc, priv), *why = NULL;
    cJSON *got = gw_edge_open_envelope(msg, strlen(msg), pub, "e1", &why);
    CHECK(got && !why && gw_json_num(got, "version", 0) == 7);
    cJSON_Delete(got);
    got = gw_edge_open_envelope(msg, strlen(msg), opub, "e1", &why);
    CHECK(!got && why && strstr(why, "signature"));
    free(why);
    got = gw_edge_open_envelope(msg, strlen(msg), pub, "e2", &why);
    CHECK(!got && why && strstr(why, "'e1'"));
    free(why);
    got = gw_edge_open_envelope(msg, strlen(msg) - 1, pub, "e1", &why);
    CHECK(!got && why);
    free(why);
    free(msg);
    static const char *const BAD[] = {"{\"edge_id\":\"e1\",\"version\":0}", "{\"edge_id\":\"e1\",\"version\":1.5}",
                                      "{\"edge_id\":\"e1\"}", "[1]", "{\"edge_id\":\"e1\",\"version\":1e300}"};
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++) {
        cJSON *d = cJSON_Parse(BAD[i]);
        msg = gw_edge_seal(d, priv);
        got = gw_edge_open_envelope(msg, strlen(msg), pub, "e1", &why);
        CHECK(!got && why);
        free(why);
        free(msg);
        cJSON_Delete(d);
    }
    CHECK(!gw_edge_seal(doc, "ed25519:AAAA"));
    cJSON_Delete(doc);
    got = gw_edge_open_envelope("{\"config\":1}", 12, pub, "e1", &why);
    CHECK(!got && why);
    free(why);

    cJSON *secrets = cJSON_Parse("{\"pw\":\"s3cret\",\"user\":\"admin\"}");
    cJSON *cfg = cJSON_Parse("{\"a\":\"${secret:pw}\",\"b\":[\"x${secret:user}y${secret:pw}\"],\"c\":{\"d\":\"${secret:nope}\"},"
                             "\"e\":\"${secret:pw\",\"f\":7}");
    gw_strv missing = {0};
    gw_edge_resolve_secrets(cfg, secrets, &missing);
    CHECK_STR(gw_json_str(cfg, "a", ""), "s3cret");
    CHECK_STR(cJSON_GetArrayItem(cJSON_GetObjectItem(cfg, "b"), 0)->valuestring, "xadminys3cret");
    CHECK(missing.n == 1 && !strcmp(missing.v[0], "nope"));
    CHECK_STR(gw_json_str(cfg, "e", ""), "${secret:pw"); /* not a reference */
    gw_strv_free(&missing);
    cJSON_Delete(cfg);
    cJSON_Delete(secrets);

    CHECK(gw_edge_valid_id("plant1-line3.plc_17") && !gw_edge_valid_id("a/b") && !gw_edge_valid_id("a+b") &&
          !gw_edge_valid_id("") && !gw_edge_valid_id(NULL) && !gw_edge_valid_id("a b"));
    char *topic = gw_edge_topic("e1", "config");
    CHECK_STR(topic, "uns/$edge/e1/config");
    free(topic);
    CHECK_STR(gw_edge_bridge_type("s7plus"), "s7plus-to-opcua");
    CHECK(!gw_edge_bridge_type("rest") && !gw_edge_bridge_type(NULL));

    cJSON *st = gw_fleet_parse_status("{\"state\":\"running\",\"applied\":3}", 33);
    CHECK(st && gw_json_num(st, "applied", 0) == 3);
    cJSON_Delete(st);
    CHECK(!gw_fleet_parse_status("{\"state\":1}", 11) && !gw_fleet_parse_status("{\"state\":\"x\",\"applied\":\"3\"}", 28) &&
          !gw_fleet_parse_status("", 0) && !gw_fleet_parse_status("nope", 4));
    free(sig);
    free(pub);
    free(opub);
    free(priv);
    free(other);
}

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

static const cip_template *cip_test_lookup(void *ctx, bool by_handle, uint16_t key) {
    const cip_template *t = ctx;
    for (int i = 0; i < 2; i++)
        if (by_handle ? t[i].handle == key : t[i].instance == key) return &t[i];
    return NULL;
}

static char *cip_test_decode(const uint8_t *d, size_t n, int count, bool as_array, int bit, void *ctx) {
    uint16_t type = 0, handle = 0;
    char *why = NULL;
    cJSON *v = cip_decode(d, n, count, as_array, bit, cip_test_lookup, ctx, &type, &handle, &why);
    char *s = v ? cJSON_PrintUnformatted(v) : gw_printf("error: %s", why ? why : "?");
    cJSON_Delete(v);
    free(why);
    return s;
}

static void test_cip(void) {
    cip_addr a;
    char *why = NULL;
    /* addresses */
    CHECK(cip_parse_address("Speed", &a, &why) && a.eplen == 8 && !memcmp(a.epath, "\x91\x05Speed\x00", 8) &&
          a.bit == -1 && a.count == 1 && !a.has_count && !a.type);
    CHECK(cip_parse_address("Motor1.Speed:REAL", &a, &why) && a.type == CIP_REAL && a.eplen == 8 + 8);
    CHECK(cip_parse_address("Program:Main.Count", &a, &why) && a.program && a.epath[0] == 0x91 && a.epath[1] == 12 &&
          !memcmp(a.epath + 2, "Program:Main", 12));
    CHECK(cip_parse_address("Grid[1,2]", &a, &why) && a.eplen == 6 + 4 && a.epath[6] == 0x28 && a.epath[7] == 1 &&
          a.epath[8] == 0x28 && a.epath[9] == 2);
    CHECK(cip_parse_address("Trend[300]", &a, &why) && a.epath[8] == 0x29 && a.epath[10] == 0x2C && a.epath[11] == 1);
    CHECK(cip_parse_address("Big[70000]", &a, &why) && a.epath[6] == 0x2A);
    CHECK(cip_parse_address("Status.3", &a, &why) && a.bit == 3 && a.eplen == 8);
    CHECK(cip_parse_address("Speeds[0]{10}", &a, &why) && a.count == 10 && a.has_count);
    CHECK(cip_parse_address("Name:STRING", &a, &why) && a.type == CIP_TYPE_STRING);
    static const char *const BAD[] = {"", "Bad Name", "1abc", "A..B", "A[", "A[1,2,3,4]", "A{0}", "A{100000}", "A:FOO",
                                      "A[-1]", "A.", ".A", "Program:", "A.99", "A]", NULL};
    for (int i = 0; BAD[i]; i++) {
        if (cip_parse_address(BAD[i], &a, &why)) {
            fprintf(stderr, "cip address '%s' was accepted\n", BAD[i]);
            CHECK(!"a malformed CIP address is refused");
        }
        free(why);
        why = NULL;
    }
    char longname[600];
    memset(longname, 'a', sizeof longname - 1);
    longname[sizeof longname - 1] = 0;
    CHECK(!cip_parse_address(longname, &a, &why));
    free(why);
    why = NULL;

    /* route paths */
    uint8_t route[64];
    size_t rlen = 0;
    CHECK(cip_parse_route("1,0", route, sizeof route, &rlen, &why) && rlen == 2 && route[0] == 1 && route[1] == 0);
    CHECK(cip_parse_route("", route, sizeof route, &rlen, &why) && rlen == 0);
    CHECK(cip_parse_route("1,0,2,192.168.1.5,1,0", route, sizeof route, &rlen, &why) && route[2] == 0x12 &&
          route[3] == 11 && !memcmp(route + 4, "192.168.1.5", 11) && route[15] == 0 && rlen == 18);
    CHECK(!cip_parse_route("1", route, sizeof route, &rlen, &why));
    free(why);
    why = NULL;
    CHECK(!cip_parse_route("1,x", route, sizeof route, &rlen, &why));
    free(why);
    why = NULL;

    /* framing */
    uint8_t buf[600];
    size_t n = cip_encap_build(buf, sizeof buf, 0x65, 0, 0x1122334455667788ULL, (const uint8_t *)"\x01\x00\x00\x00", 4);
    CHECK(n == 28 && buf[0] == 0x65 && buf[2] == 4 && buf[12] == 0x88 && buf[19] == 0x11);
    cip_encap h;
    CHECK(cip_encap_parse(buf, &h) == NULL && h.command == 0x65 && h.length == 4 && h.context == 0x1122334455667788ULL);
    buf[2] = 0xFF, buf[3] = 0xFF;
    CHECK(cip_encap_parse(buf, &h) != NULL); /* longer than CIP_MAX_FRAME */
    n = cip_rr_build(buf, sizeof buf, 5, (const uint8_t *)"\x4c\x00", 2);
    CHECK(n == 16 + 2 && buf[6] == 2 && buf[12] == 0xB2 && buf[14] == 2);
    const uint8_t *msg = NULL;
    size_t mlen = 0;
    CHECK(cip_rr_parse(buf, n, &msg, &mlen) == NULL && mlen == 2 && msg[0] == 0x4c);
    CHECK(cip_rr_parse(buf, n - 1, &msg, &mlen) != NULL);
    uint8_t lp[12];
    CHECK(cip_logical_path(lp, 0x6B, 5, -1) == 4 && lp[0] == 0x20 && lp[1] == 0x6B && lp[2] == 0x24 && lp[3] == 5);
    CHECK(cip_logical_path(lp, 0x6B, 0x1234, 1) == 8 && lp[2] == 0x25 && lp[4] == 0x34 && lp[5] == 0x12);
    CHECK(cip_logical_path(lp, 0x6B, 0x12345, -1) == 8 && lp[2] == 0x26);
    uint8_t req[64];
    size_t qn = cip_request(req, sizeof req, 0x4C, a.epath, 0, (const uint8_t *)"\x01\x00", 2);
    CHECK(qn == 4 && req[0] == 0x4C && req[1] == 0);
    n = cip_unconnected_send(buf, sizeof buf, (const uint8_t *)"\x4c\x00\x01", 3, route, 2);
    CHECK(n > 0 && buf[0] == 0x52 && buf[1] == 2 && !memcmp(buf + 2, "\x20\x06\x24\x01", 4) && buf[8] == 3 &&
          buf[13] == 0 /* pad */ && buf[14] == 1 /* route words */ && buf[16] == 1 && buf[17] == 0);

    /* replies */
    cip_reply r;
    CHECK(cip_parse_reply((const uint8_t *)"\xCC\x00\x00\x00\xC4\x00\x2A\x00\x00\x00", 10, &r) && r.service == 0x4C &&
          r.status == 0 && r.len == 6);
    CHECK(cip_parse_reply((const uint8_t *)"\xCD\x00\xFF\x01\x07\x21", 6, &r) && r.status == 0xFF && r.ext == 0x2107);
    CHECK(!cip_parse_reply((const uint8_t *)"\x4C\x00\x00\x00", 4, &r)); /* no reply bit */
    CHECK(!cip_parse_reply((const uint8_t *)"\xCD\x00\xFF\x02\x07\x21", 6, &r)); /* extended status cut off */
    CHECK(strlen(cip_status_text(0x05, 0)) > 0 && strlen(cip_status_text(0x77, 0)) > 0);
    /* Multiple Service Packet */
    const uint8_t *reqs[2] = {(const uint8_t *)"\x4C\x00\x01\x00", (const uint8_t *)"\x4C\x00\x02\x00"};
    size_t lens[2] = {4, 4};
    n = cip_msp_build(buf, sizeof buf, reqs, lens, 2);
    CHECK(n > 0 && buf[0] == 0x0A && buf[6] == 2 && buf[8] == 6 && buf[10] == 10);
    CHECK(cip_msp_build(buf, 8, reqs, lens, 2) == 0);
    const uint8_t mrep[] = {0x8A, 0, 0x1E, 0, 2, 0, 6, 0, 16, 0, 0xCC, 0, 0, 0, 0xC4, 0, 1, 0, 0, 0, 0xCC, 0, 0x05, 0};
    cip_reply sub[2];
    const char *mwhy = NULL;
    CHECK(cip_parse_reply(mrep, sizeof mrep, &r) && cip_msp_parse(&r, sub, 2, &mwhy) && sub[0].status == 0 &&
          sub[0].len == 6 && sub[1].status == 5);
    CHECK(!cip_msp_parse(&r, sub, 3, &mwhy));
    uint8_t bad_off[sizeof mrep];
    memcpy(bad_off, mrep, sizeof mrep);
    bad_off[8] = 200;
    CHECK(cip_parse_reply(bad_off, sizeof bad_off, &r) && !cip_msp_parse(&r, sub, 2, &mwhy));

    /* identity */
    const uint8_t id[] = {1, 0, 14, 0, 166, 0, 33, 11, 0x60, 0x30, 0xEE, 0xFF, 0xC0, 0x00,
                          11, '1', '7', '5', '6', '-', 'L', '8', '3', 'E', '/', 'B'};
    cip_identity ident;
    CHECK(cip_identity_parse(id, sizeof id, &ident) && ident.vendor == 1 && ident.major == 33 && ident.minor == 11 &&
          ident.serial == 0x00C0FFEE && !strcmp(ident.name, "1756-L83E/B"));
    CHECK(!cip_identity_parse(id, sizeof id - 1, &ident));
    CHECK(cip_logix_program(1, 0x3060) == 0 && cip_logix_program(1, 0x3070) == 1 && cip_logix_program(2, 0x3070) == -1);
    CHECK(!cip_major_fault(0x3060) && cip_major_fault(0x3460) && cip_major_fault(0x3860));

    /* tag list */
    const uint8_t syms[] = {0x10, 0, 0, 0, 5, 0, 'S', 'p', 'e', 'e', 'd', 0xCA, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                            0x20, 0, 0, 0, 3, 0, '_', '_', 'X', 0xC4, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                            0x30, 0, 0, 0, 6, 0, 'M', 'o', 't', 'o', 'r', 's', 0x01, 0xA1, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint32_t last = 0;
    const char *swhy = NULL;
    CHECK(cip_symbols_parse(syms, sizeof syms, NULL, NULL, &last, &swhy) == 3 && last == 0x30);
    CHECK(cip_symbols_parse(syms, sizeof syms - 1, NULL, NULL, &last, &swhy) == -1);
    CHECK(cip_symbol_struct(0xA101) && cip_symbol_dims(0xA101) == 1 && cip_symbol_template(0xA101) == 0x101 &&
          cip_symbol_system(0x10C4) && cip_symbol_atomic(0x00CA) == CIP_REAL);
    cip_symbol sy = {.name = "__X", .type = 0xC4};
    CHECK(!cip_symbol_user(&sy));
    snprintf(sy.name, sizeof sy.name, "Local:1:I");
    CHECK(!cip_symbol_user(&sy));
    snprintf(sy.name, sizeof sy.name, "Speed");
    CHECK(cip_symbol_user(&sy));
    sy.type = 0x10C4;
    CHECK(!cip_symbol_user(&sy));

    /* templates: Drive {Amps REAL @0, ZZZZZZZZZZDrive1 SINT @4, Fault BOOL bit 0 @4}, size 8 */
    cip_template tp[2];
    memset(tp, 0, sizeof tp);
    const uint8_t attrs[] = {4, 0, 4, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(!cip_template_attrs(attrs, 4, &tp[0]));
    const uint8_t at2[] = {4, 0, 4, 0, 0, 0, 20, 0, 0, 0, 5, 0, 0, 0, 8, 0, 0, 0, 2, 0, 0, 0, 3, 0, 1, 0, 0, 0, 0x45, 0x23};
    CHECK(cip_template_attrs(at2, sizeof at2, &tp[0]) && tp[0].def_words == 20 && tp[0].size == 8 &&
          tp[0].nmembers == 3 && tp[0].handle == 0x2345);
    tp[0].instance = 0x102;
    gw_sb sb = {0};
    const uint8_t minfo[] = {0, 0, 0xCA, 0, 0, 0, 0, 0, 0, 0, 0xC2, 0, 4, 0, 0, 0, 0, 0, 0xC1, 0, 4, 0, 0, 0};
    gw_sb_addn(&sb, (const char *)minfo, sizeof minfo);
    gw_sb_addn(&sb, "Drive;n\0Amps\0ZZZZZZZZZZDrive1\0Fault\0", 37);
    const char *twhy = NULL;
    CHECK(cip_template_parse((const uint8_t *)sb.buf, sb.len, &tp[0], &twhy) && !strcmp(tp[0].name, "Drive") &&
          !strcmp(tp[0].members[2].name, "Fault") && tp[0].members[1].hidden && !tp[0].string);
    CHECK(!cip_template_parse((const uint8_t *)sb.buf, 20, &tp[0], &twhy)); /* shorter than its member list */
    CHECK(cip_template_parse((const uint8_t *)sb.buf, sb.len, &tp[0], &twhy));
    free(sb.buf);
    cip_template_string(&tp[1]);
    CHECK(tp[1].string && tp[1].handle == CIP_STRING_HANDLE && tp[1].strmax == 82);

    /* decode */
    char *s = cip_test_decode((const uint8_t *)"\xCA\x00\x00\x00\x48\x41", 6, 1, false, -1, tp);
    CHECK_STR(s, "12.5");
    free(s);
    s = cip_test_decode((const uint8_t *)"\xC4\x00\x11\x00\x00\x00", 6, 1, false, 4, tp);
    CHECK_STR(s, "true");
    free(s);
    s = cip_test_decode((const uint8_t *)"\xC3\x00\x01\x00\x02\x00\x03\x00", 8, 3, true, -1, tp);
    CHECK_STR(s, "[1,2,3]");
    free(s);
    s = cip_test_decode((const uint8_t *)"\xC3\x00\x01\x00\x02\x00", 6, 3, true, -1, tp);
    CHECK(!strncmp(s, "error", 5)); /* fewer elements than asked */
    free(s);
    s = cip_test_decode((const uint8_t *)"\xC9\x00\xCB\x04\xFB\x71\x1F\x01\x00\x00", 10, 1, false, -1, tp);
    CHECK_STR(s, "1234567890123");
    free(s);
    uint8_t drive[4 + 8] = {0xA0, 0x02, 0x45, 0x23, 0, 0, 0x60, 0x40, 0x01, 0, 0, 0};
    s = cip_test_decode(drive, sizeof drive, 1, false, -1, tp);
    CHECK_STR(s, "{\"Amps\":3.5,\"Fault\":true}");
    free(s);
    drive[3] = 0x99; /* an unknown handle */
    s = cip_test_decode(drive, sizeof drive, 1, false, -1, tp);
    CHECK(!strncmp(s, "error", 5));
    free(s);
    uint8_t str[4 + 88] = {0xA0, 0x02, 0xCE, 0x0F, 6, 0, 0, 0, 'L', 'i', 'n', 'e', ' ', '1'};
    s = cip_test_decode(str, sizeof str, 1, false, -1, tp);
    CHECK_STR(s, "\"Line 1\"");
    free(s);
    str[4] = 200; /* LEN beyond the 82 bytes: cut to them */
    s = cip_test_decode(str, sizeof str, 1, false, -1, tp);
    CHECK(!strncmp(s, "\"Line 1", 7));
    free(s);
    s = cip_test_decode((const uint8_t *)"\xC4", 1, 1, false, -1, tp);
    CHECK(!strncmp(s, "error", 5));
    free(s);

    /* encode */
    gw_err err = {0};
    size_t len = 0;
    cJSON *v = cJSON_CreateNumber(-12);
    CHECK(cip_encode(CIP_DINT, 0, NULL, 1, false, v, buf, sizeof buf, &len, &err) && len == 8 &&
          !memcmp(buf, "\xC4\x00\x01\x00\xF4\xFF\xFF\xFF", 8));
    cJSON_Delete(v);
    v = cJSON_CreateNumber(300);
    CHECK(!cip_encode(CIP_SINT, 0, NULL, 1, false, v, buf, sizeof buf, &len, &err) && err.status == 422);
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(1.5);
    CHECK(!cip_encode(CIP_DINT, 0, NULL, 1, false, v, buf, sizeof buf, &len, &err));
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_Parse("[7,8,9]");
    CHECK(cip_encode(CIP_INT, 0, NULL, 3, true, v, buf, sizeof buf, &len, &err) && len == 4 + 6 && buf[2] == 3 &&
          buf[4] == 7 && buf[8] == 9);
    CHECK(!cip_encode(CIP_INT, 0, NULL, 2, true, v, buf, sizeof buf, &len, &err)); /* 3 values for 2 elements */
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateString("Line 22");
    CHECK(cip_encode(CIP_STRUCT, CIP_STRING_HANDLE, &tp[1], 1, false, v, buf, sizeof buf, &len, &err) && len == 6 + 88 &&
          buf[2] == 0xCE && buf[3] == 0x0F && buf[6] == 7 && !memcmp(buf + 10, "Line 22", 7));
    cJSON_Delete(v);
    char big[100];
    memset(big, 'x', 99);
    big[99] = 0;
    v = cJSON_CreateString(big);
    CHECK(!cip_encode(CIP_STRUCT, CIP_STRING_HANDLE, &tp[1], 1, false, v, buf, sizeof buf, &len, &err));
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateTrue();
    CHECK(cip_encode(CIP_BOOL, 0, NULL, 1, false, v, buf, sizeof buf, &len, &err) && len == 5 && buf[4] == 1);
    cJSON_Delete(v);
    cip_template_free(&tp[0]);
    cip_template_free(&tp[1]);

    CHECK(cip_type_parse("dint") == CIP_DINT && cip_type_parse("STRING") == CIP_TYPE_STRING && !cip_type_parse("X"));
    CHECK(cip_type_size(CIP_LREAL) == 8 && cip_type_integer(CIP_UDINT) && !cip_type_integer(CIP_REAL));
    CHECK(!strcmp(cip_type_name(CIP_REAL), "REAL"));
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
    CHECK_STR(gw_edge_bridge_type("fins"), "fins-to-opcua");
}

/* ---------------------------------------------------------------- MELSEC MC protocol */

static bool mc_ok(const char *address, mc_series series, mc_addr *a) {
    char *why = NULL;
    bool ok = mc_parse_address(address, series, "cdab", a, &why);
    free(why);
    return ok;
}

/* Decode a (ql) from run data that starts at run_start. */
static char *mc_dec(const char *address, const uint8_t *run, uint32_t run_start) {
    mc_addr a;
    if (!mc_ok(address, MC_QL, &a)) return strdup("<invalid>");
    char *why = NULL;
    cJSON *j = mc_decode(&a, run, run_start, &why);
    char *s = j ? cJSON_PrintUnformatted(j) : gw_printf("<bad: %s>", why);
    cJSON_Delete(j);
    free(why);
    return s;
}

#define MC_DEC(addr, start, want, ...)                                    \
    do {                                                                   \
        char *s_ = mc_dec(addr, (const uint8_t[]){__VA_ARGS__}, start);    \
        CHECK_STR(s_, want);                                               \
        free(s_);                                                          \
    } while (0)

static bool kv_ok(const char *address, kv_addr *a) {
    char *why = NULL;
    bool ok = kv_parse_address(address, "cdab", a, &why);
    if (ok != !why) ok = false;
    free(why);
    return ok;
}

/* The value of an address in a read that began at point start. */
#define KV_DEC_IS(addr, start, want, ...)                                                       \
    do {                                                                                        \
        kv_addr a_;                                                                             \
        char *why_ = NULL;                                                                      \
        CHECK(kv_ok(addr, &a_));                                                                \
        cJSON *j_ = kv_decode(&a_, (const uint32_t[]){__VA_ARGS__}, start, &why_);              \
        char *s_ = j_ ? cJSON_PrintUnformatted(j_) : gw_printf("<bad: %s>", why_);              \
        CHECK_STR(s_, want);                                                                    \
        free(s_);                                                                               \
        free(why_);                                                                             \
        cJSON_Delete(j_);                                                                       \
    } while (0)

/* The command that writes a JSON value; "" when it is refused. */
static void kv_wr(const char *addr, const char *json, const char *want) {
    kv_addr a;
    char buf[KV_MAX_COMMAND + 1];
    gw_err err = {0};
    cJSON *v = cJSON_Parse(json);
    CHECK(v && kv_ok(addr, &a));
    size_t n = kv_write_command(buf, KV_MAX_COMMAND, &a, v, &err);
    buf[n] = 0;
    CHECK_STR(buf, want);
    CHECK((n == 0) == (err.status == 422));
    gw_err_clear(&err);
    cJSON_Delete(v);
}

static void kv_rd(const char *addr, int count, const char *want) {
    kv_addr a;
    char buf[64];
    CHECK(kv_ok(addr, &a));
    CHECK(kv_read_command(buf, sizeof buf, &a, kv_start(&a), count) == strlen(want));
    CHECK_STR(buf, want);
    CHECK(!kv_read_command(buf, strlen(want), &a, kv_start(&a), count));
}

static void test_keyence(void) {
    kv_addr a;
    /* relays: channel and two digits, words of 16 */
    CHECK(kv_ok("MR1015", &a) && a.number == 175 && a.type == KV_BOOL && kv_start(&a) == 10 && kv_count(&a) == 1);
    CHECK(kv_ok("r5", &a) && a.number == 5 && !strcmp(a.dev->name, "R"));
    CHECK(kv_ok("X1F", &a) && a.number == 31 && kv_ok("X10A", &a) && a.number == 170);
    CHECK(kv_ok("BA0", &a) && a.number == 160 && kv_ok("VB1F", &a) && a.number == 31);
    CHECK(kv_ok("M21", &a) && a.number == 21 && kv_start(&a) == 1);
    CHECK(kv_ok("CR2002", &a) && a.dev->bit && kv_ok("C2", &a) && a.dev->unit == KV_TIMER && kv_values(&a) == 3);
    CHECK(kv_ok("DM100", &a) && a.type == KV_U16 && !a.dev->bit && kv_ok("D100", &a) && !strcmp(a.dev->name, "D"));
    CHECK(kv_ok("W1F:float32", &a) && a.number == 31 && kv_count(&a) == 2 && a.word_swap && !a.byte_swap);
    CHECK(kv_ok("DM10.A", &a) && a.bit == 10 && a.type == KV_BOOL && kv_why_readonly(&a));
    CHECK(kv_ok("TC5", &a) && a.type == KV_U32 && kv_count(&a) == 1 && kv_values(&a) == 1 && !kv_why_readonly(&a));
    CHECK(kv_ok("T5", &a) && kv_why_readonly(&a) && kv_ok("AT0", &a) && kv_why_readonly(&a) && kv_ok("Z1:int32", &a));
    CHECK(kv_ok("MR100:uint32", &a) && kv_start(&a) == 1 && kv_count(&a) == 2);
    static const char *const BAD[] = {"", "Q1", "DM", "DM-1", "DM 1", "MR16", "MR1099", "XA0", "X1G", "W1G", "DM1.G", "DM1.10", "DM1.U", "MR1.1",
                                      "DM1:bool", "T1:int16", "TC1:float32", "TC1.0", "MR105:uint16", "DM1:foo", "DM1:string", "DM1:string0",
                                      "DM1:string251", "DM1:string+5", "MR1:bool:abcd", "TC1:uint32:abcd", "DM1:int32:x", "DM16777215:int32",
                                      "DM16777216", "DM9999999999", "DM1:int16:abcd:x"};
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++)
        if (kv_ok(BAD[i], &a)) {
            fprintf(stderr, "keyence address '%s' was accepted\n", BAD[i]);
            CHECK(false);
        }

    kv_rd("DM100", 10, "RDS DM100.U 10\r");
    kv_rd("MR1015", 2, "RDS MR1000.U 2\r");
    kv_rd("X1F", 1, "RDS X10.U 1\r");
    kv_rd("B1F", 1, "RDS B10.U 1\r");
    kv_rd("M21", 1, "RDS M16.U 1\r");
    kv_rd("TC5", 3, "RDS TC5.D 3\r");
    kv_rd("T5", 1, "RDS T5.D 1\r");

    KV_DEC_IS("DM100", 100, "65534", 65534);
    KV_DEC_IS("DM100:int16", 100, "-2", 65534);
    KV_DEC_IS("DM101:float32", 100, "12.5", 7, 0, 0x4148);
    KV_DEC_IS("DM100:float32:abcd", 100, "12.5", 0x4148, 0);
    KV_DEC_IS("DM100:float32:dcba", 100, "12.5", 0, 0x4841);
    KV_DEC_IS("DM100:int64", 100, "-2", 0xFFFE, 0xFFFF, 0xFFFF, 0xFFFF);
    KV_DEC_IS("DM100:bcd16", 100, "1234", 0x1234);
    KV_DEC_IS("DM100:bcd16", 100, "<bad: 0x123A is not a BCD number>", 0x123A);
    KV_DEC_IS("DM100:bcd32", 100, "12345678", 0x5678, 0x1234);
    KV_DEC_IS("DM302:string6", 302, "\"Line 1\"", 0x4C69, 0x6E65, 0x2031);
    KV_DEC_IS("DM302:string5", 302, "\"Line \"", 0x4C69, 0x6E65, 0x2031);
    KV_DEC_IS("DM302:string4:dcba", 302, "\"Line\"", 0x694C, 0x656E);
    KV_DEC_IS("MR1015", 9, "true", 0, 0x8000);
    KV_DEC_IS("MR1015", 9, "false", 0xFFFF, 0x7FFF);
    KV_DEC_IS("MR100:uint32", 1, "65537", 1, 1);
    KV_DEC_IS("DM10.A", 10, "true", 0x400);
    KV_DEC_IS("TC5:int32", 4, "-1", 0, 0xFFFFFFFFu);
    KV_DEC_IS("T5", 4, "true", 0, 0, 0, 1, 100, 250);
    KV_DEC_IS("T4", 4, "false", 0, 1, 1, 1, 100, 250);

    kv_wr("DM100", "65535", "WRS DM100.U 1 65535\r");
    kv_wr("DM100:int16", "-2", "WRS DM100.U 1 65534\r");
    kv_wr("DM100:float32", "12.5", "WRS DM100.U 2 0 16712\r");
    kv_wr("DM100:bcd32", "12345678", "WRS DM100.U 2 22136 4660\r");
    kv_wr("DM100:string5", "\"abc\"", "WRS DM100.U 3 24930 25344 0\r");
    kv_wr("DM100:string2:badc", "\"ab\"", "WRS DM100.U 1 25185\r");
    kv_wr("MR1015", "true", "WR MR1015 1\r");
    kv_wr("X1F", "0", "WR X1F 0\r");
    kv_wr("MR100:uint16", "3", "WRS MR100.U 1 3\r");
    kv_wr("TS5", "250", "WR TS5.D 250\r");
    kv_wr("Z1:int32", "-1", "WR Z1.D 4294967295\r");
    static const char *const REFUSED[][2] = {{"DM1", "65536"},  {"DM1", "-1"},          {"DM1", "1.5"},    {"DM1", "\"1\""},         {"DM1:int32", "2147483648"},
                                             {"MR1", "2"},      {"MR1", "\"on\""},      {"MR1", "null"},   {"DM1:bcd16", "10000"},   {"DM1:string2", "\"abc\""},
                                             {"DM1:string2", "1"}, {"T1", "true"},      {"AT0", "1"},      {"DM1.3", "true"},        {"DM1:int64", "1e19"}};
    for (size_t i = 0; i < sizeof REFUSED / sizeof *REFUSED; i++) kv_wr(REFUSED[i][0], REFUSED[i][1], "");
    char *longest = gw_printf("\"%0250d\"", 1);
    CHECK(kv_ok("ZF16777000:string250", &a));
    cJSON *v = cJSON_Parse(longest);
    char buf[KV_MAX_COMMAND];
    gw_err err = {0};
    CHECK(kv_write_command(buf, sizeof buf, &a, v, &err) > 700 && !kv_write_command(buf, 100, &a, v, &err) && err.status == 422);
    gw_err_clear(&err);
    cJSON_Delete(v);
    free(longest);

    uint32_t n[4] = {0};
    CHECK(kv_numbers("00001 65535", 11, 0xFFFF, n, 2) && n[0] == 1 && n[1] == 65535);
    CHECK(kv_numbers(" 1,0000000100,4294967295 ", 25, UINT32_MAX, n, 3) && n[1] == 100 && n[2] == UINT32_MAX);
    CHECK(!kv_numbers("1 2", 3, 9, n, 1) && !kv_numbers("1 2", 3, 9, n, 3) && !kv_numbers("", 0, 9, n, 1) && !kv_numbers("65536", 5, 0xFFFF, n, 1));
    CHECK(!kv_numbers("4294967296", 10, UINT32_MAX, n, 1) && !kv_numbers("00000000001", 11, 9, n, 1) && !kv_numbers("+1", 2, 9, n, 1) &&
          !kv_numbers("1A", 2, 99, n, 1));
    CHECK(kv_error("E1", 2) == 1 && kv_error("E10", 3) == -1 && kv_error("OK", 2) == -1 && kv_error("E", 1) == -1);
    CHECK_STR(kv_error_text(4), "the PLC is write-protected");
    CHECK_STR(kv_model(57), "KV-8000");
    CHECK(!kv_model(1));
}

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

static void test_melsec(void) {
    mc_addr a;
    mc_series ser;
    CHECK(mc_parse_series("ql", &ser) && ser == MC_QL && mc_parse_series("iqr", &ser) && ser == MC_IQR);
    CHECK(mc_parse_series("fx5", &ser) && ser == MC_FX5 && !mc_parse_series("a", &ser));
    /* devices, numbers, units */
    CHECK(mc_ok("D100", MC_QL, &a) && a.dev->code == 0xA8 && a.number == 100 && a.type == MC_I16 && a.bit == -1);
    CHECK(!mc_bit_read(&a) && mc_read_start(&a) == 100 && mc_count(&a) == 1 && mc_writable(&a));
    CHECK(mc_ok("d100:float32", MC_QL, &a) && a.type == MC_F32 && mc_count(&a) == 2 && a.word_swap && !a.byte_swap);
    CHECK(mc_ok("M5", MC_QL, &a) && a.dev->code == 0x90 && a.type == MC_BOOL && mc_read_start(&a) == 0 && mc_count(&a) == 1);
    CHECK(mc_read_number(&a, 3) == 48);
    CHECK(mc_ok("X1F", MC_QL, &a) && a.dev->code == 0x9C && a.number == 31 && mc_read_start(&a) == 1);
    CHECK(mc_ok("X18", MC_QL, &a) && a.number == 24 && !mc_ok("X18", MC_FX5, &a));
    CHECK(mc_ok("X17", MC_FX5, &a) && a.number == 15 && a.dev->base == 8);
    CHECK(mc_ok("Y20:uint16", MC_FX5, &a) && a.number == 16);
    CHECK(mc_ok("BA0", MC_QL, &a) && a.dev->code == 0xA0 && a.number == 160);
    CHECK(mc_ok("DX10", MC_QL, &a) && a.dev->code == 0xA2 && a.number == 16);
    CHECK(mc_ok("SD203", MC_QL, &a) && a.dev->code == 0xA9 && !a.dev->bit);
    CHECK(mc_ok("SM400", MC_QL, &a) && a.dev->code == 0x91 && a.dev->bit);
    CHECK(mc_ok("SB1F", MC_QL, &a) && a.dev->code == 0xA1 && a.number == 31);
    CHECK(mc_ok("W1A:int32", MC_QL, &a) && a.dev->code == 0xB4 && a.number == 26);
    CHECK(mc_ok("ZR100", MC_QL, &a) && a.dev->code == 0xB0 && a.number == 256);
    CHECK(mc_ok("Z3", MC_QL, &a) && a.dev->code == 0xCC);
    CHECK(mc_ok("R5", MC_QL, &a) && a.dev->code == 0xAF);
    CHECK(mc_ok("TN5", MC_QL, &a) && a.dev->code == 0xC2 && !a.dev->bit && mc_writable(&a));
    CHECK(mc_ok("TS5", MC_QL, &a) && a.dev->code == 0xC1 && mc_bit_read(&a) && mc_read_start(&a) == 5 && !mc_writable(&a));
    CHECK(mc_ok("CC2", MC_QL, &a) && a.dev->code == 0xC3 && mc_read_number(&a, 2) == 2);
    CHECK(mc_ok("SS1", MC_QL, &a) && a.dev->code == 0xC7 && mc_ok("SN1", MC_QL, &a) && a.dev->code == 0xC8);
    CHECK(mc_ok("D10.A", MC_QL, &a) && a.bit == 10 && a.type == MC_BOOL && !mc_writable(&a) && mc_why_readonly(&a));
    CHECK(mc_ok("M16:uint16", MC_QL, &a) && mc_read_start(&a) == 1 && mc_count(&a) == 1);
    CHECK(mc_ok("D0:string6", MC_QL, &a) && a.type == MC_STRING && mc_count(&a) == 3);
    CHECK(mc_ok("D0:int32:abcd", MC_QL, &a) && !a.word_swap && !a.byte_swap);
    CHECK(mc_ok("D16777216", MC_IQR, &a) && !mc_ok("D16777216", MC_QL, &a));
    static const char *const BAD[] = {"",           "Q1",           "D",          "D-1",         "X1G",
                                      "D1.G",       "D1.10",        "M1.1",       "D1:bool",     "TS1:int16",
                                      "M10:uint16", "D1:foo",       "D1:string0", "D1:string251", "M1:bool:abcd",
                                      "D1:int32:x", "D16777215:int32", "D16777216", "D1:int16:abcd:x", "D 1"};
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++)
        if (mc_ok(BAD[i], MC_QL, &a)) {
            fprintf(stderr, "melsec address '%s' was accepted\n", BAD[i]);
            CHECK(false);
        }
    /* values: little-endian words, low word first (cdab) */
    MC_DEC("D100", 100, "-2", 0xFE, 0xFF);
    MC_DEC("D100:uint16", 100, "65534", 0xFE, 0xFF);
    MC_DEC("D100:float32", 100, "12.5", 0x00, 0x00, 0x48, 0x41);
    MC_DEC("D100:float32:abcd", 100, "12.5", 0x48, 0x41, 0x00, 0x00);
    MC_DEC("D100:float32:dcba", 100, "12.5", 0x00, 0x00, 0x41, 0x48);
    MC_DEC("D101:int32", 100, "-2", 0, 0, 0xFE, 0xFF, 0xFF, 0xFF); /* offset into the run */
    MC_DEC("D1:uint64", 1, "1", 1, 0, 0, 0, 0, 0, 0, 0);
    MC_DEC("D1:float64", 1, "1.5", 0, 0, 0, 0, 0, 0, 0xF8, 0x3F);
    MC_DEC("D300:bcd16", 300, "1234", 0x34, 0x12);
    MC_DEC("D300:bcd32", 300, "12345678", 0x78, 0x56, 0x34, 0x12);
    MC_DEC("D300:bcd16", 300, "<bad: 0x123A is not a BCD number>", 0x3A, 0x12);
    MC_DEC("D302:string6", 302, "\"Line 1\"", 'L', 'i', 'n', 'e', ' ', '1');
    MC_DEC("D302:string5", 302, "\"Line \"", 'L', 'i', 'n', 'e', ' ', '1');
    MC_DEC("D302:string6", 302, "\"Li\"", 'L', 'i', 0, 0, 0, 0);
    MC_DEC("M5", 0, "true", 0x20, 0x00);
    MC_DEC("M21", 0, "true", 0x00, 0x00, 0x20, 0x00);
    MC_DEC("M21", 0, "false", 0xFF, 0xFF, 0xDF, 0xFF);
    MC_DEC("X1F", 1, "true", 0x00, 0x80);
    MC_DEC("M16:uint16", 1, "513", 0x01, 0x02);
    MC_DEC("D10.A", 10, "true", 0x00, 0x04);
    MC_DEC("D10.0", 10, "false", 0xFE, 0xFF);
    MC_DEC("TS0", 0, "true", 0x10);
    MC_DEC("TS1", 0, "true", 0x01);
    MC_DEC("TS3", 0, "false", 0x11, 0x10);
    MC_DEC("TS2", 0, "true", 0x00, 0x10);

    /* encode */
    mc_write w;
    gw_err err = {0};
    cJSON *v = cJSON_CreateNumber(12.5);
    CHECK(mc_ok("D100:float32", MC_QL, &a) && mc_encode(&a, v, &w, &err));
    CHECK(!w.bits && w.code == 0xA8 && w.number == 100 && w.count == 2 && w.len == 4 &&
          !memcmp(w.data, (const uint8_t[]){0, 0, 0x48, 0x41}, 4));
    cJSON_Delete(v);
    v = cJSON_CreateTrue();
    CHECK(mc_ok("M3", MC_QL, &a) && mc_encode(&a, v, &w, &err));
    CHECK(w.bits && w.code == 0x90 && w.number == 3 && w.count == 1 && w.len == 1 && w.data[0] == 0x10);
    CHECK(mc_ok("TS0", MC_QL, &a) && !mc_encode(&a, v, &w, &err) && err.status == 422);
    gw_err_clear(&err);
    CHECK(mc_ok("D1.3", MC_QL, &a) && !mc_encode(&a, v, &w, &err) && err.status == 422);
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(0);
    CHECK(mc_ok("Y10", MC_QL, &a) && mc_encode(&a, v, &w, &err) && w.data[0] == 0x00 && w.number == 16);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(1234);
    CHECK(mc_ok("D1:bcd16", MC_QL, &a) && mc_encode(&a, v, &w, &err) && w.data[0] == 0x34 && w.data[1] == 0x12);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(10000);
    CHECK(!mc_encode(&a, v, &w, &err) && err.status == 422);
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(40000);
    CHECK(mc_ok("D1", MC_QL, &a) && !mc_encode(&a, v, &w, &err));
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(1.5);
    CHECK(mc_ok("D1:int32", MC_QL, &a) && !mc_encode(&a, v, &w, &err));
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateString("abc");
    CHECK(mc_ok("D1:string4", MC_QL, &a) && mc_encode(&a, v, &w, &err) && w.count == 2 && !memcmp(w.data, "abc\0", 4));
    cJSON_Delete(v);
    v = cJSON_CreateString("abcde");
    CHECK(!mc_encode(&a, v, &w, &err) && err.status == 422);
    gw_err_clear(&err);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(-2);
    CHECK(mc_ok("D1:int32", MC_QL, &a) && mc_encode(&a, v, &w, &err));
    char *s = mc_dec("D1:int32", w.data, 1);
    CHECK_STR(s, "-2");
    free(s);
    cJSON_Delete(v);
    v = cJSON_CreateNumber(513);
    CHECK(mc_ok("M16:uint16", MC_QL, &a) && mc_encode(&a, v, &w, &err) && !w.bits && w.number == 16 && w.count == 1 &&
          w.data[0] == 1 && w.data[1] == 2);
    cJSON_Delete(v);

    /* frames (checked against the bytes pymcprotocol sends for the same reads) */
    mc_route r = {.frame4e = false, .network = 0, .pc = 0xFF, .module_io = 0x3FF, .module_station = 0};
    uint8_t spec[8], buf[64];
    size_t sl = mc_device_spec(spec, MC_QL, 0xA8, 100, 2);
    CHECK(sl == 6 && !memcmp(spec, (const uint8_t[]){0x64, 0, 0, 0xA8, 2, 0}, 6));
    size_t n = mc_request(buf, sizeof buf, &r, 0, 4, MC_BATCH_READ, mc_subcommand(MC_QL, false), spec, sl);
    const uint8_t want3[] = {0x50, 0, 0, 0xFF, 0xFF, 0x03, 0, 0x0C, 0, 4, 0, 0x01, 0x04, 0, 0, 0x64, 0, 0, 0xA8, 2, 0};
    CHECK(n == sizeof want3 && !memcmp(buf, want3, n));
    CHECK(!mc_request(buf, 10, &r, 0, 4, MC_BATCH_READ, 0, spec, sl));
    sl = mc_device_spec(spec, MC_IQR, 0xA8, 100, 2);
    CHECK(sl == 8 && !memcmp(spec, (const uint8_t[]){0x64, 0, 0, 0, 0xA8, 0, 2, 0}, 8));
    CHECK(mc_subcommand(MC_IQR, false) == 2 && mc_subcommand(MC_IQR, true) == 3 && mc_subcommand(MC_FX5, true) == 1);
    r.frame4e = true;
    n = mc_request(buf, sizeof buf, &r, 0x1234, 4, MC_CPU_MODEL, 0, NULL, 0);
    const uint8_t want4[] = {0x54, 0, 0x34, 0x12, 0, 0, 0, 0xFF, 0xFF, 0x03, 0, 6, 0, 4, 0, 0x01, 0x01, 0, 0};
    CHECK(n == sizeof want4 && !memcmp(buf, want4, n));
    mc_write mw = {.bits = true, .code = 0x90, .number = 3, .count = 1, .len = 1, .data = {0x10}};
    n = mc_write_data(buf, sizeof buf, MC_QL, &mw);
    CHECK(n == 7 && !memcmp(buf, (const uint8_t[]){3, 0, 0, 0x90, 1, 0, 0x10}, 7));
    CHECK(!mc_write_data(buf, 6, MC_QL, &mw));

    mc_response rs;
    uint16_t serial;
    size_t len;
    const uint8_t ok3[] = {0xD0, 0, 0, 0xFF, 0xFF, 0x03, 0, 6, 0, 0, 0, 0, 0, 0x48, 0x41};
    CHECK(!mc_response_header(ok3, false, &serial, &len) && len == 6);
    CHECK(mc_parse_response(ok3, sizeof ok3, false, &rs) && rs.end == 0 && rs.len == 4 && rs.data[3] == 0x41);
    CHECK(!mc_parse_response(ok3, sizeof ok3 - 1, false, &rs)); /* length mismatch */
    CHECK(!mc_parse_response(ok3, sizeof ok3, true, &rs));      /* a 3E answer to a 4E reader */
    CHECK(strstr(mc_response_header(ok3, true, &serial, &len), "3E") != NULL);
    const uint8_t err3[] = {0xD0, 0, 0, 0xFF, 0xFF, 0x03, 0, 0x0B, 0, 0x56, 0xC0, 0, 0xFF, 0xFF, 0x03, 0, 0x01, 0x04, 0, 0};
    CHECK(mc_parse_response(err3, sizeof err3, false, &rs) && rs.end == 0xC056 && rs.err_cmd == 0x0401 && rs.err_sub == 0);
    CHECK_STR(mc_end_text(rs.end), "the request runs past the last device number");
    CHECK_STR(mc_end_text(0x4031), "error detected by the CPU (see the CPU's error codes)");
    CHECK_STR(mc_end_text(0x7777), "unknown end code");
    const uint8_t ok4[] = {0xD4, 0, 0x34, 0x12, 0, 0, 0, 0xFF, 0xFF, 0x03, 0, 2, 0, 0, 0};
    CHECK(mc_parse_response(ok4, sizeof ok4, true, &rs) && rs.serial == 0x1234 && rs.len == 0);
    const uint8_t tiny[9] = {0xD0, 0, 0, 0xFF, 0xFF, 0x03, 0, 1, 0};
    CHECK(mc_response_header(tiny, false, &serial, &len) != NULL);
    const uint8_t huge[9] = {0xD0, 0, 0, 0xFF, 0xFF, 0x03, 0, 0x10, 0x20};
    CHECK(mc_response_header(huge, false, &serial, &len) != NULL);
    const uint8_t ascii[9] = {'D', '0', '0', '0', 'F', 'F', '0', '3', 'F'};
    CHECK(strstr(mc_response_header(ascii, false, &serial, &len), "binary") != NULL);
    const uint8_t model[] = {0xD0, 0, 0, 0xFF, 0xFF, 0x03, 0, 20, 0, 0, 0, 'Q', '0', '3', 'U', 'D', 'V', 'C', 'P', 'U',
                             ' ', ' ', ' ', ' ', ' ', ' ', ' ', 0x66, 0x03};
    char name[17];
    CHECK(mc_parse_response(model, sizeof model, false, &rs) && mc_cpu_model(&rs, name));
    CHECK_STR(name, "Q03UDVCPU");
    CHECK(mc_parse_response(ok4, sizeof ok4, true, &rs) && !mc_cpu_model(&rs, name));
    CHECK_STR(mc_mode_name(2), "STOP");
    CHECK_STR(gw_edge_bridge_type("melsec"), "melsec-to-opcua");
    CHECK_STR(gw_edge_bridge_type("keyence"), "keyence-to-opcua");
    CHECK_STR(gw_edge_bridge_type("panasonic"), "panasonic-to-opcua");
}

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
    CHECK_STR(gw_edge_bridge_type("pccc"), "pccc-to-opcua");
}

/* ---------------------------------------------------------------- MQTT client */

/* Parses one packet the test built in sb (as if a broker had sent it). */
static bool mq_parse(const gw_sb *sb, bool v5, gw_mqtt_pkt *p, const char **why) {
    size_t off = 1;
    uint32_t rem = 0;
    if (sb->len < 2 || !gw_mqtt_varint_read((const uint8_t *)sb->buf, sb->len, &off, &rem) || off + rem != sb->len) {
        *why = "framing";
        return false;
    }
    return gw_mqtt_pkt_parse((uint8_t)sb->buf[0], (const uint8_t *)sb->buf + off, rem, v5, p, why);
}

static bool mq_raw(const char *bytes, size_t n, bool v5, const char **why) {
    gw_sb sb = {0};
    gw_sb_addn(&sb, bytes, n);
    gw_mqtt_pkt p;
    bool ok = mq_parse(&sb, v5, &p, why);
    gw_mqtt_pkt_clear(&p);
    gw_sb_free(&sb);
    return ok;
}

static void test_mqtt_wire(void) {
    /* variable byte integers: 1 to 4 bytes */
    size_t off = 0;
    uint32_t v = 0;
    CHECK(gw_mqtt_varint_read((const uint8_t *)"\xff\xff\xff\x7f", 4, &off, &v) && v == 268435455 && off == 4);
    off = 0;
    CHECK(!gw_mqtt_varint_read((const uint8_t *)"\xff\xff\xff\xff\x01", 5, &off, &v));
    off = 0;
    CHECK(!gw_mqtt_varint_read((const uint8_t *)"\x80", 1, &off, &v));
    gw_sb sb = {0};
    gw_mqtt_varint_write(&sb, 16384);
    CHECK(sb.len == 3 && !memcmp(sb.buf, "\x80\x80\x01", 3) && gw_mqtt_varint_size(16384) == 3);
    gw_sb_free(&sb);

    /* properties round trip */
    gw_mqtt_props pr = {0};
    gw_mqtt_props_add_str(&pr, GW_MQTT_PROP_CONTENT_TYPE, "application/json");
    gw_mqtt_props_add_bin(&pr, GW_MQTT_PROP_CORRELATION_DATA, "\x00\x01", 2);
    gw_mqtt_props_add_pair(&pr, GW_MQTT_PROP_USER_PROPERTY, "k", "v");
    gw_mqtt_props_add_int(&pr, GW_MQTT_PROP_MESSAGE_EXPIRY, 70000);
    gw_mqtt_props_add_int(&pr, GW_MQTT_PROP_SUBSCRIPTION_ID, 300);
    gw_mqtt_props_write(&sb, &pr);
    gw_mqtt_props back = {0};
    const char *why = NULL;
    off = 0;
    CHECK(gw_mqtt_props_read((const uint8_t *)sb.buf, sb.len, &off, &back, &why) && off == sb.len && back.n == 5);
    const gw_mqtt_prop *e = gw_mqtt_props_get(&back, GW_MQTT_PROP_CORRELATION_DATA);
    CHECK(e && e->len == 2 && !memcmp(e->bin, "\x00\x01", 2));
    e = gw_mqtt_props_get(&back, GW_MQTT_PROP_USER_PROPERTY);
    CHECK(e && gw_str_eq(e->str, "k") && gw_str_eq(e->val, "v"));
    CHECK((e = gw_mqtt_props_get(&back, GW_MQTT_PROP_MESSAGE_EXPIRY)) && e->num == 70000);
    CHECK((e = gw_mqtt_props_get(&back, GW_MQTT_PROP_SUBSCRIPTION_ID)) && e->num == 300);
    gw_mqtt_props_free(&back);
    /* every cut short of the whole list is refused */
    for (size_t n = 1; n < sb.len; n++) {
        off = 0;
        if (gw_mqtt_props_read((const uint8_t *)sb.buf, n, &off, &back, &why)) CHECK(!"truncated properties accepted");
        gw_mqtt_props_free(&back);
    }
    gw_sb_free(&sb);
    gw_mqtt_props_free(&pr);
    const struct { const char *b; size_t n; } bad[] = {
        {"\x02\x7f\x00", 3},              /* unknown identifier */
        {"\x05\x03\x00\x05" "ab", 6},     /* string runs past the list */
        {"\x04\x03\x00\x01\xff", 5},      /* invalid UTF-8 */
        {"\x04\x03\x00\x01\x00", 5},      /* NUL in a string */
        {"\x03\x02\x00\x01", 4},          /* four-byte integer cut short */
        {"\x05\x00", 2},                  /* list length past the input */
    };
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        off = 0;
        CHECK(!gw_mqtt_props_read((const uint8_t *)bad[i].b, bad[i].n, &off, &back, &why));
        gw_mqtt_props_free(&back);
    }
    gw_mqtt_props big = {0};
    char *huge = calloc(70000, 1);
    memset(huge, 'a', 69999);
    gw_mqtt_props_add_str(&big, GW_MQTT_PROP_RESPONSE_TOPIC, huge);
    CHECK(gw_mqtt_props_check(&big) != NULL);
    gw_mqtt_props_free(&big);
    free(huge);

    /* CONNECT, as the 3.1.1 specification lays it out */
    gw_mqtt_connect_opts co = {false, true, "c", NULL, NULL, 30, NULL};
    gw_mqtt_build_connect(&sb, &co);
    CHECK(sb.len == 15 && !memcmp(sb.buf, "\x10\x0d\x00\x04MQTT\x04\x02\x00\x1e\x00\x01" "c", 15));
    gw_sb_free(&sb);
    gw_mqtt_will w = {"t", "x", 1, 1, true};
    gw_mqtt_connect_opts c5 = {true, false, "c", "u", "p", 10, &w};
    gw_mqtt_build_connect(&sb, &c5);
    CHECK(sb.len > 10 && (uint8_t)sb.buf[8] == 5 && (uint8_t)sb.buf[9] == (0x80 | 0x40 | 0x20 | 0x08 | 0x04));
    gw_sb_free(&sb);

    /* PUBLISH round trip, MQTT 5 with properties and 3.1.1 */
    gw_mqtt_props_add_str(&pr, GW_MQTT_PROP_RESPONSE_TOPIC, "r/1");
    size_t n = gw_mqtt_build_publish(&sb, true, "a/b", "hello", 5, 2, true, false, 77, &pr);
    gw_mqtt_pkt p;
    CHECK(n == sb.len && mq_parse(&sb, true, &p, &why) && p.type == GW_MQTT_PUBLISH && p.qos == 2 && p.retain &&
          p.id == 77 && gw_str_eq(p.topic, "a/b") && p.len == 5 && !memcmp(p.payload, "hello", 5) &&
          (e = gw_mqtt_props_get(&p.props, GW_MQTT_PROP_RESPONSE_TOPIC)) && gw_str_eq(e->str, "r/1"));
    gw_mqtt_pkt_clear(&p);
    gw_mqtt_props_free(&pr);
    gw_sb_free(&sb);
    gw_mqtt_build_publish(&sb, false, "a", "", 0, 0, false, false, 0, NULL);
    CHECK(mq_parse(&sb, false, &p, &why) && p.qos == 0 && p.len == 0 && gw_str_eq(p.topic, "a"));
    gw_mqtt_pkt_clear(&p);
    gw_sb_free(&sb);

    /* what a broker may not send, or sends malformed */
    CHECK(!mq_raw("\x36\x03\x00\x01" "a", 5, false, &why));          /* QoS 3 */
    CHECK(!mq_raw("\x38\x03\x00\x01" "a", 5, false, &why));          /* DUP with QoS 0 */
    CHECK(!mq_raw("\x30\x02\x00\x00", 4, false, &why));              /* empty topic */
    CHECK(!mq_raw("\x30\x03\x00\x01+", 5, false, &why));             /* wildcard in a topic name */
    CHECK(!mq_raw("\x30\x03\x00\x01\x00", 5, false, &why));          /* NUL in a topic name */
    CHECK(!mq_raw("\x30\x03\x00\x05" "a", 5, false, &why));          /* topic runs past the packet */
    CHECK(!mq_raw("\x32\x05\x00\x01" "a\x00\x00", 7, false, &why));  /* packet identifier 0 */
    CHECK(!mq_raw("\x30\x07\x00\x01" "a\x03\x23\x00\x01", 9, true, &why)); /* topic alias */
    CHECK(!mq_raw("\x41\x02\x00\x01", 4, false, &why));              /* reserved flags on PUBACK */
    CHECK(mq_raw("\x62\x02\x00\x01", 4, false, &why));               /* PUBREL has flags 2 */
    CHECK(!mq_raw("\x60\x02\x00\x01", 4, false, &why));
    CHECK(!mq_raw("\x10\x00", 2, false, &why));                      /* CONNECT */
    CHECK(!mq_raw("\x80\x00", 2, false, &why));                      /* SUBSCRIBE */
    CHECK(!mq_raw("\xf0\x00", 2, true, &why));                       /* AUTH */
    CHECK(!mq_raw("\xe0\x00", 2, false, &why));                      /* DISCONNECT in 3.1.1 */
    CHECK(mq_raw("\xe0\x01\x8e", 3, true, &why));                    /* DISCONNECT with a reason in 5 */
    CHECK(!mq_raw("\xd0\x01\x00", 3, false, &why));                  /* PINGRESP with a body */
    CHECK(!mq_raw("\x20\x03\x00\x00\x00", 5, false, &why));          /* CONNACK too long in 3.1.1 */
    CHECK(!mq_raw("\x20\x02\x02\x00", 4, false, &why));              /* CONNACK reserved flags */
    CHECK(!mq_raw("\x90\x02\x00\x01", 4, false, &why));              /* SUBACK without codes */
    CHECK(mq_raw("\x90\x03\x00\x01\x80", 5, false, &why));
    CHECK(!mq_raw("\x40\x03\x00\x01\x00", 5, false, &why));          /* 3.1.1 PUBACK too long */
    CHECK(mq_raw("\x40\x03\x00\x01\x10", 5, true, &why));            /* 5: with a reason code */
}

/* A scripted broker on a loopback socket for the client session tests. */
typedef struct {
    int lfd, fd;
    uint8_t buf[4096];
    size_t len;
} mq_broker;

static int mq_listen(mq_broker *b) {
    memset(b, 0, sizeof *b);
    b->fd = -1;
    b->lfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t al = sizeof a;
    if (bind(b->lfd, (struct sockaddr *)&a, sizeof a) || listen(b->lfd, 4) || getsockname(b->lfd, (struct sockaddr *)&a, &al))
        return -1;
    return ntohs(a.sin_port);
}

static bool mq_accept(mq_broker *b) {
    struct pollfd p = {b->lfd, POLLIN, 0};
    if (poll(&p, 1, 3000) != 1) return false;
    b->fd = accept(b->lfd, NULL, NULL);
    return b->fd >= 0;
}

/* The next packet from the client within ms: its type, -1 when none. */
static int mq_next(mq_broker *b, int ms, gw_sb *body) {
    int64_t end = gw_mono_ms() + ms;
    for (;;) {
        if (b->len >= 2) {
            size_t off = 1;
            uint32_t rem;
            if (gw_mqtt_varint_read(b->buf, b->len, &off, &rem) && off + rem <= b->len) {
                int t = b->buf[0] >> 4;
                if (body) {
                    body->len = 0;
                    gw_sb_addn(body, (const char *)b->buf + off, rem);
                }
                memmove(b->buf, b->buf + off + rem, b->len - off - rem);
                b->len -= off + rem;
                return t;
            }
        }
        int left = (int)(end - gw_mono_ms());
        struct pollfd p = {b->fd, POLLIN, 0};
        if (left <= 0 || poll(&p, 1, left) != 1) return -1;
        ssize_t r = recv(b->fd, b->buf + b->len, sizeof b->buf - b->len, 0);
        if (r <= 0) return -1;
        b->len += (size_t)r;
    }
}

static void mq_send(mq_broker *b, const void *data, size_t n) { (void)!send(b->fd, data, n, MSG_NOSIGNAL); }

static void mq_close(mq_broker *b) {
    if (b->fd >= 0) close(b->fd);
    close(b->lfd);
}

typedef struct {
    pthread_mutex_t mu;
    int msgs, lost;
    char last[64], why[200];
} mq_seen;

static void mq_on_msg(void *ctx, const char *topic, const void *payload, int len, bool retain, const gw_mqtt_props *props) {
    mq_seen *s = ctx;
    pthread_mutex_lock(&s->mu);
    s->msgs++;
    snprintf(s->last, sizeof s->last, "%s=%.*s", topic, len, (const char *)payload);
    pthread_mutex_unlock(&s->mu);
}

static void mq_on_lost(void *ctx, const char *why) {
    mq_seen *s = ctx;
    pthread_mutex_lock(&s->mu);
    s->lost++;
    snprintf(s->why, sizeof s->why, "%s", why);
    pthread_mutex_unlock(&s->mu);
}

static int mq_count(mq_seen *s, bool lost) {
    pthread_mutex_lock(&s->mu);
    int n = lost ? s->lost : s->msgs;
    pthread_mutex_unlock(&s->mu);
    return n;
}

typedef struct {
    mq_broker *b;
    const char *connack;
    size_t n;
    int connect_type;
} mq_accept_job;

static void *mq_accept_thread(void *arg) {
    mq_accept_job *j = arg;
    if (mq_accept(j->b)) {
        j->connect_type = mq_next(j->b, 3000, NULL);
        mq_send(j->b, j->connack, j->n);
    }
    return NULL;
}

/* Opens a client against the scripted broker, which answers the CONNECT with `connack`. */
static gw_mqtt *mq_open(mq_broker *b, int port, bool v5, const char *connack, size_t n, int keepalive, mq_seen *s, gw_err *err) {
    char url[160];
    snprintf(url, sizeof url, "{\"broker_url\":\"mqtt://127.0.0.1:%d\",\"keepalive_s\":%d,\"connect_timeout_s\":3}", port,
             keepalive);
    cJSON *cfg = cJSON_Parse(url);
    mq_accept_job j = {b, connack, n, -1};
    pthread_t th;
    pthread_create(&th, NULL, mq_accept_thread, &j);
    gw_mqtt *c = gw_mqtt_open(cfg, "t1", v5, true, NULL, mq_on_msg, mq_on_lost, s, err);
    pthread_join(th, NULL);
    cJSON_Delete(cfg);
    CHECK(j.connect_type == GW_MQTT_CONNECT);
    return c;
}

typedef struct {
    gw_mqtt *c;
    bool ok;
} mq_wait_job;

static void *mq_wait_thread(void *arg) {
    mq_wait_job *j = arg;
    gw_err e = {0};
    j->ok = gw_mqtt_publish_wait(j->c, "w/1", "v", 1, 1, false, 3000, &e);
    gw_err_clear(&e);
    return NULL;
}

static void test_mqtt_session(void) {
    mq_seen s = {.mu = PTHREAD_MUTEX_INITIALIZER};
    gw_err err = {0};
    mq_broker b;
    gw_sb body = {0};

    /* MQTT 5: Receive Maximum 2 holds the third and fourth QoS 1 message back until acknowledgements */
    int port = mq_listen(&b);
    gw_mqtt *c = mq_open(&b, port, true, "\x20\x06\x00\x00\x03\x21\x00\x02", 8, 30, &s, &err);
    CHECK(c != NULL);
    if (c) {
        for (int i = 0; i < 4; i++) CHECK(gw_mqtt_publish(c, "q/1", "m", 1, 1, false, NULL, &err));
        uint16_t ids[4] = {0};
        for (int i = 0; i < 2; i++) {
            CHECK(mq_next(&b, 2000, &body) == GW_MQTT_PUBLISH);
            ids[i] = (uint16_t)((uint8_t)body.buf[5] << 8 | (uint8_t)body.buf[6]);
        }
        CHECK(mq_next(&b, 300, NULL) == -1); /* the window is full */
        char ack[4] = {0x40, 2, (char)(ids[0] >> 8), (char)ids[0]};
        mq_send(&b, ack, 4);
        CHECK(mq_next(&b, 2000, &body) == GW_MQTT_PUBLISH);
        ids[2] = (uint16_t)((uint8_t)body.buf[5] << 8 | (uint8_t)body.buf[6]);
        CHECK(mq_next(&b, 300, NULL) == -1);

        /* inbound QoS 2, sent twice: delivered once, PUBREC each time, PUBCOMP on PUBREL */
        const char q2[] = "\x34\x07\x00\x01" "a\x00\x09\x00" "z";
        mq_send(&b, q2, 9);
        CHECK(mq_next(&b, 2000, NULL) == GW_MQTT_PUBREC);
        mq_send(&b, "\x3c\x07\x00\x01" "a\x00\x09\x00" "z", 9); /* DUP */
        CHECK(mq_next(&b, 2000, NULL) == GW_MQTT_PUBREC);
        mq_send(&b, "\x62\x02\x00\x09", 4);
        CHECK(mq_next(&b, 2000, NULL) == GW_MQTT_PUBCOMP);
        CHECK(mq_count(&s, false) == 1 && gw_str_eq(s.last, "a=z"));

        /* MQTT 5: PUBACK "no matching subscribers" (0x10) confirms a publish_wait; 0x87 refuses it */
        for (int i = 1; i <= 2; i++) { /* free the window: the fourth message goes out */
            char a2[4] = {0x40, 2, (char)(ids[i] >> 8), (char)ids[i]};
            mq_send(&b, a2, 4);
        }
        for (int k = 0; k < 2; k++) {
            /* the two messages still in flight go first; PUBACK them as they come */
            mq_wait_job j = {c, false};
            pthread_t th;
            pthread_create(&th, NULL, mq_wait_thread, &j);
            int t;
            uint16_t id = 0;
            while ((t = mq_next(&b, 2000, &body)) == GW_MQTT_PUBLISH) {
                id = (uint16_t)((uint8_t)body.buf[2 + (uint8_t)body.buf[1]] << 8 | (uint8_t)body.buf[3 + (uint8_t)body.buf[1]]);
                bool mine = body.buf[1] == 3 && !memcmp(body.buf + 2, "w/1", 3);
                char a[5] = {0x40, 3, (char)(id >> 8), (char)id, (char)(mine ? (k ? 0x87 : 0x10) : 0)};
                mq_send(&b, a, 5);
                if (mine) break;
            }
            pthread_join(th, NULL);
            CHECK(t == GW_MQTT_PUBLISH && j.ok == (k == 0));
        }

        /* subscribe frees its identifier on SUBACK; a bad filter is refused locally */
        CHECK(gw_mqtt_subscribe(c, "x/+", 1, &err));
        CHECK(mq_next(&b, 2000, &body) == GW_MQTT_SUBSCRIBE);
        CHECK(!gw_mqtt_subscribe(c, "x/a+", 1, &err));
        gw_err_clear(&err);

        /* a remaining length of 5 bytes ends the connection with a reason */
        mq_send(&b, "\x30\xff\xff\xff\xff\x01", 6);
        for (int i = 0; i < 100 && !mq_count(&s, true); i++) usleep(20000);
        CHECK(mq_count(&s, true) == 1 && strstr(s.why, "malformed"));
        CHECK(!gw_mqtt_publish(c, "q/1", "m", 1, 0, false, NULL, &err));
        gw_err_clear(&err);
        gw_mqtt_close(c);
    }
    mq_close(&b);

    /* MQTT 3.1.1: not authorized is permanent */
    port = mq_listen(&b);
    c = mq_open(&b, port, false, "\x20\x02\x00\x05", 4, 30, &s, &err);
    CHECK(!c && gw_str_eq(err.code, GW_E_PERMANENT) && strstr(err.message, "not authorized"));
    gw_err_clear(&err);
    mq_close(&b);

    /* keepalive: an unanswered PINGREQ ends the connection */
    s.lost = 0;
    port = mq_listen(&b);
    c = mq_open(&b, port, false, "\x20\x02\x00\x00", 4, 1, &s, &err);
    CHECK(c != NULL);
    if (c) {
        CHECK(mq_next(&b, 2500, NULL) == GW_MQTT_PINGREQ);
        for (int i = 0; i < 150 && !mq_count(&s, true); i++) usleep(20000);
        CHECK(mq_count(&s, true) == 1 && strstr(s.why, "keepalive timeout"));
        gw_mqtt_close(c);
    }
    mq_close(&b);

    /* close sends DISCONNECT */
    port = mq_listen(&b);
    c = mq_open(&b, port, false, "\x20\x02\x00\x00", 4, 30, &s, &err);
    CHECK(c != NULL);
    if (c) {
        gw_mqtt_close(c);
        CHECK(mq_next(&b, 2000, NULL) == GW_MQTT_DISCONNECT);
    }
    mq_close(&b);
    gw_sb_free(&body);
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
    RUN(test_sparkplug_wire);
    RUN(test_mqtt_wire);
    RUN(test_mqtt_session);
    RUN(test_modbus);
    RUN(test_s7);
    RUN(test_s7comm);
    RUN(test_mbclient);
    RUN(test_mbclient_functions);
    RUN(test_mbclient_auto);
    RUN(test_s7_udt);
    RUN(test_s7plus);
    RUN(test_ads);
    RUN(test_fins);
    RUN(test_melsec);
    RUN(test_keyence);
    RUN(test_panasonic);
    RUN(test_bacnet);
    RUN(test_pccc);
    RUN(test_cip);
    RUN(test_nodeset_scan);
    RUN(test_edge_fleet);
    RUN(test_edge_deploy);
    RUN(test_fuzz_regressions);
    TEST_MAIN_END();
}
