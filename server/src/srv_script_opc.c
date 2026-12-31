/* opc.read, write, call, browse: every access is checked against the rights of the caller first, then done
 * on the server thread. What is allocated outside of the interpreter is held (js_hold), since every call of
 * the interpreter may end the script. */
#include "srv_script_opc.h"

#include <cJSON.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw/gw_ua.h"
#include "gw/gw_uaconv.h"
#include "gw_util.h"

#define MAX_ELEMENTS 100000 /* of an array that is read */
#define BROWSE_PAGE 500
#define OP_COST 100 /* steps one access counts as, so the clock is read often enough */

#define FN(name) static js_val name(js *J, js_val self, int argc, js_val *argv)

static srv_script_ctx *ctx_of(js *J) { return js_user(J); }

static _Noreturn void refuse(js *J, UA_StatusCode code, const char *what, const char *id) {
    char msg[300];
    snprintf(msg, sizeof msg, "%s %.200s: %s", what, id, UA_StatusCode_name(code));
    js_throw_with(J, "Error", "status", UA_StatusCode_name(code), msg);
}

/* ---- memory that must not outlive the script */

typedef struct {
    UA_NodeId id, object;
    UA_Variant value;
    UA_Variant *args;
    size_t nargs;
    UA_DataValue data;
    UA_BrowseResult browse;
    UA_CallMethodResult result;
    cJSON *json;
    char *text;
} work;

static void work_free(void *p) {
    work *w = p;
    UA_NodeId_clear(&w->id);
    UA_NodeId_clear(&w->object);
    UA_Variant_clear(&w->value);
    UA_Array_delete(w->args, w->nargs, &UA_TYPES[UA_TYPES_VARIANT]);
    UA_DataValue_clear(&w->data);
    UA_BrowseResult_clear(&w->browse);
    UA_CallMethodResult_clear(&w->result);
    cJSON_Delete(w->json);
    free(w->text);
    free(w);
}

static work *work_new(js *J) {
    work *w = calloc(1, sizeof *w);
    if (!w) js_throw(J, "Error", "out of memory");
    js_hold(J, w, work_free);
    js_charge(J, OP_COST);
    return w;
}

static const char *node_arg(js *J, js_val v, UA_NodeId *out) {
    if (v.tag != JS_STRING) js_throw(J, "TypeError", "a node id is a text such as \"ns=2;s=line1/speed\"");
    size_t n;
    const char *s = js_cstr(J, v, &n);
    if (strlen(s) != n || !gw_ua_nodeid_parse(s, out)) js_throw(J, "TypeError", "\"%.200s\" is not a node id", s);
    return s;
}

/* ---- values */

static js_val from_json(js *J, const cJSON *c) {
    js_charge(J, 1);
    if (!c || cJSON_IsNull(c)) return js_null();
    if (cJSON_IsBool(c)) return js_bool(cJSON_IsTrue(c));
    if (cJSON_IsNumber(c)) return js_number(c->valuedouble);
    if (cJSON_IsString(c) || cJSON_IsRaw(c)) return js_string(J, c->valuestring, strlen(c->valuestring));
    js_val out = cJSON_IsArray(c) ? js_array(J) : js_object(J);
    for (const cJSON *x = c->child; x; x = x->next) {
        if (cJSON_IsArray(c)) js_push(J, out, from_json(J, x));
        else js_set(J, out, x->string ? x->string : "", from_json(J, x));
    }
    return out;
}

/* Whole numbers a double cannot hold become text */
static js_val from_int64(js *J, const void *p, bool is_signed) {
    int64_t i = *(const int64_t *)p;
    uint64_t u = *(const uint64_t *)p;
    char b[24];
    if (is_signed ? i >= -9007199254740991 && i <= 9007199254740991 : u <= 9007199254740991u)
        return js_number(is_signed ? (double)i : (double)u);
    int n = is_signed ? snprintf(b, sizeof b, "%lld", (long long)i) : snprintf(b, sizeof b, "%llu", (unsigned long long)u);
    return js_string(J, b, (size_t)n);
}

