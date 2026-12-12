/* The "opcua" connector kind: the gateway as a client of an OPC UA server
 * (open62541 client), and the builtin "local" connector to this very server.
 *
 * Addresses are NodeId strings (ns=2;s=Speed, i=2258) or the stable
 * nsu=<namespace uri>;s=Speed form, resolved against the server's namespace
 * array after every connect. events:<NodeId> as a source subscribes to the
 * node's events. The client runs on the connector's I/O thread; a 10 ms timer
 * there drives UA_Client_run_iterate for subscriptions. */
#define _GNU_SOURCE
#include <dirent.h>
#include <open62541/client.h>
#include <open62541/client_config_default.h>
#include <open62541/client_highlevel.h>
#include <open62541/client_subscriptions.h>
#include <open62541/plugin/log_stdout.h>
#include <open62541/plugin/pki_default.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "gw_conn.h"
#include "gw_uaconv.h"

#define EVENTS_PREFIX "events:"
static const char *const DEFAULT_EVENT_FIELDS[] = {"EventId", "EventType", "SourceNode", "SourceName", "Time",
                                                   "ReceiveTime", "Message", "Severity", NULL};

/* ------------------------------------------------------------- addresses */

static bool split_nsu(const char *address, char **uri, char **rest) {
    const char *p = address + 4, *semi = strchr(p, ';');
    if (!semi || semi == p || !semi[1]) return false;
    *uri = strndup(p, (size_t)(semi - p));
    *rest = strdup(semi + 1);
    return true;
}

static bool check_nodeid(const char *address, char **why) {
    UA_NodeId id;
    if (gw_starts_with(address, "nsu=")) {
        char *uri, *rest;
        if (!split_nsu(address, &uri, &rest)) {
            *why = strdup("not a NodeId (expected nsu=<uri>;<i|s|g|b>=<id>)");
            return false;
        }
        bool ok = gw_ua_nodeid_parse(rest, &id);
        UA_NodeId_clear(&id);
        free(uri);
        free(rest);
        if (!ok) *why = strdup("not a NodeId");
        return ok;
    }
    bool ok = gw_ua_nodeid_parse(address, &id);
    UA_NodeId_clear(&id);
    if (!ok) *why = strdup("not a NodeId");
    return ok;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    if (gw_starts_with(address, EVENTS_PREFIX)) {
        if (role != GW_ADDR_SOURCE) return gw_invalid_address(err, address, "events: addresses can only be route sources");
        address += strlen(EVENTS_PREFIX);
    }
    char *why = NULL;
    if (!check_nodeid(address, &why)) {
        gw_fail(err, "invalid_address", 422, "invalid address '%s': %s", address, why);
        free(why);
        return false;
    }
    return true;
}

static void add_err(cJSON *errs, const char *pointer, const char *msg) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer);
    cJSON_AddStringToObject(e, "message", msg);
    cJSON_AddItemToArray(errs, e);
}

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    const char *policy = gw_json_str(config, "security_policy", "None"), *mode = gw_json_str(config, "security_mode", "None");
    if (!strcmp(policy, "None") != !strcmp(mode, "None"))
        add_err(errs, "/security_mode", "security_mode must be None exactly when security_policy is None");
    const cJSON *auth = cJSON_GetObjectItem(config, "auth");
    bool needs_cert = strcmp(policy, "None") || gw_str_eq(gw_json_str(auth, "type", NULL), "certificate");
    if (needs_cert && !(*gw_json_str(config, "client_certificate", "") && *gw_json_str(config, "client_private_key", "")))
        add_err(errs, "/client_certificate",
                "client_certificate and client_private_key are required for this security setup");
    if (gw_str_eq(gw_json_str(auth, "type", NULL), "username") && !*gw_json_str(auth, "username", ""))
        add_err(errs, "/auth/username", "username is required for username auth");
    return errs;
}

/* -------------------------------------------------------------- instance */

typedef struct {
    uint64_t key;
    char *address;
    UA_UInt32 mon_id;
    bool event;
    gw_strv fields;
    int min_severity;
} ua_sub;

typedef struct {
    char *key;
    const UA_DataType *type; /* NULL: structure */
} type_entry;

typedef struct {
    gw_conn_ctx *x;
    cJSON *config;
    char *url;
    UA_Client *client;
    UA_UInt32 sub_id;
    gw_strv ns;
    ua_sub *subs;
    size_t nsubs;
    type_entry *types;
    size_t ntypes;
    uint64_t timer;
    bool connected, lost;
} uac;

static void report_lost(uac *u, const char *why) {
    if (u->lost || !u->connected) return;
    u->lost = true;
    gw_conn_lost(u->x, "%s", why);
}

static void on_state(UA_Client *client, UA_SecureChannelState cs, UA_SessionState ss, UA_StatusCode connect_status) {
    uac *u = UA_Client_getContext(client);
    if (!u || !u->connected) return;
    if (ss != UA_SESSIONSTATE_ACTIVATED || cs != UA_SECURECHANNELSTATE_OPEN) {
        char buf[160];
        snprintf(buf, sizeof buf, "connection lost: %s",
                 connect_status != UA_STATUSCODE_GOOD ? UA_StatusCode_name(connect_status) : "session closed");
        report_lost(u, buf);
    }
}

static void on_inactive(UA_Client *client) {
    uac *u = UA_Client_getContext(client);
    if (u) report_lost(u, "connection lost: no response to the connectivity check");
}

static void on_sub_inactive(UA_Client *client, UA_UInt32 sub_id, void *ctx) {
    uac *u = UA_Client_getContext(client);
    if (u) report_lost(u, "subscription status changed: inactive");
}

static void on_sub_status(UA_Client *client, UA_UInt32 sub_id, void *ctx, UA_StatusChangeNotification *n) {
    uac *u = UA_Client_getContext(client);
    if (u) {
        char buf[128];
        snprintf(buf, sizeof buf, "subscription status changed: %s", UA_StatusCode_name(n->status));
        report_lost(u, buf);
    }
}

static void iterate(void *arg) {
    uac *u = arg;
    if (!u->client || u->lost) return;
    UA_StatusCode rc = UA_Client_run_iterate(u->client, 0);
    if (rc != UA_STATUSCODE_GOOD && u->connected) {
        char buf[128];
        snprintf(buf, sizeof buf, "connection lost: %s", UA_StatusCode_name(rc));
        report_lost(u, buf);
    }
}

/* A certificate or key: a file path, or "base64:<DER or PEM>" inline. */
static bool read_file(const char *path, UA_ByteString *out) {
    UA_ByteString_init(out);
    if (gw_starts_with(path, "base64:")) {
        size_t n = 0;
        uint8_t *data = gw_base64_decode(path + 7, &n, false);
        if (!data || !n) {
            free(data);
            return false;
        }
        UA_ByteString_allocBuffer(out, n + 1); /* PEM needs a NUL for mbedtls */
        memcpy(out->data, data, n);
        out->data[n] = 0;
        out->length = n + (data[0] == '-' ? 1 : 0);
        free(data);
        return true;
    }
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) {
        fclose(f);
        return false;
    }
    UA_ByteString_allocBuffer(out, (size_t)n + 1); /* PEM needs a NUL for mbedtls */
    size_t got = fread(out->data, 1, (size_t)n, f);
    fclose(f);
    out->data[got] = 0;
    out->length = got;
    if (got > 0 && out->data[0] == '-') out->length = got + 1;
    return true;
}

/* DER bytes of a certificate file (DER or PEM). */
static uint8_t *cert_der(const char *path, size_t *len) {
    UA_ByteString b;
    if (!read_file(path, &b)) return NULL;
    uint8_t *der = NULL;
    const char *begin = strstr((const char *)b.data, "-----BEGIN CERTIFICATE-----");
    if (b.length && b.data[0] == '-' && begin) {
        const char *p = begin + strlen("-----BEGIN CERTIFICATE-----");
        const char *end = strstr(p, "-----END CERTIFICATE-----");
        if (end) {
            gw_sb sb = {0};
            for (; p < end; p++)
                if (!strchr(" \r\n\t", *p)) gw_sb_addc(&sb, *p);
            char *b64 = gw_sb_take(&sb);
            der = gw_base64_decode(b64, len, false);
            free(b64);
        }
    } else if (b.length) {
        der = malloc(b.length);
        memcpy(der, b.data, b.length);
        *len = b.length;
    }
    UA_ByteString_clear(&b);
    return der;
}

static void sha_hex(const uint8_t *data, size_t len, char out[65]) {
    uint8_t d[32];
    gw_sha256(data, len, d);
    for (int i = 0; i < 32; i++) sprintf(out + 2 * i, "%02x", d[i]);
}

static bool trusted(const cJSON *config, const UA_ByteString *cert, gw_conn_ctx *x) {
    char want[65];
    sha_hex(cert->data, cert->length, want);
    const cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(config, "trusted_server_certs")) {
        if (!cJSON_IsString(it)) continue;
        gw_strv files = {0};
        struct stat st;
        if (stat(it->valuestring, &st) == 0 && S_ISDIR(st.st_mode)) {
            DIR *d = opendir(it->valuestring);
            struct dirent *e;
            while (d && (e = readdir(d))) {
                char *p = gw_printf("%s/%s", it->valuestring, e->d_name);
                if (stat(p, &st) == 0 && S_ISREG(st.st_mode)) gw_strv_push(&files, p);
                free(p);
            }
            if (d) closedir(d);
        } else {
            gw_strv_push(&files, it->valuestring);
        }
        for (size_t i = 0; i < files.n; i++) {
            size_t n = 0;
            uint8_t *der = cert_der(files.v[i], &n);
            if (!der) {
                gw_conn_log(x, GW_LOG_WARN, "cannot load trusted certificate %s", files.v[i]);
                continue;
            }
            char got[65];
            sha_hex(der, n, got);
            free(der);
            if (!strcmp(got, want)) {
                gw_strv_free(&files);
                return true;
            }
        }
        gw_strv_free(&files);
    }
    return false;
}

/* open62541 client logger writing through the gateway's log sink (text or JSON). */
static void ua_log_cb(void *ctx, UA_LogLevel level, UA_LogCategory cat, const char *msg, va_list args) {
    if (level < (UA_LogLevel)(uintptr_t)ctx) return;
    static const char *cats[] = {"network", "channel", "session", "server", "client", "userland", "securitypolicy",
                                 "eventloop", "pubsub", "discovery"};
    const char *lvl = level >= UA_LOGLEVEL_ERROR ? "error" : level >= UA_LOGLEVEL_WARNING ? "warn"
                      : level >= UA_LOGLEVEL_INFO ? "info" : "debug";
    char buf[2048];
    vsnprintf(buf, sizeof buf, msg, args);
    gw_log_write(lvl, "gateway", (unsigned)cat < sizeof cats / sizeof *cats ? cats[cat] : "client", buf);
}

static void ua_log_clear(UA_Logger *l) { free(l); }

static UA_Logger *gw_ua_logger(UA_LogLevel min) {
    UA_Logger *l = calloc(1, sizeof *l);
    l->log = ua_log_cb;
    l->context = (void *)(uintptr_t)min;
    l->clear = ua_log_clear;
    return l;
}

