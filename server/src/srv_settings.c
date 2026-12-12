#define _GNU_SOURCE
#include "srv_log.h"
#include "srv_settings.h"

#include <cJSON.h>
#include <open62541/client_config_default.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const cJSON *obj(const cJSON *root, const char *key) { return cJSON_GetObjectItemCaseSensitive(root, key); }

static bool num(const cJSON *o, const char *key, double *out) {
    const cJSON *v = obj(o, key);
    if (!cJSON_IsNumber(v)) return false;
    *out = v->valuedouble;
    return true;
}

#define SET_U32(o, key, field)                                                                                         \
    do {                                                                                                               \
        double _v;                                                                                                     \
        if (num(o, key, &_v)) field = (UA_UInt32)_v;                                                                   \
    } while (0)
#define SET_U16(o, key, field)                                                                                         \
    do {                                                                                                               \
        double _v;                                                                                                     \
        if (num(o, key, &_v)) field = (UA_UInt16)(_v > 65535 ? 65535 : _v);                                            \
    } while (0)
#define SET_DBL(o, key, field)                                                                                         \
    do {                                                                                                               \
        double _v;                                                                                                     \
        if (num(o, key, &_v)) field = _v;                                                                              \
    } while (0)
#define SET_RANGE(o, key, field, type)                                                                                 \
    do {                                                                                                               \
        const cJSON *_r = obj(o, key);                                                                                 \
        double _v;                                                                                                     \
        if (num(_r, "min", &_v)) field.min = (type)_v;                                                                 \
        if (num(_r, "max", &_v)) field.max = (type)_v;                                                                 \
    } while (0)

static bool any_host(const char *h) { return !h || !*h || !strcmp(h, "0.0.0.0") || !strcmp(h, "::"); }

static void set_server_urls(UA_ServerConfig *c, const SrvConfig *cfg) {
    const cJSON *urls = obj(obj(cfg->raw, "endpoint"), "urls");
    size_t n = cJSON_IsArray(urls) ? (size_t)cJSON_GetArraySize(urls) : 0;
    UA_Array_delete(c->serverUrls, c->serverUrlsSize, &UA_TYPES[UA_TYPES_STRING]);
    c->serverUrls = NULL;
    c->serverUrlsSize = 0;
    if (n) {
        c->serverUrls = (UA_String *)UA_Array_new(n, &UA_TYPES[UA_TYPES_STRING]);
        const cJSON *u;
        cJSON_ArrayForEach(u, urls) {
            if (cJSON_IsString(u)) c->serverUrls[c->serverUrlsSize++] = UA_STRING_ALLOC(u->valuestring);
        }
        return;
    }
    /* "opc.tcp://:4840" listens on every interface (IPv4 and IPv6) */
    char buf[300];
    const char *h = cfg->endpoint.host;
    bool v6 = h && strchr(h, ':') && !any_host(h);
    snprintf(buf, sizeof buf, "opc.tcp://%s%s%s:%d", v6 ? "[" : "", any_host(h) ? "" : h, v6 ? "]" : "",
             cfg->endpoint.port);
    c->serverUrls = (UA_String *)UA_Array_new(1, &UA_TYPES[UA_TYPES_STRING]);
    c->serverUrls[0] = UA_STRING_ALLOC(buf);
    c->serverUrlsSize = 1;
}

