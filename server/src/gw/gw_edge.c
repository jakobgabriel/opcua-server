#define _GNU_SOURCE
#include "gw_edge.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_conn.h"
#include "gw_core.h"
#include "gw_link.h"
#include "gw_schema.h"
#include "gw_sign.h"
#include "gw_state.h"

#define MAX_MESSAGE (16 * 1024 * 1024)
#define DEFAULT_DEVICE "PLC"

struct gw_edge {
    gw_gateway *gw;
    char *id, *pub, *host_id, *config_file;
    cJSON *broker, *secrets;
    gw_link *link;
    cJSON *applied;          /* the envelope of the applied config, or NULL */
    cJSON *applied_doc;      /* its config document */
    double applied_version;  /* 0: none */
    double rejected_version; /* 0: none or unknown */
    const char *state;       /* waiting_for_config, running, rejected */
    cJSON *errors;           /* array of strings */
    int64_t since;
    char *topic_config, *topic_status;
    uint64_t watch_timer;
    char *plc_state; /* as last reported */
};

/* ------------------------------------------------------------ helpers (no gateway state) */

bool gw_edge_valid_id(const char *s) {
    if (!s || !*s || strlen(s) > 128) return false;
    for (const char *p = s; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' ||
              *p == '_' || *p == '.'))
            return false;
    return true;
}

char *gw_edge_topic(const char *edge_id, const char *leaf) { return gw_printf(GW_EDGE_TOPIC_PREFIX "%s/%s", edge_id, leaf); }

const char *gw_edge_bridge_type(const char *kind) {
    static const char *const MAP[][2] = {{"ads", "ads-to-opcua"},       {"bacnet", "bacnet-to-opcua"},
                                         {"fins", "fins-to-opcua"},     {"cip", "cip-to-opcua"},
                                         {"melsec", "melsec-to-opcua"}, {"modbus", "modbus-to-opcua"},
                                         {"pccc", "pccc-to-opcua"},     {"s7", "s7-to-opcua"},
                                         {"s7plus", "s7plus-to-opcua"}};
    for (size_t i = 0; kind && i < sizeof MAP / sizeof MAP[0]; i++)
        if (!strcmp(kind, MAP[i][0])) return MAP[i][1];
    return NULL;
}

cJSON *gw_edge_open_envelope(const char *payload, size_t len, const char *pub, const char *edge_id, char **why) {
    *why = NULL;
    if (len > MAX_MESSAGE) {
        *why = strdup("the config message is too large");
        return NULL;
    }
    cJSON *env = cJSON_ParseWithLength(payload, len);
    const cJSON *text = cJSON_GetObjectItem(env, "config"), *sig = cJSON_GetObjectItem(env, "signature");
    if (!cJSON_IsObject(env) || !cJSON_IsString(text) || !cJSON_IsString(sig)) {
        cJSON_Delete(env);
        *why = strdup("the config message is not {\"config\": \"...\", \"signature\": \"...\"}");
        return NULL;
    }
    if (!gw_sign_verify(pub, text->valuestring, strlen(text->valuestring), sig->valuestring)) {
        cJSON_Delete(env);
        *why = strdup("the signature does not verify with the central part's public key");
        return NULL;
    }
    cJSON *doc = cJSON_Parse(text->valuestring);
    cJSON_Delete(env);
    const cJSON *v = cJSON_GetObjectItem(doc, "version");
    if (!cJSON_IsObject(doc) || !gw_json_is_int(v) || v->valuedouble < 1 || v->valuedouble > 9007199254740991.0) {
        cJSON_Delete(doc);
        *why = strdup("the config is not an object with an integer version >= 1");
        return NULL;
    }
    if (!gw_str_eq(gw_json_str(doc, "edge_id", NULL), edge_id)) {
        *why = gw_printf("the config is for edge '%s', not '%s'", gw_json_str(doc, "edge_id", "?"), edge_id);
        cJSON_Delete(doc);
        return NULL;
    }
    return doc;
}

