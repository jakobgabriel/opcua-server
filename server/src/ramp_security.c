#include "ramp_security.h"
#include "ramp_hub_access.h"

#include <open62541/server.h>
#include <open62541/server_config_default.h>
#include <open62541/plugin/accesscontrol_default.h>
#include <open62541/plugin/log_stdout.h>
#include <open62541/types.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    UA_ByteString cert;
    UA_ByteString key;
    bool have_cert;
} CertMaterial;

static UA_ByteString load_file(const char *path) {
    UA_ByteString out = UA_BYTESTRING_NULL;
    if (!path) return out;
    FILE *fp = fopen(path, "rb");
    if (!fp) return out;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return out; }
    long len = ftell(fp);
    if (len < 0) { fclose(fp); return out; }
    rewind(fp);
    out.data = (UA_Byte *)UA_malloc((size_t)len);
    if (!out.data) { fclose(fp); return out; }
    out.length = fread(out.data, 1, (size_t)len, fp);
    fclose(fp);
    return out;
}

static int load_cert_material(const RampSecurity *sec, CertMaterial *cm) {
    cm->cert = UA_BYTESTRING_NULL;
    cm->key = UA_BYTESTRING_NULL;
    cm->have_cert = false;
    if (sec->cert_file && sec->key_file) {
        cm->cert = load_file(sec->cert_file);
        cm->key = load_file(sec->key_file);
        if (cm->cert.length > 0 && cm->key.length > 0) {
            cm->have_cert = true;
            return 0;
        }
        fprintf(stderr, "ramp_security: failed to load cert/key from %s, %s\n",
                sec->cert_file, sec->key_file);
        return -1;
    }
    return 0;
}

static bool policy_requires_cert(const char *p) {
    return p && strcmp(p, "None") != 0;
}

static UA_StatusCode add_policy(UA_ServerConfig *cfg, const char *name,
                                const UA_ByteString *cert, const UA_ByteString *key) {
    if (strcmp(name, "None") == 0) {
        return UA_STATUSCODE_GOOD;
    }
    if (strcmp(name, "Basic256Sha256") == 0) {
        return UA_ServerConfig_addSecurityPolicyBasic256Sha256(cfg, cert, key);
    }
    if (strcmp(name, "Aes128_Sha256_RsaOaep") == 0) {
        return UA_ServerConfig_addSecurityPolicyAes128Sha256RsaOaep(cfg, cert, key);
    }
    if (strcmp(name, "Aes256_Sha256_RsaPss") == 0) {
        return UA_ServerConfig_addSecurityPolicyAes256Sha256RsaPss(cfg, cert, key);
    }
    if (strcmp(name, "Basic128Rsa15") == 0) {
        return UA_ServerConfig_addSecurityPolicyBasic128Rsa15(cfg, cert, key);
    }
    if (strcmp(name, "Basic256") == 0) {
        return UA_ServerConfig_addSecurityPolicyBasic256(cfg, cert, key);
    }
    fprintf(stderr, "ramp_security: unknown policy '%s', skipping\n", name);
    return UA_STATUSCODE_BADCONFIGURATIONERROR;
}

static int install_access_control(UA_ServerConfig *cfg, const RampAuth *auth) {
    UA_UsernamePasswordLogin *logins = NULL;
    size_t login_count = auth->users_count;
    if (login_count > 0) {
        logins = (UA_UsernamePasswordLogin *)UA_calloc(login_count, sizeof(UA_UsernamePasswordLogin));
        if (!logins) return -1;
        for (size_t i = 0; i < login_count; i++) {
            logins[i].username = UA_STRING_ALLOC(auth->users[i].user ? auth->users[i].user : "");
            logins[i].password = UA_STRING_ALLOC(auth->users[i].password ? auth->users[i].password : "");
        }
    }

    UA_StatusCode rc = UA_AccessControl_default(
        cfg,
        auth->anonymous,
        NULL,
        login_count,
        logins
    );

    if (logins) {
        for (size_t i = 0; i < login_count; i++) {
            UA_String_clear(&logins[i].username);
            UA_String_clear(&logins[i].password);
        }
        UA_free(logins);
    }
    return (rc == UA_STATUSCODE_GOOD) ? 0 : -1;
}

int ramp_security_apply(UA_Server *server,
                        UA_ServerConfig *cfg,
                        const RampSecurity *sec,
                        const RampAuth *auth,
                        const RampEndpoint *endpoint) {
    (void)server;
    (void)endpoint;

    bool need_cert = false;
    for (size_t i = 0; i < sec->policies_count; i++) {
        if (policy_requires_cert(sec->policies[i])) { need_cert = true; break; }
    }

    CertMaterial cm = {0};
    if (need_cert) {
        if (load_cert_material(sec, &cm) != 0) {
            return -1;
        }
        if (!cm.have_cert) {
            fprintf(stderr,
                    "ramp_security: a secure policy is configured but cert_file/key_file are missing.\n"
                    "Auto-generation should have run in the entrypoint. Aborting.\n");
            return -1;
        }
    }

    for (size_t i = 0; i < sec->policies_count; i++) {
        const char *name = sec->policies[i];
        UA_StatusCode rc = add_policy(cfg, name, &cm.cert, &cm.key);
        if (rc != UA_STATUSCODE_GOOD && policy_requires_cert(name)) {
            fprintf(stderr, "ramp_security: failed to add policy %s (0x%08x)\n",
                    name, (unsigned)rc);
        }
    }

    UA_StatusCode rc = UA_ServerConfig_addAllEndpoints(cfg);
    if (rc != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "ramp_security: addAllEndpoints failed: 0x%08x\n", (unsigned)rc);
    }

    if (install_access_control(cfg, auth) != 0 || ramp_hub_access_install(cfg, auth) != 0) {
        fprintf(stderr, "ramp_security: access control setup failed\n");
        UA_ByteString_clear(&cm.cert);
        UA_ByteString_clear(&cm.key);
        return -1;
    }

    UA_ByteString_clear(&cm.cert);
    UA_ByteString_clear(&cm.key);
    return 0;
}
