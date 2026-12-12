#define _GNU_SOURCE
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

#include <open62541/server.h>
#include <open62541/server_config_default.h>
#include <open62541/types.h>

#include "gw.h"
#include "gw_config.h"
#include "gw_util.h"

#include <getopt.h>
#include <pthread.h>
#include <unistd.h>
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
        "Usage: %s [--config PATH] [--validate PATH] [--version] [--help]\n"
        "\n"
        "  --validate PATH  check a config file against the schema (incl. connector\n"
        "                   configs) and print every error with its JSON pointer\n"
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

/* --validate: 0 when valid, 1 with one "pointer: message" line per error. */
static int validate_file(const char *path) {
    cJSON *doc = NULL;
    gw_err err = {0};
    if (!gw_config_load_file(path, &doc, &err)) {
        fprintf(stderr, "%s: %s\n", path, err.message);
        gw_err_clear(&err);
        return 1;
    }
    cJSON *errors = gw_config_validate(doc);
    int n = cJSON_GetArraySize(errors);
    const cJSON *e;
    cJSON_ArrayForEach(e, errors) {
        const char *ptr = gw_json_str(e, "pointer", "");
        printf("%s: %s\n", *ptr ? ptr : "/", gw_json_str(e, "message", ""));
    }
    if (!n) printf("%s: valid\n", path);
    cJSON_Delete(errors);
    cJSON_Delete(doc);
    return n ? 1 : 0;
}

typedef struct {
    gw_gateway *gw;
    bool done;
} stop_arg;

static void *stop_gateway(void *arg) {
    stop_arg *sa = arg;
    gw_stop(sa->gw);
    __atomic_store_n(&sa->done, true, __ATOMIC_RELEASE);
    return NULL;
}

int main(int argc, char **argv) {
    const char *cli_config = NULL;

    static struct option opts[] = {
        {"config",  required_argument, 0, 'c'},
        {"validate", required_argument, 0, 'V'},
        {"version", no_argument,       0, 'v'},
        {"help",    no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    int idx = 0;
    int c;
    while ((c = getopt_long(argc, argv, "c:vh", opts, &idx)) != -1) {
        switch (c) {
            case 'c': cli_config = optarg; break;
            case 'V': return validate_file(optarg);
            case 'v': printf("opcua-server %s\n", OPCUA_SERVER_VERSION); return 0;
            case 'h': usage(argv[0]); return 0;
            default:  usage(argv[0]); return 2;
        }
    }

    signal(SIGINT, sig_stop);
    signal(SIGTERM, sig_stop);

    const char *config_path = resolve_config_path(cli_config);
    fprintf(stderr, "opcua-server " OPCUA_SERVER_VERSION " starting; config=%s\n", config_path);

    /* The whole file is validated first; an invalid file stops the server. */
    cJSON *doc = NULL;
    {
        gw_err err = {0};
        FILE *probe = fopen(config_path, "rb");
        if (probe) {
            fclose(probe);
            if (!gw_config_load_file(config_path, &doc, &err)) {
                fprintf(stderr, "%s\n", err.message);
                return 1;
            }
            cJSON *errors = gw_config_validate(doc);
            const cJSON *e;
            cJSON_ArrayForEach(e, errors)
                fprintf(stderr, "config error at %s: %s\n", gw_json_str(e, "pointer", "/"), gw_json_str(e, "message", ""));
            int nerr = cJSON_GetArraySize(errors);
            cJSON_Delete(errors);
            if (nerr) {
                cJSON_Delete(doc);
                return 1;
            }
        }
    }

    SrvConfig cfg;
    if (srv_config_load(config_path, &cfg) != 0) {
        /* Never fall back to defaults: they allow anonymous access, which a
         * secure config that failed to load must not turn into. */
        fprintf(stderr, "config load failed\n");
        srv_config_free(&cfg);
        return 1;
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

    /* The gateway's builtin "local" connector is an OPC UA client of this
     * server. It logs in as an internal hub-role user whose random password
     * exists only in this process. */
    bool hub_enabled = doc && cJSON_IsObject(cJSON_GetObjectItem(doc, "hub")) &&
                       gw_json_bool(cJSON_GetObjectItem(doc, "hub"), "enabled", true);
    char *local_password = NULL;
    if (hub_enabled) {
        uint8_t rnd[16];
        FILE *ur = fopen("/dev/urandom", "rb");
        if (!ur || fread(rnd, 1, sizeof rnd, ur) != sizeof rnd) {
            fprintf(stderr, "cannot read /dev/urandom\n");
            return 1;
        }
        fclose(ur);
        local_password = malloc(33);
        for (int i = 0; i < 16; i++) sprintf(local_password + 2 * i, "%02x", rnd[i]);
        cfg.auth.users = realloc(cfg.auth.users, (cfg.auth.users_count + 1) * sizeof *cfg.auth.users);
        cfg.auth.users[cfg.auth.users_count++] =
            (SrvUser){strdup(GW_LOCAL_USER), strdup(local_password), strdup("hub")};
        bool secure = false;
        for (size_t i = 0; i < cfg.security.policies_count; i++)
            if (strcmp(cfg.security.policies[i], "None")) secure = true;
        /* With only the None policy a password can be sent in the clear; the
         * local connection never leaves the host. */
        if (!secure) uacfg->allowNonePolicyPassword = true;
    }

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

    /* The gateway (tags, connectors, routes, bridges, REST/WebSocket API) owns
     * namespace urn:opcua-server:hub, registered right after the demo namespace
     * so its index is stable. */
    gw_gateway *gw = NULL;
    {
        if (hub_enabled) {
            gw_err err = {0};
            gw = gw_create(server, doc, config_path, &err);
            doc = NULL;
            if (gw) {
                gw->local_url = gw_printf("opc.tcp://127.0.0.1:%d", cfg.endpoint.port);
                gw->local_user = strdup(GW_LOCAL_USER);
                gw->local_password = local_password;
                local_password = NULL;
            }
            if (!gw) {
                fprintf(stderr, "gateway: %s\n", err.message ? err.message : "cannot start");
                gw_err_clear(&err);
            }
        } else {
            UA_Server_addNamespace(server, SRV_HUB_NS_URI);
        }
        cJSON_Delete(doc);
        doc = NULL;
        free(local_password);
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

    if (gw) {
        gw_err err = {0};
        if (!gw_start(gw, &err)) {
            fprintf(stderr, "gateway: %s\n", err.message ? err.message : "cannot start");
            if (err.errors) {
                char *s = gw_json_print(err.errors);
                fprintf(stderr, "  %s\n", s);
                free(s);
            }
            gw_err_clear(&err);
            g_running = false;
        }
    }

    while (g_running) {
        UA_Server_run_iterate(server, true);
    }

    if (gw) {
        /* The server keeps serving while the gateway stops: its "local"
         * connector closes its session against this very server. */
        pthread_t stopper;
        stop_arg sa = {gw, false};
        if (pthread_create(&stopper, NULL, stop_gateway, &sa) == 0) {
            while (!__atomic_load_n(&sa.done, __ATOMIC_ACQUIRE)) UA_Server_run_iterate(server, false), usleep(5000);
            pthread_join(stopper, NULL);
        } else {
            gw_stop(gw);
        }
    }
    UA_Server_run_shutdown(server);
    gw_free(gw);
    UA_Server_delete(server);
    srv_config_free(&cfg);
    fprintf(stderr, "opcua-server stopped\n");
    return 0;
}