char *gw_edge_seal(const cJSON *config, const char *priv) {
    char *text = gw_json_print(config);
    char *sig = gw_sign(priv, text, strlen(text));
    char *out = NULL;
    if (sig) {
        cJSON *env = cJSON_CreateObject();
        cJSON_AddStringToObject(env, "config", text);
        cJSON_AddStringToObject(env, "signature", sig);
        out = gw_json_print(env);
        cJSON_Delete(env);
    }
    free(sig);
    free(text);
    return out;
}

#define SECRET_OPEN "${secret:"

static char *resolve(const char *s, const cJSON *secrets, gw_strv *missing) {
    gw_sb sb = {0};
    const char *p = s;
    for (;;) {
        const char *a = strstr(p, SECRET_OPEN);
        const char *b = a ? strchr(a, '}') : NULL;
        if (!a || !b) break;
        gw_sb_addn(&sb, p, (size_t)(a - p));
        char *name = strndup(a + strlen(SECRET_OPEN), (size_t)(b - a - strlen(SECRET_OPEN)));
        const cJSON *v = cJSON_GetObjectItem(secrets, name);
        if (cJSON_IsString(v)) gw_sb_add(&sb, v->valuestring);
        else if (missing) gw_strv_push(missing, name);
        free(name);
        p = b + 1;
    }
    gw_sb_add(&sb, p);
    return gw_sb_take(&sb);
}

void gw_edge_resolve_secrets(cJSON *doc, const cJSON *secrets, gw_strv *missing) {
    cJSON *it;
    cJSON_ArrayForEach(it, doc) {
        if (cJSON_IsString(it) && strstr(it->valuestring, SECRET_OPEN)) {
            char *r = resolve(it->valuestring, secrets, missing);
            cJSON_SetValuestring(it, r);
            free(r);
        } else if (cJSON_IsObject(it) || cJSON_IsArray(it)) {
            gw_edge_resolve_secrets(it, secrets, missing);
        }
    }
}

/* A secret field must be exactly one reference. */
static bool is_reference(const char *s) {
    size_t n = strlen(s);
    if (!gw_starts_with(s, SECRET_OPEN) || n < strlen(SECRET_OPEN) + 2 || s[n - 1] != '}') return false;
    for (const char *p = s + strlen(SECRET_OPEN); p < s + n - 1; p++)
        if (*p == '}' || *p == '{' || *p == '$') return false;
    return true;
}

/* ------------------------------------------------------------ checks and specs */

