#include "srv_log.h"
#include "srv_demo_methods.h"

#include <open62541/server.h>
#include <open62541/types.h>

#include <stdio.h>

static UA_StatusCode method_add(UA_Server *server,
                                const UA_NodeId *sessionId, void *sessionCtx,
                                const UA_NodeId *methodId, void *methodCtx,
                                const UA_NodeId *objectId, void *objectCtx,
                                size_t inputSize, const UA_Variant *input,
                                size_t outputSize, UA_Variant *output) {
    (void)server; (void)sessionId; (void)sessionCtx;
    (void)methodId; (void)methodCtx; (void)objectId; (void)objectCtx;
    if (inputSize < 2 || outputSize < 1) return UA_STATUSCODE_BADARGUMENTSMISSING;
    if (!UA_Variant_hasScalarType(&input[0], &UA_TYPES[UA_TYPES_DOUBLE]) ||
        !UA_Variant_hasScalarType(&input[1], &UA_TYPES[UA_TYPES_DOUBLE])) {
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    }
    UA_Double a = *(UA_Double *)input[0].data;
    UA_Double b = *(UA_Double *)input[1].data;
    UA_Double sum = a + b;
    return UA_Variant_setScalarCopy(&output[0], &sum, &UA_TYPES[UA_TYPES_DOUBLE]);
}

static UA_StatusCode method_echo(UA_Server *server,
                                 const UA_NodeId *sessionId, void *sessionCtx,
                                 const UA_NodeId *methodId, void *methodCtx,
                                 const UA_NodeId *objectId, void *objectCtx,
                                 size_t inputSize, const UA_Variant *input,
                                 size_t outputSize, UA_Variant *output) {
    (void)server; (void)sessionId; (void)sessionCtx;
    (void)methodId; (void)methodCtx; (void)objectId; (void)objectCtx;
    if (inputSize < 1 || outputSize < 1) return UA_STATUSCODE_BADARGUMENTSMISSING;
    if (!UA_Variant_hasScalarType(&input[0], &UA_TYPES[UA_TYPES_STRING])) {
        return UA_STATUSCODE_BADINVALIDARGUMENT;
    }
    UA_String *in = (UA_String *)input[0].data;
    return UA_Variant_setScalarCopy(&output[0], in, &UA_TYPES[UA_TYPES_STRING]);
}

static UA_StatusCode add_add_method(UA_Server *server, UA_UInt16 ns_idx, const UA_NodeId *parent) {
    UA_Argument inputs[2];
    UA_Argument output;
    for (int i = 0; i < 2; i++) {
        UA_Argument_init(&inputs[i]);
        inputs[i].name = UA_STRING(i == 0 ? "a" : "b");
        inputs[i].description = UA_LOCALIZEDTEXT("en-US", "Operand");
        inputs[i].dataType = UA_TYPES[UA_TYPES_DOUBLE].typeId;
        inputs[i].valueRank = UA_VALUERANK_SCALAR;
    }
    UA_Argument_init(&output);
    output.name = UA_STRING("sum");
    output.description = UA_LOCALIZEDTEXT("en-US", "a + b");
    output.dataType = UA_TYPES[UA_TYPES_DOUBLE].typeId;
    output.valueRank = UA_VALUERANK_SCALAR;

    UA_MethodAttributes attr = UA_MethodAttributes_default;
    attr.displayName = UA_LOCALIZEDTEXT("en-US", "Add");
    attr.description = UA_LOCALIZEDTEXT("en-US", "Returns a + b");
    attr.executable = true;
    attr.userExecutable = true;

    return UA_Server_addMethodNode(
        server,
        UA_NODEID_STRING(ns_idx, "Add"),
        *parent,
        UA_NODEID_NUMERIC(0, UA_NS0ID_HASCOMPONENT),
        UA_QUALIFIEDNAME(ns_idx, "Add"),
        attr,
        method_add,
        2, inputs,
        1, &output,
        NULL,
        NULL
    );
}

static UA_StatusCode add_echo_method(UA_Server *server, UA_UInt16 ns_idx, const UA_NodeId *parent) {
    UA_Argument input;
    UA_Argument output;
    UA_Argument_init(&input);
    input.name = UA_STRING("message");
    input.description = UA_LOCALIZEDTEXT("en-US", "Message to echo");
    input.dataType = UA_TYPES[UA_TYPES_STRING].typeId;
    input.valueRank = UA_VALUERANK_SCALAR;

    UA_Argument_init(&output);
    output.name = UA_STRING("echo");
    output.description = UA_LOCALIZEDTEXT("en-US", "Same message");
    output.dataType = UA_TYPES[UA_TYPES_STRING].typeId;
    output.valueRank = UA_VALUERANK_SCALAR;

    UA_MethodAttributes attr = UA_MethodAttributes_default;
    attr.displayName = UA_LOCALIZEDTEXT("en-US", "Echo");
    attr.description = UA_LOCALIZEDTEXT("en-US", "Echoes the input string");
    attr.executable = true;
    attr.userExecutable = true;

    return UA_Server_addMethodNode(
        server,
        UA_NODEID_STRING(ns_idx, "Echo"),
        *parent,
        UA_NODEID_NUMERIC(0, UA_NS0ID_HASCOMPONENT),
        UA_QUALIFIEDNAME(ns_idx, "Echo"),
        attr,
        method_echo,
        1, &input,
        1, &output,
        NULL,
        NULL
    );
}

UA_StatusCode srv_demo_methods_add(UA_Server *server, UA_UInt16 ns_idx, const UA_NodeId *parent) {
    UA_StatusCode rc = add_add_method(server, ns_idx, parent);
    if (rc != UA_STATUSCODE_GOOD) {
        srv_printf("srv_demo_methods: Add method failed: 0x%08x\n", (unsigned)rc);
        return rc;
    }
    rc = add_echo_method(server, ns_idx, parent);
    if (rc != UA_STATUSCODE_GOOD) {
        srv_printf("srv_demo_methods: Echo method failed: 0x%08x\n", (unsigned)rc);
    }
    return rc;
}
