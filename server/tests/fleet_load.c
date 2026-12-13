#define _GNU_SOURCE
/* Load test of the central part of an edge fleet (ci/load-fleet.sh runs it).
 *
 * Against a running central server (registry, Sparkplug host connector, a sparkplug-to-opcua
 * bridge with name_template "{root}/{uns}/{metric}") and its MQTT broker:
 *   1. registers N edges with M points each (REST) and times it;
 *   2. connects N simulated edge nodes (one MQTT session each, NDEATH as will), publishes their
 *      NBIRTH and DBIRTH and waits until the bridge has placed every tag;
 *   3. publishes DDATA at R metric changes per second in total for S seconds;
 *   4. measures the central process (RSS, CPU), the changes the bridge delivered, the latency from
 *      publish to an OPC UA data change notification (probe edges whose value is the send time),
 *      and the time of a browse of the UNS root and of a machine folder;
 *   5. optionally runs one real edge (--edge-bin) whose PLC is a Modbus server of this tool, and
 *      measures its RSS and CPU.
 * Writes a JSON report (--json) and prints it.
 */
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <math.h>
#include <modbus.h>
#include <open62541/client.h>
#include <open62541/client_config_default.h>
#include <open62541/client_highlevel.h>
#include <open62541/client_subscriptions.h>
#include <open62541/plugin/log_stdout.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "gw_mqtt.h"
#include "gw_sp_codec.h"
#include "gw_util.h"

#define PROBES 4
#define GROUP "Load"
#define DEVICE "PLC"

static struct {
    const char *hub, *token, *broker, *opcua, *bridge, *prefix, *json, *host_id, *edge_bin, *workdir;
    int pid, edges, points, rate, seconds, batch, threads, edge_points, edge_port;
    bool keep;
} opt = {.hub = "http://127.0.0.1:8080", .broker = "mqtt://127.0.0.1:1883", .opcua = "opc.tcp://127.0.0.1:4840",
         .bridge = "uns", .prefix = "load", .host_id = "central", .workdir = "/tmp", .edges = 100, .points = 100,
         .rate = 10000, .seconds = 30, .threads = 2, .edge_points = 1000, .edge_port = 17000};

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static double wall_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

/* ------------------------------------------------------------------ process stats */

static double rss_mb(int pid) {
    char path[64], line[256];
    snprintf(path, sizeof path, "/proc/%d/status", pid);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    double kb = -1;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, "VmRSS:", 6)) kb = atof(line + 6);
    fclose(f);
    return kb / 1024.0;
}

static double cpu_s(int pid) { /* user + system seconds */
    char path[64], buf[2048];
    snprintf(path, sizeof path, "/proc/%d/stat", pid);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    char *p = strrchr(buf, ')'); /* the command name may hold spaces */
    if (!p) return -1;
    unsigned long ut = 0, st = 0;
    /* fields after ")": state(3) ... utime(14) stime(15) */
    if (sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &ut, &st) != 2) return -1;
    return (double)(ut + st) / (double)sysconf(_SC_CLK_TCK);
}

/* ------------------------------------------------------------------ REST */

static size_t on_body(char *p, size_t s, size_t n, void *ud) {
    gw_sb_addn((gw_sb *)ud, p, s * n);
    return s * n;
}

static CURL *curl;

static char *http(const char *method, const char *path, const char *body, long *code) {
    char *url = gw_printf("%s%s", opt.hub, path);
    gw_sb out = {0};
    struct curl_slist *h = NULL;
    char auth[300];
    if (opt.token) {
        snprintf(auth, sizeof auth, "Authorization: Bearer %s", opt.token);
        h = curl_slist_append(h, auth);
    }
    h = curl_slist_append(h, "Content-Type: application/json");
    curl_easy_reset(curl);
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    if (body) curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
    *code = 0;
    if (curl_easy_perform(curl) == CURLE_OK) curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, code);
    curl_slist_free_all(h);
    free(url);
    return gw_sb_take(&out);
}

static cJSON *http_json(const char *path) {
    long code;
    char *b = http("GET", path, NULL, &code);
    cJSON *j = code == 200 ? cJSON_Parse(b) : NULL;
    free(b);
    return j;
}

static double bridge_num(const char *key) {
    char path[200];
    snprintf(path, sizeof path, "/api/v1/bridges/%s", opt.bridge);
    cJSON *j = http_json(path);
    double v = gw_json_num(cJSON_GetObjectItem(j, "status"), key, gw_json_num(j, key, -1));
    cJSON_Delete(j);
    return v;
}

/* ------------------------------------------------------------------ edges */

typedef struct {
    char id[64], uns[160];
    int points;
    gw_mqtt *mq;
    bool owns_mq; /* edges share a session past 300 (libmosquitto's select() ends at fd 1024) */
    int seq;
    double *vals;
    int next; /* next alias - 1 */
} sim_edge;

static sim_edge *edges; /* opt.edges simulated, then PROBES probe edges */
static int n_all;

