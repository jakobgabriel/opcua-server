/* Call the Demo methods Add(2, 3) and Echo("hello opcua-server").
 *   call_method [opc.tcp://localhost:4840] */
#include <string.h>

#include "common.h"

int main(int argc, char **argv) {
    const char *url = argc > 1 ? argv[1] : DEFAULT_URL;
    UA_Client *c = example_client();
    if (UA_Client_connect(c, url) != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "cannot connect to %s\n", url);
        UA_Client_delete(c);
        return 1;
    }
    UA_UInt16 ns = example_ns(c, DEMO_NS);
    int rc = 0;

    UA_Double a = 2, b = 3;
    UA_Variant in[2];
    UA_Variant_setScalar(&in[0], &a, &UA_TYPES[UA_TYPES_DOUBLE]);
    UA_Variant_setScalar(&in[1], &b, &UA_TYPES[UA_TYPES_DOUBLE]);
    size_t n = 0;
    UA_Variant *out = NULL;
    UA_StatusCode st = UA_Client_call(c, UA_NODEID_STRING(ns, "Demo"), UA_NODEID_STRING(ns, "Add"), 2, in, &n, &out);
    if (st == UA_STATUSCODE_GOOD && n == 1 && UA_Variant_hasScalarType(&out[0], &UA_TYPES[UA_TYPES_DOUBLE])) {
        printf("Add(2, 3) = %g\n", *(UA_Double *)out[0].data);
        rc |= *(UA_Double *)out[0].data != 5.0;
    } else {
        printf("Add failed: %s\n", UA_StatusCode_name(st));
        rc = 1;
    }
    UA_Array_delete(out, n, &UA_TYPES[UA_TYPES_VARIANT]);

    UA_String msg = UA_STRING("hello opcua-server");
    UA_Variant_setScalar(&in[0], &msg, &UA_TYPES[UA_TYPES_STRING]);
    st = UA_Client_call(c, UA_NODEID_STRING(ns, "Demo"), UA_NODEID_STRING(ns, "Echo"), 1, in, &n, &out);
    if (st == UA_STATUSCODE_GOOD && n == 1 && UA_Variant_hasScalarType(&out[0], &UA_TYPES[UA_TYPES_STRING])) {
        UA_String *s = out[0].data;
        printf("Echo('hello opcua-server') = '%.*s'\n", (int)s->length, (char *)s->data);
        rc |= !UA_String_equal(s, &msg);
    } else {
        printf("Echo failed: %s\n", UA_StatusCode_name(st));
        rc = 1;
    }
    UA_Array_delete(out, n, &UA_TYPES[UA_TYPES_VARIANT]);
    UA_Client_disconnect(c);
    UA_Client_delete(c);
    return rc;
}
