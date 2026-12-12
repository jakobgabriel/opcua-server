/* Method bindings: an implementation for a method node the gateway did not
 * create (typically one declared by a NodeSet2 file). The node is switched to
 * asynchronous calls; each call runs one action on the gateway thread:
 *   connector_call  call a method through a connector, outputs from its result
 *   write           write {method, binding, inputs} to a connector address
 *   tags            write the inputs to tags, answer with the values of tags
 * A binding whose method does not exist (yet) stays "unbound" and is bound as
 * soon as a nodeset brings the node. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "gw_bus.h"
#include "gw_conn.h"
#include "gw_core.h"
#include "gw_nodesets.h"
#include "gw_state.h"
#include "gw_ua.h"
#include "gw_uaconv.h"
#include "gw_util.h"

#define PREFIX "/api/v1"

typedef struct binding {
    gw_gateway *gw;
    char *id, *origin, *key;
    cJSON *spec; /* {id, method, action, description, enabled} */
    bool bound;
    UA_NodeId node;
    char *state, *error, *node_nsu, *method_name;
    gw_strv in_names, out_names;
    gw_datatype *out_types;
    cJSON *in_info, *out_info; /* [{name, datatype}] */
    int nout;
    uint64_t calls, failures;
    int64_t last_call;
    char *last_error;
} binding;

struct gw_bindings {
    gw_gateway *gw;
    binding **items;
    size_t n;
};

static const char *method_of(const binding *b) { return gw_json_str(b->spec, "method", ""); }
static const cJSON *action_of(const binding *b) { return cJSON_GetObjectItem(b->spec, "action"); }
static const char *action_type(const binding *b) { return gw_json_str(action_of(b), "type", ""); }

static void clear_method_info(binding *b) {
    gw_strv_free(&b->in_names);
    gw_strv_free(&b->out_names);
    free(b->out_types);
    b->out_types = NULL;
    cJSON_Delete(b->in_info);
    cJSON_Delete(b->out_info);
    b->in_info = b->out_info = NULL;
    b->nout = 0;
    gw_free_ptr(&b->method_name);
    gw_free_ptr(&b->node_nsu);
}

static void set_state(binding *b, const char *state, const char *error) {
    free(b->state);
    free(b->error);
    b->state = strdup(state);
    b->error = gw_strdup(error);
}

static void unbind(gw_gateway *gw, binding *b) {
    if (b->bound) gw_ua_unbind_method(gw->ua, b->key);
    b->bound = false;
    UA_NodeId_clear(&b->node);
}

static void binding_free(binding *b) {
    if (!b) return;
    clear_method_info(b);
    UA_NodeId_clear(&b->node);
    free(b->id);
    free(b->origin);
    free(b->key);
    free(b->state);
    free(b->error);
    free(b->last_error);
    cJSON_Delete(b->spec);
    free(b);
}

static binding *find(gw_bindings *bs, const char *id) {
    for (size_t i = 0; i < bs->n; i++)
        if (!strcmp(bs->items[i]->id, id)) return bs->items[i];
    return NULL;
}

/* ------------------------------------------------------------- arguments */