static const char *policy_uri(const char *name) {
    static char buf[96];
    snprintf(buf, sizeof buf, "http://opcfoundation.org/UA/SecurityPolicy#%s", name);
    return buf;
}

static UA_MessageSecurityMode mode_of(const char *m) {
    return !strcmp(m, "Sign") ? UA_MESSAGESECURITYMODE_SIGN
           : !strcmp(m, "SignAndEncrypt") ? UA_MESSAGESECURITYMODE_SIGNANDENCRYPT
                                          : UA_MESSAGESECURITYMODE_NONE;
}

static const char *mode_name(UA_MessageSecurityMode m) {
    return m == UA_MESSAGESECURITYMODE_SIGN ? "Sign" : m == UA_MESSAGESECURITYMODE_SIGNANDENCRYPT ? "SignAndEncrypt" : "None";
}

/* Fetch the server certificate for the configured policy and mode and check it
 * against the trust list (pinning by SHA-256, as before). */
static bool check_server_cert(uac *u, const char *policy, UA_MessageSecurityMode mode, gw_err *err) {
    UA_ClientConfig tcfg;
    memset(&tcfg, 0, sizeof tcfg);
    tcfg.logging = gw_ua_logger(UA_LOGLEVEL_ERROR);
    UA_ClientConfig_setDefault(&tcfg);
    UA_Client *tmp = UA_Client_newWithConfig(&tcfg);
    UA_ClientConfig *tc = UA_Client_getConfig(tmp);
    /* GetEndpoints over None without endpoint selection: a None-only client would
     * otherwise reject a server that offers secure endpoints only. */
    tc->endpoint.securityMode = UA_MESSAGESECURITYMODE_NONE;
    tc->endpoint.securityPolicyUri = UA_STRING_ALLOC(policy_uri("None"));
    size_t n = 0;
    UA_EndpointDescription *eps = NULL;
    UA_StatusCode rc = UA_Client_getEndpoints(tmp, u->url, &n, &eps);
    bool ok = false;
    if (rc != UA_STATUSCODE_GOOD) {
        gw_fail(err, GW_E_IO, 0, "cannot reach %s: %s", u->url, UA_StatusCode_name(rc));
        goto out;
    }
    const char *want = policy_uri(policy);
    UA_EndpointDescription *match = NULL;
    gw_sb offered = {0};
    for (size_t i = 0; i < n; i++) {
        char *uri = gw_bytes_str((const char *)eps[i].securityPolicyUri.data, eps[i].securityPolicyUri.length);
        if (!match && !strcmp(uri, want) && eps[i].securityMode == mode) match = &eps[i];
        const char *h = strrchr(uri, '#');
        if (offered.len) gw_sb_add(&offered, ", ");
        gw_sb_addf(&offered, "%s/%s", h ? h + 1 : uri, mode_name(eps[i].securityMode));
        free(uri);
    }
    char *off = gw_sb_take(&offered);
    if (!match) {
        gw_fail(err, GW_E_PERMANENT, 0, "the server offers no %s/%s endpoint (it offers %s)", policy, mode_name(mode), off);
    } else if (!gw_json_bool(u->config, "trust_server_cert", false) && !trusted(u->config, &match->serverCertificate, u->x)) {
        char fp[65];
        sha_hex(match->serverCertificate.data, match->serverCertificate.length, fp);
        gw_fail(err, GW_E_PERMANENT, 0,
                "the server certificate is untrusted (sha256 %s); add it to trusted_server_certs or set trust_server_cert", fp);
    } else {
        ok = true;
    }
    free(off);
out:
    UA_Array_delete(eps, n, &UA_TYPES[UA_TYPES_ENDPOINTDESCRIPTION]);
    UA_Client_delete(tmp);
    return ok;
}

static bool auth_failure(UA_StatusCode rc) {
    return rc == UA_STATUSCODE_BADIDENTITYTOKENINVALID || rc == UA_STATUSCODE_BADIDENTITYTOKENREJECTED ||
           rc == UA_STATUSCODE_BADUSERACCESSDENIED || rc == UA_STATUSCODE_BADSECURITYPOLICYREJECTED ||
           rc == UA_STATUSCODE_BADCERTIFICATEUNTRUSTED || rc == UA_STATUSCODE_BADCERTIFICATEINVALID;
}

static bool unreachable(UA_StatusCode rc) {
    return rc == UA_STATUSCODE_BADCONNECTIONREJECTED || rc == UA_STATUSCODE_BADCONNECTIONCLOSED ||
           rc == UA_STATUSCODE_BADTIMEOUT || rc == UA_STATUSCODE_BADCOMMUNICATIONERROR ||
           rc == UA_STATUSCODE_BADNOTCONNECTED || rc == UA_STATUSCODE_BADDISCONNECT ||
           rc == UA_STATUSCODE_BADSERVERNOTCONNECTED;
}

static bool read_namespaces(uac *u) {
    UA_Variant v;
    UA_Variant_init(&v);
    UA_StatusCode rc = UA_Client_readValueAttribute(u->client, UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER_NAMESPACEARRAY), &v);
    if (rc != UA_STATUSCODE_GOOD || !UA_Variant_hasArrayType(&v, &UA_TYPES[UA_TYPES_STRING])) {
        UA_Variant_clear(&v);
        return false;
    }
    gw_strv_free(&u->ns);
    UA_String *s = v.data;
    for (size_t i = 0; i < v.arrayLength; i++) {
        char *x = gw_bytes_str((const char *)s[i].data, s[i].length);
        gw_strv_push(&u->ns, x);
        free(x);
    }
    UA_Variant_clear(&v);
    return true;
}

static void stop(void *d);

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    uac *u = calloc(1, sizeof *u);
    u->x = x;
    u->config = cJSON_Duplicate(config, true);
    u->url = strdup(gw_json_str(config, "endpoint_url", ""));
    const char *policy = gw_json_str(config, "security_policy", "None");
    UA_MessageSecurityMode mode = mode_of(gw_json_str(config, "security_mode", "None"));
    const cJSON *auth = cJSON_GetObjectItem(config, "auth");
    const char *atype = gw_json_str(auth, "type", "anonymous");

    /* OPCUA_GW_CLIENT_LOG=1 turns on the client library's own log (debugging) */
    UA_ClientConfig initial;
    memset(&initial, 0, sizeof initial);
    initial.logging = gw_ua_logger(getenv("OPCUA_GW_CLIENT_LOG") ? UA_LOGLEVEL_INFO : UA_LOGLEVEL_ERROR);
    UA_ClientConfig_setDefault(&initial);
    u->client = UA_Client_newWithConfig(&initial);
    UA_ClientConfig *cc = UA_Client_getConfig(u->client);
    cc->clientContext = u;
    cc->timeout = (UA_UInt32)gw_json_num(config, "request_timeout_ms", 10000);
    cc->requestedSessionTimeout = (UA_UInt32)gw_json_num(config, "session_timeout_ms", 60000);
    cc->connectivityCheckInterval = 1000;
    cc->stateCallback = on_state;
    cc->inactivityCallback = on_inactive;
    cc->subscriptionInactivityCallback = on_sub_inactive;
    UA_String_clear(&cc->clientDescription.applicationUri);
    cc->clientDescription.applicationUri = UA_STRING_ALLOC(gw_json_str(config, "application_uri", "urn:opcua-server:hub"));

    bool need_cert = strcmp(policy, "None") || !strcmp(atype, "certificate");
    UA_ByteString cert, key;
    UA_ByteString_init(&cert);
    UA_ByteString_init(&key);
    if (need_cert) {
        const char *cp = gw_json_str(config, "client_certificate", ""), *kp = gw_json_str(config, "client_private_key", "");
        if (!read_file(cp, &cert) || !read_file(kp, &key)) {
            gw_fail(err, GW_E_PERMANENT, 0, "cannot read the client certificate or key (%s, %s)", cp, kp);
            goto fail;
        }
    }
    if (strcmp(policy, "None")) {
        if (!check_server_cert(u, policy, mode, err)) goto fail;
        UA_StatusCode rc = UA_ClientConfig_setDefaultEncryption(cc, cert, key, NULL, 0, NULL, 0);
        if (rc != UA_STATUSCODE_GOOD) {
            gw_fail(err, GW_E_PERMANENT, 0, "TLS setup failed: %s", UA_StatusCode_name(rc));
            goto fail;
        }
        /* the certificate was checked against the trust list above */
        if (cc->certificateVerification.clear) cc->certificateVerification.clear(&cc->certificateVerification);
        UA_CertificateVerification_AcceptAll(&cc->certificateVerification);
        cc->securityMode = mode;
        UA_String_clear(&cc->securityPolicyUri);
        cc->securityPolicyUri = UA_STRING_ALLOC(policy_uri(policy));
    } else {
        cc->securityMode = UA_MESSAGESECURITYMODE_NONE;
        UA_String_clear(&cc->securityPolicyUri);
        cc->securityPolicyUri = UA_STRING_ALLOC(policy_uri("None"));
    }
    if (!strcmp(atype, "certificate")) {
        UA_StatusCode rc = UA_ClientConfig_setAuthenticationCert(cc, cert, key);
        if (rc != UA_STATUSCODE_GOOD) {
            gw_fail(err, GW_E_PERMANENT, 0, "certificate authentication setup failed: %s", UA_StatusCode_name(rc));
            goto fail;
        }
    }
    if (!strcmp(atype, "username"))
        UA_ClientConfig_setAuthenticationUsername(cc, gw_json_str(auth, "username", ""), gw_json_str(auth, "password", ""));
    /* asynchronous connect with a deadline: a peer that accepts TCP but never
     * answers must not block the connector forever */
    UA_StatusCode rc = UA_Client_connectAsync(u->client, u->url);
    int64_t deadline = gw_now_ms() + (int64_t)cc->timeout;
    while (rc == UA_STATUSCODE_GOOD) {
        UA_SecureChannelState cs;
        UA_SessionState ss;
        UA_StatusCode st;
        UA_Client_getState(u->client, &cs, &ss, &st);
        if (st != UA_STATUSCODE_GOOD) rc = st;
        else if (ss == UA_SESSIONSTATE_ACTIVATED) break;
        else if (gw_now_ms() > deadline) rc = UA_STATUSCODE_BADTIMEOUT;
        else UA_Client_run_iterate(u->client, 20);
    }
    if (rc != UA_STATUSCODE_GOOD) {
        if (auth_failure(rc)) gw_fail(err, GW_E_PERMANENT, 0, "%s: %s", u->url, UA_StatusCode_name(rc));
        else if (unreachable(rc)) gw_fail(err, GW_E_IO, 0, "cannot reach %s: %s", u->url, UA_StatusCode_name(rc));
        else gw_fail(err, GW_E_IO, 0, "%s: %s", u->url, UA_StatusCode_name(rc));
        goto fail;
    }
    UA_ByteString_clear(&cert);
    UA_ByteString_clear(&key);
    /* From now on a lost connection is reported, and the runtime reconnects
     * (and resubscribes); during the connect the library must be free to
     * reopen the channel with the selected security. */
    cc->noReconnect = true;
    cc->noNewSession = true;
    if (!read_namespaces(u)) {
        gw_fail(err, GW_E_IO, 0, "%s: cannot read the namespace array", u->url);
        stop(u);
        return NULL;
    }
    UA_CreateSubscriptionRequest req = UA_CreateSubscriptionRequest_default();
    req.requestedPublishingInterval = gw_json_num(config, "publishing_interval_ms", 500);
    UA_CreateSubscriptionResponse resp = UA_Client_Subscriptions_create(u->client, req, NULL, on_sub_status, NULL);
    if (resp.responseHeader.serviceResult != UA_STATUSCODE_GOOD) {
        gw_fail(err, GW_E_IO, 0, "%s: cannot create a subscription: %s", u->url,
                UA_StatusCode_name(resp.responseHeader.serviceResult));
        UA_CreateSubscriptionResponse_clear(&resp);
        stop(u);
        return NULL;
    }
    u->sub_id = resp.subscriptionId;
    UA_CreateSubscriptionResponse_clear(&resp);
    u->connected = true;
    u->timer = gw_loop_timer(gw_conn_ctx_loop(x), 10, 10, iterate, u, NULL);
    return u;
