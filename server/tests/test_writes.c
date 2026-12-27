#define _GNU_SOURCE
/* Unit tests of writing to devices: the write policy, the guard that enforces it and the audit. */
#include <cJSON.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gw_audit.h"
#include "gw_cmd_auth.h"
#include "gw_schema.h"
#include "gw_scopes.h"
#include "gw_sign.h"
#include "gw_sp_codec.h"
#include "gw_test.h"
#include "gw_util.h"
#include "gw_value.h"
#include "gw_write_guard.h"
#include "gw_write_holds.h"
#include "gw_edge_specs.h"
#include "gw_write_policy.h"
#include "srv_write_rights.h"

static gw_wpol *pol(const char *json) {
    cJSON *j = cJSON_Parse(json);
    CHECK(j != NULL);
    gw_wpol *p = gw_wpol_new(j);
    cJSON_Delete(j);
    return p;
}

static void test_patterns(void) {
    CHECK(gw_wpol_match("*", "") && gw_wpol_match("*", "DB1.DBW0") && gw_wpol_match("", "") && !gw_wpol_match("", "a"));
    CHECK(gw_wpol_match("db10.*", "DB10.DBW0") && !gw_wpol_match("DB1.*", "DB10.DBW0"));
    CHECK(gw_wpol_match("hr/1?", "hr/12") && !gw_wpol_match("hr/1?", "hr/1") && !gw_wpol_match("hr/1", "hr/12"));
    CHECK(gw_wpol_match("MAIN.a[1]", "main.a[1]") && !gw_wpol_match("MAIN.a[1]", "MAIN.a1"));
    CHECK(gw_wpol_match("*.set*point", "GVL.setSetPoint") && gw_wpol_match("a*b*c", "aXbXbXc") && !gw_wpol_match("a*b", "a"));
    CHECK(gw_wpol_match("**a", "bba") && gw_wpol_match("a**", "a"));
    char s[4097];
    memset(s, 'a', 4096);
    s[4096] = 0;
    CHECK(!gw_wpol_match("*a*a*a*a*a*a*a*a*a*a*a*a*b", s)); /* no exponential backtracking */
}

static void test_modes(void) {
    const char *why = NULL;
    CHECK(gw_wpol_may_write(NULL, "x", &why) && gw_wpol_may_call(NULL, "plc_stop", &why)); /* no policy: as before */
    CHECK(gw_wpol_new(NULL) == NULL);
    gw_wpol *p = pol("{\"mode\":\"read_only\",\"allow\":[\"*\",\"call:*\"]}");
    CHECK(!gw_wpol_may_write(p, "hr/1", &why) && strstr(why, "read-only") && !gw_wpol_may_call(p, "x", &why));
    gw_wpol_free(p);
    p = pol("{\"mode\":\"allowlist\",\"allow\":[\"hr/1*\"],\"deny\":[\"hr/13\"]}");
    CHECK(gw_wpol_may_write(p, "hr/12", NULL) && !gw_wpol_may_write(p, "hr/2", &why) && strstr(why, "allowlist"));
    CHECK(!gw_wpol_may_write(p, "HR/13", &why) && strstr(why, "denied"));
    gw_wpol_free(p);
    p = pol("{\"mode\":\"open\",\"deny\":[\"hr/1\"]}");
    CHECK(gw_wpol_may_write(p, "hr/2", NULL) && !gw_wpol_may_write(p, "hr/1", NULL));
    CHECK(!gw_wpol_may_call(p, "plc_stop", NULL)); /* open is about addresses */
    gw_wpol_free(p);
    p = pol("{\"mode\":\"open\",\"allow\":[\"*\"]}");
    CHECK(!gw_wpol_may_call(p, "plc_stop", NULL)); /* "*" does not reach methods */
    gw_wpol_free(p);
    p = pol("{\"mode\":\"allowlist\",\"allow\":[\"call:plc_*\"],\"deny\":[\"call:plc_stop\"]}");
    CHECK(gw_wpol_may_call(p, "plc_start", NULL) && !gw_wpol_may_call(p, "plc_stop", NULL) &&
          !gw_wpol_may_call(p, "raw_request", NULL));
    gw_wpol_free(p);
    p = pol("{}"); /* cannot happen after validation; must not open anything */
    CHECK(!gw_wpol_may_write(p, "hr/1", NULL));
    gw_wpol_free(p);
}

static bool value(const gw_wpol *p, const char *address, const char *json, const char *code) {
    gw_err e = {0};
    cJSON *v = cJSON_Parse(json);
    bool ok = gw_wpol_value_ok(p, address, v, &e);
    if (!ok && code && !gw_str_eq(e.code, code)) fprintf(stderr, "%s: %s\n", e.code, e.message);
    ok = code ? !ok && gw_str_eq(e.code, code) : ok;
    gw_err_clear(&e);
    cJSON_Delete(v);
    return ok;
}

