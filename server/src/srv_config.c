#include "srv_config.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

static char *dup_or_null(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static char *json_string_dup(const cJSON *parent, const char *key, const char *fallback) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (cJSON_IsString(item) && item->valuestring) return dup_or_null(item->valuestring);
    return dup_or_null(fallback);
}

static char *json_string_dup_or_null(const cJSON *parent, const char *key) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (cJSON_IsString(item) && item->valuestring) return dup_or_null(item->valuestring);
    return NULL;
}

static int json_int(const cJSON *parent, const char *key, int fallback) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (cJSON_IsNumber(item)) return (int)item->valuedouble;
    return fallback;
}

static double json_double(const cJSON *parent, const char *key, double fallback) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (cJSON_IsNumber(item)) return item->valuedouble;
    return fallback;
}

static bool json_bool(const cJSON *parent, const char *key, bool fallback) {
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(parent, key);
    if (cJSON_IsBool(item)) return cJSON_IsTrue(item);
    return fallback;
}

static SrvSimType parse_sim_type(const char *s) {
    if (!s) return SRV_SIM_CONSTANT;
    if (strcmp(s, "sine") == 0) return SRV_SIM_SINE;
    if (strcmp(s, "ramp") == 0) return SRV_SIM_RAMP;
    if (strcmp(s, "counter") == 0) return SRV_SIM_COUNTER;
    if (strcmp(s, "random") == 0) return SRV_SIM_RANDOM;
    if (strcmp(s, "square") == 0) return SRV_SIM_SQUARE;
    if (strcmp(s, "triangle") == 0) return SRV_SIM_TRIANGLE;
    return SRV_SIM_CONSTANT;
}

void srv_config_set_defaults(SrvConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->endpoint.host = dup_or_null("0.0.0.0");
    cfg->endpoint.port = 4840;
    cfg->endpoint.app_uri = dup_or_null("urn:opcua-server:server");
    cfg->endpoint.app_name = dup_or_null("OPC UA Server");
    cfg->endpoint.product_uri = dup_or_null("https://github.com/jakobgabriel/opcua-server");

    cfg->security.policies_count = 1;
    cfg->security.policies = (char **)calloc(1, sizeof(char *));
    if (cfg->security.policies) cfg->security.policies[0] = dup_or_null("None");
    cfg->security.trust_list_dir = dup_or_null("/var/lib/opcua-server/pki/trusted");
    cfg->security.issuer_list_dir = dup_or_null("/var/lib/opcua-server/pki/issuer");
    cfg->security.revocation_list_dir = dup_or_null("/var/lib/opcua-server/pki/crl");

    cfg->auth.anonymous = true;
    cfg->auth.x509 = false;

    cfg->limits.max_sessions = 100;
    cfg->limits.max_subscriptions = 200;
    cfg->limits.max_secure_channels = 40;

    cfg->discovery.mdns_enabled = true;
    cfg->discovery.mdns_server_name = dup_or_null("OPC UA Server");

    cfg->pubsub.enabled = false;
    cfg->pubsub.transport = dup_or_null("udp");
    cfg->pubsub.broker_url = dup_or_null("opc.mqtt://mosquitto:1883");
    cfg->pubsub.publisher_id = 2234;

    cfg->historizing.enabled = false;
    cfg->historizing.max_values_per_node = 1000;
    cfg->historizing.initial_node_capacity = 16;
    cfg->historizing.gathering_capacity = 1024;

    cfg->diagnostics.enabled = true;
    cfg->hub_method_timeout_ms = 15000;
    cfg->demo.enabled = true;
    cfg->demo.methods = true;
    cfg->demo.events = true;

    cfg->log.level = dup_or_null("info");
    cfg->log.format = dup_or_null("text");
}