fail:
    UA_ByteString_clear(&cert);
    UA_ByteString_clear(&key);
    stop(u);
    return NULL;
}

static void stop(void *d) {
    uac *u = d;
    gw_loop_cancel(gw_conn_ctx_loop(u->x), u->timer);
    u->connected = false;
    if (u->client) {
        UA_ClientConfig *cc = UA_Client_getConfig(u->client);
        /* CloseSession is a courtesy: do not hang on a server that is gone
         * (or, for "local", one that stopped iterating at shutdown) */
        if (cc->timeout > 1000) cc->timeout = 1000;
        if (u->lost) UA_Client_disconnectSecureChannel(u->client);
        else UA_Client_disconnect(u->client);
        cc->clientContext = NULL;
        UA_Client_delete(u->client); /* also frees the logger */
    }
    for (size_t i = 0; i < u->nsubs; i++) {
        free(u->subs[i].address);
        gw_strv_free(&u->subs[i].fields);
    }
    free(u->subs);
    for (size_t i = 0; i < u->ntypes; i++) free(u->types[i].key);
    free(u->types);
    gw_strv_free(&u->ns);
    free(u->url);
    cJSON_Delete(u->config);
    free(u);
}

/* --------------------------------------------------------------- helpers */

/* NodeId of an address (nsu= resolved); false when the namespace is unknown. */
static bool node_id(uac *u, const char *address, UA_NodeId *out) {
    UA_NodeId_init(out);
    if (!gw_starts_with(address, "nsu=")) return gw_ua_nodeid_parse(address, out);
    char *uri, *rest;
    if (!split_nsu(address, &uri, &rest)) return false;
    bool ok = false, found = false;
    /* A namespace the server added after we connected (a nodeset loaded at runtime) is not in the cached
       table yet: re-read the NamespaceArray once before giving up. */
    for (int pass = 0; pass < 2 && !found; pass++) {
        if (pass && !read_namespaces(u)) break;
        for (size_t i = 0; i < u->ns.n; i++)
            if (!strcmp(u->ns.v[i], uri)) {
                char *s = gw_printf("ns=%zu;%s", i, rest);
                ok = gw_ua_nodeid_parse(s, out);
                free(s);
                found = true;
                break;
            }
    }
    free(uri);
    free(rest);
    return ok;
}

/* nsu= form for non-zero namespaces, so the address survives index changes. */
static char *stable_address(uac *u, const UA_NodeId *id) {
    char *s = gw_ua_nodeid_str(id);
    if (id->namespaceIndex && id->namespaceIndex < u->ns.n) {
        const char *semi = strchr(s, ';');
        if (semi) {
            char *o = gw_printf("nsu=%s;%s", u->ns.v[id->namespaceIndex], semi + 1);
            free(s);
            return o;
        }
    }
    return s;
}

static const char *ns0_type_name(UA_UInt32 id, char buf[24]) {
    switch (id) {
    case 22: return "Structure";
    case 24: return "BaseDataType";
    case 26: return "Number";
    case 27: return "Integer";
    case 28: return "UInteger";
    case 29: return "Enumeration";
    default: break;
    }
    UA_NodeId nid = UA_NODEID_NUMERIC(0, id);
    const UA_DataType *t = UA_findDataType(&nid);
    if (t && t->typeName) return t->typeName;
    snprintf(buf, 24, "i=%u", id);
    return buf;
}

static char *type_name(uac *u, const UA_NodeId *dt) {
    if (dt->namespaceIndex == 0 && dt->identifierType == UA_NODEIDTYPE_NUMERIC) {
        char buf[24];
        return strdup(ns0_type_name(dt->identifier.numeric, buf));
    }
    return stable_address(u, dt);
}

static const char *node_class_name(UA_NodeClass nc) {
    switch (nc) {
    case UA_NODECLASS_OBJECT: return "Object";
    case UA_NODECLASS_VARIABLE: return "Variable";
    case UA_NODECLASS_METHOD: return "Method";
    case UA_NODECLASS_OBJECTTYPE: return "ObjectType";
    case UA_NODECLASS_VARIABLETYPE: return "VariableType";
    case UA_NODECLASS_REFERENCETYPE: return "ReferenceType";
    case UA_NODECLASS_DATATYPE: return "DataType";
    case UA_NODECLASS_VIEW: return "View";
    default: return NULL;
    }
}

static void record_of(const UA_DataValue *dv, gw_value *out) {
    cJSON *v = dv->hasValue ? gw_ua_jsonable(&dv->value) : NULL;
    UA_StatusCode st = dv->hasStatus ? dv->status : UA_STATUSCODE_GOOD;
    gw_value_init(out, v, gw_ua_quality(st));
    out->source_ts = dv->hasSourceTimestamp ? gw_ua_ms(dv->sourceTimestamp)
                     : dv->hasServerTimestamp ? gw_ua_ms(dv->serverTimestamp)
                                              : 0;
    const char *nm = gw_ua_status_name(st);
    if (nm) out->status_detail = strdup(nm);
}

/* Browse one level; references are returned in *refs (caller frees). */
static UA_StatusCode browse_refs(uac *u, const UA_NodeId *node, UA_UInt32 ref_type, UA_BrowseDirection dir,
                                 UA_ReferenceDescription **refs, size_t *n) {
    *refs = NULL;
    *n = 0;
    UA_BrowseRequest req;
    UA_BrowseRequest_init(&req);
    UA_BrowseDescription bd;
    UA_BrowseDescription_init(&bd);
    bd.nodeId = *node;
    bd.referenceTypeId = UA_NODEID_NUMERIC(0, ref_type);
    bd.browseDirection = dir;
    bd.includeSubtypes = true;
    bd.resultMask = UA_BROWSERESULTMASK_ALL;
    req.nodesToBrowse = &bd;
    req.nodesToBrowseSize = 1;
    UA_BrowseResponse resp = UA_Client_Service_browse(u->client, req);
    UA_StatusCode rc = resp.responseHeader.serviceResult;
    if (rc == UA_STATUSCODE_GOOD && resp.resultsSize) rc = resp.results[0].statusCode;
    UA_ByteString cp;
    UA_ByteString_init(&cp);
    if (rc == UA_STATUSCODE_GOOD) {
        UA_BrowseResult *r = &resp.results[0];
        *refs = r->references;
        *n = r->referencesSize;
        r->references = NULL;
        r->referencesSize = 0;
        UA_ByteString_copy(&r->continuationPoint, &cp);
    }
    UA_BrowseResponse_clear(&resp);
    while (rc == UA_STATUSCODE_GOOD && cp.length) {
        UA_BrowseNextRequest nreq;
        UA_BrowseNextRequest_init(&nreq);
        nreq.continuationPoints = &cp;
        nreq.continuationPointsSize = 1;
        UA_BrowseNextResponse nr = UA_Client_Service_browseNext(u->client, nreq);
        UA_ByteString_clear(&cp);
        if (nr.responseHeader.serviceResult != UA_STATUSCODE_GOOD || !nr.resultsSize) {
            UA_BrowseNextResponse_clear(&nr);
            break;
        }
        UA_BrowseResult *r = &nr.results[0];
        if (r->referencesSize) {
            *refs = UA_realloc(*refs, (*n + r->referencesSize) * sizeof **refs);
            memcpy(*refs + *n, r->references, r->referencesSize * sizeof **refs);
            *n += r->referencesSize;
            UA_free(r->references);
            r->references = NULL;
            r->referencesSize = 0;
        }
        UA_ByteString_copy(&r->continuationPoint, &cp);
        UA_BrowseNextResponse_clear(&nr);
    }
    UA_ByteString_clear(&cp);
    return rc;
}

/* The builtin type a data type is encoded as (walking up HasSubtype), or NULL
 * for structures. *ok is false when the data type cannot be resolved. */
static const UA_DataType *datatype_builtin(uac *u, const UA_NodeId *dt, bool *ok) {
    *ok = true;
    char *key = gw_ua_nodeid_str(dt);
    for (size_t i = 0; i < u->ntypes; i++)
        if (!strcmp(u->types[i].key, key)) {
            free(key);
            return u->types[i].type;
        }
    UA_NodeId cur;
    UA_NodeId_copy(dt, &cur);
    const UA_DataType *t = NULL;
    for (int depth = 0; depth < 8; depth++) {
        if (cur.namespaceIndex == 0 && cur.identifierType == UA_NODEIDTYPE_NUMERIC) {
            UA_UInt32 id = cur.identifier.numeric;
            if (id == UA_NS0ID_ENUMERATION) {
                t = &UA_TYPES[UA_TYPES_INT32];
                break;
            }
            if (id == UA_NS0ID_STRUCTURE) break;
            if (id >= 1 && id <= 25) {
                t = UA_findDataType(&cur);
                break;
            }
        }
        UA_ReferenceDescription *refs;
        size_t n;
        if (browse_refs(u, &cur, UA_NS0ID_HASSUBTYPE, UA_BROWSEDIRECTION_INVERSE, &refs, &n) != UA_STATUSCODE_GOOD || !n) {
            UA_Array_delete(refs, n, &UA_TYPES[UA_TYPES_REFERENCEDESCRIPTION]);
            break;
        }
        UA_NodeId_clear(&cur);
        UA_NodeId_copy(&refs[0].nodeId.nodeId, &cur);
        UA_Array_delete(refs, n, &UA_TYPES[UA_TYPES_REFERENCEDESCRIPTION]);
    }
    UA_NodeId_clear(&cur);
    u->types = realloc(u->types, (u->ntypes + 1) * sizeof *u->types);
    u->types[u->ntypes++] = (type_entry){key, t};
    return t;
}

/* ------------------------------------------------------------------ read */