static void test_limits(void) {
    const char *const OUT = "value_out_of_limits";
    CHECK(value(NULL, "x", "1e9", NULL));
    gw_wpol *p = pol("{\"mode\":\"open\",\"deny\":[\"R.secret\"],\"limits\":{\"hr/1\":{\"min\":0,\"max\":80},"
                     "\"hr/*\":{\"max\":100},\"mode\":{\"values\":[\"auto\",2,true]},\"R.speed\":{\"max\":5}}}");
    CHECK(value(p, "hr/1", "80", NULL) && value(p, "hr/1", "0", NULL) && value(p, "hr/2", "-5", NULL));
    CHECK(value(p, "hr/1", "80.1", OUT) && value(p, "hr/1", "-1", OUT) && value(p, "hr/2", "101", OUT));
    CHECK(value(p, "hr/1", "[1,2,3]", NULL) && value(p, "hr/1", "[1,81]", OUT) && value(p, "hr/1", "[[1],[99]]", OUT));
    /* what is not a number does not slip past a numeric limit */
    CHECK(value(p, "hr/1", "\"9999\"", OUT) && value(p, "hr/1", "true", OUT) && value(p, "hr/1", "null", OUT));
    CHECK(value(p, "mode", "\"auto\"", NULL) && value(p, "MODE", "2", NULL) && value(p, "mode", "true", NULL));
    CHECK(value(p, "mode", "\"hand\"", OUT) && value(p, "mode", "3", OUT));
    /* the members of a structure */
    CHECK(value(p, "R", "{\"speed\":5,\"other\":99}", NULL) && value(p, "R", "{\"speed\":6}", OUT));
    CHECK(value(p, "R", "{\"secret\":1}", "write_refused"));
    char deep[256] = "";
    for (int i = 0; i < 40; i++) strcat(deep, "[");
    strcat(deep, "1");
    for (int i = 0; i < 40; i++) strcat(deep, "]");
    CHECK(value(p, "hr/1", deep, OUT));
    gw_wpol_free(p);

    p = pol("{\"mode\":\"open\",\"verify\":true,\"limits\":{\"a*\":{\"max_step\":5},\"ab\":{\"max_step\":2,\"verify\":false}}}");
    gw_wpol_io io = gw_wpol_io_for(p, "ab");
    CHECK(io.step && io.max_step == 2 && !io.verify && !io.previous);
    io = gw_wpol_io_for(p, "ac");
    CHECK(io.step && io.max_step == 5 && io.verify);
    io = gw_wpol_io_for(p, "x");
    CHECK(!io.step && io.verify);
    gw_wpol_free(p);
}

static bool step(double max, const char *cur, const char *v) {
    gw_err e = {0};
    cJSON *c = cJSON_Parse(cur), *n = cJSON_Parse(v);
    bool ok = gw_wpol_step_ok(max, "a", c, n, &e);
    CHECK(ok == !e.code);
    gw_err_clear(&e);
    cJSON_Delete(c);
    cJSON_Delete(n);
    return ok;
}

static bool same(const char *w, const char *r) {
    cJSON *a = cJSON_Parse(w), *b = cJSON_Parse(r);
    bool ok = gw_wpol_same(a, b);
    cJSON_Delete(a);
    cJSON_Delete(b);
    return ok;
}

static void test_step_and_same(void) {
    CHECK(step(5, "10", "15") && step(5, "10", "5") && !step(5, "10", "15.1") && !step(5, "10", "4"));
    CHECK(step(0.1, "0.20000000298023224", "0.3")); /* a REAL of 0.2 */
    CHECK(step(5, "[1,2]", "[6,7]") && !step(5, "[1,2]", "[1,8]") && !step(5, "[1,2]", "[1]") && !step(5, "\"a\"", "1"));
    CHECK(same("0.1", "0.10000000149011612") && !same("0.1", "0.1001") && same("true", "1") && !same("true", "0"));
    CHECK(same("\"ab\"", "\"ab  \"") && !same("\"ab\"", "\"abc\"") && same("[1,2]", "[1,2]") && !same("[1,2]", "[1,2,3]"));
    CHECK(!same("1", "\"1\"") && !same("1", "null") && same("{\"a\":1}", "{\"a\":1}"));
}

static bool schema_ok(const char *json, bool run_state) {
    cJSON *s = gw_wpol_schema(run_state), *v = cJSON_Parse(json), *e = gw_schema_validate(s, s, v, "");
    if (!cJSON_GetArraySize(e)) {
        cJSON_Delete(e);
        e = gw_wpol_check(v);
    }
    bool ok = !cJSON_GetArraySize(e);
    cJSON_Delete(e);
    cJSON_Delete(v);
    cJSON_Delete(s);
    return ok;
}

static void test_schema(void) {
    CHECK(schema_ok("{\"mode\":\"read_only\"}", false) && !schema_ok("{}", true) && !schema_ok("{\"mode\":\"any\"}", true));
    CHECK(schema_ok("{\"mode\":\"open\",\"refuse_when\":[\"program\",\"fault\",\"unknown\"]}", true));
    CHECK(!schema_ok("{\"mode\":\"open\",\"refuse_when\":[\"program\"]}", false)); /* no run state: not a silent no-op */
    CHECK(!schema_ok("{\"mode\":\"open\",\"limits\":{\"a\":{\"min\":2,\"max\":1}}}", true));
    CHECK(!schema_ok("{\"mode\":\"open\",\"limits\":{\"a\":{\"mim\":2}}}", true));
}

/* ------------------------------------------------------------------- guard */

static double mem = 10, stuck = 0;
static bool readable = true, is_stuck;
static int writes, plc;

static bool f_read(void *d, const char *const *a, size_t n, gw_value *out, gw_err *err) {
    (void)d, (void)a, (void)n;
    if (!readable) return gw_fail(err, "io_error", 502, "no answer");
    gw_value_init(out, cJSON_CreateNumber(is_stuck ? stuck : mem), GW_Q_GOOD);
    return true;
}
static bool f_write(void *d, const char *a, const gw_value *v, const cJSON *o, gw_err *err) {
    (void)d, (void)a, (void)o, (void)err;
    mem = v->value->valuedouble;
    writes++;
    return true;
}
static int f_plc(void *d) {
    (void)d;
    return plc;
}
static bool f_call_writes(const char *m) { return strcmp(m, "info") != 0; }