static js_val from_variant(js *J, work *w, const UA_Variant *v) {
    if (!v->type) return js_null();
    bool scalar = UA_Variant_isScalar(v);
    if (!scalar && v->arrayLength > MAX_ELEMENTS) js_throw(J, "RangeError", "the array has %zu elements", v->arrayLength);
    if (v->type->typeKind == UA_DATATYPEKIND_INT64 || v->type->typeKind == UA_DATATYPEKIND_UINT64) {
        bool sig = v->type->typeKind == UA_DATATYPEKIND_INT64;
        if (scalar) return from_int64(J, v->data, sig);
        js_val a = js_array(J);
        for (size_t i = 0; i < v->arrayLength; i++) js_push(J, a, from_int64(J, (const int64_t *)v->data + i, sig));
        return a;
    }
    cJSON_Delete(w->json);
    w->json = gw_ua_jsonable(v);
    return from_json(J, w->json);
}

/* A whole number of 64 bits given as text, exactly; false: not that case */
static bool exact_int(const cJSON *c, const UA_DataType *t, UA_Variant *out) {
    if (!cJSON_IsString(c) || (t->typeKind != UA_DATATYPEKIND_INT64 && t->typeKind != UA_DATATYPEKIND_UINT64)) return false;
    const char *s = c->valuestring, *digits = s + (*s == '-');
    size_t n = strlen(digits);
    if (!n || n > 20 || strspn(digits, "0123456789") != n || (*s == '-' && t->typeKind == UA_DATATYPEKIND_UINT64)) return false;
    errno = 0;
    int64_t i = t->typeKind == UA_DATATYPEKIND_INT64 ? strtoll(s, NULL, 10) : (int64_t)strtoull(s, NULL, 10);
    return !errno && UA_Variant_setScalarCopy(out, &i, t) == UA_STATUSCODE_GOOD;
}

static void to_variant(js *J, work *w, js_val v, const UA_DataType *type, UA_Variant *out) {
    const char *text = js_json_text(J, v, NULL);
    if (!text) js_throw(J, "TypeError", "undefined and functions are no values of a variable");
    cJSON_Delete(w->json);
    w->json = cJSON_Parse(text);
    if (exact_int(w->json, type, out)) return;
    if (type->typeKind == UA_DATATYPEKIND_VARIANT) { /* the variable takes any type: the one that fits */
        const cJSON *first = cJSON_IsArray(w->json) ? w->json->child : w->json;
        type = cJSON_IsBool(first) ? &UA_TYPES[UA_TYPES_BOOLEAN] : cJSON_IsNumber(first) ? &UA_TYPES[UA_TYPES_DOUBLE]
                                                                                            : &UA_TYPES[UA_TYPES_STRING];
    }
    free(w->text);
    w->text = NULL;
    if (!gw_ua_variant_from_json(w->json, type, out, &w->text)) {
        UA_Variant_clear(out);
        js_throw_with(J, "TypeError", "status", "BadTypeMismatch", w->text ? w->text : "the value does not fit");
    }
}

/* The type of a variable or an argument that holds datatype; VARIANT: any */
static const UA_DataType *type_of(const UA_NodeId *datatype) {
    const UA_DataType *t = UA_findDataType(datatype);
    if (t && t->typeKind <= UA_DATATYPEKIND_LOCALIZEDTEXT) return t;
    if (t && t->typeKind == UA_DATATYPEKIND_ENUM) return &UA_TYPES[UA_TYPES_INT32];
    if (datatype->namespaceIndex == 0 && datatype->identifierType == UA_NODEIDTYPE_NUMERIC) {
        switch (datatype->identifier.numeric) {
        case UA_NS0ID_NUMBER: return &UA_TYPES[UA_TYPES_DOUBLE];
        case UA_NS0ID_INTEGER: return &UA_TYPES[UA_TYPES_INT64];
        case UA_NS0ID_UINTEGER: return &UA_TYPES[UA_TYPES_UINT64];
        case UA_NS0ID_ENUMERATION: return &UA_TYPES[UA_TYPES_INT32];
        default: break;
        }
    }
    return &UA_TYPES[UA_TYPES_VARIANT];
}

