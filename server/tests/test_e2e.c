/* End-to-end tests of the opcua-server binary: every bridge direction against
 * real peers (Mosquitto for MQTT and Sparkplug B, a WebSocket client, an OPC UA
 * client, the REST API).
 *
 *   test_e2e [path/to/opcua-server]
 *
 * $E2E_ONLY=<part of a scenario name> runs a subset; $E2E_THROUGHPUT_S sets the
 * length of the 1000 changes/s check (default 5, 0 skips it).
 *
 * Each scenario writes a configuration, starts the binary on free ports and
 * plays the peers. A Mosquitto broker is started from $MOSQUITTO, or found on
 * the PATH or in /usr/sbin; without one the MQTT and Sparkplug scenarios are
 * skipped (exit 77 when nothing ran). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <mosquitto.h>
#include <mqtt_protocol.h>
#include <netinet/in.h>
#include <open62541/client.h>
#include <open62541/client_config_default.h>
#include <open62541/client_highlevel.h>
#include <open62541/client_subscriptions.h>
#include <open62541/plugin/log_stdout.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "gw_sp_codec.h"
#include "gw_test.h"
#include "gw_util.h"

#ifndef OPCUA_SERVER_BIN
#define OPCUA_SERVER_BIN "./opcua-server"
#endif

#define TOKEN "admintoken"
#define WS_TOKEN "peertoken-0123456789abcdef"

static const char *server_bin = OPCUA_SERVER_BIN;
static char workdir[256];
static int base_port, ua_port, http_port, mq_port;
static pid_t broker_pid, server_pid;
static int scenario_no;

static int64_t now_ms(void) { return gw_mono_ms(); }
static void sleep_ms(int ms) { usleep((useconds_t)ms * 1000); }

/* Re-evaluates cond every 50 ms until it holds or ms passed; the value of cond after. */
#define WAIT_FOR(cond, ms)                                                   \
    ({                                                                       \
        int64_t _end = now_ms() + (ms);                                      \
        bool _ok;                                                            \
        while (!(_ok = (cond)) && now_ms() < _end) sleep_ms(50);             \
        _ok;                                                                 \
    })

#define CHECKM(cond, ...)                                       \
    do {                                                        \
        gw_t_checks++;                                          \
        bool _c = (cond);                                       \
        fprintf(stderr, "  %s ", _c ? "ok  " : "FAIL");         \
        fprintf(stderr, __VA_ARGS__);                           \
        fprintf(stderr, "\n");                                  \
        if (!_c) gw_t_failed++;                                 \
    } while (0)

/* ------------------------------------------------------------------ processes */

static pid_t spawn(char *const argv[], const char *log) {
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
        }
        execv(argv[0], argv);
        _exit(127);
    }
    return pid;
}

static void stop(pid_t *pid) {
    if (*pid <= 0) return;
    kill(*pid, SIGTERM);
    for (int i = 0; i < 50 && waitpid(*pid, NULL, WNOHANG) == 0; i++) sleep_ms(100);
    kill(*pid, SIGKILL);
    waitpid(*pid, NULL, 0);
    *pid = 0;
}

static bool port_open(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool ok = connect(fd, (struct sockaddr *)&a, sizeof a) == 0;
    close(fd);
    return ok;
}

static const char *find_mosquitto(void) {
    const char *env = getenv("MOSQUITTO");
    if (env && access(env, X_OK) == 0) return env;
    static const char *const CANDIDATES[] = {"/usr/sbin/mosquitto", "/usr/bin/mosquitto", "/usr/local/sbin/mosquitto",
                                             "/usr/local/bin/mosquitto"};
    for (size_t i = 0; i < sizeof CANDIDATES / sizeof *CANDIDATES; i++)
        if (access(CANDIDATES[i], X_OK) == 0) return CANDIDATES[i];
    return NULL;
}

static bool start_broker(void) {
    const char *bin = find_mosquitto();
    if (!bin) return false;
    char conf[300], log[300];
    snprintf(conf, sizeof conf, "%s/mosquitto.conf", workdir);
    snprintf(log, sizeof log, "%s/mosquitto.log", workdir);
    FILE *f = fopen(conf, "w");
    fprintf(f, "listener %d 127.0.0.1\nallow_anonymous true\npersistence false\n", mq_port);
    fclose(f);
    char *argv[] = {(char *)bin, "-c", conf, NULL};
    broker_pid = spawn(argv, log);
    return WAIT_FOR(port_open(mq_port), 5000);
}

/* Writes the configuration (printf-style; %1$d UA port, %2$d HTTP port, %3$d broker port) and starts the server. */
static bool start_server(const char *fmt) {
    scenario_no++;
    char path[300], log[300];
    snprintf(path, sizeof path, "%s/config%d.json", workdir, scenario_no);
    snprintf(log, sizeof log, "%s/server%d.log", workdir, scenario_no);
    FILE *f = fopen(path, "w");
    fprintf(f, fmt, ua_port, http_port, mq_port);
    fclose(f);
    char *argv[] = {(char *)server_bin, "--config", path, NULL};
    server_pid = spawn(argv, log);
    bool ok = WAIT_FOR(port_open(http_port) && port_open(ua_port), 10000);
    if (!ok) fprintf(stderr, "  server did not start, see %s\n", log);
    sleep_ms(500); /* bridges set up */
    return ok;
}

/* ------------------------------------------------------------------ REST */

typedef struct {
    char *data;
    size_t len;
} buf;

static size_t on_body(char *p, size_t s, size_t n, void *ud) {
    buf *b = ud;
    b->data = realloc(b->data, b->len + s * n + 1);
    memcpy(b->data + b->len, p, s * n);
    b->len += s * n;
    b->data[b->len] = 0;
    return s * n;
}

/* status code; *out (if given) the parsed body or NULL */
static long api(const char *method, const char *path, const char *body, cJSON **out) {
    CURL *c = curl_easy_init();
    char url[512];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/api/v1%s", http_port, path);
    struct curl_slist *h = curl_slist_append(NULL, "Authorization: Bearer " TOKEN);
    h = curl_slist_append(h, "Content-Type: application/json");
    buf b = {0};
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_NOPROXY, "*");
    if (body) curl_easy_setopt(c, CURLOPT_POSTFIELDS, body);
    long status = 0;
    if (curl_easy_perform(c) == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(h);
    curl_easy_cleanup(c);
    if (out) *out = b.data ? cJSON_Parse(b.data) : NULL;
    free(b.data);
    return status;
}

static char *url_escape(const char *s) {
    gw_sb sb = {0};
    for (; *s; s++)
        if (*s == '/') gw_sb_add(&sb, "%2F");
        else if (*s == ' ') gw_sb_add(&sb, "%20");
        else gw_sb_addc(&sb, *s);
    return gw_sb_take(&sb);
}

/* The tag as JSON or NULL (caller frees). */
static cJSON *tag(const char *name) {
    char *e = url_escape(name), *p = gw_printf("/tags/%s", e);
    cJSON *t = NULL;
    long s = api("GET", p, NULL, &t);
    free(e);
    free(p);
    if (s != 200) {
        cJSON_Delete(t);
        return NULL;
    }
    return t;
}

static bool tag_exists(const char *name) {
    cJSON *t = tag(name);
    cJSON_Delete(t);
    return t != NULL;
}

static double tag_num(const char *name) {
    cJSON *t = tag(name);
    double v = cJSON_IsNumber(cJSON_GetObjectItem(t, "value")) ? cJSON_GetObjectItem(t, "value")->valuedouble : -1e300;
    cJSON_Delete(t);
    return v;
}

static bool tag_field_is(const char *name, const char *field, const char *want) {
    cJSON *t = tag(name);
    bool ok = gw_str_eq(gw_json_str(t, field, NULL), want);
    cJSON_Delete(t);
    return ok;
}

static bool tag_value_json(const char *name, const char *json) {
    cJSON *t = tag(name), *w = cJSON_Parse(json);
    bool ok = t && cJSON_Compare(cJSON_GetObjectItem(t, "value"), w, true);
    cJSON_Delete(t);
    cJSON_Delete(w);
    return ok;
}

static void put_value(const char *name, const char *json) {
    char *e = url_escape(name), *p = gw_printf("/tags/%s/value", e), *body = gw_printf("{\"value\":%s}", json);
    api("PUT", p, body, NULL);
    free(e);
    free(p);
    free(body);
}

static double bridge_num(const char *id, const char *field) {
    char *p = gw_printf("/bridges/%s", id);
    cJSON *b = NULL;
    api("GET", p, NULL, &b);
    double v = gw_json_num(b, field, -1);
    cJSON_Delete(b);
    free(p);
    return v;
}