static const gw_conn_kind DEV = {.kind = "dev", .device = true, .plc_state = f_plc, .read = f_read, .write = f_write,
                                 .call_writes = f_call_writes};
static const gw_conn_kind BUS = {.kind = "bus", .write = f_write};

static gw_op *write_op(const char *address, double v) {
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    op->address = strdup(address);
    gw_value_init(&op->value, cJSON_CreateNumber(v), GW_Q_GOOD);
    return op;
}

/* "" when it went through, else the code. */
static const char *attempt(gw_gateway *gw, const gw_conn_kind *k, gw_wguard *g, gw_op *op, bool again) {
    static char code[64];
    op->gw = gw;
    if (gw_wguard_admit(gw, g, "c", op, again)) gw_wguard_io_write(k, NULL, op);
    snprintf(code, sizeof code, "%s", op->err.code ? op->err.code : "");
    gw_op_free(op);
    return code;
}

static gw_wguard *guard(const gw_conn_kind *k, const char *policy) {
    char *s = gw_printf("{\"write_policy\":%s}", policy);
    cJSON *c = cJSON_Parse(s);
    gw_wguard *g = gw_wguard_new(k, c);
    cJSON_Delete(c);
    free(s);
    return g;
}

static void test_guard(void) {
    gw_gateway *gw = calloc(1, sizeof *gw);
    gw_wguard *g = guard(&DEV, "null");
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 1), false), "");
    CHECK(mem == 1 && writes == 1);
    gw_wguard_free(g);
    g = guard(&BUS, "{\"mode\":\"read_only\"}"); /* not a device: not guarded */
    CHECK_STR(attempt(gw, &BUS, g, write_op("a", 2), false), "");
    gw_wguard_free(g);

    /* rate */
    g = guard(&DEV, "{\"mode\":\"open\",\"rate\":{\"per_second\":2}}");
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 1), false), "");
    CHECK_STR(attempt(gw, &DEV, g, write_op("b", 1), false), "");
    CHECK_STR(attempt(gw, &DEV, g, write_op("c", 1), false), "rate_limited");
    CHECK_STR(attempt(gw, &DEV, g, write_op("c", 1), true), ""); /* from the queue: counted when it was accepted */
    usleep(600 * 1000);
    CHECK_STR(attempt(gw, &DEV, g, write_op("c", 1), false), "");
    gw_wguard_free(g);
    g = guard(&DEV, "{\"mode\":\"open\",\"rate\":{\"per_address_ms\":150},\"limits\":{\"a\":{\"max\":5}}}");
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 9), false), "value_out_of_limits");
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 1), false), ""); /* a refused write does not use up the time */
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 1), false), "rate_limited");
    CHECK_STR(attempt(gw, &DEV, g, write_op("b", 1), false), "");
    usleep(200 * 1000);
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 1), false), "");
    for (int i = 0; i < 10000; i++) { /* the addresses remembered are dropped again */
        char a[16];
        snprintf(a, sizeof a, "x%d", i);
        attempt(gw, &DEV, g, write_op(a, 1), false);
    }
    gw_wguard_free(g);

    /* state of the PLC */
    g = guard(&DEV, "{\"mode\":\"open\",\"allow\":[\"call:plc_start\"],\"refuse_when\":[\"program\",\"unknown\"]}");
    plc = GW_PLC_UNKNOWN;
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 1), false), "plc_state");
    plc = -1; /* it does not answer: not written, whatever refuse_when lists */
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 1), false), "io");
    plc = 0;
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 1), false), "");
    plc = GW_PLC_FAULT;
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 1), false), "");
    plc = GW_PLC_PROGRAM;
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 1), true), "plc_state");
    const char *const METHODS[] = {"plc_start", "plc_stop", "info"};
    for (int i = 0; i < 3; i++) { /* a stopped PLC can be started; a method that only reads is not guarded */
        gw_op *op = gw_op_new(GW_OP_CALL, NULL, NULL);
        op->address = strdup(METHODS[i]);
        CHECK(gw_wguard_admit(gw, g, "c", op, false) == (i != 1));
        CHECK((op->guard != NULL) == (i != 2));
        gw_op_free(op);
    }
    gw_wguard_free(g);

    /* around the write */
    g = guard(&DEV, "{\"mode\":\"open\",\"verify\":true,\"limits\":{\"a\":{\"max_step\":5}}}");
    mem = 10, writes = 0;
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 15), false), "");
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 100), false), "value_out_of_limits");
    CHECK(mem == 15 && writes == 1);
    readable = false;
    CHECK_STR(attempt(gw, &DEV, g, write_op("a", 16), false), "io"); /* the step cannot be checked: not written */
    CHECK(writes == 1);
    CHECK_STR(attempt(gw, &DEV, g, write_op("b", 16), false), "verify_failed");
    readable = true;
    is_stuck = true, stuck = 3;
    CHECK_STR(attempt(gw, &DEV, g, write_op("b", 17), false), "verify_failed");
    is_stuck = false;
    gw_wguard_free(g);
    free(gw);
}

/* ------------------------------------------------------------------- audit */

static int found(gw_audit *a, gw_audit_query q, char **cursor) {
    cJSON *o = gw_audit_find(a, &q);
    int n = cJSON_GetArraySize(cJSON_GetObjectItem(o, "items"));
    if (cursor) *cursor = gw_strdup(gw_json_str(o, "next_cursor", NULL));
    cJSON_Delete(o);
    return n;
}

static int lines(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int n = 0;
    char *l = NULL;
    size_t cap = 0;
    while (getline(&l, &cap, f) > 0) {
        cJSON *j = cJSON_Parse(l);
        CHECK(cJSON_IsObject(j));
        cJSON_Delete(j);
        n++;
    }
    free(l);
    fclose(f);
    return n;
}

