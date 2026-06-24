#include "ramp_methods.h"

#include <open62541/server.h>
#include <open62541/types.h>

#include <stdio.h>
#include <string.h>

typedef struct {
    RampMethodType type;
    UA_NodeId      target;       /* parsed once, owned for the server lifetime */
    int            have_target;
    const UA_DataType *dt;       /* mapped from data_type string */
    UA_Double      const_value;  /* for set_constant */
} MethodState;

#define RAMP_MAX_METHODS 64
static MethodState g_methods[RAMP_MAX_METHODS];
static size_t g_method_count = 0;

/* Map a data_type string to an open62541 scalar type (default Double). */
static const UA_DataType *parse_variant_type(const char *s) {
    if (!s) return &UA_TYPES[UA_TYPES_DOUBLE];
    if (strcmp(s, "Boolean") == 0) return &UA_TYPES[UA_TYPES_BOOLEAN];
    if (strcmp(s, "SByte") == 0)   return &UA_TYPES[UA_TYPES_SBYTE];
    if (strcmp(s, "Byte") == 0)    return &UA_TYPES[UA_TYPES_BYTE];
    if (strcmp(s, "Int16") == 0)   return &UA_TYPES[UA_TYPES_INT16];
    if (strcmp(s, "UInt16") == 0)  return &UA_TYPES[UA_TYPES_UINT16];
    if (strcmp(s, "Int32") == 0)   return &UA_TYPES[UA_TYPES_INT32];
    if (strcmp(s, "UInt32") == 0)  return &UA_TYPES[UA_TYPES_UINT32];
    if (strcmp(s, "Int64") == 0)   return &UA_TYPES[UA_TYPES_INT64];
    if (strcmp(s, "UInt64") == 0)  return &UA_TYPES[UA_TYPES_UINT64];
    if (strcmp(s, "Float") == 0)   return &UA_TYPES[UA_TYPES_FLOAT];
    if (strcmp(s, "Double") == 0)  return &UA_TYPES[UA_TYPES_DOUBLE];
    if (strcmp(s, "String") == 0)  return &UA_TYPES[UA_TYPES_STRING];
    return &UA_TYPES[UA_TYPES_DOUBLE];
}

/* Build a scalar variant of type `dt` from a double (numeric/boolean types). */
static UA_StatusCode variant_from_double(UA_Variant *v, const UA_DataType *dt, double x) {
    if (dt == &UA_TYPES[UA_TYPES_BOOLEAN]) { UA_Boolean t = (x != 0.0); return UA_Variant_setScalarCopy(v, &t, dt); }
    if (dt == &UA_TYPES[UA_TYPES_SBYTE])   { UA_SByte t = (UA_SByte)x;   return UA_Variant_setScalarCopy(v, &t, dt); }
    if (dt == &UA_TYPES[UA_TYPES_BYTE])    { UA_Byte t = (UA_Byte)x;     return UA_Variant_setScalarCopy(v, &t, dt); }
    if (dt == &UA_TYPES[UA_TYPES_INT16])   { UA_Int16 t = (UA_Int16)x;   return UA_Variant_setScalarCopy(v, &t, dt); }
    if (dt == &UA_TYPES[UA_TYPES_UINT16])  { UA_UInt16 t = (UA_UInt16)x; return UA_Variant_setScalarCopy(v, &t, dt); }
    if (dt == &UA_TYPES[UA_TYPES_INT32])   { UA_Int32 t = (UA_Int32)x;   return UA_Variant_setScalarCopy(v, &t, dt); }
    if (dt == &UA_TYPES[UA_TYPES_UINT32])  { UA_UInt32 t = (UA_UInt32)x; return UA_Variant_setScalarCopy(v, &t, dt); }
    if (dt == &UA_TYPES[UA_TYPES_INT64])   { UA_Int64 t = (UA_Int64)x;   return UA_Variant_setScalarCopy(v, &t, dt); }
    if (dt == &UA_TYPES[UA_TYPES_UINT64])  { UA_UInt64 t = (UA_UInt64)x; return UA_Variant_setScalarCopy(v, &t, dt); }
    if (dt == &UA_TYPES[UA_TYPES_FLOAT])   { UA_Float t = (UA_Float)x;   return UA_Variant_setScalarCopy(v, &t, dt); }
    if (dt == &UA_TYPES[UA_TYPES_DOUBLE])  { UA_Double t = (UA_Double)x; return UA_Variant_setScalarCopy(v, &t, dt); }
    return UA_STATUSCODE_BADTYPEMISMATCH;
}