static void load_security(const cJSON *root, SrvConfig *cfg) {
    const cJSON *sec = cJSON_GetObjectItemCaseSensitive(root, "security");
    if (!cJSON_IsObject(sec)) return;

    const cJSON *policies = cJSON_GetObjectItemCaseSensitive(sec, "policies");
    if (cJSON_IsArray(policies)) {
        for (size_t i = 0; i < cfg->security.policies_count; i++) free(cfg->security.policies[i]);
        free(cfg->security.policies);
        cfg->security.policies_count = (size_t)cJSON_GetArraySize(policies);
        cfg->security.policies = (char **)calloc(cfg->security.policies_count, sizeof(char *));
        size_t i = 0;
        const cJSON *p;
        cJSON_ArrayForEach(p, policies) {
            if (cJSON_IsString(p) && p->valuestring) {
                cfg->security.policies[i++] = dup_or_null(p->valuestring);
            }
        }
        cfg->security.policies_count = i;
    }

    free(cfg->security.cert_file);
    cfg->security.cert_file = json_string_dup_or_null(sec, "cert_file");
    free(cfg->security.key_file);
    cfg->security.key_file = json_string_dup_or_null(sec, "key_file");

    char *v;
    if ((v = json_string_dup_or_null(sec, "trust_list_dir"))) { free(cfg->security.trust_list_dir); cfg->security.trust_list_dir = v; }
    if ((v = json_string_dup_or_null(sec, "issuer_list_dir"))) { free(cfg->security.issuer_list_dir); cfg->security.issuer_list_dir = v; }
    if ((v = json_string_dup_or_null(sec, "revocation_list_dir"))) { free(cfg->security.revocation_list_dir); cfg->security.revocation_list_dir = v; }
}

static void load_write_tags(const cJSON *u, SrvUser *user) {
    const cJSON *l = cJSON_GetObjectItemCaseSensitive(u, "write_tags"), *p;
    if (!cJSON_IsArray(l)) return;
    user->write_tags = (char **)calloc((size_t)cJSON_GetArraySize(l) + 1, sizeof(char *)); /* [] allows none */
    cJSON_ArrayForEach(p, l) {
        if (cJSON_IsString(p)) user->write_tags[user->write_tags_count++] = dup_or_null(p->valuestring);
    }
}

/* Returns -1 when a user's password_env names a variable that is not set: a
 * user without a password must not be able to log in with an empty one. */
static int load_auth(const cJSON *root, SrvConfig *cfg) {
    const cJSON *auth = cJSON_GetObjectItemCaseSensitive(root, "auth");
    if (!cJSON_IsObject(auth)) return 0;
    cfg->auth.anonymous = json_bool(auth, "anonymous", cfg->auth.anonymous);
    cfg->auth.x509 = json_bool(auth, "x509", cfg->auth.x509);
    cfg->auth.allow_node_management_all =
        json_bool(auth, "allow_node_management_all", cfg->auth.allow_node_management_all);
    cfg->auth.writes_need_encryption = json_bool(auth, "writes_need_encryption", false);
    const cJSON *w = cJSON_GetObjectItemCaseSensitive(auth, "writes");
    if (cJSON_IsString(w))
        cfg->auth.writes = !strcmp(w->valuestring, "role")            ? SRV_WRITES_ROLE
                           : !strcmp(w->valuestring, "authenticated") ? SRV_WRITES_AUTHENTICATED
                                                                      : SRV_WRITES_ANYONE;

    const cJSON *users = cJSON_GetObjectItemCaseSensitive(auth, "username_password");
    if (cJSON_IsArray(users)) {
        cfg->auth.users_count = (size_t)cJSON_GetArraySize(users);
        cfg->auth.users = (SrvUser *)calloc(cfg->auth.users_count, sizeof(SrvUser));
        size_t i = 0;
        const cJSON *u;
        cJSON_ArrayForEach(u, users) {
            if (cJSON_IsObject(u)) {
                cfg->auth.users[i].user = json_string_dup(u, "user", "");
                cfg->auth.users[i].role = json_string_dup_or_null(u, "role");
                load_write_tags(u, &cfg->auth.users[i]);
                const cJSON *env = cJSON_GetObjectItemCaseSensitive(u, "password_env");
                if (cJSON_IsString(env)) {
                    const char *val = getenv(env->valuestring);
                    if (!val || !*val) {
                        fprintf(stderr, "srv_config: user '%s': environment variable %s (password_env) is not set\n",
                                cfg->auth.users[i].user, env->valuestring);
                        cfg->auth.users_count = i + 1;
                        return -1;
                    }
                    cfg->auth.users[i].password = dup_or_null(val);
                } else {
                    cfg->auth.users[i].password = json_string_dup(u, "password", "");
                }
                i++;
            }
        }
        cfg->auth.users_count = i;
    }
    return 0;
}