static void test_two_layers(void) {
    /* the second key of the same name must not get past the edge's own policy */
    cJSON *central = cJSON_Parse("{\"mode\":\"open\",\"allow\":[\"call:stop\"],\"limits\":{\"a\":{\"min\":1,\"max\":100,\"max_step\":3}},"
                                 "\"rate\":{\"per_second\":9},\"also\":{\"mode\":\"open\"},\"also\":{\"mode\":\"open\"}}");
    cJSON *local = cJSON_Parse("{\"mode\":\"allowlist\",\"allow\":[\"a\",\"b\"],\"limits\":{\"a\":{\"max\":10,\"max_step\":5,\"four_eyes\":true}},"
                               "\"rate\":{\"per_second\":2,\"per_address_ms\":50},\"refuse_when\":[\"fault\"],\"verify\":true,\"confirm_within_s\":30}");
    cJSON *both = gw_wpol_both(central, local), *alone = gw_wpol_both(NULL, local);
    CHECK(gw_wpol_both(NULL, NULL) == NULL && cJSON_Compare(alone, local, true));
    char *text = cJSON_PrintUnformatted(both);
    CHECK(schema_ok(text, true) && !schema_ok(text, false)); /* refuse_when counts in the second layer too */
    free(text);
    gw_wpol *p = gw_wpol_new(both);
    const char *why = NULL;
    CHECK(gw_wpol_may_write(p, "a", &why) && !gw_wpol_may_write(p, "c", &why) && why);
    CHECK(!gw_wpol_may_call(p, "stop", &why)); /* only the central one allows it */
    gw_err err = {0};
    cJSON *n50 = cJSON_CreateNumber(50), *n0 = cJSON_CreateNumber(0), *n5 = cJSON_CreateNumber(5);
    CHECK(!gw_wpol_value_ok(p, "a", n50, &err));
    gw_err_clear(&err);
    CHECK(!gw_wpol_value_ok(p, "a", n0, &err));
    gw_err_clear(&err);
    CHECK(gw_wpol_value_ok(p, "a", n5, &err));
    gw_wpol_io io = gw_wpol_io_for(p, "a");
    CHECK(io.step && io.max_step == 3 && io.verify && io.refuse_when == GW_PLC_FAULT);
    CHECK(gw_wpol_four_eyes(p, "a", NULL) && !gw_wpol_four_eyes(p, "b", NULL) && gw_wpol_confirm_within(p) == 30);
    CHECK(gw_wpol_per_second(p) == 2 && gw_wpol_per_address_ms(p) == 50);
    gw_wpol_free(p);

    char *bad = gw_wpol_invalid(local);
    CHECK(!bad);
    static const char *const WRONG[] = {"{}", "3", "{\"mode\":\"open\",\"also\":{\"mode\":\"open\"}}", "{\"mode\":\"open\",\"limits\":{\"a\":{\"min\":2,\"max\":1}}}"};
    for (size_t i = 0; i < sizeof WRONG / sizeof WRONG[0]; i++) {
        cJSON *j = cJSON_Parse(WRONG[i]);
        bad = gw_wpol_invalid(j);
        CHECK(bad != NULL);
        free(bad);
        cJSON_Delete(j);
    }

    /* in the config an edge builds from the central document */
    if (!gw_conn_kind_get("modbus")) return; /* not in this build */
    cJSON *doc = cJSON_Parse("{\"connector\":{\"kind\":\"modbus\",\"config\":{\"host\":\"x\",\"write_policy\":{\"mode\":\"open\"},"
                             "\"write_policy\":{\"mode\":\"open\"}}},\"points\":[]}");
    for (int off = 0; off < 2; off++) {
        gw_edge_local l = {.id = "e", .writes_off = off, .write_policy = local};
        gw_edge_specs s;
        cJSON *errors = cJSON_CreateArray();
        gw_edge_specs_build(&l, doc, &s, errors);
        const cJSON *cfg = cJSON_GetObjectItem(s.plc, "config");
        CHECK(cJSON_GetArraySize(errors) == 0 && cJSON_GetArraySize(cfg) == 2); /* host and one policy */
        p = gw_wpol_new(cJSON_GetObjectItem(cfg, "write_policy"));
        CHECK(gw_wpol_may_write(p, "a", NULL) == !off && !gw_wpol_may_write(p, "c", NULL));
        gw_wpol_free(p);
        gw_edge_specs_free(&s);
        cJSON_Delete(errors);
    }
    cJSON_Delete(doc);
    cJSON_Delete(n50), cJSON_Delete(n0), cJSON_Delete(n5);
    cJSON_Delete(central), cJSON_Delete(local), cJSON_Delete(both), cJSON_Delete(alone);
}

static bool eyes(const char *policy, const char *address, const char *value) {
    cJSON *j = cJSON_Parse(policy), *v = value ? cJSON_Parse(value) : NULL;
    gw_wpol *p = gw_wpol_new(j);
    bool r = gw_wpol_four_eyes(p, address, v);
    gw_wpol_free(p);
    cJSON_Delete(j);
    cJSON_Delete(v);
    return r;
}

/* Puts a write on hold; its id, or "" with the code printed into code. */
static const char *ask(gw_gateway *gw, gw_wguard *g, const char *by, gw_op *op, char code[64]) {
    static char id[64];
    op->gw = gw;
    free(op->value.by);
    op->value.by = strdup(by);
    gw_op_may_hold(op);
    CHECK(!gw_wguard_admit(gw, g, "c", op, false));
    cJSON *h = gw_op_take_hold(op);
    snprintf(id, sizeof id, "%s", gw_json_str(h, "hold_id", ""));
    snprintf(code, 64, "%s", op->err.code ? op->err.code : "");
    CHECK(!h == (op->err.code != NULL));
    cJSON_Delete(h);
    gw_op_free(op);
    return id;
}