static UA_StatusCode set_status_output(UA_Variant *out, UA_StatusCode code) {
    const char *msg = (code == UA_STATUSCODE_GOOD) ? "Good" : UA_StatusCode_name(code);
    UA_String s = UA_STRING((char *)msg);
    return UA_Variant_setScalarCopy(out, &s, &UA_TYPES[UA_TYPES_STRING]);
}

static UA_StatusCode method_dispatch(UA_Server *server,
                                     const UA_NodeId *sessionId, void *sessionCtx,
                                     const UA_NodeId *methodId, void *methodCtx,
                                     const UA_NodeId *objectId, void *objectCtx,
                                     size_t inputSize, const UA_Variant *input,
                                     size_t outputSize, UA_Variant *output) {
    (void)sessionId; (void)sessionCtx; (void)methodId;
    (void)objectId; (void)objectCtx;
    MethodState *st = (MethodState *)methodCtx;
    if (!st) return UA_STATUSCODE_BADINTERNALERROR;

    switch (st->type) {
        case RAMP_METHOD_ADD: {
            if (inputSize < 2 || outputSize < 1) return UA_STATUSCODE_BADARGUMENTSMISSING;
            if (!UA_Variant_hasScalarType(&input[0], &UA_TYPES[UA_TYPES_DOUBLE]) ||
                !UA_Variant_hasScalarType(&input[1], &UA_TYPES[UA_TYPES_DOUBLE]))
                return UA_STATUSCODE_BADINVALIDARGUMENT;
            UA_Double sum = *(UA_Double *)input[0].data + *(UA_Double *)input[1].data;
            return UA_Variant_setScalarCopy(&output[0], &sum, &UA_TYPES[UA_TYPES_DOUBLE]);
        }
        case RAMP_METHOD_ECHO: {
            if (inputSize < 1 || outputSize < 1) return UA_STATUSCODE_BADARGUMENTSMISSING;
            if (!UA_Variant_hasScalarType(&input[0], st->dt))
                return UA_STATUSCODE_BADINVALIDARGUMENT;
            return UA_Variant_setScalarCopy(&output[0], input[0].data, st->dt);
        }
        case RAMP_METHOD_WRITE_NODE: {
            if (inputSize < 1 || outputSize < 1) return UA_STATUSCODE_BADARGUMENTSMISSING;
            if (!st->have_target) return set_status_output(&output[0], UA_STATUSCODE_BADNODEIDINVALID);
            if (!UA_Variant_hasScalarType(&input[0], st->dt))
                return UA_STATUSCODE_BADINVALIDARGUMENT;
            UA_StatusCode rc = UA_Server_writeValue(server, st->target, input[0]);
            return set_status_output(&output[0], rc);
        }
        case RAMP_METHOD_SET_CONSTANT: {
            if (outputSize < 1) return UA_STATUSCODE_BADARGUMENTSMISSING;
            if (!st->have_target) return set_status_output(&output[0], UA_STATUSCODE_BADNODEIDINVALID);
            UA_Variant v;
            UA_Variant_init(&v);
            UA_StatusCode rc = variant_from_double(&v, st->dt, st->const_value);
            if (rc == UA_STATUSCODE_GOOD) {
                rc = UA_Server_writeValue(server, st->target, v);
                UA_Variant_clear(&v);
            }
            return set_status_output(&output[0], rc);
        }
    }
    return UA_STATUSCODE_BADNOTSUPPORTED;
}

static void init_argument(UA_Argument *arg, const char *name, const char *desc,
                          const UA_DataType *dt) {
    UA_Argument_init(arg);
    arg->name = UA_STRING((char *)name);
    arg->description = UA_LOCALIZEDTEXT("en-US", (char *)desc);
    arg->dataType = dt->typeId;
    arg->valueRank = UA_VALUERANK_SCALAR;
}