static void load_limits(const cJSON *root, SrvConfig *cfg) {
    const cJSON *l = cJSON_GetObjectItemCaseSensitive(root, "limits");
    if (!cJSON_IsObject(l)) return;
    cfg->limits.max_sessions = json_int(l, "max_sessions", cfg->limits.max_sessions);
    cfg->limits.max_subscriptions = json_int(l, "max_subscriptions", cfg->limits.max_subscriptions);
    cfg->limits.max_secure_channels = json_int(l, "max_secure_channels", cfg->limits.max_secure_channels);
}

static void load_discovery(const cJSON *root, SrvConfig *cfg) {
    const cJSON *d = cJSON_GetObjectItemCaseSensitive(root, "discovery");
    if (!cJSON_IsObject(d)) return;
    char *v = json_string_dup_or_null(d, "lds_url");
    if (v) { free(cfg->discovery.lds_url); cfg->discovery.lds_url = v; }
    cfg->discovery.mdns_enabled = json_bool(d, "mdns_enabled", cfg->discovery.mdns_enabled);
    v = json_string_dup_or_null(d, "mdns_server_name");
    if (v) { free(cfg->discovery.mdns_server_name); cfg->discovery.mdns_server_name = v; }
}

static void load_pubsub(const cJSON *root, SrvConfig *cfg) {
    const cJSON *p = cJSON_GetObjectItemCaseSensitive(root, "pubsub");
    if (!cJSON_IsObject(p)) return;
    cfg->pubsub.enabled = json_bool(p, "enabled", cfg->pubsub.enabled);
    char *v = json_string_dup_or_null(p, "transport");
    if (v) { free(cfg->pubsub.transport); cfg->pubsub.transport = v; }
    v = json_string_dup_or_null(p, "broker_url");
    if (v) { free(cfg->pubsub.broker_url); cfg->pubsub.broker_url = v; }
    cfg->pubsub.publisher_id = json_int(p, "publisher_id", cfg->pubsub.publisher_id);

    const cJSON *topics = cJSON_GetObjectItemCaseSensitive(p, "topics");
    if (cJSON_IsArray(topics)) {
        cfg->pubsub.topics_count = (size_t)cJSON_GetArraySize(topics);
        cfg->pubsub.topics = (SrvPubsubTopic *)calloc(cfg->pubsub.topics_count, sizeof(SrvPubsubTopic));
        size_t i = 0;
        const cJSON *t;
        cJSON_ArrayForEach(t, topics) {
            if (cJSON_IsObject(t)) {
                cfg->pubsub.topics[i].name = json_string_dup(t, "name", "");
                cfg->pubsub.topics[i].node_id = json_string_dup(t, "node_id", "");
                cfg->pubsub.topics[i].interval_ms = json_int(t, "interval_ms", 1000);
                i++;
            }
        }
        cfg->pubsub.topics_count = i;
    }
}

