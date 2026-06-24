#ifndef RAMP_CONFIG_H
#define RAMP_CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    char *host;
    int port;
    char *app_uri;
    char *app_name;
    char *product_uri;
} RampEndpoint;

typedef struct {
    char **policies;
    size_t policies_count;
    char *cert_file;
    char *key_file;
    char *trust_list_dir;
    char *issuer_list_dir;
    char *revocation_list_dir;
} RampSecurity;

typedef struct {
    char *user;
    char *password;
} RampUser;

typedef struct {
    bool anonymous;
    RampUser *users;
    size_t users_count;
    bool x509;
} RampAuth;

typedef struct {
    int max_sessions;
    int max_subscriptions;
    int max_secure_channels;
} RampLimits;

typedef struct {
    char *lds_url;
    bool mdns_enabled;
    char *mdns_server_name;
} RampDiscovery;

typedef struct {
    char *name;
    char *node_id;
    int interval_ms;
} RampPubsubTopic;

typedef struct {
    bool enabled;
    char *transport;
    char *broker_url;
    int publisher_id;
    RampPubsubTopic *topics;
    size_t topics_count;
} RampPubsub;

typedef struct {
    bool enabled;
    int max_values_per_node;
} RampHistorizing;

typedef struct {
    bool enabled;
} RampDiagnostics;

typedef struct {
    bool methods;
    bool events;
} RampDemo;

typedef enum {
    RAMP_SIM_SINE = 0,
    RAMP_SIM_RAMP,
    RAMP_SIM_COUNTER,
    RAMP_SIM_RANDOM,
    RAMP_SIM_CONSTANT
} RampSimType;

typedef struct {
    char *name;
    RampSimType type;
    int interval_ms;
    double min;
    double max;
    int period_ms;
} RampSimulator;

typedef enum {
    RAMP_METHOD_WRITE_NODE = 0,
    RAMP_METHOD_SET_CONSTANT,
    RAMP_METHOD_ECHO,
    RAMP_METHOD_ADD
} RampMethodType;

typedef struct {
    char          *name;
    RampMethodType type;
    char          *target;     /* node-id string, may be NULL */
    char          *data_type;  /* "Double","String","Int32",... may be NULL */
    double         value;      /* for set_constant */
    char          *description;
} RampMethod;

typedef struct {
    char *level;
} RampLog;

typedef struct {
    RampEndpoint endpoint;
    RampSecurity security;
    RampAuth auth;
    RampLimits limits;
    RampDiscovery discovery;
    RampPubsub pubsub;
    RampHistorizing historizing;
    RampDiagnostics diagnostics;
    RampDemo demo;
    RampSimulator *simulators;
    size_t simulators_count;
    RampMethod *methods;
    size_t methods_count;
    char **nodeset_files;
    size_t nodeset_files_count;
    RampLog log;
} RampConfig;

int ramp_config_load(const char *path, RampConfig *out);
void ramp_config_free(RampConfig *cfg);
void ramp_config_set_defaults(RampConfig *cfg);

#endif
