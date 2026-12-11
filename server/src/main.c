#include "srv_config.h"
#include "srv_log.h"
#include "srv_security.h"
#include "srv_hub_access.h"
#include "srv_demo_nodes.h"
#include "srv_demo_methods.h"
#include "srv_demo_events.h"
#include "srv_simulators.h"
#include "srv_nodeset_loader.h"
#include "srv_pubsub.h"
#include "srv_historizing.h"
#include "srv_hub_methods.h"

#include <open62541/server.h>
#include <open62541/server_config_default.h>
#include <open62541/types.h>

#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define OPCUA_SERVER_VERSION "0.1.0"

static volatile UA_Boolean g_running = true;

static void sig_stop(int sig) {
    (void)sig;
    g_running = false;
}

static void usage(const char *prog) {
    fprintf(stderr,
        "OPC UA Server " OPCUA_SERVER_VERSION " (open62541-based)\n"
        "Usage: %s [--config PATH] [--version] [--help]\n"
        "\n"
        "Config path precedence: --config > $OPCUA_CONFIG > /etc/opcua-server/config.json\n",
        prog);
}

static const char *resolve_config_path(const char *cli_path) {
    if (cli_path) return cli_path;
    const char *env = getenv("OPCUA_CONFIG");
    if (env && *env) return env;
    return "/etc/opcua-server/config.json";
}

static void apply_app_description(UA_ServerConfig *cfg, const SrvEndpoint *ep) {
    UA_String_clear(&cfg->applicationDescription.applicationUri);
    cfg->applicationDescription.applicationUri = UA_STRING_ALLOC(ep->app_uri ? ep->app_uri : "");
    UA_String_clear(&cfg->applicationDescription.productUri);
    cfg->applicationDescription.productUri = UA_STRING_ALLOC(ep->product_uri ? ep->product_uri : "");
    UA_LocalizedText_clear(&cfg->applicationDescription.applicationName);
    cfg->applicationDescription.applicationName =
        UA_LOCALIZEDTEXT_ALLOC("en-US", ep->app_name ? ep->app_name : "OPC UA Server");
    cfg->applicationDescription.applicationType = UA_APPLICATIONTYPE_SERVER;

    UA_String_clear(&cfg->buildInfo.productUri);
    cfg->buildInfo.productUri = UA_STRING_ALLOC(ep->product_uri ? ep->product_uri : "");
    UA_String_clear(&cfg->buildInfo.manufacturerName);
    cfg->buildInfo.manufacturerName = UA_STRING_ALLOC("opcua-server");
    UA_String_clear(&cfg->buildInfo.productName);
    cfg->buildInfo.productName = UA_STRING_ALLOC(ep->app_name ? ep->app_name : "OPC UA Server");
    UA_String_clear(&cfg->buildInfo.softwareVersion);
    cfg->buildInfo.softwareVersion = UA_STRING_ALLOC(OPCUA_SERVER_VERSION);
}

static void apply_limits(UA_ServerConfig *cfg, const SrvLimits *lim) {
    if (lim->max_sessions > 0 && lim->max_sessions <= 65535) {
        cfg->maxSessions = (UA_UInt16)lim->max_sessions;
    }
    if (lim->max_subscriptions > 0) {
        cfg->maxSubscriptions = (UA_UInt32)lim->max_subscriptions;
        cfg->maxSubscriptionsPerSession = (UA_UInt32)lim->max_subscriptions;
    }
    if (lim->max_secure_channels > 0 && lim->max_secure_channels <= 65535) {
        cfg->maxSecureChannels = (UA_UInt16)lim->max_secure_channels;
    }
}

static void apply_discovery(UA_ServerConfig *cfg, const SrvDiscovery *d) {
#ifdef UA_ENABLE_DISCOVERY_MULTICAST
    cfg->mdnsEnabled = d->mdns_enabled;
    if (d->mdns_server_name) {
        UA_String_clear(&cfg->mdnsConfig.mdnsServerName);
        cfg->mdnsConfig.mdnsServerName = UA_STRING_ALLOC(d->mdns_server_name);
    }
#else
    (void)cfg;
    (void)d;
#endif
}

