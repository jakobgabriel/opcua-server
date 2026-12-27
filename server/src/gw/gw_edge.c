#define _GNU_SOURCE
#include "gw_edge.h"
#include "gw_edge_specs.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_cmd_auth.h"
#include "gw_conns.h"
#include "gw_core.h"
#include "gw_link.h"
#include "gw_schema.h"
#include "gw_sign.h"
#include "gw_state.h"
#include "gw_write_guard.h"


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
    bool writes_off;         /* hub.edge.writes "off": whatever the registry says */
    cJSON *write_policy;     /* hub.edge.write_policy: the central one can only add to it; or NULL */
    uint64_t refused;        /* commands, as last reported */
};

/* ------------------------------------------------------------ checks and specs */

static void build(const gw_edge *e, const cJSON *doc, gw_edge_specs *out, cJSON *errors) {
    gw_edge_local l = {.id = e->id, .host_id = e->host_id, .broker = e->broker, .secrets = e->secrets, .writes_off = e->writes_off,
                       .write_policy = e->write_policy};
    gw_edge_specs_build(&l, doc, out, errors);
}

/* Everything that can be checked before anything is changed. */
static void check_doc(gw_edge *e, const cJSON *doc, cJSON *errors) {
    const cJSON *def = gw_json_pointer((cJSON *)gw_main_schema(), "/$defs/edge_config");
    cJSON *serr = gw_schema_validate(gw_main_schema(), def, doc, "");
    const cJSON *x;
    cJSON_ArrayForEach(x, serr) gw_edge_add_error(errors, "%s: %s", gw_json_str(x, "pointer", ""), gw_json_str(x, "message", ""));
    cJSON_Delete(serr);
    if (cJSON_GetArraySize(errors)) return;
    const cJSON *conn = cJSON_GetObjectItem(doc, "connector");
    const char *kind = gw_json_str(conn, "kind", "");
    if (gw_conn_kind_get(kind)) {
        cJSON *schema = gw_conn_full_schema(kind);
        cJSON *vals = gw_schema_secret_values(cJSON_GetObjectItem(conn, "config"), schema);
        cJSON_ArrayForEach(x, vals) if (cJSON_IsString(x) && !gw_edge_is_reference(x->valuestring)) {
            gw_edge_add_error(errors, "/connector/config holds a secret value; reference it as ${secret:<name>}");
            break;
        }
        cJSON_Delete(vals);
        cJSON_Delete(schema);
    }
    gw_edge_specs s;
    build(e, doc, &s, errors);
    gw_err ge = {0};
    if (s.plc && !gw_conns_check(e->gw, s.plc, &ge)) gw_edge_add_err(errors, "connector", &ge);
    gw_err_clear(&ge);
    if (s.uns && !gw_conns_check(e->gw, s.uns, &ge)) gw_edge_add_err(errors, "sparkplug connector", &ge);
    gw_err_clear(&ge);
    if (s.points && !gw_bridges_check(e->gw, s.points, &ge)) gw_edge_add_err(errors, "points", &ge);
    gw_err_clear(&ge);
    gw_edge_specs_free(&s);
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
    gw_edge_specs s;
    build(e, doc, &s, errors);
    gw_gateway *gw = e->gw;
    gw_err ge = {0};
    bool ok = s.plc != NULL;
    if (ok && !(ok = gw_conns_put(gw, s.plc, GW_ORIGIN_EDGE, &ge) != NULL)) gw_edge_add_err(errors, "connector", &ge);
    gw_err_clear(&ge);
    if (ok && !(ok = gw_bridges_put(gw, s.points, GW_ORIGIN_EDGE, &ge))) gw_edge_add_err(errors, "points", &ge);
    gw_err_clear(&ge);
    if (ok && !(ok = gw_conns_put(gw, s.uns, GW_ORIGIN_EDGE, &ge) != NULL)) gw_edge_add_err(errors, "sparkplug connector", &ge);
    gw_err_clear(&ge);
    if (ok && !(ok = gw_bridges_put(gw, s.publish, GW_ORIGIN_EDGE, &ge))) gw_edge_add_err(errors, "publish", &ge);
    gw_err_clear(&ge);
    gw_edge_specs_free(&s);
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
        cJSON_AddStringToObject(o, "writes", e->writes_off ? "off" : e->write_policy ? "limited" : "on");
        gw_cmd_stats st;
        gw_cmd_auth_stats(e->gw->cmd_auth, &st);
        cJSON *cmd = cJSON_AddObjectToObject(o, "commands");
        cJSON_AddNumberToObject(cmd, "refused", (double)st.refused);
        if (st.accept_unsigned) cJSON_AddTrueToObject(cmd, "unsigned_accepted");
        if (st.why) cJSON_AddStringToObject(cmd, "last_refusal", st.why);
        if (st.has_offset) cJSON_AddNumberToObject(cmd, "clock_offset_ms", (double)st.offset_ms);
        free(st.why);
        free(st.topic);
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
        gw_edge_add_error(errors, "cannot write %s: %s", e->config_file, strerror(errno));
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
    while ((n = fread(buf, 1, sizeof buf, f)) > 0 && sb.len <= GW_EDGE_MAX_MESSAGE) gw_sb_addn(&sb, buf, n);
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

/* Refused commands get one log line, audit record and status per second, however many there are:
 * anybody on the broker can send them. */
static bool report_refused(gw_edge *e) {
    gw_cmd_stats st;
    gw_cmd_auth_stats(e->gw->cmd_auth, &st);
    uint64_t n = st.refused - e->refused;
    e->refused = st.refused;
    if (n) {
        char *msg = n == 1 ? strdup(st.why) : gw_printf("%llu commands refused, the last one: %s", (unsigned long long)n, st.why);
        GW_WARN("edge: refused a command on %s: %s", st.topic, msg);
        gw_writes_refused_command(e->gw, "uns", st.topic, msg);
        free(msg);
    }
    free(st.why);
    free(st.topic);
    return n > 0;
}

/* The PLC connector's state and refused commands are part of the status: report changes. */
static void watch(void *arg) {
    gw_edge *e = arg;
    bool refused = report_refused(e);
    gw_conn *plc = gw_conn_find(e->gw, "plc");
    const char *now = plc ? gw_conn_state_name(gw_conn_get_state(plc)) : NULL;
    if (refused || !gw_str_eq(now, e->plc_state)) publish_status(e);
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
    const cJSON *policy = cJSON_GetObjectItem(cfg, "write_policy");
    char *bad = policy ? gw_wpol_invalid(policy) : NULL;
    if (bad) {
        gw_fail_ptr(err, "invalid_config", 422, "/hub/edge/write_policy", bad, "hub.edge.write_policy: %s", bad);
        free(bad);
        return false;
    }
    gw_edge *e = calloc(1, sizeof *e);
    e->gw = gw;
    e->write_policy = policy ? cJSON_Duplicate(policy, true) : NULL;
    e->id = strdup(id);
    e->pub = strdup(pub);
    e->host_id = gw_strdup(gw_json_str(central, "host_id", NULL));
    e->writes_off = gw_str_eq(gw_json_str(cfg, "writes", "on"), "off");
    gw_cmd_expect x = {.id = id, .pub = pub, .since = gw_now_ms(),
                       .max_age_ms = (int64_t)gw_json_num(cfg, "command_max_age_ms", GW_CMD_MAX_AGE_MS),
                       .accept_unsigned = gw_json_bool(cfg, "accept_unsigned_commands", false)};
    gw_cmd_auth_expect(gw->cmd_auth, &x);
    if (x.accept_unsigned)
        GW_WARN("edge: unsigned write commands are accepted (hub.edge.accept_unsigned_commands): anybody who can "
                "publish on the broker can write to the PLC");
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
    cJSON_Delete(e->write_policy);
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