static void add_error(cJSON *errors, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void add_error(cJSON *errors, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *m = NULL;
    if (vasprintf(&m, fmt, ap) < 0) m = NULL;
    va_end(ap);
    cJSON_AddItemToArray(errors, cJSON_CreateString(m ? m : "error"));
    free(m);
}

static void add_err(cJSON *errors, const char *what, gw_err *e) {
    gw_sb sb = {0};
    gw_sb_addf(&sb, "%s: %s", what, e->message ? e->message : "invalid");
    const cJSON *x;
    cJSON_ArrayForEach(x, e->errors) {
        const char *ptr = gw_json_str(x, "pointer", ""), *msg = gw_json_str(x, "message", "");
        gw_sb_addf(&sb, "; %s %s", ptr, msg);
    }
    char *s = gw_sb_take(&sb);
    cJSON_AddItemToArray(errors, cJSON_CreateString(s));
    free(s);
}

typedef struct {
    cJSON *plc, *points, *uns, *publish;
} edge_specs;

static void specs_free(edge_specs *s) {
    cJSON_Delete(s->plc);
    cJSON_Delete(s->points);
    cJSON_Delete(s->uns);
    cJSON_Delete(s->publish);
    memset(s, 0, sizeof *s);
}

static const char *device_of(const cJSON *doc) {
    return gw_json_str(cJSON_GetObjectItem(doc, "sparkplug"), "device_id", DEFAULT_DEVICE);
}

/* The four objects of a config document; NULL entries for what cannot be built (errors say why). */
static void build_specs(gw_edge *e, const cJSON *doc, edge_specs *out, cJSON *errors) {
    memset(out, 0, sizeof *out);
    const cJSON *conn = cJSON_GetObjectItem(doc, "connector");
    const char *kind = gw_json_str(conn, "kind", "");
    const char *btype = gw_edge_bridge_type(kind);
    if (!btype) {
        add_error(errors, "connector kind '%s' cannot run at an edge (ads, bacnet, cip, fins, melsec, modbus, pccc, s7, s7plus)", kind);
        return;
    }
    const char *device = device_of(doc);

    out->plc = cJSON_CreateObject();
    cJSON_AddStringToObject(out->plc, "id", "plc");
    cJSON_AddStringToObject(out->plc, "kind", kind);
    cJSON *cfg = cJSON_Duplicate(cJSON_GetObjectItem(conn, "config"), true);
    if (!cJSON_IsObject(cfg)) {
        cJSON_Delete(cfg);
        cfg = cJSON_CreateObject();
    }
    gw_strv missing = {0};
    if (e->secrets) gw_edge_resolve_secrets(cfg, e->secrets, &missing);
    for (size_t i = 0; i < missing.n; i++)
        add_error(errors, "secret '%s' is not in this edge's bootstrap (hub.edge.secrets)", missing.v[i]);
    gw_strv_free(&missing);
    cJSON_AddItemToObject(out->plc, "config", cfg);

    out->points = cJSON_CreateObject();
    cJSON_AddStringToObject(out->points, "id", "points");
    cJSON_AddStringToObject(out->points, "type", btype);
    cJSON *src = cJSON_Duplicate(cJSON_GetObjectItem(doc, "source"), true);
    if (!cJSON_IsObject(src)) {
        cJSON_Delete(src);
        src = cJSON_CreateObject();
    }
    cJSON_DeleteItemFromObject(src, "connector");
    cJSON_DeleteItemFromObject(src, "points");
    cJSON_AddStringToObject(src, "connector", "plc");
    const cJSON *points = cJSON_GetObjectItem(doc, "points");
    cJSON_AddItemToObject(src, "points", cJSON_IsArray(points) ? cJSON_Duplicate(points, true) : cJSON_CreateArray());
    cJSON_AddItemToObject(out->points, "source", src);
    cJSON *tgt = cJSON_AddObjectToObject(out->points, "target");
    cJSON_AddStringToObject(tgt, "root", device);
    cJSON_AddStringToObject(tgt, "name_template", "{root}/{name}");
    const cJSON *opts = cJSON_GetObjectItem(doc, "options");
    cJSON_AddItemToObject(out->points, "options", cJSON_IsObject(opts) ? cJSON_Duplicate(opts, true) : cJSON_CreateObject());

    out->uns = cJSON_CreateObject();
    cJSON_AddStringToObject(out->uns, "id", "uns");
    cJSON_AddStringToObject(out->uns, "kind", "sparkplug");
    cJSON *sc = cJSON_AddObjectToObject(out->uns, "config");
    static const char *const BROKER_KEYS[] = {"broker_url", "username", "password", "tls",
                                              "keepalive_s", "connect_timeout_s", "protocol_version"};
    for (size_t i = 0; i < sizeof BROKER_KEYS / sizeof BROKER_KEYS[0]; i++) {
        const cJSON *v = cJSON_GetObjectItem(e->broker, BROKER_KEYS[i]);
        if (v) cJSON_AddItemToObject(sc, BROKER_KEYS[i], cJSON_Duplicate(v, true));
    }
    cJSON_AddStringToObject(sc, "role", "edge");
    char *cid = gw_printf("%s-sparkplug", e->id); /* unique on the broker: one per edge */
    cJSON_AddStringToObject(sc, "client_id", cid);
    free(cid);
    cJSON_AddStringToObject(sc, "group_id", gw_json_str(cJSON_GetObjectItem(doc, "sparkplug"), "group_id", ""));
    cJSON_AddStringToObject(sc, "edge_node_id", e->id);
    if (e->host_id) cJSON_AddStringToObject(sc, "primary_host_id", e->host_id);

    out->publish = cJSON_CreateObject();
    cJSON_AddStringToObject(out->publish, "id", "publish");
    cJSON_AddStringToObject(out->publish, "type", "opcua-to-sparkplug");
    cJSON *ps = cJSON_AddObjectToObject(out->publish, "source");
    cJSON_AddStringToObject(ps, "connector", "local");
    cJSON *roots = cJSON_AddArrayToObject(ps, "roots");
    char *root = gw_printf("nsu=" GW_HUB_NS_URI ";s=folder:%s", device);
    cJSON_AddItemToArray(roots, cJSON_CreateString(root));
    free(root);
    cJSON *pt = cJSON_AddObjectToObject(out->publish, "target");
    cJSON_AddStringToObject(pt, "connector", "uns");
    cJSON_AddStringToObject(pt, "devices", "per_root");
    cJSON *po = cJSON_AddObjectToObject(out->publish, "options");
    cJSON *allow = cJSON_CreateArray();
    const cJSON *p;
    cJSON_ArrayForEach(p, points) if (gw_json_bool(p, "writable", false)) {
        const char *name = gw_json_str(p, "name", "");
        char *a = gw_printf("%s/%s", device, name), *b = gw_printf("%s/%s/*", device, name);
        cJSON_AddItemToArray(allow, cJSON_CreateString(a));
        cJSON_AddItemToArray(allow, cJSON_CreateString(b));
        free(a);
        free(b);
    }
    cJSON *wb = cJSON_AddObjectToObject(po, "write_back");
    cJSON_AddBoolToObject(wb, "enabled", cJSON_GetArraySize(allow) > 0);
    cJSON_AddItemToObject(wb, "allow", allow);
}

/* Everything that can be checked before anything is changed. */
static void check_doc(gw_edge *e, const cJSON *doc, cJSON *errors) {
    const cJSON *def = gw_json_pointer((cJSON *)gw_main_schema(), "/$defs/edge_config");
    cJSON *serr = gw_schema_validate(gw_main_schema(), def, doc, "");
    const cJSON *x;
    cJSON_ArrayForEach(x, serr) add_error(errors, "%s: %s", gw_json_str(x, "pointer", ""), gw_json_str(x, "message", ""));
    cJSON_Delete(serr);
    if (cJSON_GetArraySize(errors)) return;
    const cJSON *conn = cJSON_GetObjectItem(doc, "connector");
    const char *kind = gw_json_str(conn, "kind", "");
    if (gw_conn_kind_get(kind)) {
        cJSON *schema = gw_conn_full_schema(kind);
        cJSON *vals = gw_schema_secret_values(cJSON_GetObjectItem(conn, "config"), schema);
        cJSON_ArrayForEach(x, vals) if (cJSON_IsString(x) && !is_reference(x->valuestring)) {
            add_error(errors, "/connector/config holds a secret value; reference it as ${secret:<name>}");
            break;
        }
        cJSON_Delete(vals);
        cJSON_Delete(schema);
    }
    edge_specs s;
    build_specs(e, doc, &s, errors);
    gw_err ge = {0};
    if (s.plc && !gw_conns_check(e->gw, s.plc, &ge)) add_err(errors, "connector", &ge);
    gw_err_clear(&ge);
    if (s.uns && !gw_conns_check(e->gw, s.uns, &ge)) add_err(errors, "sparkplug connector", &ge);
    gw_err_clear(&ge);
    if (s.points && !gw_bridges_check(e->gw, s.points, &ge)) add_err(errors, "points", &ge);
    gw_err_clear(&ge);
    specs_free(&s);
}

cJSON *gw_edge_check_config(gw_gateway *gw, const cJSON *doc) {
    cJSON *broker = cJSON_CreateObject();
    cJSON_AddStringToObject(broker, "broker_url", "mqtt://broker.invalid:1883");
    const char *id = gw_json_str(doc, "edge_id", "edge");
    gw_edge tmp = {.gw = gw, .id = (char *)(gw_edge_valid_id(id) ? id : "edge"), .broker = broker};
    cJSON *errors = cJSON_CreateArray();
    check_doc(&tmp, doc, errors);
    cJSON_Delete(broker);
    return errors;
}

static bool put_all(gw_edge *e, const cJSON *doc, cJSON *errors) {
    edge_specs s;
    build_specs(e, doc, &s, errors);
    gw_gateway *gw = e->gw;
    gw_err ge = {0};
    bool ok = s.plc != NULL;
    if (ok && !(ok = gw_conns_put(gw, s.plc, GW_ORIGIN_EDGE, &ge) != NULL)) add_err(errors, "connector", &ge);
    gw_err_clear(&ge);
    if (ok && !(ok = gw_bridges_put(gw, s.points, GW_ORIGIN_EDGE, &ge))) add_err(errors, "points", &ge);
    gw_err_clear(&ge);
    if (ok && !(ok = gw_conns_put(gw, s.uns, GW_ORIGIN_EDGE, &ge) != NULL)) add_err(errors, "sparkplug connector", &ge);
    gw_err_clear(&ge);
    if (ok && !(ok = gw_bridges_put(gw, s.publish, GW_ORIGIN_EDGE, &ge))) add_err(errors, "publish", &ge);
    gw_err_clear(&ge);
    specs_free(&s);
    return ok;
}

static void remove_all(gw_edge *e) {
    gw_bridges_delete(e->gw, "publish", true, NULL);
    gw_bridges_delete(e->gw, "points", true, NULL);
    gw_conns_remove(e->gw, "uns");
    gw_conns_remove(e->gw, "plc");
}

/* ------------------------------------------------------------ status */

static cJSON *status_json(gw_edge *e, bool offline) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "edge_id", e->id);
    cJSON_AddStringToObject(o, "state", offline ? "offline" : e->state);
    if (e->applied_version > 0) cJSON_AddNumberToObject(o, "applied", e->applied_version);
    else cJSON_AddNullToObject(o, "applied");
    if (!offline) {
        if (e->rejected_version > 0) cJSON_AddNumberToObject(o, "rejected", e->rejected_version);
        cJSON_AddItemToObject(o, "errors", cJSON_Duplicate(e->errors, true));
        const cJSON *conn = cJSON_GetObjectItem(e->applied_doc, "connector");
        if (conn) cJSON_AddStringToObject(o, "kind", gw_json_str(conn, "kind", ""));
        gw_conn *plc = gw_conn_find(e->gw, "plc");
        if (plc) cJSON_AddStringToObject(o, "plc", gw_conn_state_name(gw_conn_get_state(plc)));
        char ts[32];
        cJSON_AddStringToObject(o, "since", gw_ts_format(e->since, ts));
    }
    return o;
}