/* ------------------------------------------------------------------ OPC UA client */

static UA_Client *ua_connect(void) {
    UA_ClientConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.logging = UA_Log_Stdout_new(UA_LOGLEVEL_ERROR);
    UA_ClientConfig_setDefault(&cfg);
    UA_Client *c = UA_Client_newWithConfig(&cfg);
    char url[64];
    snprintf(url, sizeof url, "opc.tcp://127.0.0.1:%d", ua_port);
    if (UA_Client_connect(c, url) != UA_STATUSCODE_GOOD) {
        UA_Client_delete(c);
        return NULL;
    }
    return c;
}

static UA_UInt16 ua_ns(UA_Client *c, const char *uri) {
    UA_String u = UA_STRING((char *)uri);
    UA_UInt16 idx = 0;
    UA_Client_NamespaceGetIndex(c, &u, &idx);
    return idx;
}

static bool ua_read_double(UA_Client *c, UA_UInt16 ns, const char *id, double *out) {
    UA_Variant v;
    UA_Variant_init(&v);
    bool ok = UA_Client_readValueAttribute(c, UA_NODEID_STRING(ns, (char *)id), &v) == UA_STATUSCODE_GOOD &&
              UA_Variant_hasScalarType(&v, &UA_TYPES[UA_TYPES_DOUBLE]);
    if (ok) *out = *(UA_Double *)v.data;
    UA_Variant_clear(&v);
    return ok;
}

static UA_StatusCode ua_write_double(UA_Client *c, UA_UInt16 ns, const char *id, double d) {
    UA_Variant v;
    UA_Variant_setScalar(&v, &d, &UA_TYPES[UA_TYPES_DOUBLE]);
    return UA_Client_writeValueAttribute(c, UA_NODEID_STRING(ns, (char *)id), &v);
}

/* Calls method:<path> on folder:<folder> with one double; *out the first Boolean output. */
static UA_StatusCode ua_call1(UA_Client *c, UA_UInt16 ns, const char *folder, const char *method, double arg, bool *out) {
    char *obj = gw_printf("folder:%s", folder), *m = gw_printf("method:%s", method);
    UA_Variant in;
    UA_Variant_setScalar(&in, &arg, &UA_TYPES[UA_TYPES_DOUBLE]);
    size_t n = 0;
    UA_Variant *outs = NULL;
    UA_StatusCode st = UA_Client_call(c, UA_NODEID_STRING(ns, obj), UA_NODEID_STRING(ns, m), 1, &in, &n, &outs);
    if (st == UA_STATUSCODE_GOOD && n && out && UA_Variant_hasScalarType(&outs[0], &UA_TYPES[UA_TYPES_BOOLEAN]))
        *out = *(UA_Boolean *)outs[0].data;
    UA_Array_delete(outs, n, &UA_TYPES[UA_TYPES_VARIANT]);
    free(obj);
    free(m);
    return st;
}

/* ------------------------------------------------------------------ MQTT peer */

typedef struct {
    int64_t at;
    char *topic;
    uint8_t *payload;
    int len;
    bool retain;
    char *corr; /* MQTT 5 correlation data */
} msg;

typedef struct peer peer;
typedef void (*peer_hook)(peer *p, const msg *m);
struct peer {
    struct mosquitto *m;
    pthread_mutex_t mu;
    msg *v;
    size_t n, cap;
    peer_hook hook;
};

static void on_message(struct mosquitto *mo, void *ud, const struct mosquitto_message *mm, const mosquitto_property *props) {
    (void)mo;
    peer *p = ud;
    msg m = {now_ms(), strdup(mm->topic), malloc((size_t)mm->payloadlen + 1), mm->payloadlen, mm->retain, NULL};
    memcpy(m.payload, mm->payload, (size_t)mm->payloadlen);
    m.payload[mm->payloadlen] = 0;
    void *cd = NULL;
    uint16_t cdl = 0;
    if (props && mosquitto_property_read_binary(props, MQTT_PROP_CORRELATION_DATA, &cd, &cdl, false)) {
        m.corr = strndup(cd, cdl);
        free(cd);
    }
    if (p->hook) p->hook(p, &m);
    pthread_mutex_lock(&p->mu);
    if (p->n == p->cap) p->v = realloc(p->v, (p->cap = p->cap ? 2 * p->cap : 64) * sizeof *p->v);
    p->v[p->n++] = m;
    pthread_mutex_unlock(&p->mu);
}

static peer *peer_new(const char *id, peer_hook hook, const char *const *subs) {
    peer *p = calloc(1, sizeof *p);
    pthread_mutex_init(&p->mu, NULL);
    p->hook = hook;
    p->m = mosquitto_new(id, true, p);
    mosquitto_int_option(p->m, MOSQ_OPT_PROTOCOL_VERSION, MQTT_PROTOCOL_V5);
    mosquitto_message_v5_callback_set(p->m, on_message);
    if (mosquitto_connect_bind_v5(p->m, "127.0.0.1", mq_port, 30, NULL, NULL) != MOSQ_ERR_SUCCESS) return p;
    for (; subs && *subs; subs++) mosquitto_subscribe_v5(p->m, NULL, *subs, 1, 0, NULL);
    mosquitto_loop_start(p->m);
    sleep_ms(300);
    return p;
}

static void peer_free(peer *p) {
    mosquitto_disconnect(p->m);
    mosquitto_loop_stop(p->m, false);
    mosquitto_destroy(p->m);
    for (size_t i = 0; i < p->n; i++) {
        free(p->v[i].topic);
        free(p->v[i].payload);
        free(p->v[i].corr);
    }
    free(p->v);
    pthread_mutex_destroy(&p->mu);
    free(p);
}

static void pub(peer *p, const char *topic, const void *data, int len, bool retain) {
    mosquitto_publish_v5(p->m, NULL, topic, len, data, 1, retain, NULL);
}
static void pubs(peer *p, const char *topic, const char *text) { pub(p, topic, text, (int)strlen(text), false); }

typedef bool (*msg_pred)(const msg *m, const void *arg);

/* A copy of the first message since `since` on `topic` satisfying pred (NULL: any), within ms. */
static bool wait_msg(peer *p, const char *topic, int64_t since, msg_pred pred, const void *arg, int ms, msg *out) {
    int64_t end = now_ms() + ms;
    for (;;) {
        pthread_mutex_lock(&p->mu);
        for (size_t i = 0; i < p->n; i++) {
            msg *m = &p->v[i];
            if (m->at < since || strcmp(m->topic, topic) || (pred && !pred(m, arg))) continue;
            if (out) {
                *out = *m;
                out->topic = strdup(m->topic);
                out->payload = malloc((size_t)m->len + 1);
                memcpy(out->payload, m->payload, (size_t)m->len + 1);
                out->corr = gw_strdup(m->corr);
            }
            pthread_mutex_unlock(&p->mu);
            return true;
        }
        pthread_mutex_unlock(&p->mu);
        if (now_ms() >= end) return false;
        sleep_ms(50);
    }
}

static int count_msgs(peer *p, const char *topic, int64_t since) {
    int n = 0;
    pthread_mutex_lock(&p->mu);
    for (size_t i = 0; i < p->n; i++) n += p->v[i].at >= since && !strcmp(p->v[i].topic, topic);
    pthread_mutex_unlock(&p->mu);
    return n;
}

static void msg_clear(msg *m) {
    free(m->topic);
    free(m->payload);
    free(m->corr);
    memset(m, 0, sizeof *m);
}

static bool payload_is(const msg *m, const void *arg) { return !strcmp((const char *)m->payload, arg); }
static bool payload_has(const msg *m, const void *arg) { return strstr((const char *)m->payload, arg) != NULL; }
static bool json_field_num(const msg *m, const void *arg) { /* arg "field=value" */
    const char *a = arg, *eq = strchr(a, '=');
    char *field = strndup(a, (size_t)(eq - a));
    cJSON *j = cJSON_Parse((const char *)m->payload);
    bool ok = cJSON_IsNumber(cJSON_GetObjectItem(j, field)) && gw_json_num(j, field, 0) == atof(eq + 1);
    cJSON_Delete(j);
    free(field);
    return ok;
}

/* ------------------------------------------------------------------ WebSocket client */

typedef struct {
    int fd;
    pthread_t th;
    pthread_mutex_t mu;
    cJSON *msgs; /* array of received messages {at, doc} */
    bool stop;
} wsc;

static bool read_full(int fd, void *b, size_t n) {
    uint8_t *p = b;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) return false;
        p += r;
        n -= (size_t)r;
    }
    return true;
}

