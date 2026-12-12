/* Shared helpers of the C client examples (open62541). */
#ifndef EXAMPLE_COMMON_H
#define EXAMPLE_COMMON_H

#include <open62541/client.h>
#include <open62541/client_config_default.h>
#include <open62541/client_highlevel.h>
#include <open62541/client_subscriptions.h>
#include <open62541/plugin/log_stdout.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEFAULT_URL "opc.tcp://localhost:4840"
#define DEMO_NS "urn:opcua-server:demo"

static inline UA_Client *example_client(void) {
    UA_ClientConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.logging = UA_Log_Stdout_new(UA_LOGLEVEL_ERROR);
    UA_ClientConfig_setDefault(&cfg);
    return UA_Client_newWithConfig(&cfg);
}

static inline UA_UInt16 example_ns(UA_Client *c, const char *uri) {
    UA_String u = UA_STRING((char *)uri);
    UA_UInt16 idx = 0;
    if (UA_Client_NamespaceGetIndex(c, &u, &idx) != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "namespace %s not found\n", uri);
        exit(1);
    }
    return idx;
}

/* Print a scalar variant compactly. */
static inline void example_print(const UA_Variant *v) {
    UA_String s = UA_STRING_NULL;
    if (UA_Variant_isScalar(v) && v->type) UA_print(v->data, v->type, &s);
    else UA_print(v, &UA_TYPES[UA_TYPES_VARIANT], &s);
    printf("%.*s", (int)s.length, (char *)s.data);
    UA_String_clear(&s);
}

#endif