/* ---- rights */

static UA_Byte user_access(srv_script_ctx *c, const UA_NodeId *id) {
    UA_AccessControl *ac = &UA_Server_getConfig(c->server)->accessControl;
    UA_Byte node = 0;
    void *node_ctx = NULL;
    if (UA_Server_readAccessLevel(c->server, *id, &node) != UA_STATUSCODE_GOOD) return 0;
    UA_Server_getNodeContext(c->server, *id, &node_ctx);
    return node & ac->getUserAccessLevel(c->server, ac, c->session, c->session_ctx, id, node_ctx);
}

/* Good, or why the script may not do this: also when there is no such variable */
static UA_StatusCode check(srv_script_ctx *c, const UA_NodeId *id, UA_Byte right) {
    UA_NodeClass cls;
    UA_StatusCode rc = UA_Server_readNodeClass(c->server, *id, &cls);
    if (rc != UA_STATUSCODE_GOOD) return rc;
    if (cls != UA_NODECLASS_VARIABLE) return UA_STATUSCODE_BADATTRIBUTEIDINVALID;
    return user_access(c, id) & right ? UA_STATUSCODE_GOOD : UA_STATUSCODE_BADUSERACCESSDENIED;
}

/* ---- opc.* */

static const char *read_data(js *J, js_val id, work *w) {
    srv_script_ctx *c = ctx_of(J);
    const char *s = node_arg(J, id, &w->id);
    UA_StatusCode rc = check(c, &w->id, UA_ACCESSLEVELMASK_READ);
    if (rc != UA_STATUSCODE_GOOD) refuse(J, rc, "cannot read", s);
    UA_ReadValueId rv;
    UA_ReadValueId_init(&rv);
    rv.nodeId = w->id; /* borrowed */
    rv.attributeId = UA_ATTRIBUTEID_VALUE;
    w->data = UA_Server_read(c->server, &rv, UA_TIMESTAMPSTORETURN_BOTH);
    c->reads++;
    return s;
}

FN(opc_read) {
    work *w = work_new(J);
    const char *s = read_data(J, js_arg(argc, argv, 0), w);
    if (w->data.hasStatus && UA_StatusCode_isBad(w->data.status)) refuse(J, w->data.status, "cannot read", s);
    js_val v = from_variant(J, w, &w->data.value);
    js_drop(J);
    return v;
}

FN(opc_read_value) {
    work *w = work_new(J);
    char ts[32];
    read_data(J, js_arg(argc, argv, 0), w);
    const char *status = UA_StatusCode_name(w->data.hasStatus ? w->data.status : UA_STATUSCODE_GOOD);
    js_val o = js_object(J);
    js_set(J, o, "value", w->data.hasValue ? from_variant(J, w, &w->data.value) : js_null());
    js_set(J, o, "status", js_string(J, status, strlen(status)));
    UA_DateTime t = w->data.hasSourceTimestamp ? w->data.sourceTimestamp : w->data.hasServerTimestamp ? w->data.serverTimestamp : 0;
    if (t) gw_ts_format(gw_ua_ms(t), ts);
    js_set(J, o, "timestamp", t ? js_string(J, ts, strlen(ts)) : js_null());
    js_drop(J);
    return o;
}