static void *ws_reader(void *arg) {
    wsc *w = arg;
    while (!w->stop) {
        uint8_t h[2];
        if (!read_full(w->fd, h, 2)) break;
        uint64_t len = h[1] & 0x7f;
        if (len == 126) {
            uint8_t e[2];
            if (!read_full(w->fd, e, 2)) break;
            len = (uint64_t)e[0] << 8 | e[1];
        } else if (len == 127) {
            uint8_t e[8];
            if (!read_full(w->fd, e, 8)) break;
            len = 0;
            for (int i = 0; i < 8; i++) len = len << 8 | e[i];
        }
        char *data = malloc(len + 1);
        if (!read_full(w->fd, data, len)) {
            free(data);
            break;
        }
        data[len] = 0;
        if ((h[0] & 0x0f) == 1) {
            cJSON *doc = cJSON_Parse(data);
            if (doc) {
                cJSON *e = cJSON_CreateObject();
                cJSON_AddNumberToObject(e, "at", (double)now_ms());
                cJSON_AddItemToObject(e, "doc", doc);
                pthread_mutex_lock(&w->mu);
                cJSON_AddItemToArray(w->msgs, e);
                pthread_mutex_unlock(&w->mu);
            }
        } else if ((h[0] & 0x0f) == 8) {
            free(data);
            break;
        }
        free(data);
    }
    return NULL;
}

static wsc *ws_open(const char *path) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons((uint16_t)http_port)};
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&a, sizeof a)) {
        close(fd);
        return NULL;
    }
    char req[512];
    int n = snprintf(req, sizeof req,
                     "GET %s HTTP/1.1\r\nHost: 127.0.0.1:%d\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                     "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n",
                     path, http_port);
    if (write(fd, req, (size_t)n) != n) {
        close(fd);
        return NULL;
    }
    char resp[1024];
    size_t got = 0;
    while (got < sizeof resp - 1 && read(fd, resp + got, 1) == 1) {
        got++;
        resp[got] = 0;
        if (got >= 4 && !memcmp(resp + got - 4, "\r\n\r\n", 4)) break;
    }
    if (!strstr(resp, " 101 ")) {
        close(fd);
        return NULL;
    }
    wsc *w = calloc(1, sizeof *w);
    w->fd = fd;
    w->msgs = cJSON_CreateArray();
    pthread_mutex_init(&w->mu, NULL);
    pthread_create(&w->th, NULL, ws_reader, w);
    return w;
}

static void ws_send(wsc *w, const char *text) {
    size_t len = strlen(text), hl = 2;
    uint8_t h[14] = {0x81};
    if (len < 126) {
        h[1] = 0x80 | (uint8_t)len;
    } else {
        h[1] = 0x80 | 126;
        h[2] = (uint8_t)(len >> 8);
        h[3] = (uint8_t)len;
        hl = 4;
    }
    uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
    memcpy(h + hl, mask, 4);
    hl += 4;
    uint8_t *frame = malloc(hl + len);
    memcpy(frame, h, hl);
    for (size_t i = 0; i < len; i++) frame[hl + i] = (uint8_t)text[i] ^ mask[i % 4];
    if (write(w->fd, frame, hl + len) < 0) perror("ws write");
    free(frame);
}

static void ws_close(wsc *w) {
    w->stop = true;
    shutdown(w->fd, SHUT_RDWR);
    pthread_join(w->th, NULL);
    close(w->fd);
    cJSON_Delete(w->msgs);
    pthread_mutex_destroy(&w->mu);
    free(w);
}

/* A copy of the first message since `since` whose "topic" is topic and that has key=want_json (NULL: any). */
static cJSON *ws_wait(wsc *w, const char *topic, int64_t since, const char *key, const char *want_json, int ms) {
    cJSON *want = want_json ? cJSON_Parse(want_json) : NULL, *found = NULL;
    int64_t end = now_ms() + ms;
    while (!found) {
        pthread_mutex_lock(&w->mu);
        cJSON *e;
        cJSON_ArrayForEach(e, w->msgs) {
            const cJSON *d = cJSON_GetObjectItem(e, "doc");
            if (gw_json_num(e, "at", 0) < (double)since || !gw_str_eq(gw_json_str(d, "topic", NULL), topic)) continue;
            if (want && !cJSON_Compare(cJSON_GetObjectItem(d, key), want, true)) continue;
            found = cJSON_Duplicate(d, true);
            break;
        }
        pthread_mutex_unlock(&w->mu);
        if (found || now_ms() >= end) break;
        sleep_ms(50);
    }
    cJSON_Delete(want);
    return found;
}

/* ------------------------------------------------------------------ Sparkplug helpers */

typedef struct {
    char name[128];
    uint64_t alias;
    bool has_alias;
    int datatype;
} sp_known;

static sp_known known[256];
static size_t nknown;

static void sp_learn(const gw_sp_payload *p) {
    for (size_t i = 0; i < p->n && nknown < 256; i++)
        if (p->m[i].name) {
            sp_known *k = &known[nknown++];
            snprintf(k->name, sizeof k->name, "%s", p->m[i].name);
            k->has_alias = p->m[i].has_alias;
            k->alias = p->m[i].alias;
            k->datatype = p->m[i].datatype;
        }
}

static int sp_lookup(void *ctx, const char *name, bool has_alias, uint64_t alias) {
    (void)ctx;
    for (size_t i = nknown; i-- > 0;)
        if ((name && !strcmp(known[i].name, name)) || (!name && has_alias && known[i].has_alias && known[i].alias == alias))
            return known[i].datatype;
    return -1;
}

static const char *sp_name_of(const gw_sp_metric *m) {
    if (m->name) return m->name;
    for (size_t i = nknown; i-- > 0;)
        if (known[i].has_alias && known[i].alias == m->alias) return known[i].name;
    return "?";
}

static bool sp_decode_msg(const msg *m, gw_sp_payload *p) { return gw_sp_decode(m->payload, (size_t)m->len, sp_lookup, NULL, p); }

/* The metric `name` of a payload, or NULL. */
static const gw_sp_metric *sp_metric(const gw_sp_payload *p, const char *name) {
    for (size_t i = 0; i < p->n; i++)
        if (!strcmp(sp_name_of(&p->m[i]), name)) return &p->m[i];
    return NULL;
}

static bool sp_has_metric(const msg *m, const void *name) {
    gw_sp_payload p;
    if (!sp_decode_msg(m, &p)) return false;
    bool ok = sp_metric(&p, name) != NULL;
    gw_sp_payload_clear(&p);
    return ok;
}

static bool sp_lacks_metric(const msg *m, const void *name) { return !sp_has_metric(m, name); }

static bool sp_metric_num(const msg *m, const void *arg) { /* "name=value" */
    const char *a = arg, *eq = strrchr(a, '=');
    char *name = strndup(a, (size_t)(eq - a));
    gw_sp_payload p;
    bool ok = false;
    if (sp_decode_msg(m, &p)) {
        const gw_sp_metric *mm = sp_metric(&p, name);
        ok = mm && cJSON_IsNumber(mm->value) && mm->value->valuedouble == atof(eq + 1);
        gw_sp_payload_clear(&p);
    }
    free(name);
    return ok;
}

static void sp_publish(peer *pr, const char *topic, const gw_sp_out *m, size_t n, int seq) {
    size_t len;
    char *why = NULL;
    uint8_t *data = gw_sp_encode(m, n, seq, 0, &len, &why);
    if (!data) {
        fprintf(stderr, "encode failed: %s\n", why);
        free(why);
        return;
    }
    pub(pr, topic, data, (int)len, false);
    free(data);
}

/* ================================================================== scenarios */

static const char *const HUB_HEAD =
    "{\"endpoint\":{\"port\":%1$d},\"security\":{\"policies\":[\"None\"]},\"auth\":{\"anonymous\":true},";
#define HUB_AUTH "\"listen\":\"127.0.0.1:%2$d\",\"auth\":{\"tokens\":[{\"name\":\"admin\",\"role\":\"admin\",\"token\":\"" TOKEN "\"}]},"

static char *cfg(const char *rest) { return gw_printf("%s%s", HUB_HEAD, rest); }

/* ---- mqtt-to-opcua */

static void responder(peer *p, const msg *m) {
    if (strcmp(m->topic, "cmd/start")) return;
    cJSON *req = cJSON_Parse((const char *)m->payload);
    double speed = gw_json_num(cJSON_GetObjectItem(req, "args"), "speed", 0);
    char *reply = NULL, *id = gw_json_print(cJSON_GetObjectItem(req, "id"));
    if (speed < 0) reply = gw_printf("{\"id\":%s,\"status\":\"BadOutOfRange\"}", id);
    else if (speed != 99) reply = gw_printf("{\"id\":%s,\"status\":\"Good\",\"outputs\":{\"ok\":true}}", id);
    free(id);
    if (reply) pubs(p, "cmd/start/reply", reply);
    free(reply);
    cJSON_Delete(req);
}

