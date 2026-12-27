#define _GNU_SOURCE
#include "gw_config.h"
#include "gw_scopes.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_conn.h"
#include "gw_schema.h"
#include "gw_util.h"

extern const char gw_res_main_schema[];
extern const char gw_res_openapi[];
extern const char gw_res_kind_ads[], gw_res_kind_bacnet[], gw_res_kind_cip[], gw_res_kind_fins[], gw_res_kind_keyence[], gw_res_kind_melsec[], gw_res_kind_modbus[], gw_res_kind_opcua[], gw_res_kind_panasonic[], gw_res_kind_pccc[], gw_res_kind_mqtt[], gw_res_kind_rest[], gw_res_kind_sparkplug[],
    gw_res_kind_websocket[], gw_res_kind_s7[], gw_res_kind_s7plus[];

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static cJSON *g_main, *g_bridge, *g_kinds;

static void load_resources(void) {
    g_main = cJSON_Parse(gw_res_main_schema);
    if (!g_main) {
        fprintf(stderr, "embedded config schema does not parse\n");
        abort();
    }
    g_bridge = cJSON_CreateObject();
    cJSON_AddItemToObject(g_bridge, "$defs", cJSON_Duplicate(cJSON_GetObjectItem(g_main, "$defs"), true));
    cJSON_AddStringToObject(g_bridge, "$ref", "#/$defs/bridge");
    g_kinds = cJSON_CreateArray();
    /* sorted by id */
    const char *docs[] = {gw_res_kind_ads, gw_res_kind_bacnet, gw_res_kind_cip, gw_res_kind_fins, gw_res_kind_keyence, gw_res_kind_melsec, gw_res_kind_modbus, gw_res_kind_mqtt, gw_res_kind_opcua, gw_res_kind_panasonic, gw_res_kind_pccc, gw_res_kind_rest, gw_res_kind_s7,
                          gw_res_kind_s7plus, gw_res_kind_sparkplug, gw_res_kind_websocket};
    for (size_t i = 0; i < sizeof docs / sizeof *docs; i++) {
        cJSON *d = cJSON_Parse(docs[i]);
        if (!d) {
            fprintf(stderr, "embedded connector kind %zu does not parse\n", i);
            abort();
        }
        cJSON_AddItemToArray(g_kinds, d);
    }
}

const cJSON *gw_main_schema(void) {
    pthread_once(&g_once, load_resources);
    return g_main;
}

const cJSON *gw_bridge_schema(void) {
    pthread_once(&g_once, load_resources);
    return g_bridge;
}

const cJSON *gw_connector_kind_docs(void) {
    pthread_once(&g_once, load_resources);
    return g_kinds;
}

const cJSON *gw_connector_kind_doc(const char *kind) {
    const cJSON *d;
    cJSON_ArrayForEach(d, gw_connector_kind_docs()) if (gw_str_eq(gw_json_str(d, "id", NULL), kind)) return d;
    return NULL;
}

const char *gw_openapi_json(void) { return gw_res_openapi; }

static const char *ROLES[] = {"none", "viewer", "operator", "admin"};
const char *gw_role_name(gw_role r) { return (unsigned)r < 4 ? ROLES[r] : "none"; }
gw_role gw_role_parse(const char *s) {
    for (int i = 1; i < 4; i++)
        if (gw_str_eq(s, ROLES[i])) return (gw_role)i;
    return GW_ROLE_NONE;
}

cJSON *gw_config_validate(const cJSON *doc) {
    cJSON *errors = gw_schema_validate(gw_main_schema(), gw_main_schema(), doc, "");
    /* Connector configs are validated against their kind's schema, as at runtime. */
    const cJSON *conns = cJSON_GetObjectItem(cJSON_GetObjectItem(doc, "hub"), "connectors");
    int i = 0;
    const cJSON *c;
    cJSON_ArrayForEach(c, conns) {
        const char *kind = gw_json_str(c, "kind", NULL);
        const gw_conn_kind *k = kind ? gw_conn_kind_get(kind) : NULL;
        char prefix[64];
        if (kind && !k) {
            snprintf(prefix, sizeof prefix, "/hub/connectors/%d/kind", i);
            cJSON *e = cJSON_CreateObject();
            cJSON_AddStringToObject(e, "pointer", prefix);
            char *m = gw_printf("no connector kind '%s' is registered", kind);
            cJSON_AddStringToObject(e, "message", m);
            free(m);
            cJSON_AddItemToArray(errors, e);
        } else if (k) {
            cJSON *schema = gw_conn_full_schema(kind);
            const cJSON *cfg = cJSON_GetObjectItem(c, "config");
            cJSON *empty = cfg ? NULL : cJSON_CreateObject();
            snprintf(prefix, sizeof prefix, "/hub/connectors/%d/config", i);
            cJSON *more = gw_conn_config_errors(k, schema, cfg ? cfg : empty, prefix);
            cJSON *e;
            while ((e = more->child)) cJSON_AddItemToArray(errors, cJSON_DetachItemViaPointer(more, e));
            cJSON_Delete(more);
            cJSON_Delete(empty);
            cJSON_Delete(schema);
        }
        i++;
    }
    return errors;
}

