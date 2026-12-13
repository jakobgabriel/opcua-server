#define _GNU_SOURCE
#include "gw_kube.h"

#include <curl/curl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_core.h"
#include "gw_loop.h"

#define SA_DIR "/var/run/secrets/kubernetes.io/serviceaccount"

struct gw_kube {
    gw_gateway *gw;
    gw_loop *io;
    CURL *curl; /* io thread */
    char *url, *token_file, *ca_file, *ns;
    long timeout_ms;
    atomic_bool stopped;
};

typedef struct {
    gw_kube *k;
    char *method, *path, *content_type, *body;
    gw_kube_done fn;
    void *ctx;
    void (*free_ctx)(void *);
    bool called; /* fn ran and took ctx and resp */
    /* result */
    long status;
    cJSON *resp;
    char *error;
} kreq;

static pthread_once_t g_curl = PTHREAD_ONCE_INIT;
static void curl_init(void) { curl_global_init(CURL_GLOBAL_DEFAULT); }

static char *read_small(const char *path, size_t max) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    char *buf = malloc(max + 1);
    size_t n = fread(buf, 1, max, f);
    fclose(f);
    buf[n] = 0;
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) buf[--n] = 0;
    return buf;
}

char *gw_kube_sa_namespace(void) {
    char *ns = read_small(SA_DIR "/namespace", 253);
    if (ns && !*ns) {
        free(ns);
        ns = NULL;
    }
    return ns;
}

static void kreq_free(kreq *r) {
    if (!r->called && r->free_ctx) r->free_ctx(r->ctx);
    free(r->method);
    free(r->path);
    free(r->content_type);
    free(r->body);
    cJSON_Delete(r->resp);
    free(r->error);
    free(r);
}

typedef struct {
    gw_sb sb;
    bool over;
} sink;

static size_t collect(char *ptr, size_t size, size_t n, void *ud) {
    sink *s = ud;
    size_t len = size * n;
    if (s->sb.len + len > GW_KUBE_MAX_BODY) {
        s->over = true;
        return 0; /* aborts the transfer */
    }
    gw_sb_addn(&s->sb, ptr, len);
    return len;
}

static void deliver(void *arg) {
    kreq *r = arg;
    if (!atomic_load(&r->k->stopped)) {
        r->called = true;
        r->fn(r->k->gw, r->ctx, r->status, r->resp, r->error);
        r->resp = NULL; /* the callee's */
    }
    kreq_free(r);
}

static void run_on_io(void *arg) {
    kreq *r = arg;
    gw_kube *k = r->k;
    if (atomic_load(&k->stopped)) {
        kreq_free(r);
        return;
    }
    if (!k->curl) k->curl = curl_easy_init();
    CURL *c = k->curl;
    curl_easy_reset(c);
    char *url = gw_printf("%s%s", k->url, r->path);
    struct curl_slist *h = NULL;
    char *token = k->token_file ? read_small(k->token_file, 16384) : NULL; /* rotated by the kubelet: read each time */
    if (token && *token) {
        char *a = gw_printf("Authorization: Bearer %s", token);
        h = curl_slist_append(h, a);
        memset(a, 0, strlen(a));
        free(a);
    }
    if (token) {
        memset(token, 0, strlen(token));
        free(token);
    }
    h = curl_slist_append(h, "Accept: application/json");
    if (r->content_type) {
        char *ct = gw_printf("Content-Type: %s", r->content_type);
        h = curl_slist_append(h, ct);
        free(ct);
    }
    sink s = {0};
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, r->method);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    if (r->body) {
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, r->body);
        curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)strlen(r->body));
    }
    if (k->ca_file) curl_easy_setopt(c, CURLOPT_CAINFO, k->ca_file);
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, k->timeout_ms);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, k->timeout_ms < 5000 ? k->timeout_ms : 5000L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &s);
    curl_easy_setopt(c, CURLOPT_PROTOCOLS_STR, "http,https");
    CURLcode rc = curl_easy_perform(c);
    if (rc != CURLE_OK) {
        r->status = 0;
        r->error = s.over ? gw_printf("the response is larger than %d bytes", GW_KUBE_MAX_BODY)
                          : gw_printf("%s", curl_easy_strerror(rc));
    } else {
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r->status);
        if (s.sb.len) r->resp = cJSON_ParseWithLength(s.sb.buf, s.sb.len);
    }
    gw_sb_free(&s.sb);
    curl_slist_free_all(h);
    free(url);
    gw_loop_post(k->gw->loop, deliver, r);
}

