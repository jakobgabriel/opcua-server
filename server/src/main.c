#define _GNU_SOURCE
#include "srv_config.h"
#include "srv_log.h"
#include "srv_security.h"
#include "srv_settings.h"
#include "srv_cert.h"
#include "srv_hub_access.h"
#include "srv_demo_nodes.h"
#include "srv_demo_methods.h"
#include "srv_script.h"
#include "srv_demo_events.h"
#include "srv_simulators.h"
#include "srv_nodeset_loader.h"
#include "gw/gw_device_tags.h"
#include "srv_write_rights.h"
#include "gw_nodesets.h"
#include "srv_pubsub.h"
#include "srv_historizing.h"

#include <open62541/server.h>
#include <open62541/server_config_default.h>
#include <open62541/types.h>

#include "gw.h"
#include "gw_cfgsrc.h"
#include "gw_config.h"
#include "gw_util.h"

#include <getopt.h>
#include <pthread.h>
#include <unistd.h>
#include <signal.h>
#include <stdio.h>
#include <errno.h>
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
        "Usage: %s [options]\n"
        "\n"
        "  -c, --config PATH      config file; repeat to layer files (later ones win)\n"
        "  -d, --config-dir DIR   merge every *.json in DIR, in name order ($OPCUA_CONFIG_DIR)\n"
        "  -s, --set PATH=VALUE   override one value, e.g. --set endpoint.port=4841\n"
        "                         (VALUE is JSON when it parses, else a string)\n"
        "      --print-config     print the effective config (secrets masked) and exit\n"
        "      --validate PATH    validate PATH, layered like --config, and exit\n"
        "  -v, --version          print the version\n"
        "  -h, --help             this help\n"
        "\n"
        "Sources, lowest precedence first: --config files (else $OPCUA_CONFIG, else\n"
        "/etc/opcua-server/config.json if present), the config directory, OPCUA__<path>\n"
        "environment variables (path segments separated by __), --set. Strings may use\n"
        "${VAR} and ${VAR:-default}.\n",
        prog);
}