FN(opc_write) {
    srv_script_ctx *c = ctx_of(J);
    work *w = work_new(J);
    const char *s = node_arg(J, js_arg(argc, argv, 0), &w->id);
    UA_StatusCode rc = check(c, &w->id, UA_ACCESSLEVELMASK_WRITE);
    if (rc != UA_STATUSCODE_GOOD) refuse(J, rc, "cannot write", s);
    UA_NodeId datatype;
    rc = UA_Server_readDataType(c->server, w->id, &datatype);
    if (rc != UA_STATUSCODE_GOOD) refuse(J, rc, "cannot write", s);
    const UA_DataType *type = type_of(&datatype);
    UA_NodeId_clear(&datatype);
    UA_WriteValue wv;
    UA_WriteValue_init(&wv);
    to_variant(J, w, js_arg(argc, argv, 1), type, &w->value);
    wv.nodeId = w->id; /* borrowed, as the value */
    wv.attributeId = UA_ATTRIBUTEID_VALUE;
    wv.value.hasValue = true;
    wv.value.value = w->value;
    wv.value.hasSourceTimestamp = true;
    wv.value.sourceTimestamp = UA_DateTime_now();
    gw_ua_act_as(c->session); /* the gateway passes the value on as a write of the caller */
    rc = UA_Server_write(c->server, &wv);
    gw_ua_act_as(NULL);
    if (rc != UA_STATUSCODE_GOOD) refuse(J, rc, "cannot write", s);
    c->writes++;
    js_drop(J);
    return js_undefined();
}

/* The input arguments of a method, in w->value; false: it has none */
static bool input_arguments(srv_script_ctx *c, work *w) {
    UA_BrowseDescription bd;
    UA_BrowseDescription_init(&bd);
    bd.nodeId = w->id;
    bd.referenceTypeId = UA_NODEID_NUMERIC(0, UA_NS0ID_HASPROPERTY);
    bd.resultMask = UA_BROWSERESULTMASK_BROWSENAME;
    UA_BrowseResult_clear(&w->browse);
    w->browse = UA_Server_browse(c->server, 0, &bd);
    const UA_String name = UA_STRING_STATIC("InputArguments");
    for (size_t i = 0; i < w->browse.referencesSize; i++) {
        const UA_ReferenceDescription *r = &w->browse.references[i];
        if (!UA_String_equal(&r->browseName.name, &name)) continue;
        return UA_Server_readValue(c->server, r->nodeId.nodeId, &w->value) == UA_STATUSCODE_GOOD &&
               w->value.type == &UA_TYPES[UA_TYPES_ARGUMENT];
    }
    return false;
}