/* The InputArguments/OutputArguments property of a method (none: empty). */
static void read_arguments(gw_gateway *gw, const UA_NodeId *m, const char *which, UA_Argument **args, size_t *n) {
    *args = NULL;
    *n = 0;
    UA_BrowseDescription bd;
    UA_BrowseDescription_init(&bd);
    bd.nodeId = *m;
    bd.browseDirection = UA_BROWSEDIRECTION_FORWARD;
    bd.referenceTypeId = UA_NODEID_NUMERIC(0, UA_NS0ID_HASPROPERTY);
    bd.includeSubtypes = true;
    bd.nodeClassMask = UA_NODECLASS_VARIABLE;
    bd.resultMask = UA_BROWSERESULTMASK_BROWSENAME;
    UA_BrowseResult r = UA_Server_browse(gw->server, 0, &bd);
    for (size_t i = 0; i < r.referencesSize && !*n; i++) {
        const UA_QualifiedName *bn = &r.references[i].browseName;
        if (bn->namespaceIndex != 0 || !UA_String_equal(&bn->name, &(UA_String){strlen(which), (UA_Byte *)which}))
            continue;
        UA_Variant v;
        UA_Variant_init(&v);
        if (UA_Server_readValue(gw->server, r.references[i].nodeId.nodeId, &v) == UA_STATUSCODE_GOOD &&
            v.type == &UA_TYPES[UA_TYPES_ARGUMENT] && v.data) {
            size_t len = UA_Variant_isScalar(&v) ? 1 : v.arrayLength;
            if (UA_Array_copy(v.data, len, (void **)args, &UA_TYPES[UA_TYPES_ARGUMENT]) == UA_STATUSCODE_GOOD) *n = len;
        }
        UA_Variant_clear(&v);
    }
    UA_BrowseResult_clear(&r);
}

static bool map_type(const UA_Argument *a, gw_datatype *dt) {
    for (int s = 0; s < GW_DT__COUNT; s++) {
        if (s == GW_DT_JSON) continue;
        const UA_DataType *t = gw_ua_type_for((gw_scalar)s);
        if (t && UA_NodeId_equal(&t->typeId, &a->dataType)) {
            dt->scalar = (gw_scalar)s;
            dt->array = a->valueRank >= 0;
            return true;
        }
    }
    return false;
}

static cJSON *arg_info(const UA_Argument *a, const gw_datatype *dt) {
    cJSON *o = cJSON_CreateObject();
    char *name = gw_strndup((const char *)a->name.data, a->name.length);
    cJSON_AddStringToObject(o, "name", name);
    free(name);
    if (dt) {
        char *d = gw_datatype_name(*dt);
        cJSON_AddStringToObject(o, "datatype", d);
        free(d);
    } else {
        char *d = gw_ua_nodeid_str(&a->dataType);
        cJSON_AddStringToObject(o, "datatype", d);
        free(d);
    }
    return o;
}

/* --------------------------------------------------------------- calls */

static UA_StatusCode status_for(const gw_err *e) {
    switch (e->status) {
    case 504: return UA_STATUSCODE_BADTIMEOUT;
    case 502:
    case 503: return UA_STATUSCODE_BADCOMMUNICATIONERROR;
    case 400:
    case 422: return UA_STATUSCODE_BADINVALIDARGUMENT;
    case 404: return UA_STATUSCODE_BADNOTFOUND;
    case 409: return UA_STATUSCODE_BADINVALIDSTATE;
    default: return UA_STATUSCODE_BADINTERNALERROR;
    }
}

static void finished(gw_gateway *gw, const char *id, const char *error) {
    binding *b = find(gw->bindings, id);
    if (!b) return;
    if (error) {
        b->failures++;
        free(b->last_error);
        b->last_error = strdup(error);
    }
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "id", id);
    cJSON_AddBoolToObject(d, "ok", !error);
    if (error) cJSON_AddStringToObject(d, "error", error);
    gw_bus_publish(gw->bus, "method_call", d);
}

typedef struct {
    gw_call *call;
    char *id;
} pending;

static cJSON *named_inputs(const binding *b, const cJSON *inputs) {
    cJSON *o = cJSON_CreateObject();
    int i = 0;
    const cJSON *v;
    cJSON_ArrayForEach(v, inputs) {
        char *fallback = gw_printf("in%d", i);
        const char *name = (size_t)i < b->in_names.n && *b->in_names.v[i] ? b->in_names.v[i] : fallback;
        cJSON_AddItemToObject(o, name, cJSON_Duplicate(v, true));
        free(fallback);
        i++;
    }
    return o;
}

