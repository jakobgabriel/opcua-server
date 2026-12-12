#include "srv_log.h"
#include "srv_security.h"
#include "srv_cert.h"
#include "srv_hub_access.h"

#include <cJSON.h>
#include <open62541/plugin/accesscontrol_default.h>
#include <open62541/plugin/log_stdout.h>
#include <open62541/plugin/pki_default.h>
#include <open62541/server.h>
#include <open62541/server_config_default.h>
#include <open62541/types.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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

static const cJSON *sec_json(const SrvConfig *cfg, const char *key) {
    return cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(cfg->raw, "security"), key);
}

bool srv_security_has_secure_policy(const SrvConfig *cfg) {
    for (size_t i = 0; i < cfg->security.policies_count; i++)
        if (strcmp(cfg->security.policies[i], "None")) return true;
    return false;
}

bool srv_security_has_none_policy(const SrvConfig *cfg) {
    for (size_t i = 0; i < cfg->security.policies_count; i++)
        if (!strcmp(cfg->security.policies[i], "None")) return true;
    return false;
}

unsigned srv_security_modes(const SrvConfig *cfg) {
    const cJSON *m = sec_json(cfg, "modes");
    if (!cJSON_IsArray(m)) return SRV_MODE_NONE | SRV_MODE_SIGN | SRV_MODE_SIGNANDENCRYPT;
    unsigned out = 0;
    const cJSON *e;
    cJSON_ArrayForEach(e, m) {
        if (!cJSON_IsString(e)) continue;
        if (!strcmp(e->valuestring, "None")) out |= SRV_MODE_NONE;
        else if (!strcmp(e->valuestring, "Sign")) out |= SRV_MODE_SIGN;
        else if (!strcmp(e->valuestring, "SignAndEncrypt")) out |= SRV_MODE_SIGNANDENCRYPT;
    }
    return out;
}

static UA_StatusCode add_policy(UA_ServerConfig *cfg, const char *name,
                                const UA_ByteString *cert, const UA_ByteString *key) {
    if (strcmp(name, "None") == 0) return UA_STATUSCODE_GOOD; /* always present: discovery runs over it */
    if (strcmp(name, "Basic256Sha256") == 0) return UA_ServerConfig_addSecurityPolicyBasic256Sha256(cfg, cert, key);
    if (strcmp(name, "Aes128_Sha256_RsaOaep") == 0) return UA_ServerConfig_addSecurityPolicyAes128Sha256RsaOaep(cfg, cert, key);
    if (strcmp(name, "Aes256_Sha256_RsaPss") == 0) return UA_ServerConfig_addSecurityPolicyAes256Sha256RsaPss(cfg, cert, key);
    if (strcmp(name, "Basic128Rsa15") == 0) return UA_ServerConfig_addSecurityPolicyBasic128Rsa15(cfg, cert, key);
    if (strcmp(name, "Basic256") == 0) return UA_ServerConfig_addSecurityPolicyBasic256(cfg, cert, key);
    srv_printf("srv_security: unknown policy '%s'\n", name);
    return UA_STATUSCODE_BADCONFIGURATIONERROR;
}

/* ------------------------------------------------ client certificate checks */

/* A verification that accepts one extra certificate (the gateway's in-process
 * client) and defers to the trust list for everything else. */
typedef struct {
    UA_CertificateVerification inner;
    UA_ByteString extra;
} pki_wrap;

static UA_StatusCode wrap_verify(const UA_CertificateVerification *cv, const UA_ByteString *cert) {
    pki_wrap *w = cv->context;
    if (w->extra.length && UA_ByteString_equal(cert, &w->extra)) return UA_STATUSCODE_GOOD;
    return w->inner.verifyCertificate(&w->inner, cert);
}

static UA_StatusCode wrap_verify_uri(const UA_CertificateVerification *cv, const UA_ByteString *cert,
                                     const UA_String *uri) {
    pki_wrap *w = cv->context;
    return w->inner.verifyApplicationURI(&w->inner, cert, uri);
}

static void wrap_clear(UA_CertificateVerification *cv) {
    pki_wrap *w = cv->context;
    if (!w) return;
    if (w->inner.clear) w->inner.clear(&w->inner);
    UA_ByteString_clear(&w->extra);
    UA_free(w);
    cv->context = NULL;
}

