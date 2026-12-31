#include "srv_script.h"

#include <cJSON.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw/gw.h"
#include "srv_hub_access.h"
#include "srv_log.h"
#include "srv_script_opc.h"

#define OBJECT_ID "scripting:Scripting" /* no tag can be named like this: a tag name has no colon */
#define METHOD_ID "scripting:ExecuteScript"
#define STACK (512 * 1024)

static struct {
    bool enabled, anyone, allow_gateway;
    char **users;
    size_t nusers, max_source;
    js_limits limits;
    double max_load;        /* share of the server's time, 0..1 */
    double budget_us;       /* time scripts may still take; grows with max_load */
    UA_DateTime budget_at;  /* monotonic */
    UA_UInt16 ns;
} S;

/* ---- access */

bool srv_script_is_method(const UA_NodeId *m) {
    return S.enabled && m->namespaceIndex == S.ns && m->identifierType == UA_NODEIDTYPE_STRING &&
           m->identifier.string.length == strlen(METHOD_ID) && !memcmp(m->identifier.string.data, METHOD_ID, strlen(METHOD_ID));
}

/* The user name, or the subject of the certificate; empty: anonymous */
static void user_of(UA_Server *server, const UA_NodeId *session, char *out, size_t size) {
    UA_String u = UA_STRING_NULL; /* borrowed */
    *out = 0;
    if (UA_Server_getSessionAttribute_scalar(server, session, UA_QUALIFIEDNAME(0, "clientUserId"), &UA_TYPES[UA_TYPES_STRING],
                                             &u) == UA_STATUSCODE_GOOD)
        snprintf(out, size, "%.*s", (int)(u.length < size ? u.length : size - 1), (const char *)u.data);
}

bool srv_script_may_run(UA_Server *server, const UA_NodeId *session) {
    char user[256];
    if (!S.enabled || !session) return false;
    user_of(server, session, user, sizeof user);
    /* The gateway's own session stands for whoever uses its REST API or a bridge */
    if (!strcmp(user, GW_LOCAL_USER)) return S.allow_gateway;
    if (!*user) return S.anyone && !S.nusers;
    for (size_t i = 0; i < S.nusers; i++)
        if (!strcmp(S.users[i], user)) return true;
    return !S.nusers;
}

/* ---- running */

typedef struct {
    const UA_String *args;
    js_val result;
    const char *json; /* of the result */
    size_t len;
} job;

static void setup(js *J, void *arg) {
    job *w = arg;
    srv_script_opc_setup(J);
    js_set_global(J, "args", w->args->length ? js_json_parse(J, (const char *)w->args->data, w->args->length) : js_undefined());
}

static void result_text(js *J, void *arg) {
    job *w = arg;
    w->json = js_json_text(J, w->result, &w->len);
}

/* Scripts run on the server thread: together they get max_load of its time, and may save up a second's worth */
static bool take_budget(void) {
    UA_DateTime now = UA_DateTime_nowMonotonic();
    double most = 1e6 * S.max_load + (double)S.limits.time_us;
    S.budget_us += (double)(now - S.budget_at) / UA_DATETIME_USEC * S.max_load;
    if (S.budget_us > most) S.budget_us = most;
    S.budget_at = now;
    return S.budget_us > 0;
}

static UA_StatusCode set_text(UA_Variant *out, const char *s, size_t n) {
    UA_String u = {n, (UA_Byte *)(uintptr_t)s};
    return UA_Variant_setScalarCopy(out, &u, &UA_TYPES[UA_TYPES_STRING]);
}

static UA_StatusCode set_log(UA_Variant *out, const srv_script_ctx *c) {
    UA_String *lines = UA_Array_new(c->nlog, &UA_TYPES[UA_TYPES_STRING]);
    if (!lines) return UA_STATUSCODE_BADOUTOFMEMORY;
    for (size_t i = 0; i < c->nlog; i++) lines[i] = UA_STRING_ALLOC(c->log[i]);
    UA_Variant_setArray(out, lines, c->nlog, &UA_TYPES[UA_TYPES_STRING]);
    return UA_STATUSCODE_GOOD;
}

static UA_StatusCode execute(UA_Server *server, const UA_NodeId *session, void *session_ctx, const UA_NodeId *method,
                             void *method_ctx, const UA_NodeId *object, void *object_ctx, size_t nin, const UA_Variant *in,
                             size_t nout, UA_Variant *out) {
    if (nin < 2 || nout < 4) return UA_STATUSCODE_BADARGUMENTSMISSING;
    if (!UA_Variant_hasScalarType(&in[0], &UA_TYPES[UA_TYPES_STRING]) || !UA_Variant_hasScalarType(&in[1], &UA_TYPES[UA_TYPES_STRING]))
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    const UA_String *code = in[0].data, *args = in[1].data;
    if (code->length > S.max_source || args->length > S.max_source) return UA_STATUSCODE_BADREQUESTTOOLARGE;
    if (!take_budget()) {
        srv_printf("script: refused, scripts used up their share of the server's time (scripts.max_load_percent)\n");
        return UA_STATUSCODE_BADRESOURCEUNAVAILABLE;
    }

    srv_script_ctx c = {.server = server, .session = session, .session_ctx = session_ctx, .ns = S.ns, .self = execute};
    user_of(server, session, c.user, sizeof c.user);
    js *J = js_new(&S.limits);
    if (!J) return UA_STATUSCODE_BADOUTOFMEMORY;
    js_set_user(J, &c);
    job w = {.args = args};
    UA_Boolean ok = js_run(J, (const char *)code->data, code->length, setup, &w, &w.result) && js_guard(J, result_text, &w);
    const char *error = ok ? "" : js_error(J);
    double used = (double)js_used_us(J);
    S.budget_us -= used;
    srv_printf("script: user \"%s\", %.1f ms, %d reads, %d writes, %d calls, %s%s\n", c.user, used / 1000, c.reads, c.writes, c.calls,
               ok ? "ok" : "failed: ", error);

    UA_StatusCode rc = UA_Variant_setScalarCopy(&out[0], &ok, &UA_TYPES[UA_TYPES_BOOLEAN]);
    rc |= set_text(&out[1], ok && w.json ? w.json : "", ok && w.json ? w.len : 0);
    rc |= set_text(&out[2], error, strlen(error));
    rc |= set_log(&out[3], &c);
    js_free(J);
    return rc;
}