/* A connector call result -> the outputs array. */
static cJSON *outputs_from(const binding *b, const cJSON *res) {
    if (cJSON_IsObject(res)) {
        const cJSON *list = cJSON_GetObjectItem(res, "output_list");
        if (cJSON_IsArray(list)) return cJSON_Duplicate(list, true);
        const cJSON *named = cJSON_GetObjectItem(res, "outputs");
        if (cJSON_IsObject(named)) res = named;
        bool any = false;
        for (size_t i = 0; i < b->out_names.n; i++) any = any || cJSON_GetObjectItem(res, b->out_names.v[i]);
        cJSON *a = cJSON_CreateArray();
        if (any) {
            for (size_t i = 0; i < b->out_names.n; i++) {
                const cJSON *v = cJSON_GetObjectItem(res, b->out_names.v[i]);
                cJSON_AddItemToArray(a, v ? cJSON_Duplicate(v, true) : cJSON_CreateNull());
            }
        } else if (b->nout == 1) {
            cJSON_AddItemToArray(a, cJSON_Duplicate(res, true));
        }
        return a;
    }
    if (cJSON_IsArray(res) && !(b->nout == 1 && b->out_types[0].array)) return cJSON_Duplicate(res, true);
    cJSON *a = cJSON_CreateArray();
    if (res) cJSON_AddItemToArray(a, cJSON_Duplicate(res, true));
    return a;
}

static void call_done(gw_gateway *gw, gw_op *op) {
    pending *pc = op->ctx;
    binding *b = find(gw->bindings, pc->id);
    if (op->err.status) {
        gw_call_done(gw->ua, pc->call, status_for(&op->err), NULL);
        finished(gw, pc->id, op->err.message ? op->err.message : "connector error");
    } else if (!b) {
        gw_call_done(gw->ua, pc->call, UA_STATUSCODE_BADINVALIDSTATE, NULL);
    } else {
        UA_StatusCode code = UA_STATUSCODE_GOOD;
        const char *st = cJSON_IsObject(op->result) ? gw_json_str(op->result, "status", NULL) : NULL;
        if (st && gw_ua_status_parse(st, &code) && UA_StatusCode_isBad(code)) {
            gw_call_done(gw->ua, pc->call, code, NULL);
            finished(gw, pc->id, st);
        } else {
            cJSON *outs = outputs_from(b, op->result);
            gw_call_done(gw->ua, pc->call, UA_STATUSCODE_GOOD, outs);
            cJSON_Delete(outs);
            finished(gw, pc->id, NULL);
        }
    }
    free(pc->id);
    free(pc);
}

static void write_done(gw_gateway *gw, gw_op *op) {
    pending *pc = op->ctx;
    if (op->err.status) {
        gw_call_done(gw->ua, pc->call, status_for(&op->err), NULL);
        finished(gw, pc->id, op->err.message ? op->err.message : "connector error");
    } else {
        gw_call_done(gw->ua, pc->call, UA_STATUSCODE_GOOD, NULL);
        finished(gw, pc->id, NULL);
    }
    free(pc->id);
    free(pc);
}

static void fail_call(gw_gateway *gw, binding *b, gw_call *call, UA_StatusCode code, gw_err *err) {
    gw_call_done(gw->ua, call, code, NULL);
    finished(gw, b->id, err->message ? err->message : UA_StatusCode_name(code));
    gw_err_clear(err);
}

