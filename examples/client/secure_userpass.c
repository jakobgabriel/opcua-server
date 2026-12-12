/* Connect with Basic256Sha256 (SignAndEncrypt) and username/password, then read
 * the server state. The client certificate and key (DER) come from
 * $OPCUA_CLIENT_CERT / $OPCUA_CLIENT_KEY (default client.der / client.key.der);
 * create them with
 *   docker/generate-cert.sh urn:opcua-server:example-client "example client" ./client-pki
 * (it writes server.der and server.key.der: the names are the script's). The
 * server must trust the certificate (or accept unknown clients). The client
 * trusts the server certificate in $OPCUA_SERVER_CERT (DER), e.g. copied with
 *   docker cp opcua-server-secure:/var/lib/opcua-server/pki/own/server.der .
 * and without it accepts any server certificate (with a warning).
 *   secure_userpass [opc.tcp://localhost:4840] [user=admin] [password=admin123] */
#include <open62541/plugin/pki_default.h>
#include <string.h>

#include "common.h"

static UA_ByteString load(const char *path) {
    UA_ByteString b = UA_BYTESTRING_NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return b;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n > 0 && UA_ByteString_allocBuffer(&b, (size_t)n) == UA_STATUSCODE_GOOD && fread(b.data, 1, (size_t)n, f) != (size_t)n)
        UA_ByteString_clear(&b);
    fclose(f);
    return b;
}

int main(int argc, char **argv) {
    const char *url = argc > 1 ? argv[1] : DEFAULT_URL;
    const char *user = argc > 2 ? argv[2] : "admin";
    const char *password = argc > 3 ? argv[3] : "admin123";
#ifdef UA_ENABLE_ENCRYPTION
    const char *cert_path = getenv("OPCUA_CLIENT_CERT") ? getenv("OPCUA_CLIENT_CERT") : "client.der";
    const char *key_path = getenv("OPCUA_CLIENT_KEY") ? getenv("OPCUA_CLIENT_KEY") : "client.key.der";
    UA_ByteString cert = load(cert_path), key = load(key_path);
    if (!cert.length || !key.length) {
        fprintf(stderr, "cannot read %s and %s\n", cert_path, key_path);
        return 1;
    }
    UA_ClientConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.logging = UA_Log_Stdout_new(UA_LOGLEVEL_ERROR);
    const char *server_cert = getenv("OPCUA_SERVER_CERT");
    UA_ByteString trust = server_cert ? load(server_cert) : UA_BYTESTRING_NULL;
    if (server_cert && !trust.length) {
        fprintf(stderr, "cannot read %s\n", server_cert);
        return 1;
    }
    UA_ClientConfig_setDefaultEncryption(&cfg, cert, key, trust.length ? &trust : NULL, trust.length ? 1 : 0, NULL, 0);
    if (!trust.length) {
        fprintf(stderr, "warning: OPCUA_SERVER_CERT not set, accepting any server certificate\n");
        cfg.certificateVerification.clear(&cfg.certificateVerification);
        UA_CertificateVerification_AcceptAll(&cfg.certificateVerification);
    }
    UA_ByteString_clear(&trust);
    UA_String_clear(&cfg.clientDescription.applicationUri);
    cfg.clientDescription.applicationUri = UA_STRING_ALLOC("urn:opcua-server:example-client");
    cfg.securityMode = UA_MESSAGESECURITYMODE_SIGNANDENCRYPT;
    cfg.securityPolicyUri = UA_STRING_ALLOC("http://opcfoundation.org/UA/SecurityPolicy#Basic256Sha256");
    UA_ByteString_clear(&key);
    UA_ByteString_clear(&cert);
    UA_Client *c = UA_Client_newWithConfig(&cfg);
    if (UA_Client_connectUsername(c, url, user, password) != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "cannot connect to %s as '%s'\n", url, user);
        UA_Client_delete(c);
        return 1;
    }
    UA_Variant v;
    UA_Variant_init(&v);
    UA_StatusCode st = UA_Client_readValueAttribute(c, UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER_SERVERSTATUS_STATE), &v);
    printf("connected as '%s' - server state: ", user);
    if (st == UA_STATUSCODE_GOOD) example_print(&v);
    else printf("%s", UA_StatusCode_name(st));
    printf("\n");
    UA_Variant_clear(&v);
    UA_Client_disconnect(c);
    UA_Client_delete(c);
    return st != UA_STATUSCODE_GOOD;
#else
    (void)url, (void)user, (void)password;
    fprintf(stderr, "open62541 was built without encryption\n");
    return 1;
#endif
}