static bool read_values(void *d, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    uac *u = d;
    UA_ReadValueId *ids = calloc(n ? n : 1, sizeof *ids);
    size_t *map = calloc(n ? n : 1, sizeof *map);
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        UA_NodeId nid;
        if (!node_id(u, addresses[i], &nid)) {
            gw_value_init(&out[i], NULL, GW_Q_BAD);
            out[i].status_detail = strdup("BadNodeIdUnknown");
            continue;
        }
        UA_ReadValueId_init(&ids[k]);
        ids[k].nodeId = nid;
        ids[k].attributeId = UA_ATTRIBUTEID_VALUE;
        map[k++] = i;
    }
    bool ok = true;
    if (k) {
        UA_ReadRequest req;
        UA_ReadRequest_init(&req);
        req.nodesToRead = ids;
        req.nodesToReadSize = k;
        req.timestampsToReturn = UA_TIMESTAMPSTORETURN_BOTH;
        UA_ReadResponse resp = UA_Client_Service_read(u->client, req);
        if (resp.responseHeader.serviceResult != UA_STATUSCODE_GOOD || resp.resultsSize != k) {
            gw_fail(err, GW_E_IO, 0, "%s", UA_StatusCode_name(resp.responseHeader.serviceResult));
            ok = false;
        } else {
            for (size_t j = 0; j < k; j++) record_of(&resp.results[j], &out[map[j]]);
        }
        UA_ReadResponse_clear(&resp);
    }
    for (size_t j = 0; j < k; j++) UA_NodeId_clear(&ids[j].nodeId);
    free(ids);
    free(map);
    return ok;
}

/* ----------------------------------------------------------------- write */

static bool to_variant(uac *u, const UA_NodeId *dt, const cJSON *value, bool must_array, const char *what,
                       const char *pointer, UA_Variant *out, gw_err *err) {
    bool ok;
    const UA_DataType *t = datatype_builtin(u, dt, &ok);
    if (!t) {
        gw_fail(err, pointer ? "invalid_arguments" : "type_mismatch", 422, "%s: structured types are not supported yet", what);
        if (pointer) gw_err_add(err, pointer, "structured type");
        return false;
    }
    if (must_array && !cJSON_IsArray(value)) {
        gw_fail(err, "type_mismatch", 422, "%s must be an array", what);
        if (pointer) gw_err_add(err, pointer, "expected an array");
        return false;
    }
    char *why = NULL;
    if (!gw_ua_variant_from_json(value, t, out, &why)) {
        if (pointer) {
            gw_fail(err, "type_mismatch", 422, "%s: %s", what, why);
            gw_err_add(err, pointer, why);
        } else {
            gw_fail(err, "type_mismatch", 422, "%s", why);
        }
        free(why);
        return false;
    }
    return true;
}

static bool write_value(void *d, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    uac *u = d;
    UA_NodeId nid;
    if (!node_id(u, address, &nid)) return gw_fail(err, GW_E_IO, 0, "unknown namespace in %s", address);
    UA_NodeId dt;
    UA_StatusCode rc = UA_Client_readDataTypeAttribute(u->client, nid, &dt);
    if (rc != UA_STATUSCODE_GOOD) {
        UA_NodeId_clear(&nid);
        return gw_fail(err, GW_E_IO, 0, "write to %s failed: %s", address, UA_StatusCode_name(rc));
    }
    UA_WriteValue wv;
    UA_WriteValue_init(&wv);
    bool ok = to_variant(u, &dt, v->value, false, "value", NULL, &wv.value.value, err);
    UA_NodeId_clear(&dt);
    if (!ok) {
        UA_NodeId_clear(&nid);
        return false;
    }
    wv.nodeId = nid;
    wv.attributeId = UA_ATTRIBUTEID_VALUE;
    wv.value.hasValue = true;
    if (gw_json_bool(options, "write_timestamps", false) && v->source_ts) {
        wv.value.hasSourceTimestamp = true;
        wv.value.sourceTimestamp = gw_ua_datetime(v->source_ts);
    }
    if (v->quality != GW_Q_GOOD) {
        wv.value.hasStatus = true;
        wv.value.status = v->quality == GW_Q_UNCERTAIN ? UA_STATUSCODE_UNCERTAIN : UA_STATUSCODE_BAD;
    }
    UA_WriteRequest req;
    UA_WriteRequest_init(&req);
    req.nodesToWrite = &wv;
    req.nodesToWriteSize = 1;
    UA_WriteResponse resp = UA_Client_Service_write(u->client, req);
    rc = resp.responseHeader.serviceResult;
    if (rc == UA_STATUSCODE_GOOD && resp.resultsSize) rc = resp.results[0];
    UA_WriteResponse_clear(&resp);
    UA_WriteValue_clear(&wv);
    if (rc != UA_STATUSCODE_GOOD) {
        gw_fail(err, GW_E_IO, 0, "write to %s failed: %s", address, UA_StatusCode_name(rc));
        err->extra = cJSON_CreateObject();
        cJSON_AddStringToObject(err->extra, "opcua_status", UA_StatusCode_name(rc));
        return false;
    }
    return true;
}

/* ---------------------------------------------------------- subscriptions */

static ua_sub *sub_by_key(uac *u, uint64_t key) {
    for (size_t i = 0; i < u->nsubs; i++)
        if (u->subs[i].key == key) return &u->subs[i];
    return NULL;
}

static void on_change(UA_Client *client, UA_UInt32 sub_id, void *sub_ctx, UA_UInt32 mon_id, void *mon_ctx,
                      UA_DataValue *dv) {
    uac *u = UA_Client_getContext(client);
    if (!u) return;
    ua_sub *s = sub_by_key(u, (uint64_t)(uintptr_t)mon_ctx);
    if (!s) return;
    gw_value v;
    record_of(dv, &v);
    gw_conn_deliver(u->x, s->key, s->address, &v);
}

static void on_event(UA_Client *client, UA_UInt32 sub_id, void *sub_ctx, UA_UInt32 mon_id, void *mon_ctx,
                     size_t nfields, UA_Variant *fields) {
    uac *u = UA_Client_getContext(client);
    if (!u) return;
    ua_sub *s = sub_by_key(u, (uint64_t)(uintptr_t)mon_ctx);
    if (!s) return;
    cJSON *o = cJSON_CreateObject();
    int64_t ts = 0;
    for (size_t i = 0; i < s->fields.n; i++) {
        const UA_Variant *f = i < nfields ? &fields[i] : NULL;
        cJSON *jv = f && !UA_Variant_isEmpty(f) ? gw_ua_jsonable(f) : cJSON_CreateNull();
        cJSON_AddItemToObject(o, s->fields.v[i], jv);
        if (!strcmp(s->fields.v[i], "Time") && f && UA_Variant_hasScalarType(f, &UA_TYPES[UA_TYPES_DATETIME]))
            ts = gw_ua_ms(*(UA_DateTime *)f->data);
    }
    if (s->min_severity) {
        const cJSON *sev = cJSON_GetObjectItem(o, "Severity");
        if (!gw_json_is_int(sev) || sev->valuedouble < s->min_severity) {
            cJSON_Delete(o);
            return;
        }
    }
    gw_value v;
    gw_value_init(&v, o, GW_Q_GOOD);
    v.source_ts = ts;
    gw_conn_deliver(u->x, s->key, s->address, &v);
}

static ua_sub *add_sub(uac *u, uint64_t key, const char *address) {
    u->subs = realloc(u->subs, (u->nsubs + 1) * sizeof *u->subs);
    ua_sub *s = &u->subs[u->nsubs++];
    memset(s, 0, sizeof *s);
    s->key = key;
    s->address = strdup(address);
    return s;
}

static void drop_sub(uac *u, uint64_t key) {
    for (size_t i = 0; i < u->nsubs; i++)
        if (u->subs[i].key == key) {
            free(u->subs[i].address);
            gw_strv_free(&u->subs[i].fields);
            u->subs[i] = u->subs[--u->nsubs];
            return;
        }
}

static bool subscribe_events(uac *u, uint64_t key, const char *address, const cJSON *options, gw_err *err) {
    UA_NodeId nid;
    if (!node_id(u, address + strlen(EVENTS_PREFIX), &nid)) return gw_fail(err, GW_E_IO, 0, "unknown namespace in %s", address);
    gw_strv fields = {0};
    const cJSON *given = cJSON_GetObjectItem(options, "fields");
    if (given) {
        const cJSON *it;
        bool okf = cJSON_IsArray(given);
        cJSON_ArrayForEach(it, given) {
            if (!cJSON_IsString(it) || !*it->valuestring) okf = false;
            else gw_strv_push(&fields, it->valuestring);
        }
        if (!okf) {
            gw_strv_free(&fields);
            UA_NodeId_clear(&nid);
            return gw_invalid_address(err, address, "fields must be a list of event field names");
        }
    } else {
        for (const char *const *f = DEFAULT_EVENT_FIELDS; *f; f++) gw_strv_push(&fields, *f);
    }
    bool has_time = false;
    for (size_t i = 0; i < fields.n; i++)
        if (!strcmp(fields.v[i], "Time")) has_time = true;
    if (!has_time) gw_strv_push(&fields, "Time");

    UA_SimpleAttributeOperand *ops = UA_Array_new(fields.n, &UA_TYPES[UA_TYPES_SIMPLEATTRIBUTEOPERAND]);
    for (size_t i = 0; i < fields.n; i++) {
        ops[i].typeDefinitionId = UA_NODEID_NUMERIC(0, UA_NS0ID_BASEEVENTTYPE);
        ops[i].attributeId = UA_ATTRIBUTEID_VALUE;
        gw_strv parts = gw_split(fields.v[i], '/', false);
        ops[i].browsePath = UA_Array_new(parts.n, &UA_TYPES[UA_TYPES_QUALIFIEDNAME]);
        ops[i].browsePathSize = parts.n;
        for (size_t j = 0; j < parts.n; j++) ops[i].browsePath[j] = UA_QUALIFIEDNAME_ALLOC(0, parts.v[j]);
        gw_strv_free(&parts);
    }
    UA_EventFilter *filter = UA_EventFilter_new();
    filter->selectClauses = ops;
    filter->selectClausesSize = fields.n;
    UA_MonitoredItemCreateRequest item;
    UA_MonitoredItemCreateRequest_init(&item);
    item.itemToMonitor.nodeId = nid;
    item.itemToMonitor.attributeId = UA_ATTRIBUTEID_EVENTNOTIFIER;
    item.monitoringMode = UA_MONITORINGMODE_REPORTING;
    item.requestedParameters.samplingInterval = 0;
    item.requestedParameters.queueSize = (UA_UInt32)gw_json_num(options, "queue_size", 100);
    item.requestedParameters.discardOldest = true;
    UA_ExtensionObject_setValue(&item.requestedParameters.filter, filter, &UA_TYPES[UA_TYPES_EVENTFILTER]);
    ua_sub *s = add_sub(u, key, address);
    s->event = true;
    s->fields = fields;
    s->min_severity = (int)gw_json_num(options, "min_severity", 0);
    UA_MonitoredItemCreateResult res = UA_Client_MonitoredItems_createEvent(
        u->client, u->sub_id, UA_TIMESTAMPSTORETURN_BOTH, item, (void *)(uintptr_t)key, on_event, NULL);
    UA_MonitoredItemCreateRequest_clear(&item);
    if (res.statusCode != UA_STATUSCODE_GOOD) {
        gw_fail(err, GW_E_IO, 0, "%s", UA_StatusCode_name(res.statusCode));
        UA_MonitoredItemCreateResult_clear(&res);
        drop_sub(u, key);
        return false;
    }
    sub_by_key(u, key)->mon_id = res.monitoredItemId;
    UA_MonitoredItemCreateResult_clear(&res);
    return true;
}