static bool env_value(const char *name, const char *pointer, const char **out, gw_err *err) {
    const char *v = getenv(name);
    if (!v) {
        char *m = gw_printf("$%s is not set", name);
        gw_fail_ptr(err, "invalid_config", 422, pointer, m, "environment variable %s is not set", name);
        free(m);
        return false;
    }
    *out = v;
    return true;
}

static bool read_text(const char *path, char **out) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    gw_sb sb = {0};
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) gw_sb_addn(&sb, buf, n);
    fclose(f);
    *out = gw_sb_take(&sb);
    return true;
}

static bool load_tokens(const cJSON *auth, gw_config *c, gw_err *err) {
    cJSON *raw = cJSON_CreateArray();
    const cJSON *t;
    cJSON_ArrayForEach(t, cJSON_GetObjectItem(auth, "tokens")) cJSON_AddItemToArray(raw, cJSON_Duplicate(t, true));
    const char *tf = gw_json_str(auth, "tokens_file", NULL);
    if (tf && *tf) {
        char *text = NULL;
        cJSON *data = read_text(tf, &text) ? cJSON_Parse(text) : NULL;
        free(text);
        if (!data) {
            cJSON_Delete(raw);
            return gw_fail_ptr(err, "invalid_config", 422, "/hub/auth/tokens_file", "cannot read tokens file",
                               "cannot read tokens file %s", tf);
        }
        const cJSON *list = cJSON_IsArray(data) ? data : cJSON_GetObjectItem(data, "tokens");
        cJSON_ArrayForEach(t, list) cJSON_AddItemToArray(raw, cJSON_Duplicate(t, true));
        cJSON_Delete(data);
    }
    int n = cJSON_GetArraySize(raw);
    c->tokens = calloc(n ? n : 1, sizeof *c->tokens);
    int i = 0;
    bool ok = true;
    cJSON_ArrayForEach(t, raw) {
        char ptr[64];
        snprintf(ptr, sizeof ptr, "/hub/auth/tokens/%d", i);
        gw_token *tk = &c->tokens[i];
        const char *sha = gw_json_str(t, "token_sha256", NULL), *envn = gw_json_str(t, "token_env", NULL),
                   *plain = gw_json_str(t, "token", NULL);
        if (sha && *sha) {
            snprintf(tk->sha256, sizeof tk->sha256, "%s", sha);
        } else if (envn && *envn) {
            char p2[80];
            snprintf(p2, sizeof p2, "%s/token_env", ptr);
            const char *v;
            if (!env_value(envn, p2, &v, err)) {
                ok = false;
                break;
            }
            gw_sha256_hex(v, tk->sha256);
        } else if (plain && *plain) {
            gw_sha256_hex(plain, tk->sha256);
        } else {
            ok = gw_fail_ptr(err, "invalid_config", 422, ptr, "no token value",
                             "a token needs token, token_env or token_sha256");
            break;
        }
        tk->role = gw_role_parse(gw_json_str(t, "role", NULL));
        if (!tk->role) {
            char p2[80];
            snprintf(p2, sizeof p2, "%s/role", ptr);
            ok = gw_fail_ptr(err, "invalid_config", 422, p2, "must be viewer, operator or admin", "invalid token role");
            break;
        }
        const char *name = gw_json_str(t, "name", NULL);
        tk->name = name ? strdup(name) : gw_printf("token%d", i);
        c->ntokens = ++i;
        const cJSON *sc = cJSON_GetObjectItemCaseSensitive(t, "scopes");
        const char *bad = !sc ? NULL : tk->role != GW_ROLE_OPERATOR ? "only operator tokens have scopes" : gw_scopes_invalid(sc);
        if (bad) {
            ok = gw_fail_ptr(err, "invalid_config", 422, ptr, bad, "invalid scopes of token '%s': %s", tk->name, bad);
            break;
        }
        tk->scopes = sc ? cJSON_Duplicate(sc, true) : NULL;
    }
    cJSON_Delete(raw);
    /* writes are traced back to a token by its name */
    for (int a = 0; ok && a < c->ntokens; a++)
        for (int b = 0; ok && c->tokens[a].scopes && b < c->ntokens; b++)
            if (a != b && !strcmp(c->tokens[a].name, c->tokens[b].name))
                ok = gw_fail_ptr(err, "invalid_config", 422, "/hub/auth/tokens", "names must be unique with scopes",
                                 "two tokens are named '%s': a token with scopes needs a name of its own", c->tokens[a].name);
    return ok;
}