static void run_tags(gw_gateway *gw, binding *b, gw_call *call, const cJSON *inputs) {
    const cJSON *action = action_of(b);
    gw_err err = {0};
    char *origin = gw_printf("method:%s", b->id);
    int i = 0;
    const cJSON *name;
    cJSON_ArrayForEach(name, cJSON_GetObjectItem(action, "inputs")) {
        const cJSON *v = cJSON_GetArrayItem(inputs, i++);
        if (!cJSON_IsString(name) || !*name->valuestring || !v) continue;
        gw_value rec;
        gw_value_init(&rec, cJSON_Duplicate(v, true), GW_Q_GOOD);
        gw_value_stamp(&rec);
        gw_value_set_origin(&rec, origin);
        bool ok = gw_tags_write(gw->tags, name->valuestring, &rec, &err) != NULL;
        gw_value_clear(&rec);
        if (!ok) {
            free(origin);
            fail_call(gw, b, call, err.status == 404 ? UA_STATUSCODE_BADNOTFOUND : UA_STATUSCODE_BADTYPEMISMATCH, &err);
            return;
        }
    }
    free(origin);
    cJSON *outs = cJSON_CreateArray();
    cJSON_ArrayForEach(name, cJSON_GetObjectItem(action, "outputs")) {
        gw_tag *t = cJSON_IsString(name) ? gw_tags_get(gw->tags, name->valuestring, &err) : NULL;
        if (!t) {
            cJSON_Delete(outs);
            fail_call(gw, b, call, UA_STATUSCODE_BADNOTFOUND, &err);
            return;
        }
        cJSON_AddItemToArray(outs, t->cur.value ? cJSON_Duplicate(t->cur.value, true) : cJSON_CreateNull());
    }
    gw_call_done(gw->ua, call, UA_STATUSCODE_GOOD, outs);
    cJSON_Delete(outs);
    finished(gw, b->id, NULL);
}

static void on_call(void *ctx, gw_call *call, const cJSON *inputs) {
    binding *b = ctx;
    gw_gateway *gw = b->gw;
    b->calls++;
    b->last_call = gw_now_ms();
    const cJSON *action = action_of(b);
    const char *type = action_type(b);
    if (!strcmp(type, "tags")) {
        run_tags(gw, b, call, inputs);
        return;
    }
    gw_err err = {0};
    gw_conn *c = gw_conn_get(gw, gw_json_str(action, "connector", ""), &err);
    if (!c) {
        fail_call(gw, b, call, UA_STATUSCODE_BADCOMMUNICATIONERROR, &err);
        return;
    }
    pending *pc = calloc(1, sizeof *pc);
    pc->call = call;
    pc->id = strdup(b->id);
    gw_op *op;
    if (!strcmp(type, "connector_call")) {
        op = gw_op_new(GW_OP_CALL, call_done, pc);
        op->address = strdup(gw_json_str(action, "method", ""));
        const char *object = gw_json_str(action, "object", NULL);
        op->object = gw_strdup(object);
        op->args = gw_str_eq(gw_json_str(action, "args", "list"), "object") ? named_inputs(b, inputs)
                                                                           : cJSON_Duplicate(inputs, true);
        op->options = cJSON_CreateObject();
        const cJSON *t = cJSON_GetObjectItem(action, "timeout_ms");
        if (cJSON_IsNumber(t)) cJSON_AddNumberToObject(op->options, "timeout_ms", t->valuedouble);
    } else {
        op = gw_op_new(GW_OP_WRITE, write_done, pc);
        op->address = strdup(gw_json_str(action, "address", ""));
        cJSON *doc = cJSON_CreateObject();
        cJSON_AddStringToObject(doc, "method", b->method_name ? b->method_name : "");
        cJSON_AddStringToObject(doc, "binding", b->id);
        cJSON_AddItemToObject(doc, "inputs", named_inputs(b, inputs));
        gw_value_init(&op->value, doc, GW_Q_GOOD);
        gw_value_stamp(&op->value);
        char *origin = gw_printf("method:%s", b->id);
        gw_value_set_origin(&op->value, origin);
        free(origin);
        const cJSON *opts = cJSON_GetObjectItem(action, "options");
        op->options = cJSON_IsObject(opts) ? cJSON_Duplicate(opts, true) : cJSON_CreateObject();
    }
    gw_conn_run(c, op);
}

/* ------------------------------------------------------------- binding */