static void publish_status(gw_edge *e) {
    gw_conn *plc = gw_conn_find(e->gw, "plc");
    free(e->plc_state);
    e->plc_state = plc ? strdup(gw_conn_state_name(gw_conn_get_state(plc))) : NULL;
    if (!e->link || !gw_link_connected(e->link)) return;
    cJSON *s = status_json(e, false);
    char *text = gw_json_print(s);
    gw_err err = {0};
    if (!gw_link_publish(e->link, e->topic_status, text, (int)strlen(text), true, &err))
        GW_WARN("edge: cannot publish the status: %s", err.message ? err.message : "?");
    gw_err_clear(&err);
    free(text);
    cJSON_Delete(s);
}

static void set_state(gw_edge *e, const char *state, cJSON *errors /* owned */) {
    e->state = state;
    cJSON_Delete(e->errors);
    e->errors = errors ? errors : cJSON_CreateArray();
    e->since = gw_now_ms();
    publish_status(e);
}

/* ------------------------------------------------------------ applying */

/* Check and apply the config of an envelope (parsed). The envelope is kept on success. */
static bool take(gw_edge *e, cJSON *env, cJSON *doc, bool from_file) {
    cJSON *errors = cJSON_CreateArray();
    double version = cJSON_GetObjectItem(doc, "version")->valuedouble;
    check_doc(e, doc, errors);
    bool ok = cJSON_GetArraySize(errors) == 0 && put_all(e, doc, errors);
    if (!ok) {
        GW_ERROR("edge: config version %.0f rejected", version);
        const cJSON *x;
        cJSON_ArrayForEach(x, errors) GW_ERROR("edge:   %s", x->valuestring);
        if (cJSON_GetArraySize(errors) && e->applied_doc) { /* back to the last good config */
            cJSON *ignored = cJSON_CreateArray();
            if (!put_all(e, e->applied_doc, ignored)) GW_ERROR("edge: cannot restore config version %.0f", e->applied_version);
            cJSON_Delete(ignored);
        } else if (!e->applied_doc) {
            remove_all(e);
        }
        e->rejected_version = version;
        set_state(e, "rejected", errors);
        return false;
    }
    if (!from_file && !gw_write_atomic(e->config_file, env))
        add_error(errors, "cannot write %s: %s", e->config_file, strerror(errno));
    cJSON_Delete(e->applied);
    cJSON_Delete(e->applied_doc);
    e->applied = cJSON_Duplicate(env, true);
    e->applied_doc = cJSON_Duplicate(doc, true);
    e->applied_version = version;
    e->rejected_version = 0;
    GW_INFO("edge: config version %.0f applied (%d points)", version,
            cJSON_GetArraySize(cJSON_GetObjectItem(doc, "points")));
    set_state(e, "running", errors);
    return true;
}