static char *edge_json(const sim_edge *e, const char *connector) {
    gw_sb sb = {0};
    gw_sb_addf(&sb, "{\"id\":\"%s\",\"uns_path\":\"%s\",\"group_id\":\"" GROUP "\",\"connector\":%s,\"points\":[", e->id, e->uns,
               connector);
    for (int i = 0; i < e->points; i++) gw_sb_addf(&sb, "%s{\"name\":\"p%d\",\"address\":\"hr/%d\"}", i ? "," : "", i, i);
    gw_sb_add(&sb, "]}");
    return gw_sb_take(&sb);
}

static bool register_edge(const sim_edge *e, const char *connector) {
    char *body = edge_json(e, connector);
    long code;
    char *r = http("POST", "/api/v1/edges", body, &code);
    if (code == 409) { /* left over from an earlier run */
        char path[120];
        snprintf(path, sizeof path, "/api/v1/edges/%s", e->id);
        free(r);
        r = http("PUT", path, body, &code);
    }
    if (code >= 300) fprintf(stderr, "fleet_load: registering %s: %ld %s\n", e->id, code, r ? r : "");
    free(r);
    free(body);
    return code > 0 && code < 300;
}

static void on_msg(void *ctx, const char *topic, const void *payload, int len, bool retain, const mosquitto_property *props) {
    (void)ctx, (void)topic, (void)payload, (void)len, (void)retain, (void)props;
}

static void on_lost(void *ctx, const char *reason) {
    fprintf(stderr, "fleet_load: edge %s lost its broker: %s\n", ((sim_edge *)ctx)->id, reason);
}

static void publish(sim_edge *e, const char *type, const gw_sp_out *m, size_t n, bool device) {
    size_t len;
    char *why = NULL;
    uint8_t *data = gw_sp_encode(m, n, e->seq, 0, &len, &why);
    e->seq = (e->seq + 1) % 256;
    if (!data) {
        fprintf(stderr, "fleet_load: encode: %s\n", why);
        free(why);
        return;
    }
    char *topic = gw_sp_topic_str(type, GROUP, e->id, device ? DEVICE : NULL);
    gw_err err = {0};
    if (!gw_mqtt_publish(e->mq, topic, data, (int)len, 0, false, NULL, &err)) gw_err_clear(&err);
    free(topic);
    free(data);
}

static int per_session = 1;

static bool connect_edge(sim_edge *e, sim_edge *prev) {
    cJSON *zero = cJSON_CreateNumber(0);
    if (prev && prev->mq && (e - edges) % per_session) {
        e->mq = prev->mq;
        goto births;
    }
    cJSON *cfg = cJSON_CreateObject();
    cJSON_AddStringToObject(cfg, "broker_url", opt.broker);
    cJSON_AddNumberToObject(cfg, "keepalive_s", 60);
    /* NDEATH with bdSeq 0 as the will */
    gw_sp_out bd = {.name = "bdSeq", .datatype = GW_SP_INT64, .value = zero};
    size_t wl;
    char *why = NULL;
    uint8_t *will_p = gw_sp_encode(&bd, 1, -1, 0, &wl, &why);
    char *wt = gw_sp_topic_str("NDEATH", GROUP, e->id, NULL);
    gw_mqtt_will will = {.topic = wt, .payload = (const char *)will_p, .len = (int)wl, .qos = 1};
    char cid[96];
    snprintf(cid, sizeof cid, "fleet-load-%s", e->id);
    gw_err err = {0};
    e->mq = gw_mqtt_open(cfg, cid, false, true, &will, on_msg, on_lost, e, &err);
    if (!e->mq) {
        fprintf(stderr, "fleet_load: %s cannot connect: %s\n", e->id, err.message ? err.message : "?");
        gw_err_clear(&err);
    }
    free(wt);
    free(will_p);
    free(why);
    cJSON_Delete(cfg);
    if (!e->mq) {
        cJSON_Delete(zero);
        return false;
    }
    e->owns_mq = true;
births:;
    /* NBIRTH (bdSeq, Rebirth), then DBIRTH with every point */
    cJSON *f = cJSON_CreateFalse();
    gw_sp_out nb[] = {{.name = "bdSeq", .datatype = GW_SP_INT64, .value = zero},
                      {.name = GW_SP_REBIRTH, .datatype = GW_SP_BOOLEAN, .value = f}};
    e->seq = 0;
    publish(e, "NBIRTH", nb, 2, false);
    gw_sp_out *db = calloc((size_t)e->points, sizeof *db);
    cJSON **vals = calloc((size_t)e->points, sizeof *vals);
    char (*names)[16] = calloc((size_t)e->points, sizeof *names);
    for (int i = 0; i < e->points; i++) {
        snprintf(names[i], sizeof names[i], "p%d", i);
        vals[i] = cJSON_CreateNumber(e->vals[i]);
        db[i] = (gw_sp_out){.name = names[i], .datatype = GW_SP_DOUBLE, .value = vals[i], .has_alias = true,
                            .alias = (uint64_t)i + 1};
    }
    publish(e, "DBIRTH", db, (size_t)e->points, true);
    for (int i = 0; i < e->points; i++) cJSON_Delete(vals[i]);
    free(vals);
    free(names);
    free(db);
    cJSON_Delete(f);
    cJSON_Delete(zero);
    return true;
}