static void try_bind(gw_gateway *gw, binding *b) {
    if (!gw_json_bool(b->spec, "enabled", true)) {
        unbind(gw, b);
        clear_method_info(b);
        set_state(b, "disabled", NULL);
        return;
    }
    UA_NodeId id;
    UA_NodeClass nc = UA_NODECLASS_UNSPECIFIED;
    if (!gw_nodeid_resolve(gw, method_of(b), &id) || UA_Server_readNodeClass(gw->server, id, &nc) != UA_STATUSCODE_GOOD) {
        UA_NodeId_clear(&id);
        unbind(gw, b);
        clear_method_info(b);
        set_state(b, "unbound", "the method node does not exist (is its nodeset loaded?)");
        return;
    }
    if (b->bound && UA_NodeId_equal(&id, &b->node)) {
        UA_NodeId_clear(&id);
        return;
    }
    unbind(gw, b);
    clear_method_info(b);
    if (nc != UA_NODECLASS_METHOD) {
        UA_NodeId_clear(&id);
        set_state(b, "error", "the node is not a method");
        return;
    }
    if (id.namespaceIndex == gw->ns) {
        UA_NodeId_clear(&id);
        set_state(b, "error", "the method belongs to the gateway's own namespace");
        return;
    }
    UA_QualifiedName bn;
    if (UA_Server_readBrowseName(gw->server, id, &bn) == UA_STATUSCODE_GOOD) {
        b->method_name = gw_strndup((const char *)bn.name.data, bn.name.length);
        UA_QualifiedName_clear(&bn);
    }
    b->node_nsu = gw_nodeid_nsu(gw, &id);
    UA_Argument *in = NULL, *out = NULL;
    size_t nin = 0, nout = 0;
    read_arguments(gw, &id, "InputArguments", &in, &nin);
    read_arguments(gw, &id, "OutputArguments", &out, &nout);
    b->in_info = cJSON_CreateArray();
    b->out_info = cJSON_CreateArray();
    for (size_t i = 0; i < nin; i++) {
        char *nm = gw_strndup((const char *)in[i].name.data, in[i].name.length);
        gw_strv_push(&b->in_names, nm);
        free(nm);
        gw_datatype dt;
        cJSON_AddItemToArray(b->in_info, arg_info(&in[i], map_type(&in[i], &dt) ? &dt : NULL));
    }
    b->out_types = calloc(nout ? nout : 1, sizeof *b->out_types);
    char *problem = NULL;
    for (size_t i = 0; i < nout; i++) {
        char *nm = gw_strndup((const char *)out[i].name.data, out[i].name.length);
        gw_strv_push(&b->out_names, nm);
        bool ok = map_type(&out[i], &b->out_types[i]);
        cJSON_AddItemToArray(b->out_info, arg_info(&out[i], ok ? &b->out_types[i] : NULL));
        if (!ok && !problem) {
            char *t = gw_ua_nodeid_str(&out[i].dataType);
            problem = gw_printf("output '%s' has data type %s, which a binding cannot produce", nm, t);
            free(t);
        }
        free(nm);
    }
    b->nout = (int)nout;
    UA_Array_delete(in, nin, &UA_TYPES[UA_TYPES_ARGUMENT]);
    UA_Array_delete(out, nout, &UA_TYPES[UA_TYPES_ARGUMENT]);
    const cJSON *outs = cJSON_GetObjectItem(action_of(b), "outputs");
    if (!problem && !strcmp(action_type(b), "tags") && cJSON_GetArraySize(outs) != b->nout)
        problem = gw_printf("the method has %d outputs but action.outputs names %d tags", b->nout,
                            cJSON_GetArraySize(outs));
    if (problem) {
        set_state(b, "error", problem);
        free(problem);
        UA_NodeId_clear(&id);
        return;
    }
    gw_err err = {0};
    if (!gw_ua_bind_method(gw->ua, &id, b->key, b->nout, b->out_types, on_call, b, &err)) {
        set_state(b, "error", err.message);
        gw_err_clear(&err);
        UA_NodeId_clear(&id);
        return;
    }
    b->node = id;
    b->bound = true;
    set_state(b, "bound", NULL);
}

