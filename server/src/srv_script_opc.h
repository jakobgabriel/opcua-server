/* What a script can do with the server; srv_script_opc.c. */
#ifndef SRV_SCRIPT_OPC_H
#define SRV_SCRIPT_OPC_H

#include <open62541/server.h>

#include "js/js.h"

#define SCRIPT_LOG_LINES 200

typedef struct {
    UA_Server *server;
    const UA_NodeId *session;
    void *session_ctx;
    UA_UInt16 ns; /* of the gateway's tags */
    UA_MethodCallback self; /* refused in opc.call */
    char user[256];
    const char *log[SCRIPT_LOG_LINES]; /* memory of the interpreter */
    size_t nlog;
    int reads, writes, calls;
} srv_script_ctx;

/* Adds opc, log and console to the globals of a script; js_user is the srv_script_ctx. */
void srv_script_opc_setup(js *J);

#endif