/* DDATA with up to n metrics of e, the next ones round-robin */
static int send_data(sim_edge *e, int n) {
    if (n > e->points) n = e->points;
    gw_sp_out m[64];
    cJSON *v[64];
    if (n > 64) n = 64;
    for (int i = 0; i < n; i++) {
        int a = e->next;
        e->next = (e->next + 1) % e->points;
        e->vals[a] += (double)(rand() % 200 - 100) / 100.0;
        v[i] = cJSON_CreateNumber(e->vals[a]);
        m[i] = (gw_sp_out){.datatype = GW_SP_DOUBLE, .value = v[i], .has_alias = true, .alias = (uint64_t)a + 1};
    }
    publish(e, "DDATA", m, (size_t)n, true);
    for (int i = 0; i < n; i++) cJSON_Delete(v[i]);
    return n;
}

/* ------------------------------------------------------------------ data phase */

static atomic_bool running;
static atomic_long sent_changes;

typedef struct {
    int first, count; /* edges of this thread */
    double rate;      /* changes per second */
} pub_arg;

static void *publisher(void *arg) {
    pub_arg *a = arg;
    double t0 = now_s(), done = 0;
    int k = 0;
    while (atomic_load(&running)) {
        double due = (now_s() - t0) * a->rate;
        while (done < due && atomic_load(&running)) {
            sim_edge *e = &edges[a->first + k];
            k = (k + 1) % a->count;
            int n = send_data(e, opt.batch);
            done += n;
            atomic_fetch_add(&sent_changes, n);
        }
        usleep(2000);
    }
    return NULL;
}

/* probe edges: p0 is the send time (µs since the epoch), 20 per second in total */
static void *prober(void *arg) {
    (void)arg;
    int k = 0;
    while (atomic_load(&running)) {
        sim_edge *e = &edges[opt.edges + k];
        k = (k + 1) % PROBES;
        cJSON *v = cJSON_CreateNumber(wall_us());
        gw_sp_out m = {.datatype = GW_SP_DOUBLE, .value = v, .has_alias = true, .alias = 1};
        publish(e, "DDATA", &m, 1, true);
        cJSON_Delete(v);
        usleep(50000);
    }
    return NULL;
}

/* ------------------------------------------------------------------ OPC UA */

static pthread_mutex_t lat_mu = PTHREAD_MUTEX_INITIALIZER;
static double *lat;
static size_t n_lat, cap_lat;
static atomic_bool measuring;

static void on_change(UA_Client *c, UA_UInt32 sub, void *sctx, UA_UInt32 mon, void *mctx, UA_DataValue *v) {
    (void)c, (void)sub, (void)sctx, (void)mon, (void)mctx;
    if (!atomic_load(&measuring) || !v->hasValue || !UA_Variant_hasScalarType(&v->value, &UA_TYPES[UA_TYPES_DOUBLE])) return;
    double ms = (wall_us() - *(UA_Double *)v->value.data) / 1000.0;
    if (ms < 0 || ms > 60000) return; /* the birth value, or not a probe */
    pthread_mutex_lock(&lat_mu);
    if (n_lat == cap_lat) {
        cap_lat = cap_lat ? 2 * cap_lat : 1024;
        lat = realloc(lat, cap_lat * sizeof *lat);
    }
    lat[n_lat++] = ms;
    pthread_mutex_unlock(&lat_mu);
}

static UA_Client *ua_open(void) {
    UA_ClientConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.logging = UA_Log_Stdout_new(UA_LOGLEVEL_ERROR);
    UA_ClientConfig_setDefault(&cfg);
    cfg.timeout = 60000;
    UA_Client *c = UA_Client_newWithConfig(&cfg);
    if (UA_Client_connect(c, opt.opcua) != UA_STATUSCODE_GOOD) {
        UA_Client_delete(c);
        return NULL;
    }
    return c;
}

static UA_UInt16 hub_ns(UA_Client *c) {
    UA_String u = UA_STRING("urn:opcua-server:hub");
    UA_UInt16 idx = 0;
    UA_Client_NamespaceGetIndex(c, &u, &idx);
    return idx;
}

