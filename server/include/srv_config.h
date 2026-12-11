#ifndef SRV_CONFIG_H
#define SRV_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char *host;
    int port;
    char *app_uri;
    char *app_name;
    char *product_uri;
} SrvEndpoint;

typedef struct {
    char **policies;
    size_t policies_count;
    char *cert_file;
    char *key_file;
    char *trust_list_dir;
    char *issuer_list_dir;
    char *revocation_list_dir;
} SrvSecurity;

typedef struct {
    char *user;
    char *password;
    char *role;              /* NULL or "hub" */
} SrvUser;

typedef struct {
    bool anonymous;
    SrvUser *users;
    size_t users_count;
    bool x509;
    bool allow_node_management_all;
} SrvAuth;

typedef struct {
    int max_sessions;
    int max_subscriptions;
    int max_secure_channels;
} SrvLimits;

typedef struct {
    char *lds_url;
    bool mdns_enabled;
    char *mdns_server_name;
} SrvDiscovery;

typedef struct {
    char *name;
    char *node_id;
    int interval_ms;
} SrvPubsubTopic;

typedef struct {
    bool enabled;
    char *transport;
    char *broker_url;
    int publisher_id;
    SrvPubsubTopic *topics;
    size_t topics_count;
} SrvPubsub;

typedef struct {
    bool enabled;
    int max_values_per_node;
} SrvHistorizing;

typedef struct {
    bool enabled;
} SrvDiagnostics;

typedef struct {
    bool methods;
    bool events;
} SrvDemo;

typedef enum {
    SRV_SIM_SINE = 0,
    SRV_SIM_RAMP,
    SRV_SIM_COUNTER,
    SRV_SIM_RANDOM,
    SRV_SIM_CONSTANT
} SrvSimType;

typedef struct {
    char *name;
    SrvSimType type;
    int interval_ms;
    double min;
    double max;
    int period_ms;
} SrvSimulator;

typedef struct {
    char *level;
} SrvLog;

typedef struct {
    SrvEndpoint endpoint;
    SrvSecurity security;
    SrvAuth auth;
    SrvLimits limits;
    SrvDiscovery discovery;
    SrvPubsub pubsub;
    SrvHistorizing historizing;
    SrvDiagnostics diagnostics;
    SrvDemo demo;
    int hub_method_timeout_ms; /* hub.method_timeout_ms: pending hub method calls answer BadTimeout after it */
    SrvSimulator *simulators;
    size_t simulators_count;
    char **nodeset_files;
    size_t nodeset_files_count;
    SrvLog log;
} SrvConfig;

int srv_config_load(const char *path, SrvConfig *out);
void srv_config_free(SrvConfig *cfg);
void srv_config_set_defaults(SrvConfig *cfg);

#endif