static void test_four_eyes(void) {
    static const char P[] = "{\"mode\":\"open\",\"limits\":{\"Recipe.Mode\":{\"four_eyes\":true},\"x*\":{\"max\":5,\"four_eyes\":true},\"y\":{\"four_eyes\":false}}}";
    CHECK(eyes(P, "recipe.mode", NULL) && eyes(P, "x1", "1") && !eyes(P, "y", "1") && !eyes("null", "x", "1"));
    CHECK(!eyes(P, "Recipe", NULL) && !eyes(P, "Recipe", "{\"Speed\":1}"));
    CHECK(eyes(P, "Recipe", "{\"Speed\":1,\"Mode\":2}")); /* inside a structure */
    CHECK(eyes("{\"mode\":\"open\",\"limits\":{\"A.B.C\":{\"four_eyes\":true}}}", "A", "{\"B\":{\"C\":2}}"));
    CHECK(schema_ok(P, true) && !schema_ok("{\"mode\":\"open\",\"confirm_within_s\":1}", true));
    CHECK(!schema_ok("{\"mode\":\"open\",\"limits\":{\"call:plc_stop\":{\"four_eyes\":true}}}", true)); /* not a silent no-op */

    gw_gateway *gw = calloc(1, sizeof *gw);
    gw->loop = gw_loop_new(); /* not started: nothing expires on its own here */
    gw_wguard *g = guard(&DEV, P);
    char code[64];
    int before = writes;
    CHECK_STR(attempt(gw, &DEV, g, write_op("x1", 1), false), "needs_confirmation"); /* a route, a bridge, OPC UA */
    CHECK_STR(attempt(gw, &DEV, g, write_op("x1", 1), true), "needs_confirmation");  /* queued under an older policy */
    CHECK_STR(attempt(gw, &DEV, g, write_op("y", 1), false), "");
    CHECK(writes == before + 1);
    CHECK_STR(ask(gw, g, "api:a", write_op("x1", 9), code), ""); /* the limits come first */
    CHECK_STR(code, "value_out_of_limits");
    char id[64];
    snprintf(id, sizeof id, "%s", ask(gw, g, "api:a", write_op("x1", 1), code));
    CHECK(strlen(id) == 32 && gw_wholds_count(gw) == 1 && writes == before + 1);

    gw_err err = {0};
    CHECK(!gw_wholds_confirm(gw, id, "a", NULL, NULL, &err));
    CHECK_STR(err.code, "own_write");
    gw_err_clear(&err);
    CHECK(!gw_wholds_confirm(gw, "nope", "b", NULL, NULL, &err));
    CHECK_STR(err.code, "not_found");
    gw_err_clear(&err);
    CHECK(gw_wholds_count(gw) == 1); /* it goes on waiting */
    CHECK(!gw_wholds_confirm(gw, id, "b", NULL, NULL, &err)); /* there is no such connector (any more) */
    CHECK_STR(err.code, "connector_unavailable");
    gw_err_clear(&err);
    CHECK(gw_wholds_count(gw) == 0);

    for (int i = 0; i < 20; i++) ask(gw, g, "api:a", write_op("x1", 1), code);
    CHECK_STR(code, "");
    ask(gw, g, "api:a", write_op("x1", 1), code);
    CHECK_STR(code, "too_many_holds");
    snprintf(id, sizeof id, "%s", ask(gw, g, "api:b", write_op("x1", 1), code)); /* others still can */
    CHECK_STR(code, "");
    CHECK(gw_wholds_reject(gw, id, "b", NULL, &err) && gw_wholds_count(gw) == 20); /* one's own */
    CHECK(!gw_wholds_reject(gw, id, "b", NULL, &err));
    gw_err_clear(&err);
    for (int i = 0; i < 300; i++) {
        char by[16];
        snprintf(by, sizeof by, "api:u%d", i);
        ask(gw, g, by, write_op("x1", 1), code);
    }
    CHECK_STR(code, "too_many_holds");
    CHECK(gw_wholds_count(gw) == 200);
    cJSON *l = gw_wholds_list(gw);
    CHECK(cJSON_GetArraySize(l) == 200);
    cJSON_Delete(l);
    CHECK(writes == before + 1);

    gw_wguard_free(g);
    gw_wholds_free(gw);
    gw_loop_free(gw->loop);
    free(gw);
}