gw_kube *gw_kube_start(gw_gateway *gw, const cJSON *cfg, gw_err *err) {
    pthread_once(&g_curl, curl_init);
    const char *url = gw_json_str(cfg, "api_url", NULL);
    char *in_cluster = NULL;
    if (!url) {
        const char *host = getenv("KUBERNETES_SERVICE_HOST"), *port = getenv("KUBERNETES_SERVICE_PORT");
        if (!host || !*host) {
            gw_fail_ptr(err, "invalid_config", 422, "/hub/fleet/kubernetes/api_url", "not in a cluster",
                        "hub.fleet.kubernetes needs api_url outside a Kubernetes cluster");
            return NULL;
        }
        in_cluster = strchr(host, ':') ? gw_printf("https://[%s]:%s", host, port && *port ? port : "443")
                                       : gw_printf("https://%s:%s", host, port && *port ? port : "443");
        url = in_cluster;
    }
    if (strncmp(url, "https://", 8) && strncmp(url, "http://", 7)) {
        free(in_cluster);
        gw_fail_ptr(err, "invalid_config", 422, "/hub/fleet/kubernetes/api_url", "http(s) only",
                    "hub.fleet.kubernetes.api_url must be an http:// or https:// URL");
        return NULL;
    }
    gw_kube *k = calloc(1, sizeof *k);
    k->gw = gw;
    k->url = strdup(url);
    size_t n = strlen(k->url);
    while (n && k->url[n - 1] == '/') k->url[--n] = 0;
    free(in_cluster);
    const char *tf = gw_json_str(cfg, "token_file", SA_DIR "/token");
    k->token_file = *tf ? strdup(tf) : NULL;
    const char *ca = gw_json_str(cfg, "ca_file", NULL);
    if (!ca && !strncmp(k->url, "https://", 8)) {
        FILE *f = fopen(SA_DIR "/ca.crt", "rb");
        if (f) {
            fclose(f);
            ca = SA_DIR "/ca.crt";
        }
    }
    k->ca_file = ca ? strdup(ca) : NULL;
    const char *ns = gw_json_str(cfg, "namespace", NULL);
    k->ns = ns ? strdup(ns) : gw_kube_sa_namespace();
    if (!k->ns) k->ns = strdup("default");
    k->timeout_ms = (long)gw_json_num(cfg, "timeout_ms", 10000);
    k->io = gw_loop_new();
    if (!gw_loop_start(k->io)) {
        gw_loop_free(k->io);
        free(k->url);
        free(k->token_file);
        free(k->ca_file);
        free(k->ns);
        free(k);
        gw_fail(err, "internal", 500, "cannot start the Kubernetes client thread");
        return NULL;
    }
    return k;
}

void gw_kube_request(gw_kube *k, const char *method, const char *path, const char *content_type, const char *body,
                     gw_kube_done fn, void *ctx, void (*free_ctx)(void *)) {
    if (!k || atomic_load(&k->stopped)) {
        if (free_ctx) free_ctx(ctx);
        return;
    }
    kreq *r = calloc(1, sizeof *r);
    r->k = k;
    r->method = strdup(method);
    r->path = strdup(path);
    r->content_type = content_type ? strdup(content_type) : NULL;
    r->body = body ? strdup(body) : NULL;
    r->fn = fn;
    r->ctx = ctx;
    r->free_ctx = free_ctx;
    gw_loop_post(k->io, run_on_io, r);
}

const char *gw_kube_namespace(const gw_kube *k) { return k ? k->ns : NULL; }
const char *gw_kube_url(const gw_kube *k) { return k ? k->url : NULL; }

static void cleanup_on_io(void *arg) {
    gw_kube *k = arg;
    if (k->curl) curl_easy_cleanup(k->curl);
    k->curl = NULL;
}

void gw_kube_stop(gw_kube *k) {
    if (!k || atomic_exchange(&k->stopped, true)) return;
    gw_loop_call(k->io, cleanup_on_io, k);
    gw_loop_stop(k->io);
}

void gw_kube_free(gw_kube *k) {
    if (!k) return;
    gw_kube_stop(k);
    gw_loop_free(k->io);
    free(k->url);
    free(k->token_file);
    free(k->ca_file);
    free(k->ns);
    free(k);
}