void gw_bindings_refresh(gw_gateway *gw) {
    gw_bindings *bs = gw->bindings;
    for (size_t i = 0; bs && i < bs->n; i++) try_bind(gw, bs->items[i]);
}

const char *gw_bindings_for_method(gw_gateway *gw, const char *nsu_id) {
    gw_bindings *bs = gw->bindings;
    for (size_t i = 0; bs && i < bs->n; i++) {
        binding *b = bs->items[i];
        if (gw_str_eq(b->node_nsu, nsu_id) || gw_str_eq(method_of(b), nsu_id)) return b->id;
    }
    return NULL;
}

/* ------------------------------------------------------------ validation */

static bool valid_id(const char *id) {
    size_t n = id ? strlen(id) : 0;
    return n && n <= 128 && strspn(id, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == n;
}

static bool check_spec(gw_gateway *gw, const cJSON *spec, const char *self, gw_err *err) {
    if (!gw_api_check_body(spec, "MethodBindingIn", err)) return false;
    const char *id = gw_json_str(spec, "id", NULL);
    if (!valid_id(id))
        return gw_fail_ptr(err, "invalid_request", 422, "/id", "letters, digits, '.', '_' and '-' (at most 128)",
                           "invalid binding id");
    const char *method = gw_json_str(spec, "method", "");
    UA_NodeId probe;
    if (strncmp(method, "nsu=", 4)) {
        if (!gw_ua_nodeid_parse(method, &probe))
            return gw_fail_ptr(err, "invalid_request", 422, "/method", "a NodeId: nsu=<uri>;i=… or ns=<n>;i=…",
                               "invalid method node id");
        bool own = probe.namespaceIndex == gw->ns;
        UA_NodeId_clear(&probe);
        if (own) return gw_fail(err, "managed", 409, "methods of the gateway's own namespace cannot be bound");
    }
    for (size_t i = 0; i < gw->bindings->n; i++) {
        binding *o = gw->bindings->items[i];
        if (self && !strcmp(o->id, self)) continue;
        if (!strcmp(method_of(o), method) || (o->node_nsu && !strcmp(o->node_nsu, method)))
            return gw_fail(err, "conflict", 409, "method %s is already bound by '%s'", method, o->id);
    }
    const cJSON *action = cJSON_GetObjectItem(spec, "action");
    const char *type = gw_json_str(action, "type", "");
    if (!strcmp(type, "tags")) {
        const char *keys[] = {"inputs", "outputs"};
        for (int k = 0; k < 2; k++) {
            const cJSON *names = cJSON_GetObjectItem(action, keys[k]), *n;
            if (names && !cJSON_IsArray(names))
                return gw_fail_ptr(err, "invalid_request", 422, k ? "/action/outputs" : "/action/inputs",
                                   "an array of tag names", "invalid action");
            cJSON_ArrayForEach(n, names) if (!cJSON_IsNull(n) && !(cJSON_IsString(n) && gw_tag_valid_name(n->valuestring)))
                return gw_fail_ptr(err, "invalid_request", 422, k ? "/action/outputs" : "/action/inputs",
                                   "tag names (null skips an input)", "invalid tag name");
        }
        return true;
    }
    const char *cid = gw_json_str(action, "connector", NULL);
    if (!cid) return gw_fail_ptr(err, "invalid_request", 422, "/action/connector", "required", "connector is required");
    gw_conn *c = gw_conn_get(gw, cid, err);
    if (!c) return false;
    if (!strcmp(type, "connector_call")) {
        const char *m = gw_json_str(action, "method", NULL), *obj = gw_json_str(action, "object", NULL);
        if (!m) return gw_fail_ptr(err, "invalid_request", 422, "/action/method", "required", "method is required");
        return gw_conn_validate_address(c, m, GW_ADDR_TARGET, err) &&
               (!obj || gw_conn_validate_address(c, obj, GW_ADDR_TARGET, err));
    }
    const char *address = gw_json_str(action, "address", NULL);
    if (!address) return gw_fail_ptr(err, "invalid_request", 422, "/action/address", "required", "address is required");
    return gw_conn_validate_address(c, address, GW_ADDR_TARGET, err);
}

static binding *add(gw_gateway *gw, const cJSON *spec, const char *origin) {
    binding *b = calloc(1, sizeof *b);
    b->gw = gw;
    b->id = strdup(gw_json_str(spec, "id", ""));
    b->origin = strdup(origin);
    b->key = gw_printf("binding:%s", b->id);
    b->spec = cJSON_Duplicate(spec, true);
    if (!cJSON_GetObjectItem(b->spec, "enabled")) cJSON_AddBoolToObject(b->spec, "enabled", true);
    set_state(b, "unbound", NULL);
    gw_bindings *bs = gw->bindings;
    bs->items = realloc(bs->items, (bs->n + 1) * sizeof *bs->items);
    bs->items[bs->n++] = b;
    return b;
}

static void remove_binding(gw_gateway *gw, binding *b) {
    gw_bindings *bs = gw->bindings;
    unbind(gw, b);
    for (size_t i = 0; i < bs->n; i++)
        if (bs->items[i] == b) {
            memmove(&bs->items[i], &bs->items[i + 1], (bs->n - i - 1) * sizeof *bs->items);
            bs->n--;
            break;
        }
    binding_free(b);
}

/* ----------------------------------------------------------- lifecycle */

gw_bindings *gw_bindings_new(gw_gateway *gw) {
    gw_bindings *bs = calloc(1, sizeof *bs);
    bs->gw = gw;
    return bs;
}

void gw_bindings_free(gw_bindings *bs) {
    if (!bs) return;
    for (size_t i = 0; i < bs->n; i++) binding_free(bs->items[i]);
    free(bs->items);
    free(bs);
}

void gw_bindings_restore(gw_gateway *gw) {
    const cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(gw->state->loaded, "method_bindings")) {
        const char *id = gw_json_str(it, "id", NULL);
        if (valid_id(id) && !find(gw->bindings, id) && cJSON_IsObject(cJSON_GetObjectItem(it, "action")))
            add(gw, it, "api");
    }
}