static void test_audit(void) {
    char dir[] = "/tmp/gw-audit-XXXXXX";
    CHECK(mkdtemp(dir) != NULL);
    char *path = gw_printf("%s/writes.jsonl", dir);
    char *s = gw_printf("{\"max_records\":5,\"log\":\"off\",\"file\":\"%s\",\"max_bytes\":1024,\"keep\":2}", path);
    cJSON *c = cJSON_Parse(s);
    free(s);
    gw_err err = {0};
    gw_audit *a = gw_audit_new(c, &err);
    CHECK(a != NULL);
    cJSON *v = cJSON_CreateNumber(3), *big = cJSON_CreateArray();
    for (int i = 0; i < 600; i++) cJSON_AddItemToArray(big, cJSON_CreateNumber(i));
    for (int i = 0; i < 8; i++) {
        char addr[16];
        snprintf(addr, sizeof addr, "hr/%d", i);
        gw_audit_rec r = {.op = "write", .connector = i % 2 ? "m1" : "m2", .address = addr, .result = i == 7 ? "refused" : "written",
                          .by = i == 6 ? "opcua:alice" : "api:op", .value = i == 5 ? big : v};
        gw_audit_add(a, &r);
    }
    CHECK(found(a, (gw_audit_query){.limit = 100}, NULL) == 5); /* the ring keeps the newest */
    CHECK(found(a, (gw_audit_query){.limit = 100, .connector = "m1"}, NULL) == 3);
    CHECK(found(a, (gw_audit_query){.limit = 100, .address = "hr/?"}, NULL) == 5);
    CHECK(found(a, (gw_audit_query){.limit = 100, .origin = "opcua:*"}, NULL) == 1);
    CHECK(found(a, (gw_audit_query){.limit = 100, .result = "refused"}, NULL) == 1);
    CHECK(found(a, (gw_audit_query){.limit = 100, .to = 1000}, NULL) == 0);
    char *cur = NULL;
    CHECK(found(a, (gw_audit_query){.limit = 2}, &cur) == 2);
    CHECK_STR(cur, "7");
    char *next = NULL;
    CHECK(found(a, (gw_audit_query){.limit = 3, .before = 7}, &next) == 3 && next == NULL);
    free(cur);
    cJSON *o = gw_audit_find(a, &(gw_audit_query){.limit = 1, .address = "hr/5"});
    const cJSON *it = cJSON_GetArrayItem(cJSON_GetObjectItem(o, "items"), 0);
    CHECK(!cJSON_GetObjectItem(it, "value") && gw_json_num(it, "value_bytes", 0) > 1024); /* large values: size only */
    cJSON_Delete(o);
    gw_audit_free(a); /* writes out the queue */
    char *p1 = gw_printf("%s.1", path), *p2 = gw_printf("%s.2", path), *p3 = gw_printf("%s.3", path);
    CHECK(lines(path) > 0 && lines(p1) > 0 && lines(p3) == -1);
    CHECK(lines(path) + lines(p1) + (lines(p2) > 0 ? lines(p2) : 0) <= 8);
    struct stat st;
    CHECK(stat(path, &st) == 0 && !(st.st_mode & 007) && st.st_size <= 1024);
    unlink(path), unlink(p1), unlink(p2);
    free(p1), free(p2), free(p3);
    cJSON_ReplaceItemInObject(c, "file", cJSON_CreateString("/nonexistent/dir/x"));
    CHECK(gw_audit_new(c, &err) == NULL && gw_str_eq(err.code, "invalid_config")); /* not silently without a file */
    gw_err_clear(&err);
    cJSON_Delete(c);
    c = cJSON_Parse("{\"max_records\":0}");
    a = gw_audit_new(c, &err);
    gw_audit_add(a, &(gw_audit_rec){.op = "write", .result = "written", .value = v});
    CHECK(found(a, (gw_audit_query){.limit = 1}, NULL) == 0);
    gw_audit_free(a);
    cJSON_Delete(c);
    cJSON_Delete(v);
    cJSON_Delete(big);
    rmdir(dir);
    free(path);
}

/* ---- who may write: OPC UA sessions */

static void session_as(UA_UInt32 id, const char *user, UA_MessageSecurityMode mode) {
    UA_UserNameIdentityToken un;
    UA_AnonymousIdentityToken an;
    UA_UserNameIdentityToken_init(&un);
    UA_AnonymousIdentityToken_init(&an);
    if (user) un.userName = UA_STRING((char *)user);
    UA_ExtensionObject t;
    if (user) UA_ExtensionObject_setValueNoDelete(&t, &un, &UA_TYPES[UA_TYPES_USERNAMEIDENTITYTOKEN]);
    else UA_ExtensionObject_setValueNoDelete(&t, &an, &UA_TYPES[UA_TYPES_ANONYMOUSIDENTITYTOKEN]);
    UA_EndpointDescription e;
    UA_EndpointDescription_init(&e);
    e.securityMode = mode;
    UA_NodeId s = UA_NODEID_NUMERIC(1, id);
    srv_write_rights_activated(&s, &t, &e);
}

static bool allows(UA_UInt32 id, const char *node, bool hub) {
    UA_NodeId s = UA_NODEID_NUMERIC(1, id), n = UA_NODEID_STRING(2, (char *)node);
    return srv_write_rights_allow(&s, &n, hub);
}