static void load_simulators(const cJSON *root, SrvConfig *cfg) {
    const cJSON *sims = cJSON_GetObjectItemCaseSensitive(root, "simulators");
    if (!cJSON_IsArray(sims)) return;
    cfg->simulators_count = (size_t)cJSON_GetArraySize(sims);
    cfg->simulators = (SrvSimulator *)calloc(cfg->simulators_count, sizeof(SrvSimulator));
    size_t i = 0;
    const cJSON *s;
    cJSON_ArrayForEach(s, sims) {
        if (!cJSON_IsObject(s)) continue;
        cfg->simulators[i].name = json_string_dup(s, "name", "Variable");
        const cJSON *t = cJSON_GetObjectItemCaseSensitive(s, "type");
        cfg->simulators[i].type = parse_sim_type(cJSON_IsString(t) ? t->valuestring : "constant");
        cfg->simulators[i].interval_ms = json_int(s, "interval_ms", 500);
        cfg->simulators[i].min = json_double(s, "min", 0.0);
        cfg->simulators[i].max = json_double(s, "max", 100.0);
        cfg->simulators[i].period_ms = json_int(s, "period_ms", 10000);
        cfg->simulators[i].folder = json_string_dup_or_null(s, "folder");
        cfg->simulators[i].node_id = json_string_dup_or_null(s, "node_id");
        cfg->simulators[i].datatype = json_string_dup_or_null(s, "datatype");
        cfg->simulators[i].description = json_string_dup_or_null(s, "description");
        i++;
    }
    cfg->simulators_count = i;
}

static void load_nodesets(const cJSON *root, SrvConfig *cfg) {
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "nodeset_files");
    if (!cJSON_IsArray(arr)) return;
    cfg->nodeset_files_count = (size_t)cJSON_GetArraySize(arr);
    cfg->nodeset_files = (char **)calloc(cfg->nodeset_files_count, sizeof(char *));
    size_t i = 0;
    const cJSON *f;
    cJSON_ArrayForEach(f, arr) {
        if (cJSON_IsString(f) && f->valuestring) {
            cfg->nodeset_files[i++] = dup_or_null(f->valuestring);
        }
    }
    cfg->nodeset_files_count = i;
}

static char *read_file(const char *path, long *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long len = ftell(fp);
    if (len < 0) { fclose(fp); return NULL; }
    rewind(fp);
    char *buf = (char *)malloc((size_t)len + 1);
    if (!buf) { fclose(fp); return NULL; }
    size_t got = fread(buf, 1, (size_t)len, fp);
    fclose(fp);
    buf[got] = '\0';
    if (out_len) *out_len = (long)got;
    return buf;
}

int srv_config_load(const char *path, SrvConfig *out) {
    if (!path) {
        srv_config_set_defaults(out);
        return 0;
    }
    long len = 0;
    char *text = read_file(path, &len);
    if (!text) {
        srv_config_set_defaults(out);
        fprintf(stderr, "srv_config: cannot read %s: %s\n", path, strerror(errno));
        return -1;
    }
    cJSON *root = cJSON_ParseWithLength(text, (size_t)len);
    free(text);
    if (!root) {
        srv_config_set_defaults(out);
        fprintf(stderr, "srv_config: JSON parse error near: %s\n", cJSON_GetErrorPtr() ? cJSON_GetErrorPtr() : "?");
        return -1;
    }
    int rc = srv_config_from_json(root, out);
    cJSON_Delete(root);
    return rc;
}