FN(opc_call) {
    srv_script_ctx *c = ctx_of(J);
    work *w = work_new(J);
    node_arg(J, js_arg(argc, argv, 0), &w->object);
    const char *s = node_arg(J, js_arg(argc, argv, 1), &w->id);
    UA_NodeClass cls;
    UA_Boolean executable = false;
    UA_StatusCode rc = UA_Server_readNodeClass(c->server, w->id, &cls);
    if (rc == UA_STATUSCODE_GOOD && cls != UA_NODECLASS_METHOD) rc = UA_STATUSCODE_BADMETHODINVALID;
    if (rc != UA_STATUSCODE_GOOD) refuse(J, rc, "cannot call", s);

    UA_AccessControl *ac = &UA_Server_getConfig(c->server)->accessControl;
    void *method_ctx = NULL, *object_ctx = NULL;
    UA_Server_getNodeContext(c->server, w->id, &method_ctx);
    UA_Server_getNodeContext(c->server, w->object, &object_ctx);
    UA_Server_readExecutable(c->server, w->id, &executable);
    if (!executable || !ac->getUserExecutable(c->server, ac, c->session, c->session_ctx, &w->id, method_ctx) ||
        !ac->getUserExecutableOnObject(c->server, ac, c->session, c->session_ctx, &w->id, method_ctx, &w->object, object_ctx))
        refuse(J, UA_STATUSCODE_BADUSERACCESSDENIED, "cannot call", s);

    UA_MethodCallback fn = NULL;
    UA_Server_getMethodNodeCallback(c->server, w->id, &fn);
    if (!w->id.namespaceIndex) js_throw_with(J, "Error", "status", "BadNotSupported", "a script cannot call the methods of OPC UA itself");
    if (fn == c->self) js_throw_with(J, "Error", "status", "BadNotSupported", "a script cannot run another script");
    if (!fn)
        js_throw_with(J, "Error", "status", "BadNotSupported",
                      "a script cannot call this method: it is answered later, e.g. by a device");

    size_t given = argc > 2 ? (size_t)argc - 2 : 0, wanted = input_arguments(c, w) ? w->value.arrayLength : 0;
    if (given != wanted) js_throw(J, "TypeError", "the method takes %zu arguments, not %zu", wanted, given);
    if (given) {
        w->args = UA_Array_new(given, &UA_TYPES[UA_TYPES_VARIANT]);
        if (!w->args) js_throw(J, "Error", "out of memory");
        w->nargs = given;
    }
    for (size_t i = 0; i < given; i++)
        to_variant(J, w, argv[i + 2], type_of(&((const UA_Argument *)w->value.data)[i].dataType), &w->args[i]);
    UA_CallMethodRequest req;
    UA_CallMethodRequest_init(&req);
    req.objectId = w->object;
    req.methodId = w->id;
    req.inputArguments = w->args;
    req.inputArgumentsSize = w->nargs;
    gw_ua_act_as(c->session);
    w->result = UA_Server_call(c->server, &req);
    gw_ua_act_as(NULL);
    c->calls++;
    if (w->result.statusCode != UA_STATUSCODE_GOOD) refuse(J, w->result.statusCode, "calling", s);
    size_t n = w->result.outputArgumentsSize;
    js_val out = n == 0 ? js_undefined() : n == 1 ? from_variant(J, w, w->result.outputArguments) : js_array(J);
    for (size_t i = 0; n > 1 && i < n; i++) js_push(J, out, from_variant(J, w, &w->result.outputArguments[i]));
    js_drop(J);
    return out;
}

static const char *class_name(UA_NodeClass c) {
    switch (c) {
    case UA_NODECLASS_OBJECT: return "Object";
    case UA_NODECLASS_VARIABLE: return "Variable";
    case UA_NODECLASS_METHOD: return "Method";
    case UA_NODECLASS_OBJECTTYPE: return "ObjectType";
    case UA_NODECLASS_VARIABLETYPE: return "VariableType";
    case UA_NODECLASS_REFERENCETYPE: return "ReferenceType";
    case UA_NODECLASS_DATATYPE: return "DataType";
    default: return "View";
    }
}

static js_val text(js *J, const UA_String *s) { return js_string(J, (const char *)s->data, s->length); }

typedef struct {
    UA_Server *server;
    UA_ByteString point;
} pager;

static void pager_free(void *p) { /* a browse that did not reach its end is remembered by the server */
    pager *g = p;
    if (g->point.length) {
        UA_BrowseResult r = UA_Server_browseNext(g->server, true, &g->point);
        UA_BrowseResult_clear(&r);
    }
    UA_ByteString_clear(&g->point);
    free(g);
}