static cJSON *array_or_empty(const cJSON *hub, const char *key) {
    const cJSON *a = cJSON_GetObjectItem(hub, key);
    return cJSON_IsArray(a) ? cJSON_Duplicate(a, true) : cJSON_CreateArray();
}

bool gw_config_parse(const cJSON *doc, const char *source_path, gw_config *out, gw_err *err) {
    memset(out, 0, sizeof *out);
    cJSON *errors = gw_config_validate(doc);
    if (cJSON_GetArraySize(errors) > 0) {
        gw_fail(err, "invalid_config", 422, "config file does not match the schema");
        if (err) {
            cJSON_Delete(err->errors);
            err->errors = errors;
        } else {
            cJSON_Delete(errors);
        }
        return false;
    }
    cJSON_Delete(errors);
    const cJSON *hub = cJSON_GetObjectItem(doc, "hub");
    out->enabled = gw_json_bool(hub, "enabled", true);
    const char *listen = gw_json_str(hub, "listen", "0.0.0.0:8080");
    const char *colon = strrchr(listen, ':');
    out->host = colon && colon > listen ? strndup(listen, (size_t)(colon - listen)) : strdup("0.0.0.0");
    out->port = colon ? atoi(colon + 1) : 8080;
    out->docs_ui = gw_json_bool(hub, "docs_ui", true);
    out->method_timeout_ms = (int)gw_json_num(hub, "method_timeout_ms", 15000);
    const cJSON *lim = cJSON_GetObjectItem(hub, "limits");
    out->limits.http_max_body_bytes = (size_t)gw_json_num(lim, "http_max_body_bytes", 8.0 * 1024 * 1024);
    out->limits.ws_max_message_bytes = (size_t)gw_json_num(lim, "ws_max_message_bytes", 8.0 * 1024 * 1024);
    out->limits.ws_client_queue = (size_t)gw_json_num(lim, "ws_client_queue", 1000);
    out->limits.route_queue = (size_t)gw_json_num(lim, "route_queue", 1000);
    out->limits.bridge_max_inflight = (int)gw_json_num(lim, "bridge_max_inflight", 10000);
    out->limits.state_save_delay_ms = (int)gw_json_num(lim, "state_save_delay_ms", 1000);
    const cJSON *srv = cJSON_GetObjectItem(hub, "server");
    out->write_batch_ms = (int)gw_json_num(hub, "write_batch_ms", gw_json_num(srv, "write_batch_ms", 20));
    if (cJSON_IsObject(srv))
        GW_WARN("hub.server is ignored: the gateway runs inside the server process and needs no client session");
    const cJSON *auth = cJSON_GetObjectItem(hub, "auth");
    out->allow_anonymous = gw_json_bool(auth, "allow_anonymous", false);
    out->persist = gw_json_bool(hub, "persist", false);
    out->state_file = gw_strdup(gw_json_str(hub, "state_file", NULL));
    out->connectors = array_or_empty(hub, "connectors");
    out->tags = array_or_empty(hub, "tags");
    out->routes = array_or_empty(hub, "routes");
    out->bridges = array_or_empty(hub, "bridges");
    out->historizing = gw_json_bool(cJSON_GetObjectItem(doc, "historizing"), "enabled", false);
    out->source_path = gw_strdup(source_path);
    if (!load_tokens(auth, out, err)) {
        gw_config_clear(out);
        return false;
    }
    return true;
}

bool gw_config_load_file(const char *path, cJSON **doc_out, gw_err *err) {
    char *text = NULL;
    if (!read_text(path, &text)) return gw_fail(err, "invalid_config", 422, "cannot read %s", path);
    const char *end = NULL;
    cJSON *doc = cJSON_ParseWithOpts(text, &end, true);
    if (!doc) {
        int line = 1;
        for (const char *p = text; end && p < end; p++)
            if (*p == '\n') line++;
        free(text);
        return gw_fail(err, "invalid_config", 422, "%s is not valid JSON (near line %d)", path, line);
    }
    free(text);
    *doc_out = doc;
    return true;
}

void gw_config_clear(gw_config *c) {
    free(c->host);
    for (int i = 0; i < c->ntokens; i++) {
        free(c->tokens[i].name);
        cJSON_Delete(c->tokens[i].scopes);
    }
    free(c->tokens);
    free(c->state_file);
    free(c->source_path);
    cJSON_Delete(c->connectors);
    cJSON_Delete(c->tags);
    cJSON_Delete(c->routes);
    cJSON_Delete(c->bridges);
    memset(c, 0, sizeof *c);
}