static bool subscribe(void *d, uint64_t key, const char *address, const cJSON *options, gw_err *err) {
    uac *u = d;
    if (gw_starts_with(address, EVENTS_PREFIX)) return subscribe_events(u, key, address, options, err);
    UA_NodeId nid;
    if (!node_id(u, address, &nid)) return gw_fail(err, GW_E_IO, 0, "unknown namespace in %s", address);
    UA_MonitoredItemCreateRequest item = UA_MonitoredItemCreateRequest_default(nid);
    item.requestedParameters.samplingInterval =
        gw_json_num(options, "sampling_interval_ms", gw_json_num(u->config, "publishing_interval_ms", 500));
    item.requestedParameters.queueSize = (UA_UInt32)gw_json_num(options, "queue_size", 10);
    item.requestedParameters.discardOldest = true;
    const cJSON *db = cJSON_GetObjectItem(options, "deadband");
    bool with_filter = cJSON_IsNumber(cJSON_GetObjectItem(db, "absolute"));
    if (with_filter) {
        UA_DataChangeFilter *f = UA_DataChangeFilter_new();
        f->trigger = UA_DATACHANGETRIGGER_STATUSVALUE;
        f->deadbandType = UA_DEADBANDTYPE_ABSOLUTE;
        f->deadbandValue = cJSON_GetObjectItem(db, "absolute")->valuedouble;
        UA_ExtensionObject_setValue(&item.requestedParameters.filter, f, &UA_TYPES[UA_TYPES_DATACHANGEFILTER]);
    }
    add_sub(u, key, address);
    UA_MonitoredItemCreateResult res = UA_Client_MonitoredItems_createDataChange(
        u->client, u->sub_id, UA_TIMESTAMPSTORETURN_BOTH, item, (void *)(uintptr_t)key, on_change, NULL);
    if (res.statusCode != UA_STATUSCODE_GOOD && with_filter) {
        /* the server cannot apply the deadband: the route does it instead */
        UA_MonitoredItemCreateResult_clear(&res);
        UA_ExtensionObject_clear(&item.requestedParameters.filter);
        res = UA_Client_MonitoredItems_createDataChange(u->client, u->sub_id, UA_TIMESTAMPSTORETURN_BOTH, item,
                                                        (void *)(uintptr_t)key, on_change, NULL);
    }
    UA_MonitoredItemCreateRequest_clear(&item);
    if (res.statusCode != UA_STATUSCODE_GOOD) {
        gw_fail(err, GW_E_IO, 0, "%s", UA_StatusCode_name(res.statusCode));
        UA_MonitoredItemCreateResult_clear(&res);
        drop_sub(u, key);
        return false;
    }
    sub_by_key(u, key)->mon_id = res.monitoredItemId;
    UA_MonitoredItemCreateResult_clear(&res);
    return true;
}

static void unsubscribe(void *d, uint64_t key) {
    uac *u = d;
    ua_sub *s = sub_by_key(u, key);
    if (!s) return;
    if (s->mon_id && u->connected && !u->lost) UA_Client_MonitoredItems_deleteSingle(u->client, u->sub_id, s->mon_id);
    drop_sub(u, key);
}

/* ---------------------------------------------------------------- browse */

static cJSON *browse(void *d, const char *node, gw_err *err) {
    uac *u = d;
    UA_NodeId nid = UA_NODEID_NUMERIC(0, UA_NS0ID_OBJECTSFOLDER);
    if (node && !node_id(u, node, &nid)) {
        gw_fail(err, GW_E_IO, 0, "unknown namespace in %s", node);
        return NULL;
    }
    UA_ReferenceDescription *refs;
    size_t n;
    UA_StatusCode rc = browse_refs(u, &nid, UA_NS0ID_HIERARCHICALREFERENCES, UA_BROWSEDIRECTION_FORWARD, &refs, &n);
    UA_NodeId_clear(&nid);
    if (rc != UA_STATUSCODE_GOOD) {
        gw_fail(err, GW_E_IO, 0, "%s", UA_StatusCode_name(rc));
        return NULL;
    }
    cJSON *items = cJSON_CreateArray();
    UA_ReadValueId *dts = calloc(n ? n : 1, sizeof *dts);
    cJSON **dt_items = calloc(n ? n : 1, sizeof *dt_items);
    size_t nd = 0;
    for (size_t i = 0; i < n; i++) {
        UA_ReferenceDescription *r = &refs[i];
        const char *nc = node_class_name(r->nodeClass);
        char *addr = stable_address(u, &r->nodeId.nodeId), *nidstr = gw_ua_nodeid_str(&r->nodeId.nodeId);
        char *name = gw_bytes_str((const char *)r->browseName.name.data, r->browseName.name.length);
        char *dn = gw_bytes_str((const char *)r->displayName.text.data, r->displayName.text.length);
        bool kids = nc && (!strcmp(nc, "Object") || !strcmp(nc, "ObjectType") || !strcmp(nc, "View") || !strcmp(nc, "Variable"));
        cJSON *it = gw_browse_item(addr, name, dn, nc, NULL, kids);
        cJSON_AddStringToObject(it, "node_id", nidstr);
        cJSON_AddItemToArray(items, it);
        if (nc && !strcmp(nc, "Variable")) {
            UA_ReadValueId_init(&dts[nd]);
            UA_NodeId_copy(&r->nodeId.nodeId, &dts[nd].nodeId);
            dts[nd].attributeId = UA_ATTRIBUTEID_DATATYPE;
            dt_items[nd++] = it;
        }
        free(addr);
        free(nidstr);
        free(name);
        free(dn);
    }
    UA_Array_delete(refs, n, &UA_TYPES[UA_TYPES_REFERENCEDESCRIPTION]);
    if (nd) {
        UA_ReadRequest req;
        UA_ReadRequest_init(&req);
        req.nodesToRead = dts;
        req.nodesToReadSize = nd;
        UA_ReadResponse resp = UA_Client_Service_read(u->client, req);
        for (size_t j = 0; j < nd && j < resp.resultsSize; j++) {
            UA_DataValue *dv = &resp.results[j];
            if (dv->hasValue && UA_Variant_hasScalarType(&dv->value, &UA_TYPES[UA_TYPES_NODEID])) {
                char *tn = type_name(u, dv->value.data);
                cJSON_ReplaceItemInObject(dt_items[j], "datatype", cJSON_CreateString(tn));
                free(tn);
            }
        }
        UA_ReadResponse_clear(&resp);
    }
    for (size_t j = 0; j < nd; j++) UA_NodeId_clear(&dts[j].nodeId);
    free(dts);
    free(dt_items);
    return items;
}


/* ---------------------------------------------------------------- select */

/* Batched recursive browse for bridges (design D2). request: {roots, max_depth,
 * include, exclude, methods}. Result: {"nodes": [...]} with the variables (and
 * methods) below the roots; include/exclude match the path below the root.
 * Properties are not items: EngineeringUnits and EURange become unit and
 * eu_range of their variable. */

typedef struct {
    UA_NodeId nid;
    gw_strv rel;
    int depth;
    int node; /* index in out of the selected variable, -1 */
    bool props_only;
} sel_pending;

typedef struct {
    int node;
    bool unit; /* else EURange */
    UA_NodeId nid;
} sel_prop;

static const char *tag_scalar_of(const UA_DataType *t) {
    if (!t) return NULL;
    switch (t->typeKind) {
    case UA_DATATYPEKIND_BOOLEAN: return "bool";
    case UA_DATATYPEKIND_SBYTE: return "int8";
    case UA_DATATYPEKIND_INT16: return "int16";
    case UA_DATATYPEKIND_INT32: return "int32";
    case UA_DATATYPEKIND_INT64: return "int64";
    case UA_DATATYPEKIND_BYTE: return "uint8";
    case UA_DATATYPEKIND_UINT16: return "uint16";
    case UA_DATATYPEKIND_UINT32: return "uint32";
    case UA_DATATYPEKIND_UINT64: return "uint64";
    case UA_DATATYPEKIND_FLOAT: return "float";
    case UA_DATATYPEKIND_DOUBLE: return "double";
    case UA_DATATYPEKIND_STRING: return "string";
    case UA_DATATYPEKIND_DATETIME: return "datetime";
    case UA_DATATYPEKIND_GUID: return "guid";
    case UA_DATATYPEKIND_BYTESTRING: return "bytes";
    case UA_DATATYPEKIND_LOCALIZEDTEXT:
    case UA_DATATYPEKIND_QUALIFIEDNAME:
    case UA_DATATYPEKIND_NODEID: return "string";
    case UA_DATATYPEKIND_STATUSCODE: return "uint32";
    case UA_DATATYPEKIND_ENUM: return "int32";
    default: return NULL;
    }
}

/* Reads (node, attribute) pairs in batches of 500; out has n DataValues (caller clears). */
static void read_attrs(uac *u, const UA_NodeId *nodes, const UA_UInt32 *attrs, size_t n, UA_DataValue *out) {
    for (size_t off = 0; off < n; off += 500) {
        size_t m = n - off < 500 ? n - off : 500;
        UA_ReadValueId *ids = calloc(m, sizeof *ids);
        for (size_t i = 0; i < m; i++) {
            UA_ReadValueId_init(&ids[i]);
            ids[i].nodeId = nodes[off + i]; /* borrowed */
            ids[i].attributeId = attrs[off + i];
        }
        UA_ReadRequest req;
        UA_ReadRequest_init(&req);
        req.nodesToRead = ids;
        req.nodesToReadSize = m;
        UA_ReadResponse resp = UA_Client_Service_read(u->client, req);
        for (size_t i = 0; i < m; i++) {
            UA_DataValue_init(&out[off + i]);
            if (i < resp.resultsSize) {
                out[off + i] = resp.results[i];
                UA_DataValue_init(&resp.results[i]);
            } else {
                out[off + i].hasStatus = true;
                out[off + i].status = resp.responseHeader.serviceResult ? resp.responseHeader.serviceResult
                                                                        : UA_STATUSCODE_BADINTERNALERROR;
            }
        }
        UA_ReadResponse_clear(&resp);
        free(ids);
    }
}

static bool dv_good(const UA_DataValue *dv) { return dv->hasValue && (!dv->hasStatus || dv->status == UA_STATUSCODE_GOOD); }