int srv_config_from_json(const cJSON *root, SrvConfig *out) {
    srv_config_set_defaults(out);
    out->raw = cJSON_Duplicate(root, true);

    const cJSON *ep = cJSON_GetObjectItemCaseSensitive(root, "endpoint");
    if (cJSON_IsObject(ep)) {
        char *v;
        if ((v = json_string_dup_or_null(ep, "host"))) { free(out->endpoint.host); out->endpoint.host = v; }
        out->endpoint.port = json_int(ep, "port", out->endpoint.port);
        if ((v = json_string_dup_or_null(ep, "app_uri"))) { free(out->endpoint.app_uri); out->endpoint.app_uri = v; }
        if ((v = json_string_dup_or_null(ep, "app_name"))) { free(out->endpoint.app_name); out->endpoint.app_name = v; }
        if ((v = json_string_dup_or_null(ep, "product_uri"))) { free(out->endpoint.product_uri); out->endpoint.product_uri = v; }
    }

    load_security(root, out);
    if (load_auth(root, out) != 0) return -1;
    load_limits(root, out);
    load_discovery(root, out);
    load_pubsub(root, out);

    const cJSON *hist = cJSON_GetObjectItemCaseSensitive(root, "historizing");
    if (cJSON_IsObject(hist)) {
        out->historizing.enabled = json_bool(hist, "enabled", out->historizing.enabled);
        out->historizing.max_values_per_node = json_int(hist, "max_values_per_node", out->historizing.max_values_per_node);
        out->historizing.initial_node_capacity =
            json_int(hist, "initial_node_capacity", out->historizing.initial_node_capacity);
        out->historizing.gathering_capacity = json_int(hist, "gathering_capacity", out->historizing.gathering_capacity);
    }
    const cJSON *diag = cJSON_GetObjectItemCaseSensitive(root, "diagnostics");
    if (cJSON_IsObject(diag)) {
        out->diagnostics.enabled = json_bool(diag, "enabled", out->diagnostics.enabled);
    }
    const cJSON *demo = cJSON_GetObjectItemCaseSensitive(root, "demo");
    if (cJSON_IsObject(demo)) {
        out->demo.enabled = json_bool(demo, "enabled", out->demo.enabled);
        out->demo.methods = json_bool(demo, "methods", out->demo.methods);
        out->demo.events = json_bool(demo, "events", out->demo.events);
    }

    const cJSON *hubc = cJSON_GetObjectItemCaseSensitive(root, "hub");
    if (cJSON_IsObject(hubc)) {
        out->hub_method_timeout_ms = json_int(hubc, "method_timeout_ms", out->hub_method_timeout_ms);
    }

    load_simulators(root, out);
    load_nodesets(root, out);

    const cJSON *log = cJSON_GetObjectItemCaseSensitive(root, "log");
    if (cJSON_IsObject(log)) {
        char *v = json_string_dup_or_null(log, "level");
        if (v) { free(out->log.level); out->log.level = v; }
        v = json_string_dup_or_null(log, "format");
        if (v) { free(out->log.format); out->log.format = v; }
    }
    return 0;
}

void srv_config_free(SrvConfig *cfg) {
    if (!cfg) return;
    free(cfg->endpoint.host);
    free(cfg->endpoint.app_uri);
    free(cfg->endpoint.app_name);
    free(cfg->endpoint.product_uri);

    for (size_t i = 0; i < cfg->security.policies_count; i++) free(cfg->security.policies[i]);
    free(cfg->security.policies);
    free(cfg->security.cert_file);
    free(cfg->security.key_file);
    free(cfg->security.trust_list_dir);
    free(cfg->security.issuer_list_dir);
    free(cfg->security.revocation_list_dir);

    for (size_t i = 0; i < cfg->auth.users_count; i++) {
        free(cfg->auth.users[i].user);
        free(cfg->auth.users[i].password);
        free(cfg->auth.users[i].role);
        for (size_t k = 0; k < cfg->auth.users[i].write_tags_count; k++) free(cfg->auth.users[i].write_tags[k]);
        free(cfg->auth.users[i].write_tags);
    }
    free(cfg->auth.users);

    free(cfg->discovery.lds_url);
    free(cfg->discovery.mdns_server_name);

    free(cfg->pubsub.transport);
    free(cfg->pubsub.broker_url);
    for (size_t i = 0; i < cfg->pubsub.topics_count; i++) {
        free(cfg->pubsub.topics[i].name);
        free(cfg->pubsub.topics[i].node_id);
    }
    free(cfg->pubsub.topics);

    for (size_t i = 0; i < cfg->simulators_count; i++) {
        free(cfg->simulators[i].name);
        free(cfg->simulators[i].folder);
        free(cfg->simulators[i].node_id);
        free(cfg->simulators[i].datatype);
        free(cfg->simulators[i].description);
    }
    free(cfg->simulators);

    for (size_t i = 0; i < cfg->nodeset_files_count; i++) free(cfg->nodeset_files[i]);
    free(cfg->nodeset_files);

    free(cfg->log.level);
    free(cfg->log.format);
    cJSON_Delete(cfg->raw);

    memset(cfg, 0, sizeof(*cfg));
}