/* Build, validate and return the effective document; prints the errors. */
static cJSON *effective_config(gw_cfgsrc *src) {
    gw_err err = {0};
    cJSON *doc = gw_cfgsrc_build(src, &err);
    if (!doc) {
        fprintf(stderr, "config: %s\n", err.message ? err.message : "cannot load");
        gw_err_clear(&err);
        return NULL;
    }
    cJSON *errors = gw_config_validate(doc);
    const cJSON *e;
    cJSON_ArrayForEach(e, errors) {
        const char *ptr = gw_json_str(e, "pointer", "");
        fprintf(stderr, "config error at %s: %s\n", *ptr ? ptr : "/", gw_json_str(e, "message", ""));
    }
    int n = cJSON_GetArraySize(errors);
    cJSON_Delete(errors);
    if (n) {
        cJSON_Delete(doc);
        return NULL;
    }
    return doc;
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

/* The gateway's builtin "local" connector reaches this server over the most
 * secure endpoint it offers: with a secure policy, an in-memory client
 * certificate and SignAndEncrypt (else Sign). Returns false when only the None
 * endpoint is available. */
typedef struct {
    const char *policy, *mode;
    UA_ByteString cert, key;
} local_security;

static bool choose_local_security(const SrvConfig *cfg, local_security *ls) {
    static const char *const prefer[] = {"Basic256Sha256", "Aes256_Sha256_RsaPss", "Aes128_Sha256_RsaOaep",
                                         "Basic256", "Basic128Rsa15", NULL};
    unsigned modes = srv_security_modes(cfg);
    if (!(modes & (SRV_MODE_SIGN | SRV_MODE_SIGNANDENCRYPT))) return false;
    for (const char *const *p = prefer; *p && !ls->policy; p++)
        for (size_t i = 0; i < cfg->security.policies_count; i++)
            if (!strcmp(cfg->security.policies[i], *p)) ls->policy = *p;
    if (!ls->policy) return false;
    ls->mode = (modes & SRV_MODE_SIGNANDENCRYPT) ? "SignAndEncrypt" : "Sign";
    const char *san[] = {"URI:urn:opcua-server:gateway"};
    char err[256];
    if (srv_cert_generate("CN=opcua-server gateway,O=opcua-server", san, 1, 2048, 3650, &ls->cert, &ls->key, err,
                          sizeof err) != 0) {
        srv_printf("gateway: cannot create the local client certificate: %s\n", err);
        ls->policy = NULL;
        return false;
    }
    return true;
}

int main(int argc, char **argv) {
    gw_cfgsrc src = {0};
    const char *validate_path = NULL;
    bool print_config = false;

    enum { OPT_PRINT = 1000, OPT_VALIDATE };
    static struct option opts[] = {
        {"config",       required_argument, 0, 'c'},
        {"config-dir",   required_argument, 0, 'd'},
        {"set",          required_argument, 0, 's'},
        {"print-config", no_argument,       0, OPT_PRINT},
        {"validate",     required_argument, 0, OPT_VALIDATE},
        {"version",      no_argument,       0, 'v'},
        {"help",         no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    int idx = 0;
    int c;
    while ((c = getopt_long(argc, argv, "c:d:s:vh", opts, &idx)) != -1) {
        switch (c) {
            case 'c': gw_strv_push(&src.files, optarg); break;
            case 'd': src.dir = optarg; break;
            case 's': gw_strv_push(&src.sets, optarg); break;
            case OPT_PRINT: print_config = true; break;
            case OPT_VALIDATE: validate_path = optarg; break;
            case 'v': printf("opcua-server %s\n", OPCUA_SERVER_VERSION); return 0;
            case 'h': usage(argv[0]); return 0;
            default:  usage(argv[0]); return 2;
        }
    }
    if (optind < argc) {
        fprintf(stderr, "unexpected argument: %s\n", argv[optind]);
        usage(argv[0]);
        return 2;
    }

    extern char **environ;
    src.env = environ;
    if (!src.dir) {
        const char *d = getenv("OPCUA_CONFIG_DIR");
        if (d && *d) src.dir = d;
    }
    if (validate_path) {
        gw_strv_free(&src.files);
        gw_strv_push(&src.files, validate_path);
        src.files_required = true;
    } else if (src.files.n) {
        src.files_required = true;
    } else {
        const char *env = getenv("OPCUA_CONFIG");
        src.files_required = env && *env;
        gw_strv_push(&src.files, src.files_required ? env : "/etc/opcua-server/config.json");
    }

    if (validate_path || print_config) {
        cJSON *doc = effective_config(&src);
        int rc = doc ? 0 : 1;
        if (doc && print_config) {
            cJSON *m = gw_cfg_masked(doc);
            char *out = cJSON_Print(m);
            printf("%s\n", out);
            free(out);
            cJSON_Delete(m);
        } else if (doc) {
            printf("%s: valid\n", validate_path);
        }
        cJSON_Delete(doc);
        gw_strv_free(&src.files);
        gw_strv_free(&src.sets);
        return rc;
    }

    signal(SIGINT, sig_stop);
    signal(SIGTERM, sig_stop);
    /* Threads created from here on (gateway, connectors, OPC UA clients) inherit a
     * mask without SIGINT/SIGTERM: only the main loop below is interrupted (see the
     * errno note there). */
    sigset_t stop_signals;
    sigemptyset(&stop_signals);
    sigaddset(&stop_signals, SIGINT);
    sigaddset(&stop_signals, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &stop_signals, NULL);

    /* The effective configuration is validated as a whole; an invalid one stops the server. */
    cJSON *doc = effective_config(&src);
    gw_strv_free(&src.sets);
    if (!doc) {
        gw_strv_free(&src.files);
        return 1;
    }
    char *config_path = gw_strdup(src.files.v[src.files.n - 1]);
    char *config_paths = gw_join(&src.files, ",");
    const char *config_dir = src.dir;
    gw_strv_free(&src.files);

    SrvConfig cfg;
    if (srv_config_from_json(doc, &cfg) != 0) {
        /* Never fall back to defaults: they allow anonymous access, which a
         * secure config that failed to load must not turn into. */
        fprintf(stderr, "config load failed\n");
        free(config_paths);
        srv_config_free(&cfg);
        cJSON_Delete(doc);
        free(config_path);
        return 1;
    }
    srv_log_configure(&cfg.log);
    srv_printf("opcua-server " OPCUA_SERVER_VERSION " starting; config=%s%s%s\n", config_paths,
               config_dir ? " dir=" : "", config_dir ? config_dir : "");
    free(config_paths);

    /* The logger goes in first, so the event loop and every plugin log through it. */
    UA_ServerConfig initial;
    memset(&initial, 0, sizeof initial);
    initial.logging = srv_log_new(&cfg.log);
    UA_ServerConfig_setMinimalCustomBuffer(&initial, (UA_UInt16)cfg.endpoint.port, NULL, 0, 0);
    UA_Server *server = UA_Server_newWithConfig(&initial);
    if (!server) {
        srv_printf("cannot create the OPC UA server\n");
        srv_config_free(&cfg);
        return 1;
    }
    UA_ServerConfig *uacfg = UA_Server_getConfig(server);
    apply_app_description(uacfg, &cfg.endpoint);
    apply_limits(uacfg, &cfg.limits);
    srv_settings_apply(uacfg, &cfg);
    apply_discovery(uacfg, &cfg.discovery);
    apply_diagnostics(uacfg, &cfg.diagnostics);

    /* The gateway's builtin "local" connector is an OPC UA client of this
     * server. It logs in as an internal hub-role user whose random password
     * exists only in this process. */
    bool hub_enabled = cJSON_IsObject(cJSON_GetObjectItem(doc, "hub")) &&
                       gw_json_bool(cJSON_GetObjectItem(doc, "hub"), "enabled", true);
    char *local_password = NULL;
    local_security local_sec = {0};
    if (hub_enabled) {
        uint8_t rnd[16];
        FILE *ur = fopen("/dev/urandom", "rb");
        if (!ur || fread(rnd, 1, sizeof rnd, ur) != sizeof rnd) {
            srv_printf("cannot read /dev/urandom\n");
            return 1;
        }
        fclose(ur);
        local_password = malloc(33);
        for (int i = 0; i < 16; i++) sprintf(local_password + 2 * i, "%02x", rnd[i]);
        cfg.auth.users = realloc(cfg.auth.users, (cfg.auth.users_count + 1) * sizeof *cfg.auth.users);
        cfg.auth.users[cfg.auth.users_count++] =
            (SrvUser){strdup(GW_LOCAL_USER), strdup(local_password), strdup("hub")};
        if (!choose_local_security(&cfg, &local_sec)) {
            /* With only the None endpoint a password can be sent in the clear;
             * the local connection never leaves the host. */
            uacfg->allowNonePolicyPassword = true;
        }
    }

    if (srv_security_apply(server, uacfg, &cfg, local_sec.policy ? &local_sec.cert : NULL) != 0) {
        srv_printf("security setup failed\n");
        UA_Server_delete(server);
        srv_config_free(&cfg);
        return 1;
    }

    UA_UInt16 ns_idx = 0;
    UA_NodeId demo_folder;
    UA_NodeId_init(&demo_folder);
    if (srv_demo_nodes_init(server, &ns_idx, &demo_folder, cfg.demo.enabled) != UA_STATUSCODE_GOOD) {
        srv_printf("demo nodes init failed\n");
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
                gw->local_url = srv_settings_local_url(&cfg);
                if (local_sec.policy) {
                    gw->local_policy = strdup(local_sec.policy);
                    gw->local_mode = strdup(local_sec.mode);
                    char *c64 = gw_base64_encode(local_sec.cert.data, local_sec.cert.length, false);
                    char *k64 = gw_base64_encode(local_sec.key.data, local_sec.key.length, false);
                    gw->local_cert = gw_printf("base64:%s", c64);
                    gw->local_key = gw_printf("base64:%s", k64);
                    free(c64);
                    free(k64);
                }
                gw->local_user = strdup(GW_LOCAL_USER);
                srv_write_rights_refuse_by(gw_device_tags_refused, gw);
                gw->local_password = local_password;
                local_password = NULL;
            }
            if (!gw) {
                srv_printf("gateway: %s\n", err.message ? err.message : "cannot start");
                gw_err_clear(&err);
            }
        } else {
            UA_Server_addNamespace(server, SRV_HUB_NS_URI);
        }
        cJSON_Delete(doc);
        doc = NULL;
        free(local_password);
        UA_ByteString_clear(&local_sec.cert);
        UA_ByteString_clear(&local_sec.key);
    }

    if (srv_script_add(server, &cfg) != UA_STATUSCODE_GOOD) srv_printf("cannot add the method ExecuteScript\n");
    if (cfg.demo.enabled && cfg.demo.methods) srv_demo_methods_add(server, ns_idx, &demo_folder);
    if (cfg.demo.enabled && cfg.demo.events) srv_demo_events_start(server);

    /* config nodesets load before startup; the gateway lists them next to the
     * ones uploaded through /api/v1/nodesets */
    for (size_t i = 0; i < cfg.nodeset_files_count; i++) {
        if (!cfg.nodeset_files[i]) continue;
        UA_StatusCode nrc = srv_nodeset_loader_load(server, cfg.nodeset_files[i]);
        if (gw) gw_nodesets_note_config(gw, cfg.nodeset_files[i], nrc);
    }

    srv_simulators_start(server, ns_idx, cfg.simulators, cfg.simulators_count);

    srv_historizing_apply(server, &cfg.historizing);
    srv_pubsub_apply(server, &cfg.pubsub);

    for (size_t i = 0; i < uacfg->serverUrlsSize; i++)
        srv_printf("Listening on %.*s (%zu endpoints)\n", (int)uacfg->serverUrls[i].length,
                (const char *)uacfg->serverUrls[i].data, uacfg->endpointsSize);

    UA_StatusCode rc = UA_Server_run_startup(server);
    if (rc != UA_STATUSCODE_GOOD) {
        srv_printf("Server_run_startup failed: 0x%08x\n", (unsigned)rc);
        UA_Server_delete(server);
        srv_config_free(&cfg);
        return 1;
    }

    if (gw) {
        gw_err err = {0};
        if (!gw_start(gw, &err)) {
            srv_printf("gateway: %s\n", err.message ? err.message : "cannot start");
            if (err.errors) {
                char *s = gw_json_print(err.errors);
                srv_printf("  %s\n", s);
                free(s);
            }
            gw_err_clear(&err);
            g_running = false;
        }
    }

    srv_settings_lds_start(server, &cfg);
    pthread_sigmask(SIG_UNBLOCK, &stop_signals, NULL);

    /* errno is cleared before every iteration: open62541 1.4 reads errno after a
     * recv() that returned 0 (peer closed), and a stale EINTR from the signal
     * that ended the loop makes it retry that connection forever, so
     * UA_Server_run_shutdown never finishes. */
    while (g_running) {
        errno = 0;
        UA_Server_run_iterate(server, true);
    }

    /* shutdown_delay_ms: keep serving so clients can notice the shutdown */
    if (uacfg->shutdownDelay > 0) {
        srv_printf("shutting down in %.0f ms\n", uacfg->shutdownDelay);
        UA_DateTime until = UA_DateTime_nowMonotonic() + (UA_DateTime)(uacfg->shutdownDelay * UA_DATETIME_MSEC);
        while (UA_DateTime_nowMonotonic() < until) errno = 0, UA_Server_run_iterate(server, true);
    }
    srv_settings_lds_stop(server, &cfg);

    if (gw) {
        /* The server keeps serving while the gateway stops: its "local"
         * connector closes its session against this very server. */
        pthread_t stopper;
        stop_arg sa = {gw, false};
        if (pthread_create(&stopper, NULL, stop_gateway, &sa) == 0) {
            while (!__atomic_load_n(&sa.done, __ATOMIC_ACQUIRE)) errno = 0, UA_Server_run_iterate(server, false), usleep(5000);
            pthread_join(stopper, NULL);
        } else {
            gw_stop(gw);
        }
    }
    srv_simulators_stop(server);
    errno = 0;
    UA_Server_run_shutdown(server);
    srv_write_rights_refuse_by(NULL, NULL);
    gw_free(gw);
    UA_Server_delete(server);
    srv_script_clear();
    srv_config_free(&cfg);
    free(config_path);
    srv_printf("opcua-server stopped\n");
    return 0;
}