FN(opc_browse) {
    srv_script_ctx *c = ctx_of(J);
    pager *g = calloc(1, sizeof *g);
    if (!g) js_throw(J, "Error", "out of memory");
    g->server = c->server;
    js_hold(J, g, pager_free);
    work *w = work_new(J);
    const char *s = node_arg(J, js_arg(argc, argv, 0), &w->id);
    UA_BrowseDescription bd;
    UA_BrowseDescription_init(&bd);
    bd.nodeId = w->id;
    bd.referenceTypeId = UA_NODEID_NUMERIC(0, UA_NS0ID_HIERARCHICALREFERENCES);
    bd.includeSubtypes = true;
    bd.resultMask = UA_BROWSERESULTMASK_BROWSENAME | UA_BROWSERESULTMASK_DISPLAYNAME | UA_BROWSERESULTMASK_NODECLASS;
    js_val out = js_array(J);
    for (bool first = true; first || g->point.length; first = false) {
        UA_BrowseResult_clear(&w->browse);
        w->browse = first ? UA_Server_browse(c->server, BROWSE_PAGE, &bd) : UA_Server_browseNext(c->server, false, &g->point);
        UA_ByteString_clear(&g->point);
        g->point = w->browse.continuationPoint;
        w->browse.continuationPoint = UA_BYTESTRING_NULL;
        if (w->browse.statusCode != UA_STATUSCODE_GOOD) refuse(J, w->browse.statusCode, "cannot browse", s);
        for (size_t i = 0; i < w->browse.referencesSize; i++) {
            const UA_ReferenceDescription *r = &w->browse.references[i];
            free(w->text);
            w->text = gw_ua_nodeid_str(&r->nodeId.nodeId);
            js_val o = js_object(J);
            js_set(J, o, "nodeId", js_string(J, w->text, strlen(w->text)));
            js_set(J, o, "browseName", text(J, &r->browseName.name));
            js_set(J, o, "displayName", text(J, &r->displayName.text));
            js_set(J, o, "nodeClass", js_string(J, class_name(r->nodeClass), strlen(class_name(r->nodeClass))));
            js_push(J, out, o);
            js_charge(J, 10);
        }
        js_charge(J, 1000); /* reads the clock */
    }
    js_drop(J);
    js_drop(J);
    return out;
}

FN(opc_tag) {
    size_t n;
    const char *name = js_cstr(J, js_arg(argc, argv, 0), &n);
    char head[16];
    int k = snprintf(head, sizeof head, "ns=%u;s=", ctx_of(J)->ns);
    return js_join(J, head, (size_t)k, name, n);
}

FN(opc_namespace) {
    size_t n, index = 0;
    const char *uri = js_cstr(J, js_arg(argc, argv, 0), &n);
    if (UA_Server_getNamespaceByName(ctx_of(J)->server, (UA_String){n, (UA_Byte *)(uintptr_t)uri}, &index) != UA_STATUSCODE_GOOD)
        js_throw(J, "Error", "there is no namespace \"%.200s\"", uri);
    return js_number((double)index);
}

FN(script_log) {
    srv_script_ctx *c = ctx_of(J);
    if (c->nlog == SCRIPT_LOG_LINES) return js_undefined();
    if (c->nlog == SCRIPT_LOG_LINES - 1) {
        c->log[c->nlog++] = "(more lines were left out)";
        return js_undefined();
    }
    js_val line = js_string(J, "", 0);
    for (int i = 0; i < argc; i++) {
        size_t n, k;
        const char *t = argv[i].tag == JS_OBJECT ? js_json_text(J, argv[i], &n) : NULL, *so_far = js_cstr(J, line, &k);
        if (!t) t = js_cstr(J, argv[i], &n);
        if (i) line = js_join(J, so_far, k, " ", 1), so_far = js_cstr(J, line, &k);
        line = js_join(J, so_far, k, t, n);
    }
    c->log[c->nlog++] = js_cstr(J, line, NULL);
    return js_undefined();
}

void srv_script_opc_setup(js *J) {
    static const struct { const char *name; js_native fn; } fns[] = {
        {"read", opc_read}, {"readValue", opc_read_value}, {"write", opc_write}, {"call", opc_call},
        {"browse", opc_browse}, {"tag", opc_tag}, {"namespace", opc_namespace}};
    js_val opc = js_object(J), console = js_object(J), log = js_function(J, "log", script_log);
    for (size_t i = 0; i < sizeof fns / sizeof *fns; i++) js_set(J, opc, fns[i].name, js_function(J, fns[i].name, fns[i].fn));
    js_set(J, opc, "user", js_string(J, ctx_of(J)->user, strlen(ctx_of(J)->user)));
    js_set_global(J, "opc", opc);
    js_set(J, console, "log", log);
    js_set_global(J, "console", console);
    js_set_global(J, "log", log);
}
