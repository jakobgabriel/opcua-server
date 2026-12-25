#define _GNU_SOURCE
/* Unit tests of writing to devices: the write policy, the guard that enforces it and the audit. */
#include <cJSON.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gw_audit.h"
#include "gw_schema.h"
#include "gw_test.h"
#include "gw_util.h"
#include "gw_value.h"
#include "gw_write_guard.h"
#include "gw_write_policy.h"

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

int main(void) {
    RUN(test_patterns);
    RUN(test_modes);
    RUN(test_limits);
    RUN(test_step_and_same);
    RUN(test_schema);
    RUN(test_guard);
    RUN(test_audit);
    TEST_MAIN_END();
}
