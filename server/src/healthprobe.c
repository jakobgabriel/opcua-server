#include <open62541/client.h>
#include <open62541/client_config_default.h>
#include <open62541/client_highlevel.h>
#include <open62541/types.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    const char *endpoint = "opc.tcp://127.0.0.1:4840";
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--endpoint") == 0) {
            endpoint = argv[++i];
        }
    }
    const char *env = getenv("OPCUA_PROBE_ENDPOINT");
    if (env && *env) endpoint = env;

    UA_Client *client = UA_Client_new();
    if (!client) return 2;
    UA_ClientConfig_setDefault(UA_Client_getConfig(client));

    UA_StatusCode rc = UA_Client_connect(client, endpoint);
    if (rc != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "healthprobe: connect %s failed: 0x%08x\n", endpoint, (unsigned)rc);
        UA_Client_delete(client);
        return 1;
    }

    UA_Variant value;
    UA_Variant_init(&value);
    rc = UA_Client_readValueAttribute(
        client,
        UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER_SERVERSTATUS_STATE),
        &value
    );
    UA_Client_disconnect(client);
    UA_Client_delete(client);

    if (rc != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "healthprobe: read ServerState failed: 0x%08x\n", (unsigned)rc);
        UA_Variant_clear(&value);
        return 1;
    }
    UA_Variant_clear(&value);
    return 0;
}