static cJSON *select_nodes(void *d, const cJSON *request, gw_err *err) {
    uac *u = d;
    int max_depth = (int)gw_json_num(request, "max_depth", 10);
    const cJSON *inc = cJSON_GetObjectItem(request, "include"), *exc = cJSON_GetObjectItem(request, "exclude");
    bool methods = gw_json_bool(request, "methods", false);
    cJSON *out = cJSON_CreateArray();
    UA_NodeId *onids = NULL; /* NodeId of each out entry */
    size_t nout = 0;
    sel_prop *props = NULL;
    size_t nprops = 0;
    bool ok = true;
    const cJSON *root;
    cJSON_ArrayForEach(root, cJSON_GetObjectItem(request, "roots")) {
        if (!cJSON_IsString(root)) continue;
        UA_NodeId rid;
        if (!node_id(u, root->valuestring, &rid)) {
            ok = gw_fail(err, "invalid_address", 422, "root %s: unknown namespace", root->valuestring);
            break;
        }
        UA_UInt32 bn_attr = UA_ATTRIBUTEID_BROWSENAME;
        UA_DataValue bn;
        read_attrs(u, &rid, &bn_attr, 1, &bn);
        if (!dv_good(&bn) || !UA_Variant_hasScalarType(&bn.value, &UA_TYPES[UA_TYPES_QUALIFIEDNAME])) {
            UA_StatusCode st = bn.hasStatus ? bn.status : UA_STATUSCODE_BADNODEIDUNKNOWN;
            ok = gw_fail(err, st == UA_STATUSCODE_BADNODEIDUNKNOWN ? "not_found" : GW_E_IO,
                         st == UA_STATUSCODE_BADNODEIDUNKNOWN ? 404 : 0, "root %s: %s", root->valuestring,
                         UA_StatusCode_name(st));
            UA_DataValue_clear(&bn);
            UA_NodeId_clear(&rid);
            break;
        }
        const UA_QualifiedName *qn = bn.value.data;
        char *root_name = gw_bytes_str((const char *)qn->name.data, qn->name.length);
        UA_DataValue_clear(&bn);
        gw_map *visited = gw_map_new();
        char *rk = gw_ua_nodeid_str(&rid);
        gw_map_set(visited, rk, visited);
        free(rk);
        sel_pending *front = calloc(1, sizeof *front);
        size_t nfront = 1, cap = 1;
        front[0] = (sel_pending){.nid = rid, .depth = 0, .node = -1};
        for (size_t fi = 0; fi < nfront && ok; fi++) {
            sel_pending *pp = &front[fi];
            UA_ReferenceDescription *refs;
            size_t n;
            UA_StatusCode rc = browse_refs(u, &pp->nid, UA_NS0ID_HIERARCHICALREFERENCES, UA_BROWSEDIRECTION_FORWARD,
                                           &refs, &n);
            if (rc != UA_STATUSCODE_GOOD) {
                if (rc == UA_STATUSCODE_BADCONNECTIONCLOSED || rc == UA_STATUSCODE_BADSESSIONIDINVALID ||
                    rc == UA_STATUSCODE_BADSERVERNOTCONNECTED || rc == UA_STATUSCODE_BADTIMEOUT)
                    ok = gw_fail(err, GW_E_IO, 0, "browse failed: %s", UA_StatusCode_name(rc));
                continue;
            }
            for (size_t i = 0; i < n && ok; i++) {
                UA_ReferenceDescription *r = &refs[i];
                char *name = gw_bytes_str((const char *)r->browseName.name.data, r->browseName.name.length);
                bool is_prop = r->referenceTypeId.namespaceIndex == 0 &&
                               r->referenceTypeId.identifierType == UA_NODEIDTYPE_NUMERIC &&
                               r->referenceTypeId.identifier.numeric == UA_NS0ID_HASPROPERTY;
                if (is_prop) {
                    if (pp->node >= 0 && (!strcmp(name, "EngineeringUnits") || !strcmp(name, "EURange"))) {
                        props = realloc(props, (nprops + 1) * sizeof *props);
                        props[nprops].node = pp->node;
                        props[nprops].unit = !strcmp(name, "EngineeringUnits");
                        UA_NodeId_copy(&r->nodeId.nodeId, &props[nprops].nid);
                        nprops++;
                    }
                    free(name);
                    continue;
                }
                bool cls_ok = r->nodeClass == UA_NODECLASS_OBJECT || r->nodeClass == UA_NODECLASS_VARIABLE ||
                              r->nodeClass == UA_NODECLASS_METHOD;
                char *key = gw_ua_nodeid_str(&r->nodeId.nodeId);
                if (pp->props_only || !cls_ok || r->nodeId.serverIndex || gw_map_has(visited, key)) {
                    free(key);
                    free(name);
                    continue;
                }
                gw_map_set(visited, key, visited);
                free(key);
                gw_strv rel = {0};
                for (size_t k = 0; k < pp->rel.n; k++) gw_strv_push(&rel, pp->rel.v[k]);
                gw_strv_push(&rel, name);
                free(name);
                char *relp = gw_join(&rel, "/");
                int node = -1;
                bool var = r->nodeClass == UA_NODECLASS_VARIABLE, meth = r->nodeClass == UA_NODECLASS_METHOD;
                if ((var || (meth && methods)) && gw_selected(relp, inc, exc)) {
                    cJSON *o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "root", root->valuestring);
                    cJSON_AddStringToObject(o, "root_name", root_name);
                    cJSON *path = cJSON_AddArrayToObject(o, "path");
                    cJSON_AddItemToArray(path, cJSON_CreateString(root_name));
                    for (size_t k = 0; k < rel.n; k++) cJSON_AddItemToArray(path, cJSON_CreateString(rel.v[k]));
                    char *addr = stable_address(u, &r->nodeId.nodeId), *par = stable_address(u, &pp->nid);
                    cJSON_AddStringToObject(o, "address", addr);
                    cJSON_AddStringToObject(o, "parent", par);
                    free(addr);
                    free(par);
                    cJSON_AddStringToObject(o, "node_class", var ? "Variable" : "Method");
                    cJSON_AddItemToArray(out, o);
                    onids = realloc(onids, (nout + 1) * sizeof *onids);
                    UA_NodeId_copy(&r->nodeId.nodeId, &onids[nout]);
                    node = (int)nout++;
                }
                free(relp);
                if (meth) {
                    gw_strv_free(&rel);
                    continue;
                }
                int depth = pp->depth + 1;
                if (depth < max_depth || node >= 0) {
                    if (nfront == cap) {
                        cap *= 2;
                        size_t off = (size_t)(pp - front);
                        front = realloc(front, cap * sizeof *front);
                        pp = &front[off];
                    }
                    sel_pending np = {.rel = rel, .depth = depth, .node = node, .props_only = depth >= max_depth};
                    UA_NodeId_copy(&r->nodeId.nodeId, &np.nid);
                    front[nfront++] = np;
                } else {
                    gw_strv_free(&rel);
                }
            }
            UA_Array_delete(refs, n, &UA_TYPES[UA_TYPES_REFERENCEDESCRIPTION]);
        }
        for (size_t fi = 0; fi < nfront; fi++) {
            UA_NodeId_clear(&front[fi].nid);
            gw_strv_free(&front[fi].rel);
        }
        free(front);
        gw_map_free(visited);
        free(root_name);
        if (!ok) break;
    }
    if (ok && nout) { /* attributes: DataType, ValueRank, UserAccessLevel, Description */
        static const UA_UInt32 A[] = {UA_ATTRIBUTEID_DATATYPE, UA_ATTRIBUTEID_VALUERANK, UA_ATTRIBUTEID_USERACCESSLEVEL,
                                      UA_ATTRIBUTEID_DESCRIPTION};
        size_t n = nout * 4;
        UA_NodeId *nodes = calloc(n, sizeof *nodes);
        UA_UInt32 *attrs = calloc(n, sizeof *attrs);
        for (size_t i = 0; i < nout; i++)
            for (size_t k = 0; k < 4; k++) {
                nodes[i * 4 + k] = onids[i];
                attrs[i * 4 + k] = A[k];
            }
        UA_DataValue *dv = calloc(n, sizeof *dv);
        read_attrs(u, nodes, attrs, n, dv);
        for (size_t i = 0; i < nout; i++) {
            cJSON *o = cJSON_GetArrayItem(out, (int)i);
            UA_DataValue *v = &dv[i * 4];
            bool var = gw_str_eq(gw_json_str(o, "node_class", ""), "Variable");
            if (dv_good(&v[3]) && UA_Variant_hasScalarType(&v[3].value, &UA_TYPES[UA_TYPES_LOCALIZEDTEXT])) {
                const UA_LocalizedText *lt = v[3].value.data;
                if (lt->text.length) {
                    char *t = gw_bytes_str((const char *)lt->text.data, lt->text.length);
                    cJSON_AddStringToObject(o, "description", t);
                    free(t);
                }
            }
            if (!var) continue;
            int rank = -1;
            if (dv_good(&v[1]) && UA_Variant_hasScalarType(&v[1].value, &UA_TYPES[UA_TYPES_INT32]))
                rank = *(UA_Int32 *)v[1].value.data;
            cJSON_AddNumberToObject(o, "value_rank", rank);
            const char *base = NULL;
            if (dv_good(&v[0]) && UA_Variant_hasScalarType(&v[0].value, &UA_TYPES[UA_TYPES_NODEID])) {
                char *tn = type_name(u, v[0].value.data);
                cJSON_AddStringToObject(o, "ua_datatype", tn);
                free(tn);
                bool rok;
                base = tag_scalar_of(datatype_builtin(u, v[0].value.data, &rok));
            } else {
                cJSON_AddNullToObject(o, "ua_datatype");
            }
            char *dt = gw_printf("%s%s", base ? base : "json", base && rank >= 1 ? "[]" : "");
            cJSON_AddStringToObject(o, "datatype", dt);
            free(dt);
            unsigned mask = 0;
            if (dv_good(&v[2]) && UA_Variant_hasScalarType(&v[2].value, &UA_TYPES[UA_TYPES_BYTE]))
                mask = *(UA_Byte *)v[2].value.data;
            cJSON *acc = cJSON_AddArrayToObject(o, "access");
            if (mask & 1) cJSON_AddItemToArray(acc, cJSON_CreateString("read"));
            if (mask & 2) cJSON_AddItemToArray(acc, cJSON_CreateString("write"));
            if (mask & 4) cJSON_AddItemToArray(acc, cJSON_CreateString("history"));
        }
        for (size_t i = 0; i < n; i++) UA_DataValue_clear(&dv[i]);
        free(dv);
        free(nodes);
        free(attrs);
    }
    if (ok && nprops) {
        UA_NodeId *nodes = calloc(nprops, sizeof *nodes);
        UA_UInt32 *attrs = calloc(nprops, sizeof *attrs);
        for (size_t i = 0; i < nprops; i++) {
            nodes[i] = props[i].nid;
            attrs[i] = UA_ATTRIBUTEID_VALUE;
        }
        UA_DataValue *dv = calloc(nprops, sizeof *dv);
        read_attrs(u, nodes, attrs, nprops, dv);
        for (size_t i = 0; i < nprops; i++) {
            cJSON *o = cJSON_GetArrayItem(out, props[i].node);
            if (!dv_good(&dv[i])) continue;
            if (props[i].unit && UA_Variant_hasScalarType(&dv[i].value, &UA_TYPES[UA_TYPES_EUINFORMATION])) {
                const UA_EUInformation *eu = dv[i].value.data;
                if (eu->displayName.text.length) {
                    char *t = gw_bytes_str((const char *)eu->displayName.text.data, eu->displayName.text.length);
                    cJSON_AddStringToObject(o, "unit", t);
                    free(t);
                }
            } else if (!props[i].unit && UA_Variant_hasScalarType(&dv[i].value, &UA_TYPES[UA_TYPES_RANGE])) {
                const UA_Range *rg = dv[i].value.data;
                cJSON *e = cJSON_AddObjectToObject(o, "eu_range");
                cJSON_AddNumberToObject(e, "low", rg->low);
                cJSON_AddNumberToObject(e, "high", rg->high);
            }
        }
        for (size_t i = 0; i < nprops; i++) UA_DataValue_clear(&dv[i]);
        free(dv);
        free(nodes);
        free(attrs);
    }
    for (size_t i = 0; i < nprops; i++) UA_NodeId_clear(&props[i].nid);
    free(props);
    for (size_t i = 0; i < nout; i++) UA_NodeId_clear(&onids[i]);
    free(onids);
    if (!ok) {
        cJSON_Delete(out);
        return NULL;
    }
    cJSON *res = cJSON_CreateObject();
    cJSON_AddItemToObject(res, "nodes", out);
    return res;
}