static void on_config(gw_edge *e, const char *payload, int len) {
    if (len == 0) return; /* a cleared retained message */
    char *why = NULL;
    cJSON *doc = gw_edge_open_envelope(payload, (size_t)len, e->pub, e->id, &why);
    if (!doc) {
        GW_ERROR("edge: config message rejected: %s", why);
        cJSON *errors = cJSON_CreateArray();
        cJSON_AddItemToArray(errors, cJSON_CreateString(why));
        free(why);
        e->rejected_version = 0;
        set_state(e, "rejected", errors);
        return;
    }
    double v = cJSON_GetObjectItem(doc, "version")->valuedouble;
    if (v <= e->applied_version) {
        if (v < e->applied_version) GW_WARN("edge: ignored config version %.0f (version %.0f is applied)", v, e->applied_version);
        cJSON_Delete(doc);
        return;
    }
    cJSON *env = cJSON_ParseWithLength(payload, (size_t)len);
    take(e, env, doc, false);
    cJSON_Delete(env);
    cJSON_Delete(doc);
}

static void load_file(gw_edge *e) {
    FILE *f = fopen(e->config_file, "rb");
    if (!f) {
        if (errno != ENOENT) GW_ERROR("edge: cannot read %s: %s", e->config_file, strerror(errno));
        else GW_INFO("edge: no config file %s yet; waiting for the config from the central part", e->config_file);
        return;
    }
    gw_sb sb = {0};
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0 && sb.len <= MAX_MESSAGE) gw_sb_addn(&sb, buf, n);
    fclose(f);
    char *why = NULL;
    cJSON *doc = gw_edge_open_envelope(sb.buf ? sb.buf : "", sb.len, e->pub, e->id, &why);
    if (!doc) {
        GW_ERROR("edge: ignoring %s: %s", e->config_file, why);
        free(why);
    } else {
        cJSON *env = cJSON_ParseWithLength(sb.buf, sb.len);
        take(e, env, doc, true);
        cJSON_Delete(env);
        cJSON_Delete(doc);
    }
    gw_sb_free(&sb);
}