/* Browses folder:<path> to the end (BrowseNext); returns the references, *ms the time */
static long browse(UA_Client *c, UA_UInt16 ns, const char *path, double *ms) {
    char *id = gw_printf("folder:%s", path);
    UA_BrowseRequest req;
    UA_BrowseRequest_init(&req);
    req.requestedMaxReferencesPerNode = 1000;
    req.nodesToBrowse = UA_BrowseDescription_new();
    req.nodesToBrowseSize = 1;
    req.nodesToBrowse[0].nodeId = UA_NODEID_STRING_ALLOC(ns, id);
    req.nodesToBrowse[0].browseDirection = UA_BROWSEDIRECTION_FORWARD;
    req.nodesToBrowse[0].includeSubtypes = true;
    req.nodesToBrowse[0].resultMask = UA_BROWSERESULTMASK_ALL;
    double t0 = now_s();
    long refs = 0;
    UA_BrowseResponse r = UA_Client_Service_browse(c, req);
    UA_ByteString cp = UA_BYTESTRING_NULL;
    if (r.resultsSize == 1 && r.results[0].statusCode == UA_STATUSCODE_GOOD) {
        refs += (long)r.results[0].referencesSize;
        UA_ByteString_copy(&r.results[0].continuationPoint, &cp);
    } else {
        refs = -1;
    }
    UA_BrowseResponse_clear(&r);
    while (cp.length) {
        UA_BrowseNextRequest nr;
        UA_BrowseNextRequest_init(&nr);
        nr.continuationPoints = &cp;
        nr.continuationPointsSize = 1;
        UA_BrowseNextResponse rr = UA_Client_Service_browseNext(c, nr);
        UA_ByteString_clear(&cp);
        if (rr.resultsSize == 1 && rr.results[0].statusCode == UA_STATUSCODE_GOOD) {
            refs += (long)rr.results[0].referencesSize;
            UA_ByteString_copy(&rr.results[0].continuationPoint, &cp);
        }
        UA_BrowseNextResponse_clear(&rr);
    }
    *ms = (now_s() - t0) * 1000;
    UA_BrowseRequest_clear(&req);
    free(id);
    return refs;
}

static UA_Client *sub_client;
static atomic_bool ua_stop;
static double revised_pub = -1, revised_sampling = -1;

static void *ua_loop(void *arg) {
    (void)arg;
    while (!atomic_load(&ua_stop)) UA_Client_run_iterate(sub_client, 5);
    return NULL;
}

static bool subscribe_probes(UA_UInt16 ns) {
    UA_CreateSubscriptionRequest sr = UA_CreateSubscriptionRequest_default();
    sr.requestedPublishingInterval = 10;
    UA_CreateSubscriptionResponse s = UA_Client_Subscriptions_create(sub_client, sr, NULL, NULL, NULL);
    if (s.responseHeader.serviceResult != UA_STATUSCODE_GOOD) return false;
    revised_pub = s.revisedPublishingInterval;
    for (int i = 0; i < PROBES; i++) {
        char *tag = gw_printf("UNS/%s/p0", edges[opt.edges + i].uns);
        UA_MonitoredItemCreateRequest mr = UA_MonitoredItemCreateRequest_default(UA_NODEID_STRING(ns, tag));
        mr.requestedParameters.samplingInterval = 0;
        mr.requestedParameters.queueSize = 100;
        UA_MonitoredItemCreateResult r = UA_Client_MonitoredItems_createDataChange(
            sub_client, s.subscriptionId, UA_TIMESTAMPSTORETURN_BOTH, mr, NULL, on_change, NULL);
        if (r.statusCode == UA_STATUSCODE_GOOD) revised_sampling = r.revisedSamplingInterval;
        else
            fprintf(stderr, "fleet_load: monitoring %s: %s\n", tag, UA_StatusCode_name(r.statusCode));
        free(tag);
    }
    return true;
}