/* ---------------------------------------------------------------- methods */

/* InputArguments / OutputArguments of a method (empty when absent). */
static UA_Variant method_args(uac *u, const UA_NodeId *method, const char *prop) {
    UA_Variant v;
    UA_Variant_init(&v);
    UA_RelativePathElement el;
    UA_RelativePathElement_init(&el);
    el.referenceTypeId = UA_NODEID_NUMERIC(0, UA_NS0ID_HASPROPERTY);
    el.includeSubtypes = true;
    el.targetName = UA_QUALIFIEDNAME(0, (char *)prop);
    UA_BrowsePath bp;
    UA_BrowsePath_init(&bp);
    bp.startingNode = *method;
    bp.relativePath.elements = &el;
    bp.relativePath.elementsSize = 1;
    UA_TranslateBrowsePathsToNodeIdsRequest req;
    UA_TranslateBrowsePathsToNodeIdsRequest_init(&req);
    req.browsePaths = &bp;
    req.browsePathsSize = 1;
    UA_TranslateBrowsePathsToNodeIdsResponse resp = UA_Client_Service_translateBrowsePathsToNodeIds(u->client, req);
    if (resp.responseHeader.serviceResult == UA_STATUSCODE_GOOD && resp.resultsSize &&
        resp.results[0].statusCode == UA_STATUSCODE_GOOD && resp.results[0].targetsSize) {
        UA_Client_readValueAttribute(u->client, resp.results[0].targets[0].targetId.nodeId, &v);
        if (!UA_Variant_hasArrayType(&v, &UA_TYPES[UA_TYPES_ARGUMENT]) && !UA_Variant_hasScalarType(&v, &UA_TYPES[UA_TYPES_ARGUMENT]))
            UA_Variant_clear(&v);
    }
    UA_TranslateBrowsePathsToNodeIdsResponse_clear(&resp);
    return v;
}

static size_t nargs(const UA_Variant *v) { return UA_Variant_isEmpty(v) ? 0 : UA_Variant_isScalar(v) ? 1 : v->arrayLength; }
static UA_Argument *arg_at(const UA_Variant *v, size_t i) { return &((UA_Argument *)v->data)[i]; }
static char *ua_str(const UA_String *s) { return gw_bytes_str((const char *)s->data, s->length); }

static cJSON *call(void *d, const char *method, const char *object, const cJSON *args, const cJSON *options, gw_err *err) {
    uac *u = d;
    UA_NodeId mid, oid;
    UA_NodeId_init(&oid);
    if (!node_id(u, method, &mid) || (object && !node_id(u, object, &oid))) {
        gw_fail(err, "not_found", 404, "unknown node in '%s'/'%s'", method, object ? object : "None");
        return NULL;
    }
    if (!object) {
        UA_ReferenceDescription *refs;
        size_t n;
        browse_refs(u, &mid, UA_NS0ID_HASCOMPONENT, UA_BROWSEDIRECTION_INVERSE, &refs, &n);
        if (!n) {
            UA_Array_delete(refs, n, &UA_TYPES[UA_TYPES_REFERENCEDESCRIPTION]);
            UA_NodeId_clear(&mid);
            gw_fail(err, "invalid_arguments", 422, "the method has no parent object; give \"object\"");
            gw_err_add(err, "/object", "required for this method");
            return NULL;
        }
        UA_NodeId_copy(&refs[0].nodeId.nodeId, &oid);
        UA_Array_delete(refs, n, &UA_TYPES[UA_TYPES_REFERENCEDESCRIPTION]);
    }
    UA_Variant in = method_args(u, &mid, "InputArguments"), outv = method_args(u, &mid, "OutputArguments");
    size_t nin = nargs(&in);
    gw_strv names = {0};
    for (size_t i = 0; i < nin; i++) {
        char *s = ua_str(&arg_at(&in, i)->name);
        gw_strv_push(&names, s);
        free(s);
    }
    char *joined = gw_join(&names, ", ");
    cJSON *result = NULL;
    const cJSON **ordered = calloc(nin ? nin : 1, sizeof *ordered);
    UA_Variant *variants = NULL;
    if (cJSON_IsObject(args)) {
        bool bad = false;
        const cJSON *it;
        cJSON_ArrayForEach(it, args) {
            bool known = false;
            for (size_t i = 0; i < names.n; i++)
                if (!strcmp(names.v[i], it->string)) known = true;
            if (!known) {
                if (!bad) gw_fail(err, "invalid_arguments", 422, "%s takes (%s)", method, joined);
                bad = true;
                char *p = gw_printf("/args/%s", it->string);
                gw_err_add(err, p, "unknown argument");
                free(p);
            }
        }
        for (size_t i = 0; i < names.n; i++) {
            ordered[i] = cJSON_GetObjectItem(args, names.v[i]);
            if (!ordered[i]) {
                if (!bad) gw_fail(err, "invalid_arguments", 422, "%s takes (%s)", method, joined);
                bad = true;
                char *p = gw_printf("/args/%s", names.v[i]);
                gw_err_add(err, p, "missing argument");
                free(p);
            }
        }
        if (bad) goto out;
    } else {
        size_t given = (size_t)cJSON_GetArraySize(args);
        if (given != nin) {
            gw_fail(err, "invalid_arguments", 422, "%s takes %zu argument(s) (%s), got %zu", method, nin, joined, given);
            char *m = gw_printf("expected %zu arguments", nin);
            gw_err_add(err, "/args", m);
            free(m);
            goto out;
        }
        for (size_t i = 0; i < nin; i++) ordered[i] = cJSON_GetArrayItem(args, (int)i);
    }
    variants = calloc(nin ? nin : 1, sizeof *variants);
    for (size_t i = 0; i < nin; i++) {
        UA_Argument *a = arg_at(&in, i);
        char *pointer = cJSON_IsObject(args) ? gw_printf("/args/%s", names.v[i]) : gw_printf("/args/%zu", i);
        char *what = gw_printf("argument %s", names.v[i]);
        bool ok = to_variant(u, &a->dataType, ordered[i], a->valueRank >= 1, what, pointer, &variants[i], err);
        free(pointer);
        free(what);
        if (!ok) goto out;
    }
    {
        UA_CallMethodRequest cr;
        UA_CallMethodRequest_init(&cr);
        cr.objectId = oid;
        cr.methodId = mid;
        cr.inputArguments = variants;
        cr.inputArgumentsSize = nin;
        UA_CallRequest req;
        UA_CallRequest_init(&req);
        req.methodsToCall = &cr;
        req.methodsToCallSize = 1;
        UA_ClientConfig *cc = UA_Client_getConfig(u->client);
        UA_UInt32 saved = cc->timeout;
        double tmo = gw_json_num(options, "timeout_ms", gw_json_num(u->config, "call_timeout_ms", 10000));
        cc->timeout = (UA_UInt32)tmo;
        UA_CallResponse resp = UA_Client_Service_call(u->client, req);
        cc->timeout = saved;
        UA_StatusCode rc = resp.responseHeader.serviceResult;
        if (rc == UA_STATUSCODE_BADTIMEOUT) {
            gw_fail(err, "method_timeout", 504, "%s did not return within %gs", method, tmo / 1000);
        } else if (rc != UA_STATUSCODE_GOOD || !resp.resultsSize) {
            gw_fail(err, GW_E_IO, 0, "%s", UA_StatusCode_name(rc));
        } else {
            UA_CallMethodResult *r = &resp.results[0];
            if (r->statusCode != UA_STATUSCODE_GOOD && !UA_StatusCode_isUncertain(r->statusCode)) {
                if (r->statusCode == UA_STATUSCODE_BADUSERACCESSDENIED) {
                    gw_fail(err, "forbidden", 403, "the server refused the call: %s", UA_StatusCode_name(r->statusCode));
                } else {
                    gw_fail(err, "method_failed", 502, "%s failed: %s", method, UA_StatusCode_name(r->statusCode));
                    for (size_t i = 0; i < r->inputArgumentResultsSize; i++)
                        if (r->inputArgumentResults[i] != UA_STATUSCODE_GOOD) {
                            char *p = gw_printf("/args/%zu", i);
                            gw_err_add(err, p, UA_StatusCode_name(r->inputArgumentResults[i]));
                            free(p);
                        }
                }
            } else {
                cJSON *outs = cJSON_CreateArray();
                gw_strv onames = {0};
                for (size_t i = 0; i < r->outputArgumentsSize; i++) {
                    cJSON_AddItemToArray(outs, gw_ua_jsonable(&r->outputArguments[i]));
                    if (i < nargs(&outv)) {
                        char *s = ua_str(&arg_at(&outv, i)->name);
                        gw_strv_push(&onames, s);
                        free(s);
                    }
                }
                const char *st = gw_ua_status_name(r->statusCode);
                result = gw_call_result(outs, onames.n ? &onames : NULL, st ? st : "Good");
                gw_strv_free(&onames);
            }
        }
        UA_CallResponse_clear(&resp);
    }
out:
    if (variants)
        for (size_t i = 0; i < nin; i++) UA_Variant_clear(&variants[i]);
    free(variants);
    free(ordered);
    free(joined);
    gw_strv_free(&names);
    UA_Variant_clear(&in);
    UA_Variant_clear(&outv);
    UA_NodeId_clear(&mid);
    UA_NodeId_clear(&oid);
    return result;
}

/* ---------------------------------------------------------------- history */

typedef struct {
    gw_value *v;
    size_t n, cap, limit;
} hist_acc;