/* The PLC connector's state is part of the status: report its changes. */
static void watch(void *arg) {
    gw_edge *e = arg;
    gw_conn *plc = gw_conn_find(e->gw, "plc");
    const char *now = plc ? gw_conn_state_name(gw_conn_get_state(plc)) : NULL;
    if (!gw_str_eq(now, e->plc_state)) publish_status(e);
}

/* ------------------------------------------------------------ link */

static void on_up(gw_gateway *gw, void *ctx) {
    (void)gw;
    publish_status(ctx);
}

static void on_message(gw_gateway *gw, void *ctx, const char *topic, const char *payload, int len, bool retain) {
    (void)gw;
    (void)retain;
    gw_edge *e = ctx;
    if (gw_str_eq(topic, e->topic_config)) on_config(e, payload, len);
}

/* ------------------------------------------------------------ lifecycle */

bool gw_edge_start(gw_gateway *gw, gw_err *err) {
    const cJSON *cfg = cJSON_GetObjectItem(cJSON_GetObjectItem(gw->doc, "hub"), "edge");
    if (!cJSON_IsObject(cfg)) return true;
    const char *id = gw_json_str(cfg, "id", NULL);
    const cJSON *central = cJSON_GetObjectItem(cfg, "central");
    const char *pub = gw_json_str(central, "public_key", NULL);
    if (!gw_edge_valid_id(id))
        return gw_fail_ptr(err, "invalid_config", 422, "/hub/edge/id", "invalid edge id",
                           "hub.edge.id must be 1 to 128 of A-Z a-z 0-9 - _ .");
    if (!gw_sign_is_key(pub))
        return gw_fail_ptr(err, "invalid_config", 422, "/hub/edge/central/public_key", "invalid key",
                           "hub.edge.central.public_key must be ed25519:<base64 of 32 bytes>");
    gw_edge *e = calloc(1, sizeof *e);
    e->gw = gw;
    e->id = strdup(id);
    e->pub = strdup(pub);
    e->host_id = gw_strdup(gw_json_str(central, "host_id", NULL));
    /* default: next to the hub state file (a volume in the image and the Helm chart), else /data */
    char *dflt = NULL;
    const char *sf = gw->cfg.state_file, *slash = sf ? strrchr(sf, '/') : NULL;
    if (!sf) dflt = strdup("/data/edge-config.json");
    else if (!slash) dflt = strdup("edge-config.json");
    else dflt = gw_printf("%.*s/edge-config.json", (int)(slash - sf), sf);
    e->config_file = strdup(gw_json_str(cfg, "config_file", dflt));
    free(dflt);
    e->broker = cJSON_Duplicate(cJSON_GetObjectItem(cfg, "broker"), true);
    const cJSON *secrets = cJSON_GetObjectItem(cfg, "secrets");
    e->secrets = cJSON_IsObject(secrets) ? cJSON_Duplicate(secrets, true) : cJSON_CreateObject();
    e->topic_config = gw_edge_topic(id, "config");
    e->topic_status = gw_edge_topic(id, "status");
    e->state = "waiting_for_config";
    e->errors = cJSON_CreateArray();
    e->since = gw_now_ms();
    gw->edge = e;
    GW_INFO("edge mode: edge '%s', config topic %s", id, e->topic_config);
    load_file(e);
    cJSON *will = status_json(e, true);
    char *wtext = gw_json_print(will);
    cJSON_Delete(will);
    gw_mqtt_will w = {.topic = e->topic_status, .payload = wtext, .len = (int)strlen(wtext), .qos = 1, .retain = true};
    const char *filters[] = {e->topic_config, NULL};
    char *cid = gw_printf("%s-edge", id);
    gw_link_handlers h = {.up = on_up, .message = on_message};
    e->link = gw_link_start(gw, "edge", e->broker, cid, &w, filters, h, e);
    free(cid);
    free(wtext);
    e->watch_timer = gw_loop_timer(gw->loop, 1000, 1000, watch, e, NULL);
    return true;
}