static int cmp_d(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static double pct(const double *v, size_t n, double p) {
    if (!n) return -1;
    size_t i = (size_t)ceil(p / 100.0 * (double)n);
    return v[i ? i - 1 : 0];
}

/* ------------------------------------------------------------------ the real edge's PLC */

static atomic_bool plc_stop;
static int plc_port;

static void *plc(void *arg) {
    (void)arg;
    modbus_t *m = modbus_new_tcp("127.0.0.1", plc_port);
    modbus_mapping_t *map = modbus_mapping_new(0, 0, opt.edge_points, 0);
    int s = modbus_tcp_listen(m, 1);
    if (s < 0) {
        fprintf(stderr, "fleet_load: PLC cannot listen on %d\n", plc_port);
        return NULL;
    }
    uint8_t q[MODBUS_TCP_MAX_ADU_LENGTH];
    while (!atomic_load(&plc_stop)) {
        struct timeval tv = {0, 200000};
        fd_set fs;
        FD_ZERO(&fs);
        FD_SET(s, &fs);
        if (select(s + 1, &fs, NULL, NULL, &tv) <= 0) continue;
        if (modbus_tcp_accept(m, &s) < 0) continue;
        double last = 0;
        while (!atomic_load(&plc_stop)) {
            if (now_s() - last >= 1) { /* every register changes once a second */
                for (int i = 0; i < opt.edge_points; i++) map->tab_registers[i]++;
                last = now_s();
            }
            modbus_set_indication_timeout(m, 0, 200000);
            int n = modbus_receive(m, q);
            if (n > 0) modbus_reply(m, q, n, map);
            else if (n < 0 && errno != ETIMEDOUT) break;
        }
        modbus_close(m);
    }
    close(s);
    modbus_mapping_free(map);
    modbus_free(m);
    return NULL;
}

static cJSON *run_real_edge(void) {
    plc_port = opt.edge_port + 2;
    pthread_t th;
    pthread_create(&th, NULL, plc, NULL);
    sim_edge e = {.points = opt.edge_points};
    snprintf(e.id, sizeof e.id, "%s-real", opt.prefix);
    snprintf(e.uns, sizeof e.uns, "Load/Real/Line/Cell");
    char conn[200];
    snprintf(conn, sizeof conn,
             "{\"kind\":\"modbus\",\"config\":{\"host\":\"127.0.0.1\",\"port\":%d,\"poll_interval_ms\":1000}}", plc_port);
    cJSON *out = cJSON_CreateObject();
    cJSON *fleet = http_json("/api/v1/fleet");
    const char *pub = gw_json_str(fleet, "public_key", NULL);
    double items0 = bridge_num("items");
    if (!pub || !register_edge(&e, conn)) {
        cJSON_AddStringToObject(out, "error", "cannot register the real edge");
        goto done;
    }
    char path[300], log[300], file[300];
    snprintf(path, sizeof path, "%s/real-edge.json", opt.workdir);
    snprintf(log, sizeof log, "%s/real-edge.log", opt.workdir);
    snprintf(file, sizeof file, "%s/real-edge-config.json", opt.workdir);
    FILE *f = fopen(path, "w");
    if (!f) goto done;
    fprintf(f,
            "{\"endpoint\":{\"port\":%d},\"security\":{\"policies\":[\"None\"]},\"auth\":{\"anonymous\":true},"
            "\"discovery\":{\"mdns_enabled\":false},\"demo\":{\"methods\":false,\"events\":false},"
            "\"hub\":{\"listen\":\"127.0.0.1:%d\",\"auth\":{\"allow_anonymous\":true},\"persist\":false,"
            "\"edge\":{\"id\":\"%s\",\"broker\":{\"broker_url\":\"%s\"},\"central\":{\"public_key\":\"%s\",\"host_id\":\"%s\"},"
            "\"config_file\":\"%s\"}}}",
            opt.edge_port, opt.edge_port + 1, e.id, opt.broker, pub, opt.host_id, file);
    fclose(f);
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        dup2(fd, 1);
        dup2(fd, 2);
        execl(opt.edge_bin, opt.edge_bin, "--config", path, (char *)NULL);
        _exit(127);
    }
    double t0 = now_s();
    while (now_s() - t0 < 60 && bridge_num("items") < items0 + opt.edge_points) usleep(200000);
    double up = now_s() - t0;
    bool placed = bridge_num("items") >= items0 + opt.edge_points;
    sleep(3); /* settle */
    double c0 = cpu_s(pid), w0 = now_s(), f0 = bridge_num("forwarded"), rmax = 0;
    while (now_s() - w0 < opt.seconds) {
        double r = rss_mb(pid);
        if (r > rmax) rmax = r;
        usleep(500000);
    }
    double cores = (cpu_s(pid) - c0) / (now_s() - w0);
    double fw = (bridge_num("forwarded") - f0) / (now_s() - w0);
    cJSON_AddNumberToObject(out, "points", opt.edge_points);
    cJSON_AddBoolToObject(out, "placed", placed);
    cJSON_AddNumberToObject(out, "start_to_tags_s", round(up * 10) / 10);
    cJSON_AddNumberToObject(out, "rss_mb", round(rss_mb(pid) * 10) / 10);
    cJSON_AddNumberToObject(out, "rss_max_mb", round(rmax * 10) / 10);
    cJSON_AddNumberToObject(out, "cpu_cores", round(cores * 1000) / 1000);
    cJSON_AddNumberToObject(out, "central_changes_per_s", round(fw));
    kill(pid, SIGTERM);
    waitpid(pid, NULL, 0);
    if (!opt.keep) {
        long code;
        char p[120];
        snprintf(p, sizeof p, "/api/v1/edges/%s", e.id);
        free(http("DELETE", p, NULL, &code));
    }
done:
    cJSON_Delete(fleet);
    atomic_store(&plc_stop, true);
    pthread_join(th, NULL);
    return out;
}

/* ------------------------------------------------------------------ main */

static void usage(void) {
    fprintf(stderr,
            "usage: fleet_load --pid PID [--hub URL] [--token T] [--broker URL] [--opcua URL] [--bridge ID]\n"
            "                  [--edges N] [--points M] [--rate R] [--seconds S] [--batch B] [--threads T]\n"
            "                  [--prefix P] [--host-id H] [--json FILE] [--keep]\n"
            "                  [--edge-bin BIN --edge-points M --edge-port PORT --workdir DIR]\n");
    exit(2);
}