static UA_StatusCode add_one(UA_Server *server, UA_UInt16 ns_idx,
                             const UA_NodeId *parent, const RampMethod *cfg,
                             MethodState *st) {
    st->type = cfg->type;
    st->const_value = cfg->value;
    st->have_target = 0;

    /* echo defaults to String when no data_type is given; others default Double. */
    if (cfg->type == RAMP_METHOD_ECHO && !cfg->data_type)
        st->dt = &UA_TYPES[UA_TYPES_STRING];
    else
        st->dt = parse_variant_type(cfg->data_type);

    if (cfg->target) {
#ifdef UA_ENABLE_PARSING
        UA_NodeId_init(&st->target);
        UA_StatusCode prc = UA_NodeId_parse(&st->target, UA_STRING((char *)cfg->target));
        if (prc == UA_STATUSCODE_GOOD) {
            st->have_target = 1;
        } else {
            fprintf(stderr, "ramp_methods: method '%s' has unparseable target '%s'\n",
                    cfg->name ? cfg->name : "?", cfg->target);
        }
#else
        fprintf(stderr, "ramp_methods: built without UA_ENABLE_PARSING; method '%s' "
                        "target '%s' ignored\n", cfg->name ? cfg->name : "?", cfg->target);
#endif
    }

    UA_Argument inputs[2];
    UA_Argument output;
    size_t n_in = 0;

    switch (cfg->type) {
        case RAMP_METHOD_ADD:
            init_argument(&inputs[0], "a", "First operand", &UA_TYPES[UA_TYPES_DOUBLE]);
            init_argument(&inputs[1], "b", "Second operand", &UA_TYPES[UA_TYPES_DOUBLE]);
            n_in = 2;
            init_argument(&output, "sum", "a + b", &UA_TYPES[UA_TYPES_DOUBLE]);
            break;
        case RAMP_METHOD_ECHO:
            init_argument(&inputs[0], "message", "Value to echo", st->dt);
            n_in = 1;
            init_argument(&output, "result", "Same value", st->dt);
            break;
        case RAMP_METHOD_WRITE_NODE:
            init_argument(&inputs[0], "value", "Value to write to the target", st->dt);
            n_in = 1;
            init_argument(&output, "status", "Write result", &UA_TYPES[UA_TYPES_STRING]);
            break;
        case RAMP_METHOD_SET_CONSTANT:
        default:
            n_in = 0;
            init_argument(&output, "status", "Write result", &UA_TYPES[UA_TYPES_STRING]);
            break;
    }

    UA_MethodAttributes attr = UA_MethodAttributes_default;
    attr.displayName = UA_LOCALIZEDTEXT("en-US", cfg->name ? cfg->name : "Method");
    if (cfg->description)
        attr.description = UA_LOCALIZEDTEXT("en-US", cfg->description);
    attr.executable = true;
    attr.userExecutable = true;

    return UA_Server_addMethodNode(
        server,
        UA_NODEID_STRING(ns_idx, cfg->name ? cfg->name : "Method"),
        *parent,
        UA_NODEID_NUMERIC(0, UA_NS0ID_HASCOMPONENT),
        UA_QUALIFIEDNAME(ns_idx, cfg->name ? cfg->name : "Method"),
        attr,
        method_dispatch,
        n_in, (n_in > 0) ? inputs : NULL,
        1, &output,
        st,        /* nodeContext -> surfaces as methodCtx in the callback */
        NULL);
}

UA_StatusCode ramp_methods_add_all(UA_Server *server, UA_UInt16 ns_idx,
                                   const UA_NodeId *parent,
                                   const RampMethod *methods, size_t count) {
    g_method_count = 0;
    for (size_t i = 0; i < count && g_method_count < RAMP_MAX_METHODS; i++) {
        const RampMethod *cfg = &methods[i];
        if (!cfg->name) continue;
        MethodState *st = &g_methods[g_method_count];
        UA_StatusCode rc = add_one(server, ns_idx, parent, cfg, st);
        if (rc != UA_STATUSCODE_GOOD) {
            fprintf(stderr, "ramp_methods: failed to add method '%s': 0x%08x\n",
                    cfg->name, (unsigned)rc);
            continue;
        }
        g_method_count++;
        fprintf(stderr, "ramp_methods: added method '%s' (ns=%u)\n", cfg->name, ns_idx);
    }
    return UA_STATUSCODE_GOOD;
}