static void test_session_rights(void) {
    char *tags[] = {"Line1/*", "Shared"};
    SrvUser users[] = {{.user = "op", .role = "operator"}, {.user = "hub", .role = "hub"}, {.user = "guest"},
                       {.user = "hmi1", .role = "operator", .write_tags = tags, .write_tags_count = 2},
                       {.user = "none", .role = "operator", .write_tags = tags, .write_tags_count = 0},
                       {.user = "_gateway", .role = "hub"}};
    SrvAuth a = {.users = users, .users_count = 3};
    const UA_MessageSecurityMode none = UA_MESSAGESECURITYMODE_NONE, sign = UA_MESSAGESECURITYMODE_SIGN,
                                 enc = UA_MESSAGESECURITYMODE_SIGNANDENCRYPT;
    srv_write_rights_init(&a); /* nothing restricted */
    CHECK(allows(1, "T", true));
    a.writes = SRV_WRITES_AUTHENTICATED;
    srv_write_rights_init(&a);
    CHECK(!allows(1, "T", true)); /* a session nobody activated */
    UA_NodeId n = UA_NODEID_STRING(2, "T");
    CHECK(!srv_write_rights_allow(NULL, &n, true));
    session_as(1, NULL, none), session_as(2, "guest", none), session_as(3, "who", none);
    CHECK(!allows(1, "T", true) && allows(2, "T", true) && !allows(3, "T", true));
    session_as(1, "op", none); /* the session changes its user, and back */
    CHECK(allows(1, "T", true));
    session_as(1, NULL, none);
    CHECK(!allows(1, "T", true));
    UA_NodeId two = UA_NODEID_NUMERIC(1, 2);
    srv_write_rights_closed(&two);
    srv_write_rights_closed(&two);
    CHECK(!allows(2, "T", true));
    srv_write_rights_clear();

    a.writes = SRV_WRITES_ROLE;
    a.users_count = 6;
    srv_write_rights_init(&a);
    for (UA_UInt32 i = 100; i < 2100; i++) session_as(i, i % 2 ? "op" : "guest", none);
    bool ok = true;
    for (UA_UInt32 i = 100; i < 2100; i++) ok = ok && allows(i, "T", false) == (i % 2 == 1);
    CHECK(ok);
    session_as(1, "hub", none), session_as(2, "hmi1", none), session_as(3, "none", none);
    CHECK(allows(1, "T", true) && !allows(3, "Shared", true) && !allows(3, "", true));
    CHECK(allows(2, "Line1/Speed", true) && allows(2, "Shared", true) && allows(2, "method:Line1/Reset", true));
    CHECK(!allows(2, "Line2/Speed", true) && !allows(2, "method:Line2/Reset", true) && !allows(2, "", true));
    CHECK(!allows(2, "Line1/Speed", false)); /* patterns name the gateway's tags, not other namespaces */
    char *lng = malloc(5000);
    memset(lng, 'x', 4999);
    memcpy(lng, "Line1/", 6);
    lng[4999] = 0;
    CHECK(allows(2, lng, true));
    free(lng);
    UA_NodeId s = UA_NODEID_NUMERIC(1, 2), nul = UA_NODEID_STRING(2, "Shared"), num = UA_NODEID_NUMERIC(2, 5);
    nul.identifier.string = (UA_String){9, (UA_Byte *)"Shared\0/x"};
    CHECK(!srv_write_rights_allow(&s, &nul, true) && !srv_write_rights_allow(&s, &num, true));
    srv_write_rights_clear();

    a.writes = SRV_WRITES_ANYONE;
    a.writes_need_encryption = true;
    srv_write_rights_init(&a);
    session_as(1, "op", none), session_as(2, "op", sign), session_as(3, NULL, enc), session_as(4, "_gateway", none);
    CHECK(!allows(1, "T", true) && !allows(2, "T", true) && allows(3, "T", true));
    CHECK(allows(4, "T", true)); /* the gateway's own session never leaves the server */
    srv_write_rights_clear();
}

/* ---- API tokens with scopes */

static bool tokens_ok(const char *tokens, const char *why) {
    char *s = gw_printf("{\"hub\":{\"auth\":{\"tokens\":%s}}}", tokens);
    cJSON *doc = cJSON_Parse(s);
    CHECK(doc != NULL);
    gw_config c = {0};
    gw_err err = {0};
    bool ok = gw_config_parse(doc, NULL, &c, &err);
    if (why) CHECK(!ok && err.message && strstr(err.message, why));
    gw_config_clear(&c);
    gw_err_clear(&err);
    cJSON_Delete(doc);
    free(s);
    return ok;
}

static void test_scopes(void) {
#define TOK(name, role, scopes) "{\"name\":\"" name "\",\"role\":\"" role "\",\"token\":\"t-" name role "\"" scopes "}"
    CHECK(tokens_ok("[" TOK("a", "operator", ",\"scopes\":{\"connectors\":[\"line1*\"]}") "," TOK("b", "admin", "") "]", NULL));
    tokens_ok("[" TOK("a", "admin", ",\"scopes\":{\"tags\":[\"x\"]}") "]", "only operator");
    tokens_ok("[" TOK("a", "operator", ",\"scopes\":{\"tags\":[\"x\"]}") "," TOK("a", "admin", "") "]", "two tokens");
    static const char *const BAD[] = {"[]", "\"*\"", "null", "{\"tag\":[]}", "{\"tags\":\"*\"}", "{\"tags\":[1]}", "{\"tags\":[\"\"]}"};
    for (size_t i = 0; i < sizeof BAD / sizeof *BAD; i++) {
        cJSON *j = cJSON_Parse(BAD[i]);
        CHECK(gw_scopes_invalid(j) != NULL);
        cJSON_Delete(j);
    }
}

#define T0 1800000000000LL
#define CMD_TOPIC "spBv1.0/G/DCMD/e1/PLC"

static uint8_t *cmd_payload(size_t *len) {
    cJSON *v = cJSON_CreateNumber(12.5);
    gw_sp_out m = {.name = "Setpoint", .datatype = GW_SP_FLOAT, .value = v};
    uint8_t *p = gw_sp_encode(&m, 1, -1, T0, len, NULL);
    cJSON_Delete(v);
    return p;
}

/* Whether e takes the command; the last refusal must contain why otherwise. */
static bool takes(gw_cmd_auth *e, const char *topic, const uint8_t *p, size_t n, int64_t now, const char *why) {
    bool ok = gw_cmd_auth_ok(e, "e1", topic, p, n, now);
    gw_cmd_stats st;
    gw_cmd_auth_stats(e, &st);
    if (!ok && (!why || !strstr(st.why, why))) fprintf(stderr, "    refused: %s\n", st.why);
    if (why) CHECK(!ok && strstr(st.why, why));
    free(st.why);
    free(st.topic);
    return ok;
}