static void test_mqtt_to_opcua(void) {
    char *c = cfg("\"demo\":{\"methods\":false,\"events\":false},\"hub\":{" HUB_AUTH
                  "\"connectors\":[{\"id\":\"mq\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\",\"reconnect\":{\"initial_ms\":200}}}],"
                  "\"bridges\":[{\"id\":\"min\",\"type\":\"mqtt-to-opcua\","
                  "\"source\":{\"connector\":\"mq\",\"topics\":[\"plant/#\",{\"filter\":\"ext/+\",\"extract\":\"/data/v\"}],\"exclude\":[\"plant/secret\"],"
                  "\"types\":{\"plant/*/count\":\"int32\"}},"
                  "\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"plant/*\"],\"topic_suffix\":\"/set\"},\"stale_after_s\":2,"
                  "\"commands\":[{\"name\":\"Line1/Start\",\"request_topic\":\"cmd/start\",\"response_topic\":\"cmd/start/reply\",\"timeout_ms\":800,"
                  "\"inputs\":[{\"name\":\"speed\",\"datatype\":\"double\"}],\"outputs\":[{\"name\":\"ok\",\"datatype\":\"bool\"}]}]}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    const char *subs[] = {"plant/#", "cmd/#", NULL};
    peer *p = peer_new("e2e-min", responder, subs);
    pubs(p, "plant/line1/temp", "21.5");
    pubs(p, "plant/line1/count", "7");
    pubs(p, "plant/line1/state", "{\"value\":\"run\",\"quality\":\"uncertain\"}");
    pubs(p, "plant/line1/label", "hello world");
    pubs(p, "plant/secret", "1");
    pubs(p, "ext/a", "{\"data\":{\"v\":true}}");
    CHECKM(WAIT_FOR(tag_num("MQTT/plant/line1/temp") == 21.5, 4000), "JSON number -> double tag");
    CHECKM(tag_field_is("MQTT/plant/line1/count", "datatype", "int32"), "types glob -> int32");
    CHECKM(tag_field_is("MQTT/plant/line1/label", "datatype", "string"), "raw text -> string");
    CHECKM(tag_field_is("MQTT/plant/line1/state", "quality", "uncertain"), "envelope quality");
    CHECKM(!tag_exists("MQTT/plant/secret"), "exclude");
    CHECKM(tag_value_json("MQTT/ext/a", "true"), "extract pointer");
    pubs(p, "plant/line1/count", "not a number");
    sleep_ms(300);
    CHECKM(tag_num("MQTT/plant/line1/count") == 7, "non-convertible value dropped");

    UA_Client *ua = ua_connect();
    CHECKM(ua != NULL, "OPC UA client connects");
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        double d = 0;
        CHECKM(ua_read_double(ua, ns, "MQTT/plant/line1/temp", &d) && d == 21.5, "OPC UA read %g", d);
        int64_t t = now_ms();
        CHECKM(ua_write_double(ua, ns, "MQTT/plant/line1/temp", 30.25) == UA_STATUSCODE_GOOD, "OPC UA write");
        CHECKM(wait_msg(p, "plant/line1/temp/set", t, payload_is, "30.25", 3000, NULL), "write-back published on /set");
        bool ok = false;
        UA_StatusCode st = ua_call1(ua, ns, "MQTT/Line1", "MQTT/Line1/Start", 12.5, &ok);
        CHECKM(st == UA_STATUSCODE_GOOD && ok, "command -> outputs (%s)", UA_StatusCode_name(st));
        st = ua_call1(ua, ns, "MQTT/Line1", "MQTT/Line1/Start", -1, NULL);
        CHECKM(st == UA_STATUSCODE_BADOUTOFRANGE, "reply status mapped (%s)", UA_StatusCode_name(st));
        st = ua_call1(ua, ns, "MQTT/Line1", "MQTT/Line1/Start", 99, NULL);
        CHECKM(st == UA_STATUSCODE_BADTIMEOUT, "no reply -> BadTimeout (%s)", UA_StatusCode_name(st));
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    CHECKM(WAIT_FOR(tag_field_is("MQTT/plant/line1/state", "quality", "uncertain") &&
                        tag_field_is("MQTT/plant/line1/label", "quality", "uncertain"), 4000),
           "stale_after_s -> uncertain");
    pubs(p, "plant/line1/label", "again");
    CHECKM(WAIT_FOR(tag_field_is("MQTT/plant/line1/label", "quality", "good"), 2000), "fresh value -> good");
    CHECKM(api("DELETE", "/bridges/min", NULL, NULL) == 409, "config bridge not deletable");
    long s = api("POST", "/bridges",
                 "{\"id\":\"dyn\",\"type\":\"mqtt-to-opcua\",\"source\":{\"connector\":\"mq\",\"topics\":[\"dyn/#\"]},\"target\":{\"root\":\"Dyn\"}}", NULL);
    CHECKM(s == 201, "API bridge created (%ld)", s);
    sleep_ms(300);
    pubs(p, "dyn/x", "1.5");
    CHECKM(WAIT_FOR(tag_num("Dyn/dyn/x") == 1.5, 3000), "API bridge creates the tag");
    s = api("DELETE", "/bridges/dyn", NULL, NULL);
    CHECKM((s == 200 || s == 204) && WAIT_FOR(!tag_exists("Dyn/dyn/x"), 2000), "deleting the bridge removes its tags");
    s = api("POST", "/bridges", "{\"id\":\"bad\",\"type\":\"websocket-to-opcua\",\"source\":{\"connector\":\"mq\",\"topics\":[\"#\"]}}", NULL);
    CHECKM(s == 422, "websocket bridge on an mqtt connector refused (%ld)", s);
    peer_free(p);
    stop(&server_pid);
}

/* ---- opcua-to-mqtt */

static void test_opcua_to_mqtt(void) {
    char *c = cfg("\"demo\":{\"methods\":true,\"events\":true},\"hub\":{" HUB_AUTH
                  "\"tags\":[{\"name\":\"Line1/Speed\",\"datatype\":\"double\",\"unit\":\"m/s\"},{\"name\":\"Line1/Count\",\"datatype\":\"int32\",\"access\":\"read\"}],"
                  "\"connectors\":[{\"id\":\"mq\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\",\"reconnect\":{\"initial_ms\":200}}}],"
                  "\"bridges\":[{\"id\":\"uaq\",\"type\":\"opcua-to-mqtt\","
                  "\"source\":{\"connector\":\"local\",\"roots\":[\"nsu=urn:opcua-server:hub;s=folder:\",\"nsu=urn:opcua-server:demo;s=Demo\"]},"
                  "\"target\":{\"connector\":\"mq\",\"prefix\":\"plant\"},"
                  "\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"Hub/Line1/Speed\"]},\"methods\":{\"allow\":[\"Demo/Add\"]},"
                  "\"events\":{\"notifiers\":[\"i=2253\"]},\"rescan_interval_s\":3,\"remove_grace_s\":1}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    const char *subs[] = {"plant/#", "reply/#", NULL};
    peer *p = peer_new("e2e-uaq", NULL, subs);
    CHECKM(wait_msg(p, "plant/$status", 0, payload_is, "online", 4000, NULL), "$status online (retained)");
    CHECKM(wait_msg(p, "plant/Hub/Line1/Speed/$meta", 0, payload_has, "m/s", 2000, NULL), "$meta with the unit");
    int64_t t = now_ms();
    put_value("Line1/Speed", "3.25");
    CHECKM(wait_msg(p, "plant/Hub/Line1/Speed", t, json_field_num, "value=3.25", 3000, NULL), "data change published");
    t = now_ms();
    pubs(p, "plant/Hub/Line1/Speed/set", "7.5");
    CHECKM(wait_msg(p, "plant/Hub/Line1/Speed/set/result", t, payload_has, "\"ok\":true", 3000, NULL), "/set -> result ok");
    CHECKM(WAIT_FOR(tag_num("Line1/Speed") == 7.5, 1000), "/set wrote the node");
    t = now_ms();
    pubs(p, "plant/Hub/Line1/Count/set", "5");
    CHECKM(!wait_msg(p, "plant/Hub/Line1/Count/set/result", t, NULL, NULL, 800, NULL), "not allow-listed: no write");
    t = now_ms();
    pubs(p, "plant/Demo/Add/$call", "{\"id\":7,\"args\":[2,3.5]}");
    CHECKM(wait_msg(p, "plant/Demo/Add/$call/result", t, payload_has, "\"sum\":5.5", 3000, NULL), "$call -> result");
    mosquitto_property *props = NULL;
    mosquitto_property_add_string(&props, MQTT_PROP_RESPONSE_TOPIC, "reply/x");
    mosquitto_property_add_binary(&props, MQTT_PROP_CORRELATION_DATA, "c1", 2);
    const char *req = "{\"id\":8,\"args\":{\"a\":1,\"b\":1}}";
    mosquitto_publish_v5(p->m, NULL, "plant/Demo/Add/$call", (int)strlen(req), req, 1, false, props);
    mosquitto_property_free_all(&props);
    msg m = {0};
    CHECKM(wait_msg(p, "reply/x", t, payload_has, "\"sum\":2", 3000, &m) && gw_str_eq(m.corr, "c1"),
           "MQTT 5 response topic and correlation data");
    msg_clear(&m);
    pubs(p, "plant/Demo/Echo/$call", "{\"id\":9,\"args\":[\"x\"]}");
    CHECKM(wait_msg(p, "plant/Demo/Echo/$call/result", t, payload_has, "BadNotSupported", 3000, NULL), "method not allowed");
    pubs(p, "plant/Demo/Add/$call", "not json");
    CHECKM(wait_msg(p, "plant/Demo/Add/$call/result", t, payload_has, "BadDecodingError", 3000, NULL), "bad request");
    CHECKM(wait_msg(p, "plant/Server/$events", t, payload_has, "SourceName", 7000, NULL), "events forwarded");
    t = now_ms();
    api("POST", "/tags", "{\"name\":\"Line2/Temp\",\"datatype\":\"double\"}", NULL);
    CHECKM(wait_msg(p, "plant/Hub/Line2/Temp", t, NULL, NULL, 2500, NULL), "new tag published without waiting for the interval");
    api("DELETE", "/tags/Line2%2FTemp", NULL, NULL);
    CHECKM(wait_msg(p, "plant/Hub/Line2/Temp", t, payload_has, "\"bad\"", 3000, NULL), "deleted tag -> bad");
    CHECKM(wait_msg(p, "plant/Hub/Line2/Temp", t, payload_is, "", 5000, NULL), "retained value cleared after the grace");
    t = now_ms();
    api("PUT", "/connectors/mq", "{\"enabled\":false}", NULL);
    stop(&server_pid);
    peer_free(p);
    (void)t;
}

/* ---- websocket both directions */

typedef struct {
    wsc *w;
    int64_t t;
} cmdctx;

/* The WebSocket peer answers one command request. */
static void *answer(void *arg) {
    cmdctx *x = arg;
    cJSON *r = ws_wait(x->w, "cmd/start", x->t, NULL, NULL, 3000);
    if (r) {
        char *id = gw_json_print(cJSON_GetObjectItem(r, "id"));
        char *reply = gw_printf("{\"topic\":\"cmd/start/reply\",\"id\":%s,\"status\":\"Good\",\"outputs\":{\"ok\":true}}", id);
        ws_send(x->w, reply);
        free(reply);
        free(id);
    }
    cJSON_Delete(r);
    return NULL;
}

static void test_websocket(void) {
    char *c = cfg("\"demo\":{\"methods\":true,\"events\":false},\"hub\":{" HUB_AUTH
                  "\"tags\":[{\"name\":\"Line1/Speed\",\"datatype\":\"double\"}],"
                  "\"connectors\":[{\"id\":\"wsin\",\"kind\":\"websocket\",\"config\":{\"mode\":\"server\",\"inbound_token\":\"" WS_TOKEN "\"}},"
                  "{\"id\":\"wsout\",\"kind\":\"websocket\",\"config\":{\"mode\":\"server\",\"inbound_token\":\"" WS_TOKEN "\"}}],"
                  "\"bridges\":[{\"id\":\"win\",\"type\":\"websocket-to-opcua\",\"source\":{\"connector\":\"wsin\",\"topics\":[\"plant/#\"]},"
                  "\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"plant/*\"]},"
                  "\"commands\":[{\"name\":\"Line1/Start\",\"request_topic\":\"cmd/start\",\"response_topic\":\"cmd/start/reply\",\"timeout_ms\":800,"
                  "\"inputs\":[{\"name\":\"speed\",\"datatype\":\"double\"}],\"outputs\":[{\"name\":\"ok\",\"datatype\":\"bool\"}]}]}},"
                  "{\"id\":\"wout\",\"type\":\"opcua-to-websocket\",\"source\":{\"connector\":\"local\",\"roots\":[\"nsu=urn:opcua-server:hub;s=folder:\",\"nsu=urn:opcua-server:demo;s=Demo\"]},"
                  "\"target\":{\"connector\":\"wsout\",\"prefix\":\"ws\"},\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"Hub/Line1/*\"]},"
                  "\"methods\":{\"allow\":[\"Demo/Add\"]}}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    wsc *bad = ws_open("/api/v1/connectors/wsin/ws?token=wrong-token-0123456789");
    CHECKM(bad == NULL, "wrong token refused");
    if (bad) ws_close(bad);
    wsc *in = ws_open("/api/v1/connectors/wsin/ws?token=" WS_TOKEN);
    CHECKM(in != NULL, "inbound peer connects");
    if (in) {
        ws_send(in, "{\"topic\":\"plant/line1/temp\",\"value\":21.5}");
        ws_send(in, "{\"topic\":\"plant/line1/state\",\"value\":\"run\",\"quality\":\"uncertain\"}");
        ws_send(in, "{\"topic\":\"other/x\",\"value\":1}");
        CHECKM(WAIT_FOR(tag_num("WebSocket/plant/line1/temp") == 21.5, 3000), "message -> tag");
        CHECKM(WAIT_FOR(tag_field_is("WebSocket/plant/line1/state", "quality", "uncertain"), 2000), "envelope quality");
        CHECKM(!tag_exists("WebSocket/other/x"), "topic filter");
        UA_Client *ua = ua_connect();
        if (ua) {
            UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
            int64_t t = now_ms();
            ua_write_double(ua, ns, "WebSocket/plant/line1/temp", 30.25);
            cJSON *w = ws_wait(in, "plant/line1/temp", t, "value", "30.25", 3000);
            CHECKM(w != NULL, "OPC UA write -> write-back message (no topic_suffix)");
            if (!w) {
                char *all = gw_json_print(in->msgs);
                fprintf(stderr, "    received: %.600s\n", all);
                free(all);
            }
            cJSON_Delete(w);
            /* the peer answers the command */
            pthread_t th;
            cmdctx cc = {in, now_ms()};
            pthread_create(&th, NULL, answer, &cc);
            bool ok = false;
            UA_StatusCode st = ua_call1(ua, ns, "WebSocket/Line1", "WebSocket/Line1/Start", 3, &ok);
            pthread_join(th, NULL);
            CHECKM(st == UA_STATUSCODE_GOOD && ok, "command over WebSocket (%s)", UA_StatusCode_name(st));
            UA_Client_disconnect(ua);
            UA_Client_delete(ua);
        }
        ws_close(in);
    }
    wsc *out = ws_open("/api/v1/connectors/wsout/ws?token=" WS_TOKEN);
    CHECKM(out != NULL, "outbound peer connects");
    if (out) {
        sleep_ms(200);
        int64_t t = now_ms();
        put_value("Line1/Speed", "1.25");
        cJSON *d = ws_wait(out, "ws/Hub/Line1/Speed", t, "value", "1.25", 3000);
        CHECKM(d && gw_str_eq(gw_json_str(d, "quality", NULL), "good"), "tag change -> WebSocket message");
        cJSON_Delete(d);
        t = now_ms();
        ws_send(out, "{\"topic\":\"ws/Hub/Line1/Speed/set\",\"value\":9.0}");
        d = ws_wait(out, "ws/Hub/Line1/Speed/set/result", t, NULL, NULL, 3000);
        CHECKM(d && cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(d, "value"), "ok")), "set -> result");
        cJSON_Delete(d);
        CHECKM(WAIT_FOR(tag_num("Line1/Speed") == 9.0, 1000), "set wrote the node");
        t = now_ms();
        ws_send(out, "{\"topic\":\"ws/Demo/Add/$call\",\"id\":5,\"args\":{\"a\":2,\"b\":3.5}}");
        d = ws_wait(out, "ws/Demo/Add/$call/result", t, NULL, NULL, 3000);
        const cJSON *res = cJSON_GetObjectItem(d, "value");
        CHECKM(gw_json_num(res, "id", 0) == 5 && gw_str_eq(gw_json_str(res, "status", NULL), "Good") &&
                   gw_json_num(cJSON_GetObjectItem(res, "outputs"), "sum", 0) == 5.5,
               "$call over WebSocket -> result");
        cJSON_Delete(d);
        ws_close(out);
    }
    stop(&server_pid);
}