static void apply_diagnostics(UA_ServerConfig *cfg, const SrvDiagnostics *d) {
    (void)cfg;
    (void)d;
}

int main(int argc, char **argv) {
    const char *cli_config = NULL;

    static struct option opts[] = {
        {"config",  required_argument, 0, 'c'},
        {"version", no_argument,       0, 'v'},
        {"help",    no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    int idx = 0;
    int c;
    while ((c = getopt_long(argc, argv, "c:vh", opts, &idx)) != -1) {
        switch (c) {
            case 'c': cli_config = optarg; break;
            case 'v': printf("opcua-server %s\n", OPCUA_SERVER_VERSION); return 0;
            case 'h': usage(argv[0]); return 0;
            default:  usage(argv[0]); return 2;
        }
    }

    signal(SIGINT, sig_stop);
    signal(SIGTERM, sig_stop);

    const char *config_path = resolve_config_path(cli_config);
    fprintf(stderr, "opcua-server " OPCUA_SERVER_VERSION " starting; config=%s\n", config_path);

    SrvConfig cfg;
    if (srv_config_load(config_path, &cfg) != 0) {
        fprintf(stderr, "config load failed; using built-in defaults\n");
        srv_config_set_defaults(&cfg);
    }

    UA_Server *server = UA_Server_new();
    if (!server) {
        fprintf(stderr, "UA_Server_new() returned NULL\n");
        srv_config_free(&cfg);
        return 1;
    }
    UA_ServerConfig *uacfg = UA_Server_getConfig(server);

    UA_ServerConfig_setMinimalCustomBuffer(uacfg, (UA_UInt16)cfg.endpoint.port, NULL, 0, 0);

    srv_log_apply(uacfg, &cfg.log);
    apply_app_description(uacfg, &cfg.endpoint);
    apply_limits(uacfg, &cfg.limits);
    apply_discovery(uacfg, &cfg.discovery);
    apply_diagnostics(uacfg, &cfg.diagnostics);

    if (srv_security_apply(server, uacfg, &cfg.security, &cfg.auth, &cfg.endpoint) != 0) {
        fprintf(stderr, "security setup failed\n");
        UA_Server_delete(server);
        srv_config_free(&cfg);
        return 1;
    }

    UA_UInt16 ns_idx = 0;
    UA_NodeId demo_folder;
    UA_NodeId_init(&demo_folder);
    if (srv_demo_nodes_init(server, &ns_idx, &demo_folder) != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "demo nodes init failed\n");
    }

    /* Registered right after the demo namespace so its index is stable;
     * the hub service creates its nodes here. */
    UA_Server_addNamespace(server, SRV_HUB_NS_URI);
    if (srv_hub_methods_install(server, cfg.hub_method_timeout_ms) != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "hub methods setup failed\n");
    }

    if (cfg.demo.methods) srv_demo_methods_add(server, ns_idx, &demo_folder);
    if (cfg.demo.events) srv_demo_events_start(server);

    srv_nodeset_loader_load_all(server, cfg.nodeset_files, cfg.nodeset_files_count);

    srv_simulators_start(server, ns_idx, &demo_folder, cfg.simulators, cfg.simulators_count);

    srv_historizing_apply(server, &cfg.historizing);
    srv_pubsub_apply(server, &cfg.pubsub);

    fprintf(stderr, "Listening on opc.tcp://%s:%d (policies: %zu)\n",
            cfg.endpoint.host ? cfg.endpoint.host : "0.0.0.0",
            cfg.endpoint.port,
            cfg.security.policies_count);

    UA_StatusCode rc = UA_Server_run_startup(server);
    if (rc != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "Server_run_startup failed: 0x%08x\n", (unsigned)rc);
        UA_Server_delete(server);
        srv_config_free(&cfg);
        return 1;
    }

    while (g_running) {
        UA_Server_run_iterate(server, true);
    }

    UA_Server_run_shutdown(server);
    UA_Server_delete(server);
    srv_config_free(&cfg);
    fprintf(stderr, "opcua-server stopped\n");
    return 0;
}