static bool is_dir(const char *p) {
    struct stat st;
    return p && *p && stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static int setup_trust_list(UA_CertificateVerification *cv, const SrvSecurity *sec, const UA_ByteString *extra,
                            const UA_Logger *logging) {
    if (cv->clear) cv->clear(cv);
    memset(cv, 0, sizeof *cv);
    cv->logging = logging;
    UA_CertificateVerification inner;
    memset(&inner, 0, sizeof inner);
    inner.logging = logging;
    if (!is_dir(sec->trust_list_dir)) {
        srv_printf("srv_security: client_certificates is trust_list, but trust_list_dir %s is not a directory\n",
                   sec->trust_list_dir ? sec->trust_list_dir : "(unset)");
        UA_CertificateVerification_AcceptAll(cv);
        return -1;
    }
    /* issuer and revocation folders are optional: a missing one counts as empty */
    const char *issuers = is_dir(sec->issuer_list_dir) ? sec->issuer_list_dir : NULL;
    const char *crls = is_dir(sec->revocation_list_dir) ? sec->revocation_list_dir : NULL;
#if defined(UA_ENABLE_ENCRYPTION) && defined(__linux__) && !defined(UA_ENABLE_CERT_REJECTED_DIR)
    UA_StatusCode rc = UA_CertificateVerification_CertFolders(&inner, sec->trust_list_dir, issuers, crls);
#elif defined(UA_ENABLE_ENCRYPTION) && defined(__linux__)
    UA_StatusCode rc = UA_CertificateVerification_CertFolders(&inner, sec->trust_list_dir, issuers, crls, NULL);
#else
    UA_StatusCode rc = UA_STATUSCODE_BADNOTSUPPORTED;
#endif
    if (rc != UA_STATUSCODE_GOOD) {
        srv_printf("srv_security: cannot load the trust list (%s, %s, %s): %s\n", sec->trust_list_dir,
                   issuers ? issuers : "-", crls ? crls : "-", UA_StatusCode_name(rc));
        UA_CertificateVerification_AcceptAll(cv);
        return -1;
    }
    pki_wrap *w = UA_calloc(1, sizeof *w);
    w->inner = inner;
    if (extra) UA_ByteString_copy(extra, &w->extra);
    cv->context = w;
    cv->verifyCertificate = wrap_verify;
    cv->verifyApplicationURI = wrap_verify_uri;
    cv->getExpirationDate = inner.getExpirationDate;
    cv->getSubjectName = inner.getSubjectName;
    cv->clear = wrap_clear;
    cv->logging = inner.logging;
    return 0;
}

/* ---------------------------------------------------------------- endpoints */

static unsigned mode_bit(UA_MessageSecurityMode m) {
    switch (m) {
    case UA_MESSAGESECURITYMODE_NONE: return SRV_MODE_NONE;
    case UA_MESSAGESECURITYMODE_SIGN: return SRV_MODE_SIGN;
    case UA_MESSAGESECURITYMODE_SIGNANDENCRYPT: return SRV_MODE_SIGNANDENCRYPT;
    default: return 0;
    }
}

/* Keep endpoints whose mode is allowed; the None endpoint only when "None" is a
 * configured policy (open62541 always registers the None policy for discovery). */
static int filter_endpoints(UA_ServerConfig *uacfg, const SrvConfig *cfg) {
    unsigned modes = srv_security_modes(cfg);
    bool none = srv_security_has_none_policy(cfg);
    const UA_String none_uri = UA_STRING_STATIC("http://opcfoundation.org/UA/SecurityPolicy#None");
    size_t kept = 0;
    for (size_t i = 0; i < uacfg->endpointsSize; i++) {
        UA_EndpointDescription *e = &uacfg->endpoints[i];
        bool is_none = UA_String_equal(&e->securityPolicyUri, &none_uri);
        bool keep = (mode_bit(e->securityMode) & modes) && (!is_none || none);
        if (!keep) {
            UA_EndpointDescription_clear(e);
            continue;
        }
        if (kept != i) {
            uacfg->endpoints[kept] = *e;
            UA_EndpointDescription_init(e);
        }
        kept++;
    }
    uacfg->endpointsSize = kept;
    if (kept == 0) {
        UA_free(uacfg->endpoints);
        uacfg->endpoints = NULL;
        srv_printf("srv_security: no endpoint is left after applying security.policies and security.modes\n");
        return -1;
    }
    return 0;
}

static bool drop_cert_token(UA_UserTokenPolicy *arr, size_t *n) {
    size_t kept = 0;
    bool dropped = false;
    for (size_t i = 0; i < *n; i++) {
        if (arr[i].tokenType == UA_USERTOKENTYPE_CERTIFICATE) {
            UA_UserTokenPolicy_clear(&arr[i]);
            dropped = true;
            continue;
        }
        if (kept != i) arr[kept] = arr[i];
        kept++;
    }
    /* the moved-from tail slots must not alias the entries that remain */
    for (size_t i = kept; i < *n; i++) UA_UserTokenPolicy_init(&arr[i]);
    *n = kept;
    return dropped;
}

static void filter_user_tokens(UA_ServerConfig *uacfg, bool x509) {
    if (x509) return;
    drop_cert_token(uacfg->accessControl.userTokenPolicies, &uacfg->accessControl.userTokenPoliciesSize);
    for (size_t i = 0; i < uacfg->endpointsSize; i++)
        drop_cert_token(uacfg->endpoints[i].userIdentityTokens, &uacfg->endpoints[i].userIdentityTokensSize);
}

/* ----------------------------------------------------------- access control */

static int install_access_control(UA_ServerConfig *cfg, const SrvAuth *auth) {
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
    UA_StatusCode rc = UA_AccessControl_default(cfg, auth->anonymous, NULL, login_count, logins);
    if (logins) {
        for (size_t i = 0; i < login_count; i++) {
            UA_String_clear(&logins[i].username);
            UA_String_clear(&logins[i].password);
        }
        UA_free(logins);
    }
    return (rc == UA_STATUSCODE_GOOD) ? 0 : -1;
}

int srv_security_apply(UA_Server *server, UA_ServerConfig *uacfg, SrvConfig *cfg,
                       const UA_ByteString *local_client_cert) {
    (void)server;
    SrvSecurity *sec = &cfg->security;
    bool need_cert = srv_security_has_secure_policy(cfg);

    UA_ByteString cert = UA_BYTESTRING_NULL, key = UA_BYTESTRING_NULL;
    if (need_cert) {
        if (!sec->cert_file || !sec->key_file) {
            free(sec->cert_file);
            free(sec->key_file);
            sec->cert_file = sec->key_file = NULL;
            if (srv_cert_ensure(cfg->raw, cfg->endpoint.app_uri, cfg->endpoint.app_name, &sec->cert_file,
                                &sec->key_file) != 0)
                return -1;
        }
        cert = load_file(sec->cert_file);
        key = load_file(sec->key_file);
        if (!cert.length || !key.length) {
            srv_printf("srv_security: cannot load the certificate or key (%s, %s)\n", sec->cert_file,
                    sec->key_file);
            UA_ByteString_clear(&cert);
            UA_ByteString_clear(&key);
            return -1;
        }
    }

    const cJSON *cc = sec_json(cfg, "client_certificates");
    if (cJSON_IsString(cc) && !strcmp(cc->valuestring, "trust_list")) {
        if (setup_trust_list(&uacfg->secureChannelPKI, sec, local_client_cert, uacfg->logging) != 0 ||
            setup_trust_list(&uacfg->sessionPKI, sec, local_client_cert, uacfg->logging) != 0) {
            UA_ByteString_clear(&cert);
            UA_ByteString_clear(&key);
            return -1;
        }
        srv_printf("srv_security: client certificates are checked against %s\n", sec->trust_list_dir);
    }

    int rc = 0;
    for (size_t i = 0; i < sec->policies_count; i++) {
        if (add_policy(uacfg, sec->policies[i], &cert, &key) != UA_STATUSCODE_GOOD) {
            srv_printf("srv_security: failed to add policy %s\n", sec->policies[i]);
            rc = -1;
        }
    }
    UA_ByteString_clear(&cert);
    UA_ByteString_clear(&key);
    if (rc) return -1;

    UA_StatusCode st = UA_ServerConfig_addAllEndpoints(uacfg);
    if (st != UA_STATUSCODE_GOOD) {
        srv_printf("srv_security: addAllEndpoints failed: %s\n", UA_StatusCode_name(st));
        return -1;
    }
    if (filter_endpoints(uacfg, cfg) != 0) return -1;

    if (install_access_control(uacfg, &cfg->auth) != 0 || srv_hub_access_install(uacfg, &cfg->auth) != 0) {
        srv_printf("srv_security: access control setup failed\n");
        return -1;
    }
    filter_user_tokens(uacfg, cfg->auth.x509);
    return 0;
}