int main(int argc, char **argv) {
    static struct option lo[] = {{"hub", 1, 0, 'h'},      {"token", 1, 0, 't'},      {"broker", 1, 0, 'b'},
                                 {"opcua", 1, 0, 'o'},    {"bridge", 1, 0, 'B'},     {"pid", 1, 0, 'p'},
                                 {"edges", 1, 0, 'n'},    {"points", 1, 0, 'm'},     {"rate", 1, 0, 'r'},
                                 {"seconds", 1, 0, 's'},  {"batch", 1, 0, 'k'},      {"threads", 1, 0, 'T'},
                                 {"prefix", 1, 0, 'P'},   {"host-id", 1, 0, 'H'},    {"json", 1, 0, 'j'},
                                 {"keep", 0, 0, 'K'},     {"edge-bin", 1, 0, 'e'},   {"edge-points", 1, 0, 'E'},
                                 {"edge-port", 1, 0, 'R'}, {"workdir", 1, 0, 'w'},   {0, 0, 0, 0}};
    int c;
    while ((c = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (c) {
        case 'h': opt.hub = optarg; break;
        case 't': opt.token = optarg; break;
        case 'b': opt.broker = optarg; break;
        case 'o': opt.opcua = optarg; break;
        case 'B': opt.bridge = optarg; break;
        case 'p': opt.pid = atoi(optarg); break;
        case 'n': opt.edges = atoi(optarg); break;
        case 'm': opt.points = atoi(optarg); break;
        case 'r': opt.rate = atoi(optarg); break;
        case 's': opt.seconds = atoi(optarg); break;
        case 'k': opt.batch = atoi(optarg); break;
        case 'T': opt.threads = atoi(optarg); break;
        case 'P': opt.prefix = optarg; break;
        case 'H': opt.host_id = optarg; break;
        case 'j': opt.json = optarg; break;
        case 'K': opt.keep = true; break;
        case 'e': opt.edge_bin = optarg; break;
        case 'E': opt.edge_points = atoi(optarg); break;
        case 'R': opt.edge_port = atoi(optarg); break;
        case 'w': opt.workdir = optarg; break;
        default: usage();
        }
    }
    if (opt.pid <= 0 || opt.edges < 1 || opt.points < 1 || opt.points > 65536 || opt.rate < 0 || opt.seconds < 1) usage();
    if (opt.batch <= 0) opt.batch = opt.points < 10 ? opt.points : 10;
    if (opt.threads < 1) opt.threads = 1;
    if (opt.threads > opt.edges) opt.threads = opt.edges;
    struct rlimit rl;
    if (!getrlimit(RLIMIT_NOFILE, &rl)) {
        rl.rlim_cur = rl.rlim_max;
        setrlimit(RLIMIT_NOFILE, &rl);
    }
    signal(SIGPIPE, SIG_IGN);
    curl_global_init(CURL_GLOBAL_DEFAULT);
    curl = curl_easy_init();
    mosquitto_lib_init();
    srand(1);

    cJSON *rep = cJSON_CreateObject();
    cJSON_AddNumberToObject(rep, "edges", opt.edges);
    cJSON_AddNumberToObject(rep, "points", opt.points);
    cJSON_AddNumberToObject(rep, "tags", (double)opt.edges * opt.points);
    cJSON_AddNumberToObject(rep, "rate", opt.rate);
    cJSON_AddNumberToObject(rep, "seconds", opt.seconds);
    cJSON_AddNumberToObject(rep, "batch", opt.batch);
    double rss0 = rss_mb(opt.pid);
    if (rss0 < 0) {
        fprintf(stderr, "fleet_load: no process %d\n", opt.pid);
        return 1;
    }

    /* 1. register */
    n_all = opt.edges + PROBES;
    edges = calloc((size_t)n_all, sizeof *edges);
    for (int i = 0; i < n_all; i++) {
        sim_edge *e = &edges[i];
        bool probe = i >= opt.edges;
        if (probe) {
            snprintf(e->id, sizeof e->id, "%s-probe%d", opt.prefix, i - opt.edges);
            snprintf(e->uns, sizeof e->uns, "Load/Probe/Line/Cell%d", i - opt.edges);
        } else {
            snprintf(e->id, sizeof e->id, "%s-%05d", opt.prefix, i);
            snprintf(e->uns, sizeof e->uns, "Load/Area%02d/Line%02d/Cell%05d", i / 1000, i / 100 % 10, i);
        }
        e->points = probe ? 1 : opt.points;
        e->vals = calloc((size_t)e->points, sizeof *e->vals);
    }
    const char *conn = "{\"kind\":\"modbus\",\"config\":{\"host\":\"127.0.0.1\",\"port\":1}}";
    double t0 = now_s(), cpu0 = cpu_s(opt.pid);
    int ok = 0;
    for (int i = 0; i < n_all; i++) ok += register_edge(&edges[i], conn);
    double reg_s = now_s() - t0;
    if (ok != n_all) fprintf(stderr, "fleet_load: %d of %d edges registered\n", ok, n_all);
    sleep(3); /* the registry publishes the configs (retained) */
    double rss1 = rss_mb(opt.pid);
    cJSON_AddNumberToObject(rep, "register_s", round(reg_s * 100) / 100);
    cJSON_AddNumberToObject(rep, "register_per_edge_ms", round(reg_s * 1000 / n_all * 100) / 100);

    /* 2. births */
    double items0 = bridge_num("items");
    t0 = now_s();
    int conn_ok = 0;
    if (n_all > 300) per_session = (n_all + 249) / 250;
    int sessions = 0;
    for (int i = 0; i < n_all; i++) {
        conn_ok += connect_edge(&edges[i], i ? &edges[i - 1] : NULL);
        sessions += edges[i].owns_mq;
    }
    double expect = items0 + (double)opt.edges * opt.points + PROBES;
    double items = 0;
    while (now_s() - t0 < 300 && (items = bridge_num("items")) < expect) usleep(200000);
    double birth_s = now_s() - t0;
    cJSON_AddNumberToObject(rep, "connected", conn_ok);
    cJSON_AddNumberToObject(rep, "mqtt_sessions", sessions);
    cJSON_AddNumberToObject(rep, "births_to_tags_s", round(birth_s * 100) / 100);
    cJSON_AddBoolToObject(rep, "all_tags_placed", items >= expect);
    cJSON_AddNumberToObject(rep, "bridge_items", items);
    sleep(2);
    double rss2 = rss_mb(opt.pid), cpu_birth = cpu_s(opt.pid);

    /* browse, idle */
    UA_Client *ua = ua_open();
    cJSON *br = cJSON_AddObjectToObject(rep, "browse");
    UA_UInt16 ns = 0;
    if (ua) {
        ns = hub_ns(ua);
        double ms;
        char *mf = gw_printf("UNS/%s", edges[0].uns);
        long r = browse(ua, ns, "UNS/Load", &ms);
        cJSON_AddNumberToObject(br, "uns_root_ms", round(ms * 10) / 10);
        cJSON_AddNumberToObject(br, "uns_root_refs", (double)r);
        r = browse(ua, ns, mf, &ms);
        cJSON_AddNumberToObject(br, "machine_ms", round(ms * 10) / 10);
        cJSON_AddNumberToObject(br, "machine_refs", (double)r);
        free(mf);
    } else {
        cJSON_AddStringToObject(br, "error", "cannot connect over OPC UA");
    }
    /* move one edge to another UNS path: only its tags are placed again */
    if (ua) {
        sim_edge *mv = &edges[opt.edges / 2];
        char old_uns[160];
        snprintf(old_uns, sizeof old_uns, "%s", mv->uns);
        snprintf(mv->uns, sizeof mv->uns, "Load/Moved/Line/Cell%05d", opt.edges / 2);
        char *probe_new = gw_printf("UNS/%s/p%d", mv->uns, mv->points - 1);
        char *other = gw_printf("UNS/%s/p0", edges[0].uns);
        double tm = now_s();
        bool ok = register_edge(mv, conn), there = false, other_ok = true;
        while (ok && now_s() - tm < 60) {
            UA_Variant v;
            UA_Variant_init(&v);
            there = UA_Client_readValueAttribute(ua, UA_NODEID_STRING(ns, probe_new), &v) == UA_STATUSCODE_GOOD;
            UA_Variant_clear(&v);
            if (opt.edges > 1) {
                other_ok &= UA_Client_readValueAttribute(ua, UA_NODEID_STRING(ns, other), &v) == UA_STATUSCODE_GOOD;
                UA_Variant_clear(&v);
            }
            if (there) break;
            usleep(20000);
        }
        cJSON *mvj = cJSON_AddObjectToObject(rep, "move");
        cJSON_AddNumberToObject(mvj, "seconds", there ? round((now_s() - tm) * 100) / 100 : -1);
        cJSON_AddBoolToObject(mvj, "other_edges_untouched", other_ok);
        free(probe_new);
        free(other);
        (void)old_uns;
    }
    double ci0 = cpu_s(opt.pid), wi0 = now_s();
    sleep(5);
    double idle_cores = (cpu_s(opt.pid) - ci0) / (now_s() - wi0);

    /* 3. data */
    sub_client = ua_open();
    pthread_t uat;
    bool sub_ok = sub_client && subscribe_probes(hub_ns(sub_client));
    if (sub_ok) pthread_create(&uat, NULL, ua_loop, NULL);
    sleep(1);
    atomic_store(&running, true);
    atomic_store(&measuring, true);
    double fw0 = bridge_num("forwarded"), dr0 = bridge_num("dropped");
    double c0 = cpu_s(opt.pid), w0 = now_s(), rmax = 0;
    pthread_t *th = calloc((size_t)opt.threads, sizeof *th);
    pub_arg *pa = calloc((size_t)opt.threads, sizeof *pa);
    for (int i = 0; i < opt.threads; i++) {
        pa[i].first = opt.edges * i / opt.threads;
        pa[i].count = opt.edges * (i + 1) / opt.threads - pa[i].first;
        pa[i].rate = (double)opt.rate / opt.threads;
        if (opt.rate > 0) pthread_create(&th[i], NULL, publisher, &pa[i]);
    }
    pthread_t pt;
    pthread_create(&pt, NULL, prober, NULL);
    while (now_s() - w0 < opt.seconds) {
        double r = rss_mb(opt.pid);
        if (r > rmax) rmax = r;
        usleep(500000);
    }
    atomic_store(&running, false);
    for (int i = 0; i < opt.threads; i++)
        if (opt.rate > 0) pthread_join(th[i], NULL);
    pthread_join(pt, NULL);
    double el = now_s() - w0;
    double load_cores = (cpu_s(opt.pid) - c0) / el;
    sleep(2); /* the last changes arrive */
    atomic_store(&measuring, false);
    double fw = bridge_num("forwarded") - fw0, dr = bridge_num("dropped") - dr0;
    double rss3 = rss_mb(opt.pid);
    if (rss3 > rmax) rmax = rss3;

    cJSON *mem = cJSON_AddObjectToObject(rep, "rss_mb");
    cJSON_AddNumberToObject(mem, "start", round(rss0 * 10) / 10);
    cJSON_AddNumberToObject(mem, "registered", round(rss1 * 10) / 10);
    cJSON_AddNumberToObject(mem, "placed", round(rss2 * 10) / 10);
    cJSON_AddNumberToObject(mem, "after_load", round(rss3 * 10) / 10);
    cJSON_AddNumberToObject(mem, "max", round(rmax * 10) / 10);
    cJSON_AddNumberToObject(rep, "kb_per_registered_edge", round((rss1 - rss0) * 1024 / n_all * 10) / 10);
    cJSON_AddNumberToObject(rep, "bytes_per_tag",
                            round((rss2 - rss0) * 1024 * 1024 / ((double)opt.edges * opt.points + PROBES)));
    cJSON *cpu = cJSON_AddObjectToObject(rep, "cpu_cores");
    cJSON_AddNumberToObject(cpu, "register_and_births", round((cpu_birth - cpu0) / (now_s() - t0) * 1000) / 1000);
    cJSON_AddNumberToObject(cpu, "idle", round(idle_cores * 1000) / 1000);
    cJSON_AddNumberToObject(cpu, "load", round(load_cores * 1000) / 1000);
    cJSON_AddNumberToObject(rep, "sent_changes_per_s", round((double)atomic_load(&sent_changes) / el));
    cJSON_AddNumberToObject(rep, "delivered_changes_per_s", round(fw / el));
    cJSON_AddNumberToObject(rep, "dropped", dr);
    pthread_mutex_lock(&lat_mu);
    qsort(lat, n_lat, sizeof *lat, cmp_d);
    cJSON *l = cJSON_AddObjectToObject(rep, "latency_ms");
    cJSON_AddNumberToObject(l, "samples", (double)n_lat);
    cJSON_AddNumberToObject(l, "p50", round(pct(lat, n_lat, 50) * 10) / 10);
    cJSON_AddNumberToObject(l, "p95", round(pct(lat, n_lat, 95) * 10) / 10);
    cJSON_AddNumberToObject(l, "p99", round(pct(lat, n_lat, 99) * 10) / 10);
    cJSON_AddNumberToObject(l, "max", n_lat ? round(lat[n_lat - 1] * 10) / 10 : -1);
    cJSON_AddNumberToObject(l, "publishing_interval_ms", revised_pub);
    cJSON_AddNumberToObject(l, "sampling_interval_ms", revised_sampling);
    pthread_mutex_unlock(&lat_mu);
    if (sub_ok) {
        atomic_store(&ua_stop, true);
        pthread_join(uat, NULL);
    }
    if (sub_client) {
        UA_Client_disconnect(sub_client);
        UA_Client_delete(sub_client);
    }

    /* 4. browse under load is not measured: the data phase is over. Teardown. */
    for (int i = 0; i < n_all; i++) {
        if (!edges[i].mq) continue;
        cJSON *z = cJSON_CreateNumber(0);
        gw_sp_out bd = {.name = "bdSeq", .datatype = GW_SP_INT64, .value = z};
        publish(&edges[i], "NDEATH", &bd, 1, false);
        cJSON_Delete(z);
    }
    for (int i = 0; i < n_all; i++)
        if (edges[i].owns_mq) gw_mqtt_close(edges[i].mq);
    if (!opt.keep) {
        for (int i = 0; i < n_all; i++) {
            long code;
            char p[120];
            snprintf(p, sizeof p, "/api/v1/edges/%s", edges[i].id);
            free(http("DELETE", p, NULL, &code));
        }
    }
    if (ua) {
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }

    /* 5. a real edge */
    if (opt.edge_bin) cJSON_AddItemToObject(rep, "edge", run_real_edge());

    char *text = cJSON_Print(rep);
    printf("%s\n", text);
    if (opt.json) {
        FILE *f = fopen(opt.json, "w");
        if (f) {
            fprintf(f, "%s\n", text);
            fclose(f);
        }
    }
    free(text);
    cJSON_Delete(rep);
    for (int i = 0; i < n_all; i++) free(edges[i].vals);
    free(edges);
    free(th);
    free(pa);
    free(lat);
    curl_easy_cleanup(curl);
    curl_global_cleanup();
    mosquitto_lib_cleanup();
    return 0;
}
