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
#include "gw_conns.h"
#include "gw_loop.h"
#include "gw_modules.h"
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

/* The connector modules of this build, and the schemas put together from them. */
static void test_modules(void) {
    const gw_conn_kind *k;
    size_t nk = 0;
    for (size_t i = 0; (k = gw_builtin_kind_at(i)); i++, nk++) {
        CHECK(k->kind && gw_conn_kind_get(k->kind) == k); /* no kind twice */
        CHECK(gw_connector_kind_doc(k->kind) != NULL);
        CHECK(k->start && k->stop);
    }
    CHECK(nk >= 4 && (size_t)cJSON_GetArraySize(gw_connector_kind_docs()) == nk);
    const cJSON *d, *prev = NULL;
    cJSON_ArrayForEach(d, gw_connector_kind_docs()) {
        if (prev) CHECK(strcmp(gw_json_str(prev, "id", ""), gw_json_str(d, "id", "")) < 0);
        prev = d;
    }
    /* each bridge type once in the enum and once in the settings, in both documents */
    cJSON *api = cJSON_Parse(gw_openapi_json());
    const cJSON *defs[2] = {cJSON_GetObjectItem(gw_main_schema(), "$defs"),
                            cJSON_GetObjectItem(cJSON_GetObjectItem(api, "components"), "schemas")};
    size_t nb = 0, ne = 0;
    while (gw_bridge_type_at(nb)) nb++;
    for (size_t i = 0; i < nk; i++) ne += gw_edge_bridge_type(gw_builtin_kind_at(i)->kind) != NULL;
    for (int s = 0; s < 2; s++) {
        const cJSON *b = cJSON_GetObjectItem(defs[s], "bridge"), *types = gw_json_pointer((cJSON *)b, "/properties/type/enum");
        const cJSON *all = cJSON_GetObjectItem(b, "allOf");
        CHECK((size_t)cJSON_GetArraySize(types) == nb && (size_t)cJSON_GetArraySize(all) == nb);
        for (size_t i = 0; i < nb; i++) {
            const char *t = gw_bridge_type_at(i)->type;
            const cJSON *x;
            int in_enum = 0, clauses = 0;
            cJSON_ArrayForEach(x, types) in_enum += gw_str_eq(x->valuestring, t);
            cJSON_ArrayForEach(x, all) {
                const cJSON *c = gw_json_pointer((cJSON *)x, "/if/properties/type/const");
                clauses += c && gw_str_eq(c->valuestring, t);
            }
            CHECKM(in_enum == 1 && clauses == 1, "bridge type %s: %d in the enum, %d clauses", t, in_enum, clauses);
        }
        const cJSON *kinds = gw_json_pointer((cJSON *)defs[s], "/edge_connector/properties/kind/enum");
        CHECK((size_t)cJSON_GetArraySize(kinds) == ne);
    }
    char *text = cJSON_PrintUnformatted(api);
    CHECK(!strstr(text, "#/$defs/")); /* references point into the API document */
    free(text);
    cJSON_Delete(api);
    /* a kind's own bridge reads that kind */
    for (size_t i = 0; i < nk; i++) {
        const char *kind = gw_builtin_kind_at(i)->kind, *bt = gw_edge_bridge_type(kind);
        for (size_t j = 0; bt && j < nb; j++)
            if (gw_str_eq(gw_bridge_type_at(j)->type, bt)) CHECK_STR(gw_bridge_type_at(j)->source_kinds[0], kind);
    }
    char *m = gw_no_such_kind("nothing");
    CHECK_STR(m, "no connector kind 'nothing' is registered");
    free(m);
    for (size_t i = 0; gw_build_left_out[i]; i++) {
        CHECK(!gw_conn_kind_get(gw_build_left_out[i]));
        m = gw_no_such_kind(gw_build_left_out[i]);
        CHECK(strstr(m, "is not in this build"));
        free(m);
    }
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
    CHECK(!gw_conn_kind_get("s7plus") || gw_str_eq(gw_edge_bridge_type("s7plus"), "s7plus-to-opcua"));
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
    RUN(test_modules);
    if (!gw_build_left_out[0]) {
        RUN(test_repo_configs_validate);
        RUN(test_docs_examples_validate);
    } else
        fprintf(stderr, "skip the shipped configs and examples: they use connector kinds that are not in this build\n");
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
    RUN(test_nodeset_scan);
    RUN(test_edge_fleet);
    RUN(test_edge_deploy);
    RUN(test_fuzz_regressions);
    TEST_MAIN_END();
}
