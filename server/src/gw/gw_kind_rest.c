/* The "rest" connector kind: poll and push to HTTP/JSON APIs (libcurl), and
 * receive webhooks.
 *
 * Addresses are "[METHOD ]<path>[#<json-pointer>]". METHOD defaults to GET for
 * sources and POST for targets, the path is relative to base_url and the
 * pointer picks the value out of the JSON response. With inbound: true the
 * gateway accepts POST /api/v1/connectors/<id>/inbound/<path> (authenticated by
 * X-Hub-Token when inbound_token is set) and feeds the body to routes whose
 * source is <id>:/<path>. */
#define _GNU_SOURCE
#include <ctype.h>
#include <curl/curl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gw_conn.h"

static const char *const METHODS[] = {"GET", "POST", "PUT", "PATCH", "DELETE", NULL};

typedef struct {
    char *method, *path, *pointer; /* pointer NULL when absent */
} rest_addr;

static void addr_clear(rest_addr *a) {
    free(a->method);
    free(a->path);
    free(a->pointer);
    memset(a, 0, sizeof *a);
}

/* Parse "[METHOD ]path[#pointer]"; returns the reason when invalid (malloc'd). */
static char *parse_address(const char *address, gw_addr_role role, rest_addr *out) {
    memset(out, 0, sizeof *out);
    const char *method = role == GW_ADDR_SOURCE ? "GET" : "POST";
    while (isspace((unsigned char)*address)) address++;
    char *rest = strdup(address);
    size_t n = strlen(rest);
    while (n && isspace((unsigned char)rest[n - 1])) rest[--n] = 0;
    char *sp = strchr(rest, ' ');
    char *path_part = rest;
    char *upper = NULL;
    if (sp) {
        upper = strndup(rest, (size_t)(sp - rest));
        for (char *p = upper; *p; p++) *p = (char)toupper((unsigned char)*p);
        bool known = false;
        for (const char *const *m = METHODS; *m; m++)
            if (!strcmp(*m, upper)) known = true;
        if (!known) {
            char *why = gw_printf("unknown method '%.*s' (use GET, POST, PUT, PATCH, DELETE)", (int)(sp - rest), rest);
            free(upper);
            free(rest);
            return why;
        }
        method = upper;
        path_part = sp + 1;
        while (isspace((unsigned char)*path_part)) path_part++;
    }
    char *hash = strchr(path_part, '#');
    char *path = hash ? strndup(path_part, (size_t)(hash - path_part)) : strdup(path_part);
    char *why = NULL;
    if (path[0] != '/') why = strdup("the path must start with '/'");
    for (char *p = path; !why && *p; p++)
        if (isspace((unsigned char)*p)) why = strdup("the path must not contain spaces");
    if (!why && hash) {
        if (role == GW_ADDR_TARGET) why = strdup("a target address cannot have a #pointer");
        else if (hash[1] && hash[1] != '/') why = strdup("the pointer must start with '/'");
    }
    if (!why) {
        out->method = strdup(method);
        out->path = path;
        out->pointer = hash ? strdup(hash + 1) : NULL;
        path = NULL;
    }
    free(path);
    free(upper);
    free(rest);
    return why;
}

/* ------------------------------------------------------------------ config */

static unsigned caps(const cJSON *config) {
    if (!config) return GW_CAP_READ | GW_CAP_WRITE | GW_CAP_INBOUND;
    unsigned c = 0;
    const char *base = gw_json_str(config, "base_url", NULL);
    if (base && *base) c |= GW_CAP_READ | GW_CAP_WRITE;
    if (gw_json_bool(config, "inbound", false)) c |= GW_CAP_INBOUND;
    return c;
}

static void add_err(cJSON *errs, const char *pointer, const char *msg) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer);
    cJSON_AddStringToObject(e, "message", msg);
    cJSON_AddItemToArray(errs, e);
}

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    const char *base = gw_json_str(config, "base_url", "");
    if (!*base && !gw_json_bool(config, "inbound", false))
        add_err(errs, "/base_url", "set base_url, enable inbound, or both");
    const cJSON *auth = cJSON_GetObjectItem(config, "auth");
    const char *type = gw_json_str(auth, "type", "none");
    const char *needs[3] = {0};
    if (!strcmp(type, "basic")) needs[0] = "username", needs[1] = "password";
    else if (!strcmp(type, "bearer")) needs[0] = "token";
    else if (!strcmp(type, "api_key")) needs[0] = "value";
    for (int i = 0; needs[i]; i++) {
        const char *v = gw_json_str(auth, needs[i], "");
        if (!*v) {
            char *p = gw_printf("/auth/%s", needs[i]), *m = gw_printf("%s is required for %s auth", needs[i], type);
            add_err(errs, p, m);
            free(p);
            free(m);
        }
    }
    const cJSON *tls = cJSON_GetObjectItem(config, "tls");
    if (!!*gw_json_str(tls, "client_cert", "") != !!*gw_json_str(tls, "client_key", ""))
        add_err(errs, "/tls/client_cert", "client_cert and client_key go together");
    return errs;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    rest_addr a;
    char *why = parse_address(address, role, &a);
    addr_clear(&a);
    if (why) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    if (role == GW_ADDR_TARGET && !*gw_json_str(config, "base_url", ""))
        return gw_invalid_address(err, address, "this connector has no base_url to send to");
    return true;
}