void gw_edge_shutdown(gw_gateway *gw) {
    gw_edge *e = gw->edge;
    if (!e) return;
    gw_loop_cancel(gw->loop, e->watch_timer);
    e->watch_timer = 0;
    if (e->link && gw_link_connected(e->link)) { /* a clean disconnect sends no last will */
        cJSON *s = status_json(e, true);
        char *text = gw_json_print(s);
        gw_link_publish(e->link, e->topic_status, text, (int)strlen(text), true, NULL);
        free(text);
        cJSON_Delete(s);
    }
    gw_link_stop(e->link);
}

void gw_edge_free(gw_gateway *gw) {
    gw_edge *e = gw->edge;
    if (!e) return;
    gw_link_free(e->link);
    free(e->id);
    free(e->pub);
    free(e->host_id);
    free(e->config_file);
    cJSON_Delete(e->broker);
    cJSON_Delete(e->secrets);
    cJSON_Delete(e->applied);
    cJSON_Delete(e->applied_doc);
    cJSON_Delete(e->errors);
    free(e->topic_config);
    free(e->topic_status);
    free(e->plc_state);
    free(e);
    gw->edge = NULL;
}

cJSON *gw_edge_status(gw_gateway *gw) {
    gw_edge *e = gw->edge;
    if (!e) return NULL;
    cJSON *o = status_json(e, false);
    cJSON_AddStringToObject(o, "config_file", e->config_file);
    cJSON_AddItemToObject(o, "broker", e->link ? gw_link_status(e->link) : cJSON_CreateNull());
    return o;
}