/* ---- setting up */

static const cJSON *item(const cJSON *o, const char *key) { return cJSON_GetObjectItemCaseSensitive(o, key); }
static bool flag(const cJSON *o, const char *key, bool otherwise) {
    const cJSON *v = item(o, key);
    return cJSON_IsBool(v) ? cJSON_IsTrue(v) : otherwise;
}
static double number(const cJSON *o, const char *key, double otherwise) {
    const cJSON *v = item(o, key);
    return cJSON_IsNumber(v) ? v->valuedouble : otherwise;
}

static void configure(const cJSON *raw) {
    const cJSON *o = item(raw, "scripts"), *users = item(o, "users"), *access = item(o, "access"), *u;
    S.enabled = flag(o, "enabled", true);
    S.anyone = cJSON_IsString(access) && !strcmp(access->valuestring, "anyone");
    S.allow_gateway = flag(o, "allow_gateway", false);
    S.limits.time_us = (int64_t)(number(o, "max_time_ms", 100) * 1000);
    S.limits.memory = (size_t)(number(o, "max_memory_kb", 8192) * 1024);
    S.limits.stack = STACK;
    S.max_load = number(o, "max_load_percent", 25) / 100;
    S.max_source = (size_t)number(o, "max_source_bytes", 65536);
    if (cJSON_GetArraySize(users) > 0) S.users = calloc((size_t)cJSON_GetArraySize(users), sizeof *S.users);
    cJSON_ArrayForEach(u, users) if (S.users && cJSON_IsString(u)) S.users[S.nusers++] = strdup(u->valuestring);
}

void srv_script_clear(void) {
    for (size_t i = 0; i < S.nusers; i++) free(S.users[i]);
    free(S.users);
    memset(&S, 0, sizeof S);
}

static UA_Argument argument(const char *name, const char *description, int type, bool array) {
    UA_Argument a;
    UA_Argument_init(&a);
    a.name = UA_STRING((char *)(uintptr_t)name);
    a.description = UA_LOCALIZEDTEXT("en", (char *)(uintptr_t)description);
    a.dataType = UA_TYPES[type].typeId;
    a.valueRank = array ? UA_VALUERANK_ONE_DIMENSION : UA_VALUERANK_SCALAR;
    return a;
}

UA_StatusCode srv_script_add(UA_Server *server, const SrvConfig *cfg) {
    size_t ns = 0;
    configure(cfg->raw);
    if (!S.enabled) return UA_STATUSCODE_GOOD;
    UA_StatusCode rc = UA_Server_getNamespaceByName(server, UA_STRING(SRV_HUB_NS_URI), &ns);
    if (rc != UA_STATUSCODE_GOOD) return rc;
    S.ns = (UA_UInt16)ns;
    S.budget_us = 1e6 * S.max_load + (double)S.limits.time_us;
    S.budget_at = UA_DateTime_nowMonotonic();

    UA_ObjectAttributes oa = UA_ObjectAttributes_default;
    oa.displayName = UA_LOCALIZEDTEXT("", "Scripting");
    oa.description = UA_LOCALIZEDTEXT("en", "Runs JavaScript on the server");
    rc = UA_Server_addObjectNode(server, UA_NODEID_STRING(S.ns, OBJECT_ID), UA_NODEID_NUMERIC(0, UA_NS0ID_OBJECTSFOLDER),
                                 UA_NODEID_NUMERIC(0, UA_NS0ID_ORGANIZES), UA_QUALIFIEDNAME(S.ns, "Scripting"),
                                 UA_NODEID_NUMERIC(0, UA_NS0ID_BASEOBJECTTYPE), oa, NULL, NULL);
    if (rc != UA_STATUSCODE_GOOD) return rc;
    UA_Argument in[] = {
        argument("Code", "The script. Its result is what it returns, or the value of its last expression.", UA_TYPES_STRING, false),
        argument("Arguments", "JSON the script reads as args; may be empty", UA_TYPES_STRING, false)};
    UA_Argument out[] = {
        argument("Ok", "false: the script stopped with an error", UA_TYPES_BOOLEAN, false),
        argument("Result", "The result as JSON; empty: none", UA_TYPES_STRING, false),
        argument("Error", "Why it stopped, with the line; empty: it did not", UA_TYPES_STRING, false),
        argument("Log", "What it wrote with log()", UA_TYPES_STRING, true)};
    UA_MethodAttributes ma = UA_MethodAttributes_default;
    ma.displayName = UA_LOCALIZEDTEXT("", "ExecuteScript");
    ma.description = UA_LOCALIZEDTEXT("en", "Runs a JavaScript that may read, write, browse and call what its caller may");
    ma.executable = ma.userExecutable = true;
    return UA_Server_addMethodNode(server, UA_NODEID_STRING(S.ns, METHOD_ID), UA_NODEID_STRING(S.ns, OBJECT_ID),
                                   UA_NODEID_NUMERIC(0, UA_NS0ID_HASCOMPONENT), UA_QUALIFIEDNAME(S.ns, "ExecuteScript"), ma, execute,
                                   2, in, 4, out, NULL, NULL);
}