static void test_signed_commands(void) {
    char *priv = gw_sign_keygen(), *pub = gw_sign_public(priv), *other = gw_sign_keygen();
    gw_cmd_auth *c = gw_cmd_auth_new(), *x = gw_cmd_auth_new(), *e = gw_cmd_auth_new();
    size_t n, plain;
    uint8_t *p = cmd_payload(&n);
    plain = n;
    CHECK(gw_cmd_auth_sign(c, "e1", CMD_TOPIC, &p, &n, T0) && n == plain); /* no registry */
    gw_cmd_auth_key(c, priv);
    CHECK(gw_cmd_auth_sign(c, "e1", CMD_TOPIC, &p, &n, T0) && n == plain); /* not one of its edges */
    CHECK(gw_cmd_auth_ok(e, "e1", CMD_TOPIC, p, n, T0));                   /* not an edge of a fleet */
    gw_cmd_auth_edge(c, "e1", true);
    CHECK(gw_cmd_auth_sign(c, "e1", CMD_TOPIC, &p, &n, T0) && n == plain + GW_CMD_SIG_LEN);
    CHECK(gw_cmd_auth_body(p, n) == plain && gw_cmd_auth_body(p, plain) == plain && gw_cmd_auth_body(NULL, 0) == 0);

    /* it stays a valid Sparkplug payload, with one more metric */
    gw_sp_payload sp;
    CHECK(gw_sp_decode(p, n, NULL, NULL, &sp) && sp.n == 2 && !strcmp(sp.m[1].name, GW_CMD_SIG) &&
          sp.m[1].datatype == GW_SP_STRING && strlen(sp.m[1].value->valuestring) == 138);
    gw_sp_payload_clear(&sp);

    gw_cmd_expect want = {.id = "e1", .pub = pub, .max_age_ms = 30000, .since = T0 - 60000};
    gw_cmd_auth_expect(e, &want);
    takes(e, CMD_TOPIC, p, plain, T0, "not signed");
    takes(e, CMD_TOPIC, p, n, T0 + 30001, "clock");
    takes(e, CMD_TOPIC, p, n, T0 - 30001, "clock");
    takes(e, "spBv1.0/G/DCMD/e1/Other", p, n, T0, "does not verify");
    int refused_flips = 0;
    for (size_t i = 0; i < n; i++) {
        p[i] ^= 1;
        refused_flips += !gw_cmd_auth_ok(e, "e1", CMD_TOPIC, p, n, T0);
        p[i] ^= 1;
    }
    CHECK(refused_flips == (int)n); /* whatever byte is changed */
    CHECK(takes(e, CMD_TOPIC, p, n, T0 + 400, NULL)); /* and none of that used up the command */
    takes(e, CMD_TOPIC, p, n, T0 + 500, "replay");
    takes(e, CMD_TOPIC, p, n, T0 + 29000, "replay");
    gw_cmd_stats st;
    gw_cmd_auth_stats(e, &st);
    CHECK(st.has_offset && st.offset_ms == -400 && st.refused == n + 6 && !strcmp(st.topic, CMD_TOPIC));
    free(st.why);
    free(st.topic);
    CHECK(gw_cmd_auth_ok(e, "e2", CMD_TOPIC, p, plain, T0)); /* another edge node on the same gateway */

    /* nonces are kept as long as a command is valid, however the generations turn */
    for (int64_t t = T0 + 1000; t < T0 + 400000; t += 7000) {
        size_t len;
        uint8_t *q = cmd_payload(&len);
        CHECK(gw_cmd_auth_sign(c, "e1", CMD_TOPIC, &q, &len, t));
        CHECK(takes(e, CMD_TOPIC, q, len, t - 30000 < T0 ? t : t - 30000, NULL));
        takes(e, CMD_TOPIC, q, len, t + 30000, "replay");
        free(q);
    }

    /* another key */
    size_t fn;
    uint8_t *f = cmd_payload(&fn);
    gw_cmd_auth_key(x, other);
    gw_cmd_auth_edge(x, "e1", true);
    CHECK(gw_cmd_auth_sign(x, "e1", CMD_TOPIC, &f, &fn, T0));
    takes(e, CMD_TOPIC, f, fn, T0, "does not verify");
    /* after a restart the nonces are gone: what was signed before it is refused */
    gw_cmd_auth *r = gw_cmd_auth_new();
    want.since = T0 + 1;
    gw_cmd_auth_expect(r, &want);
    takes(r, CMD_TOPIC, p, n, T0 + 1000, "before this edge started");
    /* accept_unsigned lets unsigned commands pass, not forged ones */
    want.since = 0;
    want.accept_unsigned = true;
    gw_cmd_auth_expect(r, &want);
    CHECK(takes(r, CMD_TOPIC, p, plain, T0, NULL));
    takes(r, CMD_TOPIC, f, fn, T0, "does not verify");
    /* an edge taken out of the registry gets no signed commands any more */
    gw_cmd_auth_edge(c, "e1", false);
    size_t un;
    uint8_t *u = cmd_payload(&un);
    CHECK(gw_cmd_auth_sign(c, "e1", CMD_TOPIC, &u, &un, T0) && un == plain);
    free(u);
    free(f);
    free(p);
    gw_cmd_auth_free(c);
    gw_cmd_auth_free(x);
    gw_cmd_auth_free(e);
    gw_cmd_auth_free(r);
    free(priv);
    free(pub);
    free(other);
}

int main(void) {
    RUN(test_patterns);
    RUN(test_modes);
    RUN(test_limits);
    RUN(test_step_and_same);
    RUN(test_schema);
    RUN(test_guard);
    RUN(test_two_layers);
    RUN(test_four_eyes);
    RUN(test_audit);
    RUN(test_session_rights);
    RUN(test_scopes);
    RUN(test_signed_commands);
    TEST_MAIN_END();
}