void gw_bindings_snapshot(gw_gateway *gw, cJSON *doc) {
    cJSON *a = cJSON_AddArrayToObject(doc, "method_bindings");
    for (size_t i = 0; gw->bindings && i < gw->bindings->n; i++)
        cJSON_AddItemToArray(a, cJSON_Duplicate(gw->bindings->items[i]->spec, true));
}

/* ----------------------------------------------------------------- API */

static cJSON *binding_json(const binding *b) {
    cJSON *o = cJSON_Duplicate(b->spec, true);
    cJSON_AddStringToObject(o, "origin", b->origin);
    cJSON_AddStringToObject(o, "state", b->state);
    cJSON_AddItemToObject(o, "error", b->error ? cJSON_CreateString(b->error) : cJSON_CreateNull());
    cJSON_AddItemToObject(o, "node_id", b->node_nsu ? cJSON_CreateString(b->node_nsu) : cJSON_CreateNull());
    cJSON_AddItemToObject(o, "method_name", b->method_name ? cJSON_CreateString(b->method_name) : cJSON_CreateNull());
    cJSON_AddItemToObject(o, "inputs", b->in_info ? cJSON_Duplicate(b->in_info, true) : cJSON_CreateArray());
    cJSON_AddItemToObject(o, "outputs", b->out_info ? cJSON_Duplicate(b->out_info, true) : cJSON_CreateArray());
    cJSON_AddNumberToObject(o, "calls", (double)b->calls);
    cJSON_AddNumberToObject(o, "failures", (double)b->failures);
    char ts[32];
    cJSON_AddItemToObject(o, "last_call", b->last_call ? cJSON_CreateString(gw_ts_format(b->last_call, ts)) : cJSON_CreateNull());
    cJSON_AddItemToObject(o, "last_error", b->last_error ? cJSON_CreateString(b->last_error) : cJSON_CreateNull());
    return o;
}