int srv_settings_apply(UA_ServerConfig *c, const SrvConfig *cfg) {
    const cJSON *raw = cfg->raw;
    set_server_urls(c, cfg);

    const cJSON *ep = obj(raw, "endpoint");
    SET_U32(ep, "buffer_size", c->tcpBufSize);
    SET_U32(ep, "max_message_size", c->tcpMaxMsgSize);
    SET_U32(ep, "max_chunks", c->tcpMaxChunks);

    const cJSON *l = obj(raw, "limits");
    SET_U16(l, "max_secure_channels", c->maxSecureChannels);
    SET_U32(l, "max_security_token_lifetime_ms", c->maxSecurityTokenLifetime);
    SET_U16(l, "max_sessions", c->maxSessions);
    SET_DBL(l, "max_session_timeout_ms", c->maxSessionTimeout);
    SET_U32(l, "max_nodes_per_read", c->maxNodesPerRead);
    SET_U32(l, "max_nodes_per_write", c->maxNodesPerWrite);
    SET_U32(l, "max_nodes_per_method_call", c->maxNodesPerMethodCall);
    SET_U32(l, "max_nodes_per_browse", c->maxNodesPerBrowse);
    SET_U32(l, "max_nodes_per_register_nodes", c->maxNodesPerRegisterNodes);
    SET_U32(l, "max_nodes_per_translate_browse_paths", c->maxNodesPerTranslateBrowsePathsToNodeIds);
    SET_U32(l, "max_nodes_per_node_management", c->maxNodesPerNodeManagement);
    SET_U32(l, "max_monitored_items_per_call", c->maxMonitoredItemsPerCall);
    SET_U32(l, "max_references_per_node", c->maxReferencesPerNode);
#ifdef UA_ENABLE_SUBSCRIPTIONS
    SET_U32(l, "max_subscriptions", c->maxSubscriptions);
    SET_U32(l, "max_subscriptions_per_session", c->maxSubscriptionsPerSession);
    SET_RANGE(l, "publishing_interval_ms", c->publishingIntervalLimits, UA_Double);
    SET_RANGE(l, "lifetime_count", c->lifeTimeCountLimits, UA_UInt32);
    SET_RANGE(l, "keepalive_count", c->keepAliveCountLimits, UA_UInt32);
    SET_U32(l, "max_notifications_per_publish", c->maxNotificationsPerPublish);
    const cJSON *rq = obj(l, "enable_retransmission_queue");
    if (cJSON_IsBool(rq)) c->enableRetransmissionQueue = cJSON_IsTrue(rq);
    SET_U32(l, "max_retransmission_queue_size", c->maxRetransmissionQueueSize);
#ifdef UA_ENABLE_SUBSCRIPTIONS_EVENTS
    SET_U32(l, "max_events_per_node", c->maxEventsPerNode);
#endif
    SET_U32(l, "max_monitored_items", c->maxMonitoredItems);
    SET_U32(l, "max_monitored_items_per_subscription", c->maxMonitoredItemsPerSubscription);
    SET_RANGE(l, "sampling_interval_ms", c->samplingIntervalLimits, UA_Double);
    SET_RANGE(l, "queue_size", c->queueSizeLimits, UA_UInt32);
    SET_U32(l, "max_publish_requests_per_session", c->maxPublishReqPerSession);
#endif

    const cJSON *bi = obj(raw, "build_info");
    const cJSON *v;
    if (cJSON_IsString(v = obj(bi, "manufacturer_name"))) {
        UA_String_clear(&c->buildInfo.manufacturerName);
        c->buildInfo.manufacturerName = UA_STRING_ALLOC(v->valuestring);
    }
    if (cJSON_IsString(v = obj(bi, "product_name"))) {
        UA_String_clear(&c->buildInfo.productName);
        c->buildInfo.productName = UA_STRING_ALLOC(v->valuestring);
    }
    if (cJSON_IsString(v = obj(bi, "software_version"))) {
        UA_String_clear(&c->buildInfo.softwareVersion);
        c->buildInfo.softwareVersion = UA_STRING_ALLOC(v->valuestring);
    }
    if (cJSON_IsString(v = obj(bi, "build_number"))) {
        UA_String_clear(&c->buildInfo.buildNumber);
        c->buildInfo.buildNumber = UA_STRING_ALLOC(v->valuestring);
    }

    SET_DBL(raw, "shutdown_delay_ms", c->shutdownDelay);
    return 0;
}

char *srv_settings_local_url(const SrvConfig *cfg) {
    char *out = NULL;
    const cJSON *urls = obj(obj(cfg->raw, "endpoint"), "urls");
    const cJSON *first = cJSON_GetArrayItem(urls, 0);
    if (cJSON_IsString(first)) {
        /* the first listen URL, with a wildcard host replaced by loopback */
        UA_String url = UA_STRING(first->valuestring), host = UA_STRING_NULL, path = UA_STRING_NULL;
        UA_UInt16 port = 0;
        if (UA_parseEndpointUrl(&url, &host, &port, &path) == UA_STATUSCODE_GOOD) {
            char h[256];
            snprintf(h, sizeof h, "%.*s", (int)host.length, (const char *)host.data);
            const char *use = any_host(h) ? "127.0.0.1" : h;
            bool v6 = strchr(use, ':') != NULL;
            if (asprintf(&out, "opc.tcp://%s%s%s:%u", v6 ? "[" : "", use, v6 ? "]" : "", port ? port : 4840) < 0)
                out = NULL;
            return out;
        }
    }
    const char *h = cfg->endpoint.host;
    const char *use = any_host(h) ? "127.0.0.1" : h;
    bool v6 = strchr(use, ':') != NULL;
    if (asprintf(&out, "opc.tcp://%s%s%s:%d", v6 ? "[" : "", use, v6 ? "]" : "", cfg->endpoint.port) < 0) out = NULL;
    return out;
}

/* ------------------------------------------------------------------- LDS */

static UA_UInt64 g_lds_cb;

static void lds_register(UA_Server *server, void *data) {
    const char *url = data;
    UA_ClientConfig cc;
    memset(&cc, 0, sizeof cc);
    UA_ClientConfig_setDefault(&cc);
    UA_StatusCode rc = UA_Server_registerDiscovery(server, &cc, UA_STRING((char *)url), UA_STRING_NULL);
    if (rc != UA_STATUSCODE_GOOD)
        srv_printf("srv_settings: registering with the discovery server %s failed: %s\n", url,
                UA_StatusCode_name(rc));
}

void srv_settings_lds_start(UA_Server *server, const SrvConfig *cfg) {
    const char *url = cfg->discovery.lds_url;
    if (!url || !*url) return;
    double interval = 600000;
    num(obj(cfg->raw, "discovery"), "register_interval_ms", &interval);
    lds_register(server, (void *)url);
    UA_Server_addRepeatedCallback(server, lds_register, (void *)url, interval, &g_lds_cb);
    srv_printf("srv_settings: registering with %s every %.0f ms\n", url, interval);
}

void srv_settings_lds_stop(UA_Server *server, const SrvConfig *cfg) {
    const char *url = cfg->discovery.lds_url;
    if (!url || !*url) return;
    if (g_lds_cb) UA_Server_removeCallback(server, g_lds_cb);
    UA_ClientConfig cc;
    memset(&cc, 0, sizeof cc);
    UA_ClientConfig_setDefault(&cc);
    UA_Server_deregisterDiscovery(server, &cc, UA_STRING((char *)url));
}