/* ---- sparkplug-to-opcua */

static void test_sparkplug_to_opcua(void) {
    char *c = cfg("\"demo\":{\"methods\":false,\"events\":false},\"hub\":{" HUB_AUTH
                  "\"connectors\":[{\"id\":\"sph\",\"kind\":\"sparkplug\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\",\"role\":\"host\",\"host_id\":\"H1\",\"groups\":[\"G1\"]}}],"
                  "\"bridges\":[{\"id\":\"spin\",\"type\":\"sparkplug-to-opcua\",\"source\":{\"connector\":\"sph\",\"exclude\":[\"*/Secret\"]},"
                  "\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"G1/N1/D1/Temp\"]},\"remove_grace_s\":1}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    const char *subs[] = {"spBv1.0/G1/#", NULL};
    peer *p = peer_new("e2e-spin", NULL, subs);
    cJSON *v3 = cJSON_CreateNumber(3), *vf = cJSON_CreateFalse(), *v10 = cJSON_CreateNumber(10), *v1 = cJSON_CreateNumber(1);
    gw_sp_out nb[] = {{.name = "bdSeq", .datatype = GW_SP_INT64, .value = v3},
                      {.name = GW_SP_REBIRTH, .datatype = GW_SP_BOOLEAN, .value = vf},
                      {.name = "Uptime", .datatype = GW_SP_INT64, .value = v10, .has_alias = true, .alias = 1},
                      {.name = "Secret", .datatype = GW_SP_INT32, .value = v1, .has_alias = true, .alias = 9}};
    sp_publish(p, "spBv1.0/G1/NBIRTH/N1", nb, 4, 0);
    cJSON *temp = gw_json_float(20.5), *props = cJSON_Parse("{\"engUnit\":\"C\",\"engLow\":0.0,\"engHigh\":100.0}");
    cJSON *mode = cJSON_CreateNumber(-3);
    gw_sp_out db[] = {{.name = "Temp", .datatype = GW_SP_DOUBLE, .value = temp, .has_alias = true, .alias = 2, .properties = props},
                      {.name = "Mode", .datatype = GW_SP_INT8, .value = mode, .has_alias = true, .alias = 3},
                      {.name = "Blob", .datatype = GW_SP_FILE, .value = NULL, .has_alias = true, .alias = 4}};
    sp_publish(p, "spBv1.0/G1/DBIRTH/N1/D1", db, 3, 1);
    CHECKM(WAIT_FOR(tag_num("Sparkplug/G1/N1/D1/Temp") == 20.5, 4000), "DBIRTH -> tag");
    cJSON *t = tag("Sparkplug/G1/N1/D1/Temp");
    CHECKM(gw_str_eq(gw_json_str(t, "unit", NULL), "C") && gw_json_num(cJSON_GetObjectItem(t, "eu_range"), "high", 0) == 100 &&
               gw_str_eq(gw_json_str(t, "access", NULL), "readwrite"),
           "unit, EU range and access from the properties");
    cJSON_Delete(t);
    CHECKM(tag_num("Sparkplug/G1/N1/Uptime") == 10, "NBIRTH metric");
    CHECKM(!tag_exists("Sparkplug/G1/N1/Secret") && !tag_exists("Sparkplug/G1/N1/Node Control/Rebirth"), "exclude and control metrics");
    CHECKM(tag_field_is("Sparkplug/G1/N1/D1/Mode", "access", "read"), "not allow-listed -> read-only");
    CHECKM(tag_value_json("Sparkplug/G1/N1/D1/_Online", "true"), "_Online");
    CHECKM(!tag_exists("Sparkplug/G1/N1/D1/Blob"), "File metric skipped");
    cJSON *t2 = gw_json_float(21.25);
    gw_sp_out dd[] = {{.datatype = GW_SP_DOUBLE, .value = t2, .has_alias = true, .alias = 2, .without_type = true}};
    sp_publish(p, "spBv1.0/G1/DDATA/N1/D1", dd, 1, 2);
    CHECKM(WAIT_FOR(tag_num("Sparkplug/G1/N1/D1/Temp") == 21.25, 3000), "DDATA by alias");
    UA_Client *ua = ua_connect();
    if (ua) {
        UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
        int64_t t0 = now_ms();
        CHECKM(ua_write_double(ua, ns, "Sparkplug/G1/N1/D1/Temp", 42.0) == UA_STATUSCODE_GOOD, "OPC UA write");
        CHECKM(wait_msg(p, "spBv1.0/G1/DCMD/N1/D1", t0, sp_metric_num, "Temp=42", 3000, NULL), "write -> DCMD");
        t0 = now_ms();
        UA_StatusCode st = UA_Client_call(ua, UA_NODEID_STRING(ns, "folder:Sparkplug/G1/N1"),
                                          UA_NODEID_STRING(ns, "method:Sparkplug/G1/N1/Rebirth"), 0, NULL, NULL, NULL);
        CHECKM(st == UA_STATUSCODE_GOOD && wait_msg(p, "spBv1.0/G1/NCMD/N1", t0, sp_has_metric, GW_SP_REBIRTH, 3000, NULL),
               "Rebirth() -> NCMD (%s)", UA_StatusCode_name(st));
        UA_Client_disconnect(ua);
        UA_Client_delete(ua);
    }
    sp_publish(p, "spBv1.0/G1/DDEATH/N1/D1", NULL, 0, 3);
    CHECKM(WAIT_FOR(tag_field_is("Sparkplug/G1/N1/D1/Temp", "quality", "uncertain"), 3000), "DDEATH -> uncertain");
    CHECKM(tag_value_json("Sparkplug/G1/N1/D1/_Online", "false"), "_Online false");
    cJSON *items[] = {v3, vf, v10, v1, temp, props, mode, t2};
    for (size_t i = 0; i < sizeof items / sizeof *items; i++) cJSON_Delete(items[i]);
    peer_free(p);
    stop(&server_pid);
}

/* ---- opcua-to-sparkplug */

static void test_opcua_to_sparkplug(void) {
    char *c = cfg("\"demo\":{\"methods\":true,\"events\":true},\"hub\":{" HUB_AUTH
                  "\"tags\":[{\"name\":\"Line1/Speed\",\"datatype\":\"double\",\"unit\":\"m/s\",\"eu_range\":{\"low\":0,\"high\":10}},"
                  "{\"name\":\"Line1/Count\",\"datatype\":\"int32\",\"access\":\"read\"},{\"name\":\"Top\",\"datatype\":\"string\"}],"
                  "\"connectors\":[{\"id\":\"spe\",\"kind\":\"sparkplug\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\",\"role\":\"edge\",\"group_id\":\"GE\",\"edge_node_id\":\"E1\"}}],"
                  "\"bridges\":[{\"id\":\"uasp\",\"type\":\"opcua-to-sparkplug\","
                  "\"source\":{\"connector\":\"local\",\"roots\":[\"nsu=urn:opcua-server:hub;s=folder:\",\"nsu=urn:opcua-server:demo;s=Demo\"]},"
                  "\"target\":{\"connector\":\"spe\",\"devices\":{\"per_folder\":1}},"
                  "\"options\":{\"write_back\":{\"enabled\":true,\"allow\":[\"Hub/Line1/Speed\"]},\"methods\":{\"allow\":[\"Demo/Add\"]},"
                  "\"events\":{\"notifiers\":[\"i=2253\"]},\"batch_ms\":100,\"rescan_interval_s\":3,\"remove_grace_s\":1}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    const char *subs[] = {"spBv1.0/GE/#", NULL};
    peer *p = peer_new("e2e-uasp", NULL, subs);
    nknown = 0;
    int64_t t0 = now_ms();
    cJSON *tr = cJSON_CreateTrue();
    gw_sp_out rb[] = {{.name = GW_SP_REBIRTH, .datatype = GW_SP_BOOLEAN, .value = tr}};
    sp_publish(p, "spBv1.0/GE/NCMD/E1", rb, 1, -1);
    msg nb = {0}, db = {0}, eb = {0};
    gw_sp_payload pl;
    bool got = wait_msg(p, "spBv1.0/GE/NBIRTH/E1", t0, NULL, NULL, 4000, &nb) && sp_decode_msg(&nb, &pl);
    CHECKM(got, "Rebirth -> NBIRTH");
    if (got) {
        sp_learn(&pl);
        const gw_sp_metric *top = sp_metric(&pl, "Hub/Top");
        CHECKM(top && top->datatype == GW_SP_STRING, "variable outside a device folder -> node metric");
        CHECKM(sp_metric(&pl, "Methods/Demo/Add/Execute") && sp_metric(&pl, "Methods/Demo/Add/In/a") &&
                   sp_metric(&pl, "Methods/Demo/Add/Out/sum") && sp_metric(&pl, "Methods/Demo/Add/Status"),
               "method command metrics");
        gw_sp_payload_clear(&pl);
    }
    got = wait_msg(p, "spBv1.0/GE/DBIRTH/E1/Line1", t0, NULL, NULL, 3000, &db) && sp_decode_msg(&db, &pl);
    CHECKM(got, "DBIRTH of device Line1");
    if (got) {
        sp_learn(&pl);
        const gw_sp_metric *sp = sp_metric(&pl, "Speed"), *cn = sp_metric(&pl, "Count");
        CHECKM(sp && sp->datatype == GW_SP_DOUBLE && gw_str_eq(gw_json_str(sp->properties, "engUnit", NULL), "m/s") &&
                   gw_json_num(sp->properties, "engHigh", 0) == 10 && !cJSON_GetObjectItem(sp->properties, "readOnly"),
               "Speed: Double with engUnit/engHigh, writable");
        CHECKM(cn && cn->datatype == GW_SP_INT32 && cJSON_IsTrue(cJSON_GetObjectItem(cn->properties, "readOnly")),
               "Count: Int32, readOnly");
        gw_sp_payload_clear(&pl);
    }
    got = wait_msg(p, "spBv1.0/GE/DBIRTH/E1/Events", t0, sp_has_metric, "Events/Server", 3000, &eb);
    CHECKM(got, "Events device with Events/Server");
    if (got && sp_decode_msg(&eb, &pl)) {
        sp_learn(&pl);
        gw_sp_payload_clear(&pl);
    }
    int64_t t1 = now_ms();
    put_value("Line1/Speed", "1");
    put_value("Line1/Speed", "2");
    put_value("Line1/Speed", "3");
    CHECKM(wait_msg(p, "spBv1.0/GE/DDATA/E1/Line1", t1, sp_metric_num, "Speed=3", 3000, NULL), "DDATA with the latest value");
    CHECKM(count_msgs(p, "spBv1.0/GE/DDATA/E1/Line1", t1) <= 2, "batched (%d DDATA for 3 changes)",
           count_msgs(p, "spBv1.0/GE/DDATA/E1/Line1", t1));
    cJSON *v75 = gw_json_float(7.5), *v5 = cJSON_CreateNumber(5);
    gw_sp_out cmd[] = {{.name = "Speed", .datatype = GW_SP_DOUBLE, .value = v75}};
    sp_publish(p, "spBv1.0/GE/DCMD/E1/Line1", cmd, 1, -1);
    CHECKM(WAIT_FOR(tag_num("Line1/Speed") == 7.5, 2000), "DCMD -> OPC UA write");
    gw_sp_out cmd2[] = {{.name = "Count", .datatype = GW_SP_INT32, .value = v5}};
    sp_publish(p, "spBv1.0/GE/DCMD/E1/Line1", cmd2, 1, -1);
    CHECKM(WAIT_FOR(bridge_num("uasp", "writes_rejected") >= 1, 2000), "DCMD to a read-only metric rejected");
    int64_t t2 = now_ms();
    cJSON *a = gw_json_float(2), *b = gw_json_float(3.5), *id = cJSON_CreateNumber(42);
    gw_sp_out call[] = {{.name = "Methods/Demo/Add/In/a", .datatype = GW_SP_DOUBLE, .value = a},
                        {.name = "Methods/Demo/Add/In/b", .datatype = GW_SP_DOUBLE, .value = b},
                        {.name = "Methods/Demo/Add/CallId", .datatype = GW_SP_INT64, .value = id},
                        {.name = "Methods/Demo/Add/Execute", .datatype = GW_SP_BOOLEAN, .value = tr}};
    sp_publish(p, "spBv1.0/GE/NCMD/E1", call, 4, -1);
    msg r = {0};
    got = wait_msg(p, "spBv1.0/GE/NDATA/E1", t2, sp_metric_num, "Methods/Demo/Add/Out/sum=5.5", 3000, &r);
    bool good = false;
    if (got && sp_decode_msg(&r, &pl)) {
        const gw_sp_metric *st = sp_metric(&pl, "Methods/Demo/Add/Status"), *ci = sp_metric(&pl, "Methods/Demo/Add/CallId");
        good = st && gw_str_eq(cJSON_GetStringValue(st->value), "Good") && ci && cJSON_IsNumber(ci->value) &&
               ci->value->valuedouble == 42;
        gw_sp_payload_clear(&pl);
    }
    CHECKM(got && good, "Execute -> Out/sum 5.5, Status Good, CallId echoed");
    CHECKM(wait_msg(p, "spBv1.0/GE/DDATA/E1/Events", t2, sp_has_metric, "Events/Server", 7000, NULL), "event -> DDATA");
    int64_t t3 = now_ms();
    api("POST", "/tags", "{\"name\":\"Line1/Temp\",\"datatype\":\"float\"}", NULL);
    CHECKM(wait_msg(p, "spBv1.0/GE/DBIRTH/E1/Line1", t3, sp_has_metric, "Temp", 6000, NULL), "new variable -> DBIRTH");
    t3 = now_ms();
    api("DELETE", "/tags/Line1%2FTemp", NULL, NULL);
    CHECKM(wait_msg(p, "spBv1.0/GE/DBIRTH/E1/Line1", t3, sp_lacks_metric, "Temp", 8000, NULL), "removed variable -> DBIRTH");
    long s = api("POST", "/bridges",
                 "{\"id\":\"uasp2\",\"type\":\"opcua-to-sparkplug\",\"source\":{\"connector\":\"local\",\"roots\":[\"nsu=urn:opcua-server:hub;s=folder:\"]},"
                 "\"target\":{\"connector\":\"spe\",\"devices\":[{\"device_id\":\"Dev2\",\"include\":[\"Hub/Top\"]}]}}",
                 NULL);
    CHECKM(s == 201 && wait_msg(p, "spBv1.0/GE/DBIRTH/E1/Dev2", t3, sp_has_metric, "Top", 4000, NULL), "device list -> Dev2");
    int64_t t4 = now_ms();
    s = api("DELETE", "/bridges/uasp2", NULL, NULL);
    CHECKM(wait_msg(p, "spBv1.0/GE/DDEATH/E1/Dev2", t4, NULL, NULL, 3000, NULL), "deleting the bridge -> DDEATH");
    msg_clear(&nb);
    msg_clear(&db);
    msg_clear(&eb);
    msg_clear(&r);
    cJSON *items[] = {tr, v75, v5, a, b, id};
    for (size_t i = 0; i < sizeof items / sizeof *items; i++) cJSON_Delete(items[i]);
    peer_free(p);
    stop(&server_pid);
}


/* ---- throughput: 1000 changes/s over 100 tags, MQTT -> route -> tag -> OPC UA subscription */

#define LOAD_TAGS 100
static int load_counts[LOAD_TAGS];

static void on_load(UA_Client *c, UA_UInt32 sub, void *subctx, UA_UInt32 mon, void *monctx, UA_DataValue *dv) {
    (void)c, (void)sub, (void)subctx, (void)mon;
    if (dv->hasValue && UA_Variant_hasScalarType(&dv->value, &UA_TYPES[UA_TYPES_DOUBLE]) && *(UA_Double *)dv->value.data > 0)
        load_counts[(intptr_t)monctx]++;
}

typedef struct {
    peer *p;
    int seconds, sent;
    int64_t elapsed;
} load_ctx;

static void *load_publisher(void *arg) {
    load_ctx *l = arg;
    int per_tag = 1000 / LOAD_TAGS;
    int64_t start = now_ms();
    for (int tick = 0; tick < l->seconds * per_tag; tick++) {
        char topic[32], val[32];
        snprintf(val, sizeof val, "%d.0", tick + 1);
        for (int i = 0; i < LOAD_TAGS; i++) {
            snprintf(topic, sizeof topic, "e2e/load/T%03d", i);
            mosquitto_publish_v5(l->p->m, NULL, topic, (int)strlen(val), val, 0, false, NULL);
            l->sent++;
        }
        int64_t delay = start + (int64_t)(tick + 1) * 1000 / per_tag - now_ms();
        if (delay > 0) sleep_ms((int)delay);
    }
    l->elapsed = now_ms() - start;
    return NULL;
}

static void test_throughput(void) {
    const char *env = getenv("E2E_THROUGHPUT_S");
    int seconds = env ? atoi(env) : 5;
    if (seconds <= 0) {
        fprintf(stderr, "  skipped (E2E_THROUGHPUT_S=0)\n");
        return;
    }
    char *c = cfg("\"demo\":{\"methods\":false,\"events\":false},\"hub\":{" HUB_AUTH
                  "\"connectors\":[{\"id\":\"mq\",\"kind\":\"mqtt\",\"config\":{\"broker_url\":\"mqtt://127.0.0.1:%3$d\"}}]}}");
    bool up = start_server(c);
    free(c);
    CHECKM(up, "server starts");
    if (!up) return;
    for (int i = 0; i < LOAD_TAGS; i++) {
        char body[96];
        snprintf(body, sizeof body, "{\"name\":\"Load/T%03d\",\"datatype\":\"double\"}", i);
        api("POST", "/tags", body, NULL);
    }
    long s = api("POST", "/routes", "{\"id\":\"load\",\"source\":\"mq:e2e/load/+\",\"target\":\"tag:Load\",\"tag_template\":\"{tag}/{1}\"}", NULL);
    CHECKM(s == 201, "100 tags and a wildcard route (%ld)", s);
    UA_Client *ua = ua_connect();
    if (!ua) {
        CHECKM(false, "OPC UA client connects");
        stop(&server_pid);
        return;
    }
    UA_UInt16 ns = ua_ns(ua, "urn:opcua-server:hub");
    UA_CreateSubscriptionRequest sreq = UA_CreateSubscriptionRequest_default();
    sreq.requestedPublishingInterval = 100;
    sreq.requestedMaxKeepAliveCount = 50;
    sreq.maxNotificationsPerPublish = 0;
    UA_CreateSubscriptionResponse sresp = UA_Client_Subscriptions_create(ua, sreq, NULL, NULL, NULL);
    int monitored = 0;
    for (int i = 0; i < LOAD_TAGS; i++) {
        char id[32];
        snprintf(id, sizeof id, "Load/T%03d", i);
        UA_MonitoredItemCreateRequest m = UA_MonitoredItemCreateRequest_default(UA_NODEID_STRING(ns, id));
        m.requestedParameters.samplingInterval = 0;
        m.requestedParameters.queueSize = 50;
        UA_MonitoredItemCreateResult r = UA_Client_MonitoredItems_createDataChange(
            ua, sresp.subscriptionId, UA_TIMESTAMPSTORETURN_SOURCE, m, (void *)(intptr_t)i, on_load, NULL);
        monitored += r.statusCode == UA_STATUSCODE_GOOD;
    }
    CHECKM(monitored == LOAD_TAGS, "100 monitored items");
    const char *subs[] = {NULL};
    peer *p = peer_new("e2e-load", NULL, subs);
    int64_t settle = now_ms() + 1000;
    while (now_ms() < settle) UA_Client_run_iterate(ua, 50);
    memset(load_counts, 0, sizeof load_counts);
    load_ctx l = {p, seconds, 0, 0};
    pthread_t th;
    pthread_create(&th, NULL, load_publisher, &l);
    int64_t end = now_ms() + seconds * 1000 + 15000;
    int expected = seconds * (1000 / LOAD_TAGS);
    for (;;) {
        UA_Client_run_iterate(ua, 50);
        if (l.elapsed) {
            bool all = true;
            for (int i = 0; i < LOAD_TAGS && all; i++) all = load_counts[i] >= expected;
            if (all || now_ms() > end) break;
        }
    }
    pthread_join(th, NULL);
    long received = 0, missing = 0;
    for (int i = 0; i < LOAD_TAGS; i++) {
        received += load_counts[i];
        missing += load_counts[i] < expected ? expected - load_counts[i] : 0;
    }
    double rate = l.elapsed ? l.sent * 1000.0 / (double)l.elapsed : 0;
    fprintf(stderr, "    sent %d in %.1f s (%.0f/s), received %ld over OPC UA\n", l.sent, (double)l.elapsed / 1000, rate, received);
    CHECKM(rate >= 900, "published at 1000 changes/s (%.0f/s)", rate);
    CHECKM(missing == 0, "every change reached the OPC UA subscription (%ld missing)", missing);
    UA_Client_disconnect(ua);
    UA_Client_delete(ua);
    peer_free(p);
    stop(&server_pid);
}

/* ---- OPC UA users with password_env */

static UA_StatusCode ua_login(const char *user, const char *password) {
    UA_ClientConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.logging = UA_Log_Stdout_new(UA_LOGLEVEL_FATAL);
    UA_ClientConfig_setDefault(&cfg);
    UA_Client *c = UA_Client_newWithConfig(&cfg);
    char url[64];
    snprintf(url, sizeof url, "opc.tcp://127.0.0.1:%d", ua_port);
    UA_StatusCode rc = user ? UA_Client_connectUsername(c, url, user, password) : UA_Client_connect(c, url);
    UA_Client_delete(c);
    return rc;
}

static void test_password_env(void) {
    scenario_no++;
    char path[300], log[300];
    snprintf(path, sizeof path, "%s/config%d.json", workdir, scenario_no);
    snprintf(log, sizeof log, "%s/server%d.log", workdir, scenario_no);
    FILE *f = fopen(path, "w");
    fprintf(f,
            "{\"endpoint\":{\"port\":%d},\"security\":{\"policies\":[\"None\"]},"
            "\"auth\":{\"anonymous\":false,\"username_password\":[{\"user\":\"admin\",\"password_env\":\"E2E_ADMIN_PASSWORD\"}]}}",
            ua_port);
    fclose(f);
    char *argv[] = {(char *)server_bin, "--config", path, NULL};

    unsetenv("E2E_ADMIN_PASSWORD");
    server_pid = spawn(argv, log);
    int status = 0;
    pid_t done = 0;
    for (int i = 0; i < 50 && !(done = waitpid(server_pid, &status, WNOHANG)); i++) sleep_ms(100);
    CHECKM(done == server_pid && WIFEXITED(status) && WEXITSTATUS(status) == 1,
           "unset password_env variable: server refuses to start (exit 1)");
    if (done == server_pid) server_pid = 0;
    else stop(&server_pid);

    setenv("E2E_ADMIN_PASSWORD", "from-env-123", 1);
    server_pid = spawn(argv, log);
    unsetenv("E2E_ADMIN_PASSWORD");
    if (!WAIT_FOR(port_open(ua_port), 10000)) {
        CHECKM(false, "server with password_env starts");
        stop(&server_pid);
        return;
    }
    CHECKM(ua_login("admin", "from-env-123") == UA_STATUSCODE_GOOD, "login with the password from the environment");
    CHECKM(ua_login("admin", "wrong") == UA_STATUSCODE_BADUSERACCESSDENIED, "wrong password is refused");
    CHECKM(ua_login("admin", "") != UA_STATUSCODE_GOOD, "empty password is refused");
    CHECKM(ua_login(NULL, NULL) != UA_STATUSCODE_GOOD, "anonymous is refused");
    stop(&server_pid);
}

/* ================================================================== main */

/* $E2E_ONLY: run only the scenarios whose name contains it */
#define SCENARIO(fn)                                                         \
    do {                                                                     \
        const char *_only = getenv("E2E_ONLY");                             \
        if (!_only || strstr(#fn, _only)) RUN(fn);                           \
    } while (0)

static void cleanup(void) {
    stop(&server_pid);
    stop(&broker_pid);
}

static void on_signal(int sig) {
    (void)sig;
    cleanup();
    _exit(2);
}

int main(int argc, char **argv) {
    if (argc > 1) server_bin = argv[1];
    if (access(server_bin, X_OK)) {
        fprintf(stderr, "no server binary at %s\n", server_bin);
        return 2;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);
    atexit(cleanup);
    snprintf(workdir, sizeof workdir, "/tmp/opcua-e2e-XXXXXX");
    if (!mkdtemp(workdir)) return 2;
    base_port = 30000 + (int)(getpid() % 3000) * 10;
    ua_port = base_port;
    http_port = base_port + 1;
    mq_port = base_port + 2;
    curl_global_init(CURL_GLOBAL_DEFAULT);
    mosquitto_lib_init();
    fprintf(stderr, "e2e: %s, logs in %s\n", server_bin, workdir);
    bool broker = start_broker();
    SCENARIO(test_password_env);
    SCENARIO(test_websocket);
    if (broker) {
        SCENARIO(test_mqtt_to_opcua);
        SCENARIO(test_opcua_to_mqtt);
        SCENARIO(test_sparkplug_to_opcua);
        SCENARIO(test_opcua_to_sparkplug);
        SCENARIO(test_throughput);
    } else {
        fprintf(stderr, "SKIP MQTT and Sparkplug scenarios: no mosquitto (set $MOSQUITTO)\n");
    }
    mosquitto_lib_cleanup();
    curl_global_cleanup();
    TEST_MAIN_END();
}