static void publish(gw_gateway *gw, const char *id, const char *change) {
    gw_state_changed(gw->state);
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "id", id);
    cJSON_AddStringToObject(d, "change", change);
    gw_bus_publish(gw->bus, "method_binding", d);
}

static void h_list(gw_gateway *gw, gw_req *req, char **p) {
    cJSON *o = cJSON_CreateObject();
    cJSON *items = cJSON_AddArrayToObject(o, "items");
    for (size_t i = 0; i < gw->bindings->n; i++) cJSON_AddItemToArray(items, binding_json(gw->bindings->items[i]));
    cJSON_AddNullToObject(o, "next_cursor");
    gw_http_respond_json(req, 200, o);
}

static void h_create(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    if (body && find(gw->bindings, gw_json_str(body, "id", ""))) gw_already_exists(&err, "method binding");
    if (!body || err.status || !check_spec(gw, body, NULL, &err)) {
        gw_http_respond_err(req, &err);
        return;
    }
    binding *b = add(gw, body, "api");
    try_bind(gw, b);
    publish(gw, b->id, "created");
    gw_http_respond_json(req, 201, binding_json(b));
}

static void h_get(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    binding *b = find(gw->bindings, p[0]);
    if (!b) {
        gw_not_found(&err, "method binding");
        gw_http_respond_err(req, &err);
        return;
    }
    gw_http_respond_json(req, 200, binding_json(b));
}

static void h_replace(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    binding *b = find(gw->bindings, p[0]);
    cJSON *body = b ? gw_req_json(req, &err) : NULL;
    if (!b) gw_not_found(&err, "method binding");
    if (body && !cJSON_GetObjectItem(body, "id")) cJSON_AddStringToObject(body, "id", p[0]);
    if (body && !gw_str_eq(gw_json_str(body, "id", ""), p[0]))
        gw_fail_ptr(&err, "invalid_request", 422, "/id", "must match the path", "the id cannot be changed");
    if (!body || err.status || !check_spec(gw, body, p[0], &err)) {
        gw_http_respond_err(req, &err);
        return;
    }
    unbind(gw, b);
    clear_method_info(b);
    cJSON_Delete(b->spec);
    b->spec = cJSON_Duplicate(body, true);
    if (!cJSON_GetObjectItem(b->spec, "enabled")) cJSON_AddBoolToObject(b->spec, "enabled", true);
    try_bind(gw, b);
    publish(gw, b->id, "replaced");
    gw_http_respond_json(req, 200, binding_json(b));
}

static void h_delete(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    binding *b = find(gw->bindings, p[0]);
    if (!b) {
        gw_not_found(&err, "method binding");
        gw_http_respond_err(req, &err);
        return;
    }
    char *id = strdup(b->id);
    remove_binding(gw, b);
    publish(gw, id, "deleted");
    free(id);
    gw_http_respond(req, 204, NULL, NULL, 0);
}

const gw_api_route gw_api_binding_routes[] = {
    {"GET", PREFIX "/method-bindings", GW_ROLE_VIEWER, h_list},
    {"POST", PREFIX "/method-bindings", GW_ROLE_ADMIN, h_create},
    {"GET", PREFIX "/method-bindings/{mid}", GW_ROLE_VIEWER, h_get},
    {"PUT", PREFIX "/method-bindings/{mid}", GW_ROLE_ADMIN, h_replace},
    {"DELETE", PREFIX "/method-bindings/{mid}", GW_ROLE_ADMIN, h_delete},
    {NULL, NULL, 0, NULL},
};