static UA_Boolean on_history(UA_Client *client, const UA_NodeId *node, UA_Boolean more, const UA_ExtensionObject *data,
                             void *ctx) {
    hist_acc *h = ctx;
    if (data->encoding < UA_EXTENSIONOBJECT_DECODED || data->content.decoded.type != &UA_TYPES[UA_TYPES_HISTORYDATA])
        return false;
    const UA_HistoryData *hd = data->content.decoded.data;
    for (size_t i = 0; i < hd->dataValuesSize && h->n < h->limit; i++) {
        const UA_DataValue *dv = &hd->dataValues[i];
        if (!dv->hasValue || UA_Variant_isEmpty(&dv->value)) continue;
        if (h->n == h->cap) {
            h->cap = h->cap ? h->cap * 2 : 64;
            h->v = realloc(h->v, h->cap * sizeof *h->v);
        }
        record_of(dv, &h->v[h->n++]);
    }
    return h->n < h->limit;
}

static int by_ts(const void *a, const void *b) {
    int64_t x = ((const gw_value *)a)->source_ts, y = ((const gw_value *)b)->source_ts;
    return x < y ? -1 : x > y;
}

static bool history(void *d, const char *address, int64_t start, int64_t end, int limit, gw_value **out, size_t *n,
                    gw_err *err) {
    uac *u = d;
    UA_NodeId nid;
    if (!node_id(u, address, &nid)) return gw_fail(err, GW_E_IO, 0, "unknown namespace in %s", address);
    hist_acc h = {.limit = (size_t)limit};
    UA_DateTime s = start ? gw_ua_datetime(start) : gw_ua_datetime(0);
    UA_DateTime e = end ? gw_ua_datetime(end) : gw_ua_datetime(gw_now_ms() + 86400000LL);
    UA_StatusCode rc = UA_Client_HistoryRead_raw(u->client, &nid, on_history, s, e, UA_STRING_NULL, false,
                                                 (UA_UInt32)limit, UA_TIMESTAMPSTORETURN_BOTH, &h);
    UA_NodeId_clear(&nid);
    if (rc != UA_STATUSCODE_GOOD) {
        for (size_t i = 0; i < h.n; i++) gw_value_clear(&h.v[i]);
        free(h.v);
        return gw_fail(err, "history_unavailable", 409, "no history for %s: %s", address, UA_StatusCode_name(rc));
    }
    if (h.n) qsort(h.v, h.n, sizeof *h.v, by_ts);
    *out = h.v;
    *n = h.n;
    return true;
}

/* --------------------------------------------------------------- describe */

static cJSON *access_list(const UA_DataValue *dv) {
    cJSON *a = cJSON_CreateArray();
    if (!dv->hasValue || !UA_Variant_hasScalarType(&dv->value, &UA_TYPES[UA_TYPES_BYTE])) return a;
    UA_Byte m = *(UA_Byte *)dv->value.data;
    const char *names[] = {"read", "write", "history_read", "history_write"};
    for (int i = 0; i < 4; i++)
        if (m & (1 << i)) cJSON_AddItemToArray(a, cJSON_CreateString(names[i]));
    return a;
}

static cJSON *args_json(uac *u, const UA_Variant *v) {
    cJSON *a = cJSON_CreateArray();
    for (size_t i = 0; i < nargs(v); i++) {
        UA_Argument *arg = arg_at(v, i);
        cJSON *o = cJSON_CreateObject();
        char *nm = ua_str(&arg->name), *tn = type_name(u, &arg->dataType);
        cJSON_AddStringToObject(o, "name", nm);
        cJSON_AddStringToObject(o, "datatype", tn);
        cJSON_AddNumberToObject(o, "value_rank", arg->valueRank);
        if (arg->description.text.length) {
            char *ds = ua_str(&arg->description.text);
            cJSON_AddStringToObject(o, "description", ds);
            free(ds);
        } else {
            cJSON_AddNullToObject(o, "description");
        }
        free(nm);
        free(tn);
        cJSON_AddItemToArray(a, o);
    }
    return a;
}

static cJSON *describe(void *d, const char *address, gw_err *err) {
    uac *u = d;
    UA_NodeId nid;
    if (!node_id(u, address, &nid)) {
        gw_fail(err, "not_found", 404, "unknown namespace in %s", address);
        return NULL;
    }
    enum { NC, BN, DN, DESC, DT, VR, AL, UAL, HIST, EXE, UEXE, NATTR };
    const UA_AttributeId attrs[NATTR] = {
        UA_ATTRIBUTEID_NODECLASS, UA_ATTRIBUTEID_BROWSENAME,  UA_ATTRIBUTEID_DISPLAYNAME,    UA_ATTRIBUTEID_DESCRIPTION,
        UA_ATTRIBUTEID_DATATYPE,  UA_ATTRIBUTEID_VALUERANK,   UA_ATTRIBUTEID_ACCESSLEVEL,    UA_ATTRIBUTEID_USERACCESSLEVEL,
        UA_ATTRIBUTEID_HISTORIZING, UA_ATTRIBUTEID_EXECUTABLE, UA_ATTRIBUTEID_USEREXECUTABLE};
    UA_ReadValueId ids[NATTR];
    for (int i = 0; i < NATTR; i++) {
        UA_ReadValueId_init(&ids[i]);
        ids[i].nodeId = nid;
        ids[i].attributeId = attrs[i];
    }
    UA_ReadRequest req;
    UA_ReadRequest_init(&req);
    req.nodesToRead = ids;
    req.nodesToReadSize = NATTR;
    UA_ReadResponse resp = UA_Client_Service_read(u->client, req);
    cJSON *o = NULL;
    if (resp.responseHeader.serviceResult != UA_STATUSCODE_GOOD || resp.resultsSize != NATTR) {
        gw_fail(err, GW_E_IO, 0, "%s", UA_StatusCode_name(resp.responseHeader.serviceResult));
        goto out;
    }
    UA_DataValue *r = resp.results;
#define GOT(i) (r[i].hasValue && (!r[i].hasStatus || r[i].status == UA_STATUSCODE_GOOD))
    /* NodeClass is an enumeration: decoded as Int32 off the wire */
    if (!GOT(NC) || !(UA_Variant_hasScalarType(&r[NC].value, &UA_TYPES[UA_TYPES_NODECLASS]) ||
                      UA_Variant_hasScalarType(&r[NC].value, &UA_TYPES[UA_TYPES_INT32]))) {
        gw_fail(err, "not_found", 404, "node %s does not exist", address);
        goto out;
    }
    const char *nc = node_class_name(*(UA_NodeClass *)r[NC].value.data);
    o = cJSON_CreateObject();
    char *addr = stable_address(u, &nid), *ns = gw_ua_nodeid_str(&nid);
    cJSON_AddStringToObject(o, "address", addr);
    cJSON_AddStringToObject(o, "node_id", ns);
    free(addr);
    free(ns);
    cJSON_AddStringToObject(o, "node_class", nc ? nc : "Unspecified");
    if (GOT(BN) && UA_Variant_hasScalarType(&r[BN].value, &UA_TYPES[UA_TYPES_QUALIFIEDNAME])) {
        char *s = ua_str(&((UA_QualifiedName *)r[BN].value.data)->name);
        cJSON_AddStringToObject(o, "browse_name", s);
        free(s);
    } else {
        cJSON_AddNullToObject(o, "browse_name");
    }
    cJSON_AddItemToObject(o, "display_name", GOT(DN) ? gw_ua_jsonable(&r[DN].value) : cJSON_CreateNull());
    cJSON *desc = GOT(DESC) ? gw_ua_jsonable(&r[DESC].value) : NULL;
    if (desc && cJSON_IsString(desc) && *desc->valuestring) cJSON_AddItemToObject(o, "description", desc);
    else {
        cJSON_Delete(desc);
        cJSON_AddNullToObject(o, "description");
    }
    if (nc && (!strcmp(nc, "Variable") || !strcmp(nc, "VariableType"))) {
        if (GOT(DT) && UA_Variant_hasScalarType(&r[DT].value, &UA_TYPES[UA_TYPES_NODEID])) {
            char *tn = type_name(u, r[DT].value.data);
            cJSON_AddStringToObject(o, "datatype", tn);
            free(tn);
        } else {
            cJSON_AddNullToObject(o, "datatype");
        }
        cJSON_AddItemToObject(o, "value_rank", GOT(VR) ? gw_ua_jsonable(&r[VR].value) : cJSON_CreateNull());
        cJSON_AddItemToObject(o, "access", access_list(&r[AL]));
        cJSON_AddItemToObject(o, "user_access", access_list(&r[UAL]));
        cJSON_AddBoolToObject(o, "historizing", GOT(HIST) && UA_Variant_hasScalarType(&r[HIST].value, &UA_TYPES[UA_TYPES_BOOLEAN]) &&
                                                    *(UA_Boolean *)r[HIST].value.data);
    }
    if (nc && !strcmp(nc, "Method")) {
        cJSON_AddBoolToObject(o, "executable", GOT(UEXE) && UA_Variant_hasScalarType(&r[UEXE].value, &UA_TYPES[UA_TYPES_BOOLEAN]) &&
                                                   *(UA_Boolean *)r[UEXE].value.data);
        UA_Variant in = method_args(u, &nid, "InputArguments"), outv = method_args(u, &nid, "OutputArguments");
        cJSON_AddItemToObject(o, "input_arguments", args_json(u, &in));
        cJSON_AddItemToObject(o, "output_arguments", args_json(u, &outv));
        UA_Variant_clear(&in);
        UA_Variant_clear(&outv);
    }
#undef GOT
out:
    UA_ReadResponse_clear(&resp);
    UA_NodeId_clear(&nid);
    return o;
}

const gw_conn_kind gw_kind_opcua = {
    .kind = "opcua",
    .check_config = check_config,
    .validate_address = validate_address,
    .start = start,
    .stop = stop,
    .read = read_values,
    .write = write_value,
    .subscribe = subscribe,
    .unsubscribe = unsubscribe,
    .browse = browse,
    .call = call,
    .history = history,
    .describe = describe,
    .select = select_nodes,
};

/* ------------------------------------------------- the builtin "local" one */

cJSON *gw_local_connector_config(gw_gateway *gw) {
    if (!gw->local_url) return NULL;
    cJSON *c = cJSON_CreateObject();
    cJSON_AddStringToObject(c, "endpoint_url", gw->local_url);
    cJSON *auth = cJSON_AddObjectToObject(c, "auth");
    if (gw->local_user) {
        cJSON_AddStringToObject(auth, "type", "username");
        cJSON_AddStringToObject(auth, "username", gw->local_user);
        cJSON_AddStringToObject(auth, "password", gw->local_password);
    } else {
        cJSON_AddStringToObject(auth, "type", "anonymous");
    }
    if (gw->local_policy) {
        cJSON_AddStringToObject(c, "security_policy", gw->local_policy);
        cJSON_AddStringToObject(c, "security_mode", gw->local_mode ? gw->local_mode : "SignAndEncrypt");
        cJSON_AddStringToObject(c, "client_certificate", gw->local_cert);
        cJSON_AddStringToObject(c, "client_private_key", gw->local_key);
    }
    cJSON_AddStringToObject(c, "application_uri", "urn:opcua-server:gateway");
    cJSON_AddBoolToObject(c, "trust_server_cert", true);
    /* same process: a short interval keeps bridge chains through the server fast */
    cJSON_AddNumberToObject(c, "publishing_interval_ms", 100);
    return c;
}