/* --------------------------------------------------------------- instance */

typedef struct {
    uint64_t key;
    char *path, *pointer;
} inbound_sub;

typedef struct {
    gw_conn_ctx *x;
    cJSON *config;
    CURL *curl;
    struct curl_slist *headers;
    char *base;
    inbound_sub *subs;
    size_t nsubs;
} rest;

static pthread_once_t g_curl = PTHREAD_ONCE_INIT;
static void curl_init(void) { curl_global_init(CURL_GLOBAL_DEFAULT); }

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    pthread_once(&g_curl, curl_init);
    rest *r = calloc(1, sizeof *r);
    r->x = x;
    r->config = cJSON_Duplicate(config, true);
    if (gw_json_bool(config, "inbound", false) && !*gw_json_str(config, "inbound_token", ""))
        gw_conn_log(x, GW_LOG_WARN, "accepts webhooks without a token; set inbound_token");
    const char *base = gw_json_str(config, "base_url", "");
    if (!*base) return r;
    r->base = strdup(base);
    size_t bl = strlen(r->base);
    while (bl && r->base[bl - 1] == '/') r->base[--bl] = 0;
    r->curl = curl_easy_init();
    const cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(config, "headers")) if (cJSON_IsString(it)) {
        char *h = gw_printf("%s: %s", it->string, it->valuestring);
        r->headers = curl_slist_append(r->headers, h);
        free(h);
    }
    const cJSON *auth = cJSON_GetObjectItem(config, "auth");
    const char *type = gw_json_str(auth, "type", "none");
    if (!strcmp(type, "basic")) {
        curl_easy_setopt(r->curl, CURLOPT_HTTPAUTH, CURLAUTH_BASIC);
        curl_easy_setopt(r->curl, CURLOPT_USERNAME, gw_json_str(auth, "username", ""));
        curl_easy_setopt(r->curl, CURLOPT_PASSWORD, gw_json_str(auth, "password", ""));
    } else if (!strcmp(type, "bearer")) {
        char *h = gw_printf("Authorization: Bearer %s", gw_json_str(auth, "token", ""));
        r->headers = curl_slist_append(r->headers, h);
        free(h);
    } else if (!strcmp(type, "api_key")) {
        char *h = gw_printf("%s: %s", gw_json_str(auth, "header", "X-API-Key"), gw_json_str(auth, "value", ""));
        r->headers = curl_slist_append(r->headers, h);
        free(h);
    }
    const cJSON *tls = cJSON_GetObjectItem(config, "tls");
    const char *ca = gw_json_str(tls, "ca_file", NULL);
    if (ca) curl_easy_setopt(r->curl, CURLOPT_CAINFO, ca);
    const char *cert = gw_json_str(tls, "client_cert", NULL);
    if (cert) {
        curl_easy_setopt(r->curl, CURLOPT_SSLCERT, cert);
        curl_easy_setopt(r->curl, CURLOPT_SSLKEY, gw_json_str(tls, "client_key", ""));
        if (access(cert, R_OK) != 0) {
            gw_fail(err, GW_E_PERMANENT, 0, "TLS setup failed: cannot read %s", cert);
            curl_easy_cleanup(r->curl);
            curl_slist_free_all(r->headers);
            free(r->base);
            cJSON_Delete(r->config);
            free(r);
            return NULL;
        }
    }
    if (gw_json_bool(tls, "insecure_skip_verify", false)) {
        curl_easy_setopt(r->curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(r->curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }
    curl_easy_setopt(r->curl, CURLOPT_TIMEOUT_MS, (long)gw_json_num(config, "timeout_ms", 5000));
    curl_easy_setopt(r->curl, CURLOPT_NOSIGNAL, 1L);
    return r;
}

static void stop(void *d) {
    rest *r = d;
    if (r->curl) curl_easy_cleanup(r->curl);
    curl_slist_free_all(r->headers);
    for (size_t i = 0; i < r->nsubs; i++) {
        free(r->subs[i].path);
        free(r->subs[i].pointer);
    }
    free(r->subs);
    free(r->base);
    cJSON_Delete(r->config);
    free(r);
}

static size_t collect(char *ptr, size_t size, size_t n, void *ud) {
    gw_sb_addn(ud, ptr, size * n);
    return size * n;
}

/* One request; returns the HTTP status, or -1 with *why on a transport error. */
static long request(rest *r, const char *method, const char *path, const char *body, gw_sb *resp, char **why) {
    char *url = gw_printf("%s%s", r->base, path);
    char errbuf[CURL_ERROR_SIZE] = {0};
    struct curl_slist *hdrs = NULL;
    for (struct curl_slist *h = r->headers; h; h = h->next) hdrs = curl_slist_append(hdrs, h->data);
    if (body) hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    hdrs = curl_slist_append(hdrs, "Accept: application/json");
    curl_easy_setopt(r->curl, CURLOPT_URL, url);
    curl_easy_setopt(r->curl, CURLOPT_CUSTOMREQUEST, method);
    curl_easy_setopt(r->curl, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(r->curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(r->curl, CURLOPT_POSTFIELDSIZE, body ? (long)strlen(body) : 0L);
    if (!body) curl_easy_setopt(r->curl, CURLOPT_HTTPGET, strcmp(method, "GET") == 0 ? 1L : 0L);
    curl_easy_setopt(r->curl, CURLOPT_NOBODY, 0L);
    curl_easy_setopt(r->curl, CURLOPT_WRITEFUNCTION, collect);
    curl_easy_setopt(r->curl, CURLOPT_WRITEDATA, resp);
    curl_easy_setopt(r->curl, CURLOPT_ERRORBUFFER, errbuf);
    CURLcode rc = curl_easy_perform(r->curl);
    long status = -1;
    if (rc == CURLE_OK) curl_easy_getinfo(r->curl, CURLINFO_RESPONSE_CODE, &status);
    else *why = strdup(*errbuf ? errbuf : curl_easy_strerror(rc));
    curl_easy_setopt(r->curl, CURLOPT_HTTPHEADER, NULL);
    curl_easy_setopt(r->curl, CURLOPT_ERRORBUFFER, NULL);
    curl_slist_free_all(hdrs);
    free(url);
    return status;
}

static void bad(gw_value *v, const char *fmt, const char *arg) {
    gw_value_init(v, NULL, GW_Q_BAD);
    v->status_detail = gw_printf(fmt, arg);
}

static bool read_values(void *d, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    rest *r = d;
    if (!r->curl) {
        char *m = gw_printf("connector '%s' has no base_url", gw_conn_ctx_id(r->x));
        gw_fail(err, "capability_not_supported", 409, "%s", m);
        free(m);
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        rest_addr a;
        char *why = parse_address(addresses[i], GW_ADDR_SOURCE, &a);
        if (why) {
            gw_invalid_address(err, addresses[i], "%s", why);
            free(why);
            return false;
        }
        gw_sb resp = {0};
        long st = request(r, a.method, a.path, NULL, &resp, &why);
        if (st < 0) {
            gw_fail(err, GW_E_IO, 0, "%s", why);
            free(why);
            gw_sb_free(&resp);
            addr_clear(&a);
            return false;
        }
        if (st < 200 || st >= 300) {
            char code[24];
            snprintf(code, sizeof code, "%ld", st);
            bad(&out[i], "HTTP %s", code);
        } else {
            cJSON *doc = resp.len ? cJSON_ParseWithLength(resp.buf, resp.len) : NULL;
            if (!doc) {
                bad(&out[i], "%s", "response is not JSON");
            } else if (!a.pointer) {
                if (cJSON_IsObject(doc) && cJSON_GetObjectItem(doc, "value")) {
                    gw_err e = {0};
                    if (!gw_value_from_json(doc, &out[i], &e)) {
                        gw_fail(err, GW_E_IO, 0, "%s", e.message ? e.message : "invalid value");
                        gw_err_clear(&e);
                        gw_sb_free(&resp);
                        addr_clear(&a);
                        return false;
                    }
                } else {
                    gw_value_init(&out[i], doc, GW_Q_GOOD);
                }
            } else {
                cJSON *found = gw_json_pointer(doc, a.pointer);
                if (found) gw_value_init(&out[i], cJSON_Duplicate(found, true), GW_Q_GOOD);
                else bad(&out[i], "pointer %s not found", a.pointer);
                cJSON_Delete(doc);
            }
        }
        gw_sb_free(&resp);
        addr_clear(&a);
    }
    return true;
}

static bool write_value(void *d, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    rest *r = d;
    if (!r->curl) {
        gw_fail(err, "capability_not_supported", 409, "connector '%s' has no base_url", gw_conn_ctx_id(r->x));
        return false;
    }
    rest_addr a;
    char *why = parse_address(address, GW_ADDR_TARGET, &a);
    if (why) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    cJSON *doc = gw_str_eq(gw_json_str(options, "body", NULL), "value")
                     ? (v->value ? cJSON_Duplicate(v->value, true) : cJSON_CreateNull())
                     : gw_value_to_json(v);
    char *body = gw_json_print(doc);
    cJSON_Delete(doc);
    int retries = (int)gw_json_num(options, "retries", gw_json_num(r->config, "retries", 2));
    char *last = NULL;
    bool ok = false;
    for (int attempt = 0; attempt <= retries; attempt++) {
        if (attempt) {
            double s = 0.2 * (double)(1 << (attempt - 1));
            usleep((useconds_t)((s < 5 ? s : 5) * 1e6));
        }
        gw_sb resp = {0};
        char *tw = NULL;
        long st = request(r, a.method, a.path, body, &resp, &tw);
        gw_sb_free(&resp);
        free(last);
        if (st < 0) {
            last = tw;
            continue;
        }
        if (st >= 200 && st < 300) {
            last = NULL;
            ok = true;
            break;
        }
        last = gw_printf("HTTP %ld", st);
        if (st < 500 && st != 408 && st != 429) break; /* a client error does not go away by retrying */
    }
    if (!ok) gw_fail(err, GW_E_IO, 0, "%s %s failed: %s", a.method, a.path, last ? last : "");
    free(last);
    free(body);
    addr_clear(&a);
    return ok;
}

/* ---------------------------------------------------------------- inbound */

static bool subscribe(void *d, uint64_t key, const char *address, const cJSON *options, gw_err *err) {
    rest *r = d;
    rest_addr a;
    char *why = parse_address(address, GW_ADDR_SOURCE, &a);
    if (why) {
        gw_invalid_address(err, address, "%s", why);
        free(why);
        return false;
    }
    r->subs = realloc(r->subs, (r->nsubs + 1) * sizeof *r->subs);
    r->subs[r->nsubs++] = (inbound_sub){key, a.path, a.pointer};
    free(a.method);
    return true;
}

static void unsubscribe(void *d, uint64_t key) {
    rest *r = d;
    for (size_t i = 0; i < r->nsubs; i++)
        if (r->subs[i].key == key) {
            free(r->subs[i].path);
            free(r->subs[i].pointer);
            r->subs[i] = r->subs[--r->nsubs];
            return;
        }
}

static bool inbound(void *d, const char *path, const cJSON *body, const cJSON *headers, gw_err *err) {
    rest *r = d;
    const char *token = gw_json_str(r->config, "inbound_token", "");
    if (*token && !gw_consttime_eq(gw_json_str(headers, "x-hub-token", ""), token))
        return gw_fail(err, "unauthorized", 401, "missing or wrong X-Hub-Token");
    size_t hits = 0;
    for (size_t i = 0; i < r->nsubs; i++) {
        inbound_sub *s = &r->subs[i];
        if (strcmp(s->path, path)) continue;
        hits++;
        gw_value v;
        if (s->pointer) {
            cJSON *found = gw_json_pointer((cJSON *)body, s->pointer);
            if (!found) {
                gw_conn_deliver_error(r->x, s->key, path, "pointer %s not found in the webhook body", s->pointer);
                continue;
            }
            gw_value_init(&v, cJSON_Duplicate(found, true), GW_Q_GOOD);
        } else {
            gw_err e = {0};
            if (!gw_value_from_json(cJSON_Duplicate(body, true), &v, &e)) {
                gw_conn_deliver_error(r->x, s->key, path, "%s", e.message ? e.message : "invalid value");
                gw_err_clear(&e);
                continue;
            }
        }
        gw_conn_deliver(r->x, s->key, path, &v);
    }
    if (!hits) return gw_fail(err, "not_found", 404, "no route takes values from %s:%s", gw_conn_ctx_id(r->x), path);
    return true;
}

const gw_conn_kind gw_kind_rest = {
    .kind = "rest",
    .caps = caps,
    .check_config = check_config,
    .validate_address = validate_address,
    .start = start,
    .stop = stop,
    .read = read_values,
    .write = write_value,
    .subscribe = subscribe,
    .unsubscribe = unsubscribe,
    .inbound = inbound,
};
