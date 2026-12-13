/* Connector runtime: instances, lifecycle, reconnection, subscriptions, operations. */
#define _GNU_SOURCE
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bus.h"
#include "gw_conn.h"
#include "gw_core.h"
#include "gw_schema.h"
#include "gw_state.h"

/* ------------------------------------------------------------ capabilities */

static const char *const CAP_NAMES[] = {"read", "write", "subscribe", "publish", "browse",
                                        "inbound", "call", "events", "history"};
#define NCAPS (sizeof CAP_NAMES / sizeof *CAP_NAMES)

unsigned gw_cap_parse(const char *s) {
    for (size_t i = 0; i < NCAPS; i++)
        if (gw_str_eq(s, CAP_NAMES[i])) return 1u << i;
    return 0;
}

cJSON *gw_caps_json(unsigned caps) {
    /* sorted by name */
    const char *names[NCAPS];
    size_t n = 0;
    for (size_t i = 0; i < NCAPS; i++)
        if (caps & (1u << i)) names[n++] = CAP_NAMES[i];
    for (size_t i = 1; i < n; i++)
        for (size_t j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) {
            const char *t = names[j];
            names[j] = names[j - 1];
            names[j - 1] = t;
        }
    cJSON *a = cJSON_CreateArray();
    for (size_t i = 0; i < n; i++) cJSON_AddItemToArray(a, cJSON_CreateString(names[i]));
    return a;
}

char *gw_caps_names(unsigned caps) {
    gw_sb sb = {0};
    for (size_t i = 0; i < NCAPS; i++)
        if (caps & (1u << i)) {
            if (sb.len) gw_sb_addc(&sb, '/');
            gw_sb_add(&sb, CAP_NAMES[i]);
        }
    return gw_sb_take(&sb);
}

/* ------------------------------------------------------------------ kinds */

/* gw_kinds.c: the kinds compiled in, NULL-terminated. */
extern const gw_conn_kind *const gw_builtin_kinds[];

#define MAX_KINDS 16
static const gw_conn_kind *g_extra_kinds[MAX_KINDS];
static size_t g_nextra;

const gw_conn_kind *gw_conn_kind_get(const char *kind) {
    for (const gw_conn_kind *const *k = gw_builtin_kinds; *k; k++)
        if (gw_str_eq((*k)->kind, kind)) return *k;
    for (size_t i = 0; i < g_nextra; i++)
        if (gw_str_eq(g_extra_kinds[i]->kind, kind)) return g_extra_kinds[i];
    return NULL;
}

void gw_conn_register_kind(const gw_conn_kind *k) {
    for (size_t i = 0; i < g_nextra; i++)
        if (gw_str_eq(g_extra_kinds[i]->kind, k->kind)) {
            g_extra_kinds[i] = k;
            return;
        }
    if (g_nextra < MAX_KINDS) g_extra_kinds[g_nextra++] = k;
}

static cJSON *reconnect_schema(void) {
    return cJSON_Parse("{\"type\":\"object\",\"additionalProperties\":false,\"properties\":{"
                       "\"initial_ms\":{\"type\":\"integer\",\"minimum\":10,\"default\":1000},"
                       "\"factor\":{\"type\":\"number\",\"minimum\":1,\"default\":2},"
                       "\"max_ms\":{\"type\":\"integer\",\"minimum\":10,\"default\":60000},"
                       "\"jitter\":{\"type\":\"number\",\"minimum\":0,\"maximum\":1,\"default\":0.2}}}");
}

/* Registered test kinds have no embedded document. */
static cJSON *kind_doc(const char *kind) {
    const cJSON *doc = gw_connector_kind_doc(kind);
    if (doc) return cJSON_Duplicate(doc, true);
    const gw_conn_kind *k = gw_conn_kind_get(kind);
    if (!k) return NULL;
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "id", kind);
    cJSON_AddStringToObject(d, "title", kind);
    cJSON_AddStringToObject(d, "version", "1.0.0");
    cJSON_AddItemToObject(d, "capabilities", gw_caps_json(k->caps ? k->caps(NULL) : 0));
    cJSON_AddStringToObject(d, "address_syntax", "");
    cJSON_AddItemToObject(d, "config_schema", cJSON_Parse("{\"type\":\"object\"}"));
    return d;
}

cJSON *gw_conn_kind_describe(const char *kind) {
    if (!gw_conn_kind_get(kind)) return NULL;
    cJSON *d = kind_doc(kind);
    cJSON *schema = cJSON_GetObjectItem(d, "config_schema");
    if (!cJSON_IsObject(schema)) {
        cJSON_DeleteItemFromObject(d, "config_schema");
        schema = cJSON_AddObjectToObject(d, "config_schema");
    }
    cJSON *props = cJSON_GetObjectItem(schema, "properties");
    if (!props) props = cJSON_AddObjectToObject(schema, "properties");
    if (!cJSON_GetObjectItem(props, "reconnect")) cJSON_AddItemToObject(props, "reconnect", reconnect_schema());
    if (!cJSON_GetObjectItem(schema, "type")) cJSON_AddStringToObject(schema, "type", "object");
    return d;
}

cJSON *gw_conn_full_schema(const char *kind) {
    cJSON *d = gw_conn_kind_describe(kind);
    if (!d) return NULL;
    cJSON *s = cJSON_DetachItemFromObject(d, "config_schema");
    cJSON_Delete(d);
    return s;
}

static unsigned declared_caps(const char *kind) {
    const cJSON *doc = gw_connector_kind_doc(kind);
    unsigned caps = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(doc, "capabilities")) caps |= gw_cap_parse(it->valuestring);
    return caps;
}

/* ---------------------------------------------------------------- helpers */

cJSON *gw_browse_item(const char *address, const char *name, const char *display_name, const char *node_class,
                      const char *datatype, bool has_children) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "address", address);
    cJSON_AddStringToObject(o, "name", name);
    cJSON_AddStringToObject(o, "display_name", display_name && *display_name ? display_name : name);
    if (node_class) cJSON_AddStringToObject(o, "node_class", node_class);
    else cJSON_AddNullToObject(o, "node_class");
    if (datatype) cJSON_AddStringToObject(o, "datatype", datatype);
    else cJSON_AddNullToObject(o, "datatype");
    cJSON_AddBoolToObject(o, "has_children", has_children);
    return o;
}

cJSON *gw_call_result(cJSON *outputs, const gw_strv *names, const char *status) {
    cJSON *o = cJSON_CreateObject();
    cJSON *named = cJSON_AddObjectToObject(o, "outputs");
    size_t i = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, outputs) {
        char buf[32];
        const char *nm = names && i < names->n ? names->v[i] : (snprintf(buf, sizeof buf, "out%zu", i), buf);
        cJSON_AddItemToObject(named, nm, cJSON_Duplicate(it, true));
        i++;
    }
    cJSON_AddItemToObject(o, "output_list", outputs ? outputs : cJSON_CreateArray());
    cJSON_AddStringToObject(o, "status", status ? status : "Good");
    return o;
}

bool gw_invalid_address(gw_err *err, const char *address, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *reason = NULL;
    if (vasprintf(&reason, fmt, ap) < 0) reason = NULL;
    va_end(ap);
    gw_fail(err, "invalid_address", 422, "invalid address '%s': %s", address, reason ? reason : "");
    free(reason);
    return false;
}

static bool valid_id(const char *s) {
    if (!s || !*s || strlen(s) > 63) return false;
    if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9'))) return false;
    for (const char *p = s + 1; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_')) return false;
    return true;
}

/* -------------------------------------------------------------- instances */

typedef struct sub {
    uint64_t key;
    char *address;
    cJSON *options;
    gw_conn_sink sink;
    void *ctx;
    struct sub *next;
} sub;

typedef struct {
    char *address;
    gw_value v;
    cJSON *options;
} queued_write;

struct gw_conn_ctx {
    gw_gateway *gw;
    gw_conn *c;
    uint64_t uid, gen;
    char *id;
    gw_strv secrets;
    cJSON *store;
};

struct gw_conn {
    gw_gateway *gw;
    uint64_t uid;
    char *id;
    const gw_conn_kind *kind;
    cJSON *config;
    cJSON *schema; /* full config schema */
    bool enabled;
    char *description;
    char *origin;
    gw_conn_state state;
    int64_t since;
    char *last_error;
    int64_t last_error_ts;
    uint64_t values_in, values_out, errors, dropped;
    char *degraded;
    char *lost_early; /* the instance starting now reported a loss before its start completed */
    sub *subs;
    queued_write *outbox; /* ring */
    size_t ob_head, ob_len, ob_cap;
    /* lifecycle */
    uint64_t gen;      /* bumped by every start attempt and stop */
    bool connected;    /* a driver is up for `gen` */
    bool first;        /* the next attempt is the first since start */
    uint64_t retry_timer;
    double delay_ms;
    gw_loop *io;
    /* I/O thread only */
    void *d;
    gw_conn_ctx *x;
};

struct gw_conns {
    gw_conn **v;
    size_t n;
    uint64_t next_uid;
    uint64_t next_key;
};

static gw_conns *mgr(gw_gateway *gw) {
    if (!gw->conns) {
        gw->conns = calloc(1, sizeof *gw->conns);
        gw->conns->next_uid = 1;
        gw->conns->next_key = 1;
    }
    return gw->conns;
}

static gw_conn *by_uid(gw_gateway *gw, uint64_t uid) {
    /* a lookup never creates the table: late events after shutdown find nothing */
    gw_conns *m = gw->conns;
    if (!m) return NULL;
    for (size_t i = 0; i < m->n; i++)
        if (m->v[i]->uid == uid) return m->v[i];
    return NULL;
}

gw_conn *gw_conn_find(gw_gateway *gw, const char *id) {
    gw_conns *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++)
        if (strcmp(m->v[i]->id, id) == 0) return m->v[i];
    return NULL;
}

gw_conn *gw_conn_get(gw_gateway *gw, const char *id, gw_err *err) {
    gw_conn *c = gw_conn_find(gw, id);
    if (!c) {
        char *w = gw_printf("connector '%s'", id);
        gw_not_found(err, w);
        free(w);
    }
    return c;
}

size_t gw_conn_count(gw_gateway *gw) { return mgr(gw)->n; }
gw_conn *gw_conn_at(gw_gateway *gw, size_t i) { return mgr(gw)->v[i]; }
const char *gw_conn_id(const gw_conn *c) { return c->id; }
const char *gw_conn_kind_name(const gw_conn *c) { return c->kind->kind; }
const char *gw_conn_origin(const gw_conn *c) { return c->origin; }
const cJSON *gw_conn_config(const gw_conn *c) { return c->config; }
gw_conn_state gw_conn_get_state(const gw_conn *c) { return c->state; }
bool gw_conn_enabled(const gw_conn *c) { return c->enabled; }
const char *gw_conn_last_error(const gw_conn *c) { return c->last_error; }
bool gw_conn_active(const gw_conn *c) {
    return c->connected && (c->state == GW_CS_RUNNING || c->state == GW_CS_DEGRADED);
}

unsigned gw_conn_caps(const gw_conn *c) {
    return c->kind->caps ? c->kind->caps(c->config) : declared_caps(c->kind->kind);
}
bool gw_conn_has(const gw_conn *c, unsigned cap) { return (gw_conn_caps(c) & cap) != 0; }

const char *gw_conn_state_name(gw_conn_state s) {
    static const char *const n[] = {"stopped", "starting", "running", "degraded", "reconnecting", "failed"};
    return n[s];
}

cJSON *gw_conn_to_json(const gw_conn *c) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", c->id);
    cJSON_AddStringToObject(o, "kind", c->kind->kind);
    cJSON_AddBoolToObject(o, "enabled", c->enabled);
    if (c->description) cJSON_AddStringToObject(o, "description", c->description);
    else cJSON_AddNullToObject(o, "description");
    cJSON_AddStringToObject(o, "origin", c->origin);
    cJSON_AddItemToObject(o, "config", gw_schema_mask_secrets(c->config, c->schema));
    cJSON_AddItemToObject(o, "capabilities", gw_caps_json(gw_conn_caps(c)));
    cJSON_AddStringToObject(o, "state", gw_conn_state_name(c->state));
    return o;
}

cJSON *gw_conn_status(const gw_conn *c) {
    char ts[32];
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", c->id);
    cJSON_AddStringToObject(o, "state", gw_conn_state_name(c->state));
    cJSON_AddStringToObject(o, "since", gw_ts_format(c->since, ts));
    if (c->last_error) {
        cJSON *e = cJSON_AddObjectToObject(o, "last_error");
        cJSON_AddStringToObject(e, "message", c->last_error);
        cJSON_AddStringToObject(e, "ts", gw_ts_format(c->last_error_ts, ts));
    } else {
        cJSON_AddNullToObject(o, "last_error");
    }
    cJSON_AddNumberToObject(o, "values_in", (double)c->values_in);
    cJSON_AddNumberToObject(o, "values_out", (double)c->values_out);
    cJSON_AddNumberToObject(o, "errors", (double)c->errors);
    cJSON_AddNumberToObject(o, "dropped", (double)c->dropped);
    cJSON_AddNumberToObject(o, "queued", (double)c->ob_len);
    return o;
}

static gw_strv secret_list(const cJSON *config, const cJSON *schema) {
    gw_strv sv = {0};
    cJSON *vals = gw_schema_secret_values(config, schema);
    const cJSON *it;
    cJSON_ArrayForEach(it, vals) if (cJSON_IsString(it) && strlen(it->valuestring) >= 3)
        gw_strv_push(&sv, it->valuestring);
    cJSON_Delete(vals);
    return sv;
}

static char *scrub(const char *msg, const gw_strv *secrets) {
    char *out = strdup(msg ? msg : "");
    for (size_t i = 0; i < secrets->n; i++) {
        const char *s = secrets->v[i];
        size_t sl = strlen(s);
        char *p;
        while ((p = strstr(out, s))) {
            gw_sb sb = {0};
            gw_sb_addn(&sb, out, (size_t)(p - out));
            gw_sb_add(&sb, GW_SECRET_MASK);
            gw_sb_add(&sb, p + sl);
            free(out);
            out = gw_sb_take(&sb);
        }
    }
    return out;
}

static void record_error(gw_conn *c, const char *msg) {
    gw_strv secrets = secret_list(c->config, c->schema);
    free(c->last_error);
    c->last_error = scrub(msg && *msg ? msg : "error", &secrets);
    c->last_error_ts = gw_now_ms();
    gw_strv_free(&secrets);
}

static void set_state(gw_conn *c, gw_conn_state s) {
    if (s == c->state) return;
    c->state = s;
    c->since = gw_now_ms();
    GW_INFO("connector %s -> %s", c->id, gw_conn_state_name(s));
    gw_bus_publish(c->gw->bus, "connector", gw_conn_status(c));
}

/* ------------------------------------------------------- I/O thread tasks */

typedef struct {
    gw_conn *c;
    uint64_t gen;
    cJSON *config;
    cJSON *store;
    gw_strv secrets;
} start_task;

typedef struct {
    gw_gateway *gw;
    uint64_t uid, gen;
    bool ok;
    gw_err err;
} start_result;

static void on_started(void *arg);

static void io_stop_driver(gw_conn *c) {
    if (c->d) {
        c->kind->stop(c->d);
        c->d = NULL;
    }
    if (c->x) {
        free(c->x->id);
        gw_strv_free(&c->x->secrets);
        cJSON_Delete(c->x->store);
        free(c->x);
        c->x = NULL;
    }
}

static void io_start(void *arg) {
    start_task *t = arg;
    gw_conn *c = t->c;
    io_stop_driver(c);
    gw_conn_ctx *x = calloc(1, sizeof *x);
    x->gw = c->gw;
    x->c = c;
    x->uid = c->uid;
    x->gen = t->gen;
    x->id = strdup(c->id);
    x->secrets = t->secrets;
    x->store = t->store;
    start_result *r = calloc(1, sizeof *r);
    r->gw = c->gw;
    r->uid = c->uid;
    r->gen = t->gen;
    c->x = x;
    c->d = c->kind->start(x, t->config, &r->err);
    r->ok = c->d != NULL;
    if (!r->ok) {
        if (!r->err.code) gw_fail(&r->err, GW_E_IO, 0, "start failed");
        io_stop_driver(c);
    }
    cJSON_Delete(t->config);
    free(t);
    gw_loop_post(r->gw->loop, on_started, r);
}

static void io_stop(void *arg) { io_stop_driver(arg); }

typedef struct {
    gw_conn *c;
    uint64_t key;
    char *address;
    cJSON *options;
} sub_task;

typedef struct {
    gw_gateway *gw;
    uint64_t uid;
    char *address;
    gw_err err;
} sub_fail;

static void on_sub_failed(void *arg) {
    sub_fail *f = arg;
    gw_conn *c = by_uid(f->gw, f->uid);
    if (c) {
        c->errors++;
        char *m = gw_printf("subscribe %s: %s", f->address, f->err.message ? f->err.message : "failed");
        record_error(c, m);
        free(m);
    }
    free(f->address);
    gw_err_clear(&f->err);
    free(f);
}

static void io_subscribe(void *arg) {
    sub_task *t = arg;
    gw_conn *c = t->c;
    gw_err err = {0};
    if (c->d && c->kind->subscribe && !c->kind->subscribe(c->d, t->key, t->address, t->options, &err)) {
        sub_fail *f = calloc(1, sizeof *f);
        f->gw = c->gw;
        f->uid = c->uid;
        f->address = strdup(t->address);
        f->err = err;
        gw_loop_post(c->gw->loop, on_sub_failed, f);
    } else {
        gw_err_clear(&err);
    }
    free(t->address);
    cJSON_Delete(t->options);
    free(t);
}

static void io_unsubscribe(void *arg) {
    sub_task *t = arg;
    if (t->c->d && t->c->kind->unsubscribe) t->c->kind->unsubscribe(t->c->d, t->key);
    free(t);
}

static void post_subscribe(gw_conn *c, const sub *s) {
    sub_task *t = calloc(1, sizeof *t);
    t->c = c;
    t->key = s->key;
    t->address = strdup(s->address);
    t->options = s->options ? cJSON_Duplicate(s->options, true) : cJSON_CreateObject();
    gw_loop_post(c->io, io_subscribe, t);
}

/* ---------------------------------------------------------------- lifecycle */

static double next_delay(gw_conn *c) {
    const cJSON *rc = cJSON_GetObjectItem(c->config, "reconnect");
    double initial = gw_json_num(rc, "initial_ms", 1000), factor = gw_json_num(rc, "factor", 2);
    double max = gw_json_num(rc, "max_ms", 60000), jitter = gw_json_num(rc, "jitter", 0.2);
    if (c->delay_ms <= 0) c->delay_ms = initial;
    double d = c->delay_ms;
    c->delay_ms = fmin(c->delay_ms * factor, max);
    double r = (double)random() / (double)RAND_MAX * 2.0 - 1.0;
    return d * (1 + r * jitter);
}

static void attempt(gw_conn *c) {
    c->gen++;
    c->connected = false;
    free(c->lost_early);
    c->lost_early = NULL;
    set_state(c, c->first ? GW_CS_STARTING : GW_CS_RECONNECTING);
    start_task *t = calloc(1, sizeof *t);
    t->c = c;
    t->gen = c->gen;
    t->config = cJSON_Duplicate(c->config, true);
    const cJSON *store = cJSON_GetObjectItem(c->gw->state->connector_store, c->id);
    t->store = store ? cJSON_Duplicate(store, true) : cJSON_CreateObject();
    t->secrets = secret_list(c->config, c->schema);
    gw_loop_post(c->io, io_start, t);
}

typedef struct {
    gw_gateway *gw;
    uint64_t uid;
} uid_ref;

static void retry_fire(void *arg) {
    uid_ref *r = arg;
    gw_conn *c = by_uid(r->gw, r->uid);
    if (c) {
        c->retry_timer = 0;
        if (c->enabled) attempt(c);
    }
}

static void schedule_retry(gw_conn *c) {
    uid_ref *r = malloc(sizeof *r);
    r->gw = c->gw;
    r->uid = c->uid;
    gw_loop_cancel(c->gw->loop, c->retry_timer);
    c->retry_timer = gw_loop_timer(c->gw->loop, (int64_t)next_delay(c), 0, retry_fire, r, free);
}

static void flush_outbox(gw_conn *c);

static void on_started(void *arg) {
    start_result *r = arg;
    gw_conn *c = by_uid(r->gw, r->uid);
    if (!c || r->gen != c->gen) goto out;
    if (r->ok && c->lost_early) {
        /* The connection broke while the start was still running (a kind's reader
         * thread saw it go): the start's success is stale, so reconnect. */
        record_error(c, c->lost_early);
        free(c->lost_early);
        c->lost_early = NULL;
        c->first = false;
        free(c->degraded);
        c->degraded = NULL;
        gw_loop_post(c->io, io_stop, c);
        set_state(c, GW_CS_RECONNECTING);
        schedule_retry(c);
        goto out;
    }
    if (!r->ok) {
        record_error(c, r->err.message);
        c->connected = false;
        if (gw_str_eq(r->err.code, GW_E_PERMANENT)) {
            gw_loop_post(c->io, io_stop, c);
            set_state(c, GW_CS_FAILED);
        } else {
            c->first = false;
            set_state(c, GW_CS_RECONNECTING);
            schedule_retry(c);
        }
        goto out;
    }
    c->connected = true;
    c->delay_ms = 0;
    for (sub *s = c->subs; s; s = s->next) post_subscribe(c, s);
    set_state(c, c->degraded ? GW_CS_DEGRADED : GW_CS_RUNNING);
    flush_outbox(c);
out:
    gw_err_clear(&r->err);
    free(r);
}

static void conn_start(gw_conn *c) {
    if (c->retry_timer || c->state == GW_CS_STARTING || c->state == GW_CS_RUNNING || c->state == GW_CS_DEGRADED ||
        c->state == GW_CS_RECONNECTING)
        return;
    c->first = true;
    c->delay_ms = 0;
    attempt(c);
}

static void conn_stop(gw_conn *c) {
    gw_loop_cancel(c->gw->loop, c->retry_timer);
    c->retry_timer = 0;
    c->gen++;
    c->connected = false;
    gw_loop_post(c->io, io_stop, c);
    set_state(c, GW_CS_STOPPED);
}

/* ---- reports from kinds (any thread) */

typedef struct {
    gw_gateway *gw;
    uint64_t uid, gen;
    char *msg;
    bool lost;
} report;

static void on_report(void *arg) {
    report *r = arg;
    gw_conn *c = by_uid(r->gw, r->uid);
    if (c && r->gen == c->gen && c->connected) {
        if (r->lost) {
            record_error(c, r->msg);
            c->connected = false;
            c->first = false;
            free(c->degraded); /* that instance's partial failure ends with it; the next one reports its own */
            c->degraded = NULL;
            gw_loop_post(c->io, io_stop, c);
            set_state(c, GW_CS_RECONNECTING);
            schedule_retry(c);
        } else {
            free(c->degraded);
            c->degraded = r->msg ? strdup(r->msg) : NULL;
            if (r->msg) record_error(c, r->msg);
            set_state(c, r->msg ? GW_CS_DEGRADED : GW_CS_RUNNING);
        }
    } else if (c && !r->lost && r->gen == c->gen) {
        free(c->degraded); /* remembered for when the start completes */
        c->degraded = r->msg ? strdup(r->msg) : NULL;
    } else if (c && r->lost && r->gen == c->gen && !c->lost_early) {
        c->lost_early = r->msg; /* the start is still running: settled when it completes */
        r->msg = NULL;
    }
    free(r->msg);
    free(r);
}

const char *gw_conn_ctx_id(const gw_conn_ctx *x) { return x->id; }
gw_loop *gw_conn_ctx_loop(const gw_conn_ctx *x) { return x->c->io; }
gw_gateway *gw_conn_ctx_gw(const gw_conn_ctx *x) { return x->gw; }

void gw_conn_lost(gw_conn_ctx *x, const char *fmt, ...) {
    report *r = calloc(1, sizeof *r);
    va_list ap;
    va_start(ap, fmt);
    if (vasprintf(&r->msg, fmt, ap) < 0) r->msg = strdup("connection lost");
    va_end(ap);
    r->gw = x->gw;
    r->uid = x->uid;
    r->gen = x->gen;
    r->lost = true;
    gw_loop_post(x->gw->loop, on_report, r);
}

void gw_conn_degraded(gw_conn_ctx *x, const char *reason) {
    report *r = calloc(1, sizeof *r);
    r->gw = x->gw;
    r->uid = x->uid;
    r->gen = x->gen;
    r->msg = reason ? strdup(reason) : NULL;
    gw_loop_post(x->gw->loop, on_report, r);
}

typedef struct {
    gw_gateway *gw;
    uint64_t uid, key;
    char *address;
    gw_value v;
    char *error;
} delivery;

static sub *find_sub(gw_conn *c, uint64_t key) {
    for (sub *s = c->subs; s; s = s->next)
        if (s->key == key) return s;
    return NULL;
}

static void on_delivery(void *arg) {
    delivery *d = arg;
    gw_conn *c = by_uid(d->gw, d->uid);
    sub *s = c ? find_sub(c, d->key) : NULL;
    if (s) {
        if (d->error) {
            c->errors++;
            s->sink(d->gw, s->ctx, d->address, NULL, d->error);
        } else {
            c->values_in++;
            if (!d->v.server_ts) gw_value_stamp(&d->v);
            s->sink(d->gw, s->ctx, d->address, &d->v, NULL);
        }
    }
    gw_value_clear(&d->v);
    free(d->address);
    free(d->error);
    free(d);
}

void gw_conn_deliver(gw_conn_ctx *x, uint64_t key, const char *address, gw_value *v) {
    delivery *d = calloc(1, sizeof *d);
    d->gw = x->gw;
    d->uid = x->uid;
    d->key = key;
    d->address = strdup(address);
    d->v = *v;
    memset(v, 0, sizeof *v);
    gw_loop_post(x->gw->loop, on_delivery, d);
}

void gw_conn_deliver_error(gw_conn_ctx *x, uint64_t key, const char *address, const char *fmt, ...) {
    delivery *d = calloc(1, sizeof *d);
    va_list ap;
    va_start(ap, fmt);
    if (vasprintf(&d->error, fmt, ap) < 0) d->error = strdup("delivery error");
    va_end(ap);
    d->gw = x->gw;
    d->uid = x->uid;
    d->key = key;
    d->address = strdup(address);
    gw_loop_post(x->gw->loop, on_delivery, d);
}

cJSON *gw_conn_store(gw_conn_ctx *x) { return x->store; }

typedef struct {
    gw_gateway *gw;
    uint64_t uid;
    cJSON *store;
} store_update;

static void on_store(void *arg) {
    store_update *u = arg;
    gw_conn *c = by_uid(u->gw, u->uid);
    if (c) {
        cJSON *cs = u->gw->state->connector_store;
        cJSON_DeleteItemFromObject(cs, c->id);
        cJSON_AddItemToObject(cs, c->id, u->store);
        u->store = NULL;
        gw_state_changed(u->gw->state);
    }
    cJSON_Delete(u->store);
    free(u);
}

void gw_conn_store_changed(gw_conn_ctx *x) {
    store_update *u = calloc(1, sizeof *u);
    u->gw = x->gw;
    u->uid = x->uid;
    u->store = cJSON_Duplicate(x->store, true);
    gw_loop_post(x->gw->loop, on_store, u);
}

void gw_conn_log(gw_conn_ctx *x, gw_log_level l, const char *fmt, ...) {
    char *m = NULL;
    va_list ap;
    va_start(ap, fmt);
    if (vasprintf(&m, fmt, ap) < 0) m = NULL;
    va_end(ap);
    char *s = scrub(m, &x->secrets);
    gw_log(l, "connector %s: %s", x->id, s);
    free(s);
    free(m);
}

/* ------------------------------------------------------------- addresses */

bool gw_conn_validate_address(gw_conn *c, const char *address, gw_addr_role role, gw_err *err) {
    if (!address || (!*address && !c->kind->empty_address_ok))
        return gw_invalid_address(err, address ? address : "", "empty address");
    return c->kind->validate_address ? c->kind->validate_address(c->config, address, role, err) : true;
}

bool gw_conn_matches(gw_conn *c, const char *pattern, const char *address) {
    return c->kind->matches ? c->kind->matches(c->config, pattern, address) : strcmp(pattern, address) == 0;
}

gw_strv gw_conn_wildcard_parts(gw_conn *c, const char *pattern, const char *address) {
    gw_strv none = {0};
    return c->kind->wildcard_parts ? c->kind->wildcard_parts(c->config, pattern, address) : none;
}

bool gw_conn_has_wildcards(gw_conn *c, const char *address) {
    return c->kind->has_wildcards ? c->kind->has_wildcards(c->config, address) : false;
}

bool gw_conn_require(gw_conn *c, unsigned caps, gw_err *err) {
    if (gw_conn_caps(c) & caps) return true;
    char *names = gw_caps_names(caps);
    gw_fail(err, "capability_not_supported", 409, "connector '%s' (kind %s) does not support %s", c->id,
            c->kind->kind, names);
    free(names);
    return false;
}

bool gw_conn_unavailable(gw_err *err, const char *id, const char *what) {
    return gw_fail(err, "connector_unavailable", 503, "connector '%s' is %s", id, what);
}

/* ---------------------------------------------------------- subscriptions */

uint64_t gw_conn_subscribe(gw_conn *c, const char *address, const cJSON *options, gw_conn_sink sink, void *ctx,
                           gw_err *err) {
    if (!gw_conn_require(c, GW_CAP_SUBSCRIBE | GW_CAP_INBOUND, err)) return 0;
    sub *s = calloc(1, sizeof *s);
    s->key = mgr(c->gw)->next_key++;
    s->address = strdup(address);
    s->options = options ? cJSON_Duplicate(options, true) : cJSON_CreateObject();
    s->sink = sink;
    s->ctx = ctx;
    sub **tail = &c->subs;
    while (*tail) tail = &(*tail)->next;
    *tail = s;
    if (gw_conn_active(c)) post_subscribe(c, s);
    return s->key;
}

static void free_sub(sub *s) {
    free(s->address);
    cJSON_Delete(s->options);
    free(s);
}

void gw_conn_unsubscribe(gw_gateway *gw, uint64_t key) {
    if (!key) return;
    gw_conns *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++) {
        gw_conn *c = m->v[i];
        for (sub **pp = &c->subs; *pp; pp = &(*pp)->next) {
            if ((*pp)->key != key) continue;
            sub *s = *pp;
            *pp = s->next;
            free_sub(s);
            if (c->connected) {
                sub_task *t = calloc(1, sizeof *t);
                t->c = c;
                t->key = key;
                gw_loop_post(c->io, io_unsubscribe, t);
            }
            return;
        }
    }
}

/* ------------------------------------------------------------- operations */

gw_op *gw_op_new(gw_op_type type, gw_op_done done, void *ctx) {
    gw_op *op = calloc(1, sizeof *op);
    op->type = type;
    op->done = done;
    op->ctx = ctx;
    return op;
}

void gw_op_free(gw_op *op) {
    if (!op) return;
    gw_strv_free(&op->addresses);
    free(op->address);
    free(op->object);
    free(op->filter);
    gw_value_clear(&op->value);
    cJSON_Delete(op->options);
    cJSON_Delete(op->args);
    cJSON_Delete(op->body);
    cJSON_Delete(op->headers);
    gw_err_clear(&op->err);
    for (size_t i = 0; i < op->nvalues; i++) gw_value_clear(&op->values[i]);
    free(op->values);
    cJSON_Delete(op->result);
    free(op);
}

static const char *op_name(gw_op_type t) {
    static const char *const n[] = {"read", "write", "browse", "call", "history", "describe", "inbound"};
    return n[t];
}

static void finish(gw_gateway *gw, gw_op *op) {
    if (op->done) op->done(gw, op);
    gw_op_free(op);
}

static void on_op_done(void *arg) {
    gw_op *op = arg;
    gw_conn *c = by_uid(op->gw, op->conn_uid);
    if (!c) {
        if (!op->err.code) {
            for (size_t i = 0; i < op->nvalues; i++) gw_value_clear(&op->values[i]);
            op->nvalues = 0;
            gw_fail(&op->err, "connector_unavailable", 503, "the connector was removed");
        }
        finish(op->gw, op);
        return;
    }
    if (op->err.code) {
        bool io = gw_str_eq(op->err.code, GW_E_IO);
        if (io || op->type == GW_OP_READ || op->type == GW_OP_WRITE) c->errors++;
        if (io) {
            char *msg = gw_printf("%s", op->err.message ? op->err.message : "failed");
            if (op->type == GW_OP_READ || op->type == GW_OP_WRITE) {
                record_error(c, msg);
            } else if (op->type != GW_OP_BROWSE) {
                char *m = gw_printf("%s: %s", op_name(op->type), msg);
                record_error(c, m);
                free(m);
            }
            cJSON *extra = op->err.extra, *errors = op->err.errors; /* kept: e.g. the OPC UA status */
            op->err.extra = op->err.errors = NULL;
            gw_err_clear(&op->err);
            gw_fail(&op->err, "connector_error", 502, "%s failed: %s", op_name(op->type), msg);
            op->err.extra = extra;
            op->err.errors = errors;
            free(msg);
        }
    } else if (op->type == GW_OP_READ) {
        c->values_in += op->nvalues;
        for (size_t i = 0; i < op->nvalues; i++)
            if (!op->values[i].server_ts) gw_value_stamp(&op->values[i]);
    } else if (op->type == GW_OP_WRITE) {
        c->values_out++;
    }
    finish(op->gw, op);
}

typedef struct {
    gw_conn *c;
    gw_op *op;
} io_job;

/* Keep one page of a browse result, filtered, here on the I/O thread: a node with
 * tens of thousands of children must not reach the gateway thread or the client whole. */
static bool browse_match(const cJSON *it, const char *filter) {
    if (!filter || !*filter) return true;
    const char *keys[] = {"name", "display_name"};
    for (size_t i = 0; i < 2; i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(it, keys[i]);
        if (cJSON_IsString(v) && strcasestr(v->valuestring, filter)) return true;
    }
    return false;
}

static void browse_page(gw_op *op) {
    cJSON *page = cJSON_CreateArray();
    size_t seen = 0, kept = 0, limit = op->limit > 0 ? (size_t)op->limit : SIZE_MAX;
    size_t offset = op->start > 0 ? (size_t)op->start : 0;
    cJSON *it = op->result->child;
    while (it) {
        cJSON *next = it->next;
        if (browse_match(it, op->filter)) {
            if (seen >= offset && kept < limit) {
                cJSON_AddItemToArray(page, cJSON_DetachItemViaPointer(op->result, it));
                kept++;
            }
            seen++;
        }
        it = next;
    }
    cJSON_Delete(op->result);
    op->result = page;
    op->total = seen;
}

static void io_run(void *arg) {
    io_job *j = arg;
    gw_conn *c = j->c;
    gw_op *op = j->op;
    free(j);
    const gw_conn_kind *k = c->kind;
    void *d = c->d;
    gw_err *err = &op->err;
    if (!d) {
        gw_conn_unavailable(err, c->id, "not connected");
    } else {
        switch (op->type) {
        case GW_OP_READ:
            if (!k->read) {
                gw_fail(err, "capability_not_supported", 409, "read is not implemented");
                break;
            }
            op->nvalues = op->addresses.n;
            op->values = calloc(op->nvalues ? op->nvalues : 1, sizeof *op->values);
            if (!k->read(d, (const char *const *)op->addresses.v, op->addresses.n, op->values, err)) {
                for (size_t i = 0; i < op->nvalues; i++) gw_value_clear(&op->values[i]);
                op->nvalues = 0;
                if (!err->code) gw_fail(err, GW_E_IO, 502, "read failed");
            }
            break;
        case GW_OP_WRITE:
            if (!k->write) gw_fail(err, "capability_not_supported", 409, "write is not implemented");
            else if (!k->write(d, op->address, &op->value, op->options, err) && !err->code)
                gw_fail(err, GW_E_IO, 502, "write failed");
            break;
        case GW_OP_BROWSE:
            if (k->browse_page) {
                size_t lim = op->limit > 0 ? (size_t)op->limit : SIZE_MAX, off = op->start > 0 ? (size_t)op->start : 0;
                if (!(op->result = k->browse_page(d, op->address, op->filter, off, lim, &op->total, err)) && !err->code)
                    gw_fail(err, GW_E_IO, 502, "browse failed");
            } else if (!k->browse) gw_fail(err, "capability_not_supported", 409, "browse is not implemented");
            else if (!(op->result = k->browse(d, op->address, err)) && !err->code)
                gw_fail(err, GW_E_IO, 502, "browse failed");
            else if (op->result)
                browse_page(op);
            break;
        case GW_OP_CALL:
            if (!k->call) gw_fail(err, "capability_not_supported", 409, "call is not implemented");
            else if (!(op->result = k->call(d, op->address, op->object, op->args, op->options, err)) && !err->code)
                gw_fail(err, GW_E_IO, 502, "call failed");
            break;
        case GW_OP_HISTORY:
            if (!k->history) gw_fail(err, "capability_not_supported", 409, "history is not implemented");
            else if (!k->history(d, op->address, op->start, op->end, op->limit, &op->values, &op->nvalues, err) &&
                     !err->code)
                gw_fail(err, GW_E_IO, 502, "history failed");
            break;
        case GW_OP_DESCRIBE:
            if (!k->describe) gw_fail(err, "capability_not_supported", 409, "describe is not implemented");
            else if (!(op->result = k->describe(d, op->address, err)) && !err->code)
                gw_fail(err, GW_E_IO, 502, "describe failed");
            break;
        case GW_OP_SELECT:
            if (!k->select) gw_fail(err, "capability_not_supported", 409, "select is not implemented");
            else if (!(op->result = k->select(d, op->args, err)) && !err->code)
                gw_fail(err, GW_E_IO, 502, "select failed");
            break;
        case GW_OP_CONTROL:
            if (!k->control) gw_fail(err, "capability_not_supported", 409, "control is not implemented");
            else if (!(op->result = k->control(d, op->address, op->args, err)) && !err->code)
                gw_fail(err, GW_E_IO, 502, "control failed");
            break;
        case GW_OP_INBOUND:
            if (!k->inbound) gw_fail(err, "capability_not_supported", 409, "inbound is not implemented");
            else if (!k->inbound(d, op->address, op->body, op->headers, err) && !err->code)
                gw_fail(err, GW_E_IO, 502, "inbound failed");
            break;
        }
    }
    gw_loop_post(op->gw->loop, on_op_done, op);
}

static size_t queue_limit(gw_conn *c) {
    if (!c->kind->offline_queue_key) return 0;
    double v = gw_json_num(c->config, c->kind->offline_queue_key, c->kind->offline_queue_default);
    return v > 0 ? (size_t)v : 0;
}

static void outbox_push(gw_conn *c, gw_op *op, size_t limit) {
    if (c->ob_cap != limit) { /* (re)size the ring, keeping the newest */
        queued_write *nb = calloc(limit, sizeof *nb);
        size_t keep = c->ob_len < limit ? c->ob_len : limit;
        for (size_t i = 0; i < c->ob_len; i++) {
            queued_write *q = &c->outbox[(c->ob_head + i) % c->ob_cap];
            if (i >= c->ob_len - keep) nb[i - (c->ob_len - keep)] = *q;
            else {
                free(q->address);
                gw_value_clear(&q->v);
                cJSON_Delete(q->options);
            }
        }
        free(c->outbox);
        c->outbox = nb;
        c->ob_cap = limit;
        c->ob_head = 0;
        c->ob_len = keep;
    }
    if (c->ob_len == c->ob_cap) {
        queued_write *old = &c->outbox[c->ob_head];
        free(old->address);
        gw_value_clear(&old->v);
        cJSON_Delete(old->options);
        c->ob_head = (c->ob_head + 1) % c->ob_cap;
        c->ob_len--;
        c->dropped++;
    }
    queued_write *q = &c->outbox[(c->ob_head + c->ob_len) % c->ob_cap];
    q->address = op->address;
    op->address = NULL;
    q->v = op->value;
    memset(&op->value, 0, sizeof op->value);
    q->options = op->options;
    op->options = NULL;
    c->ob_len++;
}

static void post_op(gw_conn *c, gw_op *op) {
    io_job *j = malloc(sizeof *j);
    j->c = c;
    j->op = op;
    gw_loop_post(c->io, io_run, j);
}

static void queued_done(gw_gateway *gw, gw_op *op) {
    gw_conn *c = by_uid(gw, op->conn_uid);
    if (c && op->err.code) {
        char *m = gw_printf("queued write to %s: %s", op->address, op->err.message ? op->err.message : "failed");
        record_error(c, m);
        free(m);
    }
}

static void flush_outbox(gw_conn *c) {
    while (c->ob_len && gw_conn_active(c)) {
        queued_write *q = &c->outbox[c->ob_head];
        c->ob_head = (c->ob_head + 1) % c->ob_cap;
        c->ob_len--;
        gw_op *op = gw_op_new(GW_OP_WRITE, queued_done, NULL);
        op->address = q->address;
        op->value = q->v;
        op->options = q->options;
        op->gw = c->gw;
        op->conn_uid = c->uid;
        op->gen = c->gen;
        post_op(c, op);
    }
}

void gw_conn_run(gw_conn *c, gw_op *op) {
    op->gw = c->gw;
    op->conn_uid = c->uid;
    op->gen = c->gen;
    static const unsigned need[] = {GW_CAP_READ, GW_CAP_WRITE | GW_CAP_PUBLISH, GW_CAP_BROWSE, GW_CAP_CALL,
                                    GW_CAP_HISTORY, GW_CAP_BROWSE, GW_CAP_INBOUND, GW_CAP_BROWSE, 0};
    if (need[op->type] && !gw_conn_require(c, need[op->type], &op->err)) {
        finish(c->gw, op);
        return;
    }
    if (op->type == GW_OP_WRITE) {
        size_t limit = queue_limit(c);
        bool queue = !cJSON_IsFalse(cJSON_GetObjectItem(op->options, "queue"));
        if (limit && c->state == GW_CS_RECONNECTING && queue) {
            outbox_push(c, op, limit);
            op->queued = true;
            finish(c->gw, op);
            return;
        }
    }
    if (!gw_conn_active(c)) {
        gw_conn_unavailable(&op->err, c->id, gw_conn_state_name(c->state));
        finish(c->gw, op);
        return;
    }
    post_op(c, op);
}

/* ------------------------------------------------------------- management */

static bool validate_spec(gw_gateway *gw, const cJSON *spec, const gw_conn *existing, const gw_conn_kind **kind_out,
                          cJSON **config_out, cJSON **schema_out, gw_err *err) {
    const char *id = gw_json_str(spec, "id", NULL);
    if (!valid_id(id))
        return gw_fail_ptr(err, "invalid_config", 422, "/id", "invalid connector id",
                           "id must match [a-z0-9][a-z0-9-_]{0,62}");
    const char *kind = gw_json_str(spec, "kind", "");
    const gw_conn_kind *k = gw_conn_kind_get(kind);
    if (!k) return gw_fail(err, "unknown_connector_kind", 422, "no connector kind '%s' is registered", kind);
    const cJSON *cfg = cJSON_GetObjectItem(spec, "config");
    cJSON *config = cJSON_IsObject(cfg) ? cJSON_Duplicate(cfg, true) : cJSON_CreateObject();
    cJSON *schema = gw_conn_full_schema(kind);
    if (existing) {
        cJSON *m = gw_schema_merge_secrets(config, existing->config, schema);
        cJSON_Delete(config);
        config = m;
    }
    cJSON *errors = gw_schema_validate(schema, schema, config, "/config");
    if (cJSON_GetArraySize(errors) == 0 && k->check_config) {
        cJSON *extra = k->check_config(config);
        const cJSON *e;
        cJSON_ArrayForEach(e, extra) {
            char *p = gw_printf("/config%s", gw_json_str(e, "pointer", ""));
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "pointer", p);
            cJSON_AddStringToObject(o, "message", gw_json_str(e, "message", ""));
            cJSON_AddItemToArray(errors, o);
            free(p);
        }
        cJSON_Delete(extra);
    }
    if (cJSON_GetArraySize(errors) > 0) {
        gw_fail(err, "invalid_config", 422, "invalid config for kind '%s'", kind);
        cJSON_Delete(err->errors);
        err->errors = errors;
        cJSON_Delete(config);
        cJSON_Delete(schema);
        return false;
    }
    cJSON_Delete(errors);
    *kind_out = k;
    *config_out = config;
    *schema_out = schema;
    return true;
}

static void insert_sorted(gw_conns *m, gw_conn *c) {
    m->v = realloc(m->v, (m->n + 1) * sizeof *m->v);
    size_t i = m->n;
    while (i > 0 && strcmp(m->v[i - 1]->id, c->id) > 0) {
        m->v[i] = m->v[i - 1];
        i--;
    }
    m->v[i] = c;
    m->n++;
}

gw_conn *gw_conns_create(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err) {
    const char *id = gw_json_str(spec, "id", NULL);
    if (id && gw_conn_find(gw, id)) {
        char *w = gw_printf("connector '%s'", id);
        gw_already_exists(err, w);
        free(w);
        return NULL;
    }
    const gw_conn_kind *k;
    cJSON *config, *schema;
    if (!validate_spec(gw, spec, NULL, &k, &config, &schema, err)) return NULL;
    gw_conn *c = calloc(1, sizeof *c);
    c->gw = gw;
    c->uid = mgr(gw)->next_uid++;
    c->id = strdup(id);
    c->kind = k;
    c->config = config;
    c->schema = schema;
    c->enabled = gw_json_bool(spec, "enabled", true);
    const char *desc = gw_json_str(spec, "description", NULL);
    c->description = desc ? strdup(desc) : NULL;
    c->origin = strdup(origin);
    c->state = GW_CS_STOPPED;
    c->since = gw_now_ms();
    c->io = gw_loop_new();
    gw_loop_start(c->io);
    insert_sorted(mgr(gw), c);
    if (!cJSON_GetObjectItem(gw->state->connector_store, c->id))
        cJSON_AddObjectToObject(gw->state->connector_store, c->id);
    if (c->enabled) conn_start(c);
    return c;
}

static bool editable(gw_conn *c, gw_err *err) {
    if (gw_str_eq(c->origin, "builtin"))
        return gw_fail(err, "builtin", 409, "connector '%s' is built in and cannot be changed", c->id);
    char *what = gw_printf("connector '%s'", c->id);
    bool ok = gw_check_editable(c->origin, what, err);
    free(what);
    return ok;
}

/* True when the two configs differ only in the kind's live keys. */
static bool only_live_change(const gw_conn_kind *k, const cJSON *a, const cJSON *b) {
    if (!k->live_keys || !k->reconfigure) return false;
    cJSON *x = cJSON_Duplicate(a, true), *y = cJSON_Duplicate(b, true);
    for (size_t i = 0; k->live_keys[i]; i++) {
        cJSON_DeleteItemFromObject(x, k->live_keys[i]);
        cJSON_DeleteItemFromObject(y, k->live_keys[i]);
    }
    bool same = cJSON_Compare(x, y, true);
    cJSON_Delete(x);
    cJSON_Delete(y);
    return same && !cJSON_Compare(a, b, true);
}

typedef struct {
    gw_conn *c;
    cJSON *config;
} reconf_task;

static void io_reconfigure(void *arg) {
    reconf_task *t = arg;
    if (t->c->d) t->c->kind->reconfigure(t->c->d, t->config); /* not running: the next start takes the config */
    cJSON_Delete(t->config);
    free(t);
}

static gw_conn *replace(gw_gateway *gw, gw_conn *c, const cJSON *spec_in, gw_err *err) {
    const char *kind = gw_json_str(spec_in, "kind", NULL);
    if (kind && !gw_str_eq(kind, c->kind->kind)) {
        gw_fail_ptr(err, "invalid_config", 422, "/kind", "immutable", "the kind of a connector cannot change");
        return NULL;
    }
    cJSON *spec = cJSON_Duplicate(spec_in, true);
    cJSON_DeleteItemFromObject(spec, "id");
    cJSON_AddStringToObject(spec, "id", c->id);
    cJSON_DeleteItemFromObject(spec, "kind");
    cJSON_AddStringToObject(spec, "kind", c->kind->kind);
    const gw_conn_kind *k;
    cJSON *config, *schema;
    bool ok = validate_spec(gw, spec, c, &k, &config, &schema, err);
    bool enabled = gw_json_bool(spec, "enabled", true);
    if (ok && enabled && c->enabled && only_live_change(k, c->config, config)) {
        /* applied to the running instance: no reconnect */
        cJSON_Delete(c->config);
        cJSON_Delete(c->schema);
        c->config = config;
        c->schema = schema;
        free(c->description);
        const char *desc = gw_json_str(spec, "description", NULL);
        c->description = desc ? strdup(desc) : NULL;
        reconf_task *t = calloc(1, sizeof *t);
        t->c = c;
        t->config = cJSON_Duplicate(config, true);
        gw_loop_post(c->io, io_reconfigure, t);
    } else if (ok) {
        conn_stop(c);
        cJSON_Delete(c->config);
        cJSON_Delete(c->schema);
        c->config = config;
        c->schema = schema;
        c->enabled = gw_json_bool(spec, "enabled", true);
        free(c->description);
        const char *desc = gw_json_str(spec, "description", NULL);
        c->description = desc ? strdup(desc) : NULL;
        free(c->degraded);
        c->degraded = NULL;
        if (c->enabled) conn_start(c);
    }
    cJSON_Delete(spec);
    return ok ? c : NULL;
}

gw_conn *gw_conns_replace(gw_gateway *gw, const char *id, const cJSON *spec, gw_err *err) {
    gw_conn *c = gw_conn_get(gw, id, err);
    if (!c || !editable(c, err) || !replace(gw, c, spec, err)) return NULL;
    if (gw_str_eq(c->origin, "config")) gw_state_edited(gw->state, GW_K_CONNECTORS, c->id, c->origin);
    else gw_state_changed(gw->state);
    return c;
}

gw_conn *gw_conns_patch(gw_gateway *gw, const char *id, const cJSON *patch, gw_err *err) {
    gw_conn *c = gw_conn_get(gw, id, err);
    if (!c || !editable(c, err)) return NULL;
    cJSON *spec = cJSON_CreateObject();
    cJSON_AddStringToObject(spec, "kind", c->kind->kind);
    const cJSON *en = cJSON_GetObjectItem(patch, "enabled");
    cJSON_AddBoolToObject(spec, "enabled", cJSON_IsBool(en) ? cJSON_IsTrue(en) : c->enabled);
    const char *desc = gw_json_str(patch, "description", c->description);
    if (desc) cJSON_AddStringToObject(spec, "description", desc);
    cJSON *cfg = cJSON_Duplicate(c->config, true);
    const cJSON *it;
    cJSON_ArrayForEach(it, cJSON_GetObjectItem(patch, "config")) {
        cJSON_DeleteItemFromObject(cfg, it->string);
        cJSON_AddItemToObject(cfg, it->string, cJSON_Duplicate(it, true));
    }
    cJSON_AddItemToObject(spec, "config", cfg);
    gw_conn *r = gw_conns_replace(gw, id, spec, err);
    cJSON_Delete(spec);
    return r;
}

int gw_conns_resource(gw_gateway *gw, const char *id, const char *name, const char *method, const char *item,
                      const cJSON *json, const char *text, cJSON **out, gw_err *err) {
    *out = NULL;
    gw_conn *c = gw_conn_get(gw, id, err);
    if (!c) return 0;
    const gw_conn_kind *k = c->kind;
    bool known = false;
    for (size_t i = 0; k->resource && k->resources && k->resources[i]; i++) known |= !strcmp(k->resources[i], name);
    if (!known) {
        gw_fail(err, "not_found", 404, "connector '%s' (kind %s) has no '%s'", c->id, k->kind, name);
        return 0;
    }
    bool edit = strcmp(method, "GET") != 0;
    if (edit && !editable(c, err)) return 0;
    cJSON *nc = NULL;
    int status = k->resource(c->config, name, method, item, json, text, edit ? &nc : NULL, out, err);
    if (!status || !nc) {
        cJSON_Delete(nc);
        if (!status) {
            cJSON_Delete(*out);
            *out = NULL;
        }
        return status;
    }
    cJSON *spec = cJSON_CreateObject();
    cJSON_AddStringToObject(spec, "id", c->id);
    cJSON_AddStringToObject(spec, "kind", k->kind);
    cJSON_AddBoolToObject(spec, "enabled", c->enabled);
    if (c->description) cJSON_AddStringToObject(spec, "description", c->description);
    cJSON_AddItemToObject(spec, "config", nc);
    /* the routes and bridges using the connector must still validate with the new config */
    const gw_conn_kind *kk;
    cJSON *config, *schema;
    bool ok = validate_spec(gw, spec, c, &kk, &config, &schema, err);
    if (ok) {
        cJSON *old = c->config;
        c->config = config;
        ok = gw_routes_check_connector(gw, c->id, err) && gw_bridges_check_connector(gw, c->id, err);
        c->config = old;
        cJSON_Delete(config);
        cJSON_Delete(schema);
    }
    if (ok) ok = gw_conns_replace(gw, c->id, spec, err) != NULL;
    cJSON_Delete(spec);
    if (!ok) {
        cJSON_Delete(*out);
        *out = NULL;
        return 0;
    }
    return status;
}

gw_conn *gw_conns_set_enabled(gw_gateway *gw, const char *id, bool enabled, gw_err *err) {
    gw_conn *c = gw_conn_get(gw, id, err);
    if (!c || (!gw_str_eq(c->origin, "builtin") && !editable(c, err))) return NULL;
    c->enabled = enabled;
    if (enabled) {
        if (c->state == GW_CS_FAILED) c->state = GW_CS_STOPPED;
        conn_start(c);
    } else {
        conn_stop(c);
    }
    if (!gw_str_eq(c->origin, "builtin")) {
        if (gw_str_eq(c->origin, "config")) gw_state_edited(gw->state, GW_K_CONNECTORS, c->id, c->origin);
        else gw_state_changed(gw->state);
    }
    return c;
}

static void destroy(gw_conn *c) {
    gw_loop_cancel(c->gw->loop, c->retry_timer);
    gw_loop_post(c->io, io_stop, c);
    gw_loop_stop(c->io); /* runs the queued tasks (their results find no connector) */
    gw_loop_free(c->io);
    while (c->subs) {
        sub *s = c->subs;
        c->subs = s->next;
        free_sub(s);
    }
    for (size_t i = 0; i < c->ob_len; i++) {
        queued_write *q = &c->outbox[(c->ob_head + i) % c->ob_cap];
        free(q->address);
        gw_value_clear(&q->v);
        cJSON_Delete(q->options);
    }
    free(c->outbox);
    free(c->id);
    cJSON_Delete(c->config);
    cJSON_Delete(c->schema);
    free(c->description);
    free(c->origin);
    free(c->last_error);
    free(c->degraded);
    free(c->lost_early);
    free(c);
}

static void remove_conn(gw_gateway *gw, gw_conn *c) {
    gw_conns *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++)
        if (m->v[i] == c) {
            memmove(&m->v[i], &m->v[i + 1], (m->n - i - 1) * sizeof *m->v);
            m->n--;
            break;
        }
}

bool gw_conns_delete(gw_gateway *gw, const char *id, bool cascade, gw_err *err) {
    gw_conn *c = gw_conn_get(gw, id, err);
    if (!c) return false;
    char *what = gw_printf("connector '%s'", id);
    bool ok = gw_check_deletable(gw, GW_K_CONNECTORS, c->origin, what, err);
    free(what);
    if (!ok) return false;
    cJSON *routes = gw_routes_using_connector(gw, id), *bridges = gw_bridges_using_connector(gw, id);
    if ((cJSON_GetArraySize(routes) || cJSON_GetArraySize(bridges)) && !cascade) {
        gw_fail(err, "in_use", 409, "connector '%s' is used by routes or bridges", id);
        err->extra = cJSON_CreateObject();
        cJSON_AddItemToObject(err->extra, "routes", routes);
        cJSON_AddItemToObject(err->extra, "bridges", bridges);
        return false;
    }
    const cJSON *it;
    cJSON_ArrayForEach(it, bridges) gw_bridges_delete(gw, it->valuestring, true, NULL);
    cJSON_ArrayForEach(it, routes) gw_routes_delete(gw, it->valuestring, true, NULL);
    cJSON_Delete(routes);
    cJSON_Delete(bridges);
    char *cid = strdup(c->id), *origin = strdup(c->origin);
    conn_stop(c);
    remove_conn(gw, c);
    destroy(c);
    cJSON *cs = gw->state->connector_store;
    if (cJSON_GetArraySize(cJSON_GetObjectItem(cs, cid)) > 0) gw_state_changed(gw->state);
    cJSON_DeleteItemFromObject(cs, cid);
    gw_state_deleted(gw->state, GW_K_CONNECTORS, cid, origin);
    free(cid);
    free(origin);
    return true;
}

/* ------------------------------------------------------------------ managed */

bool gw_conns_check(gw_gateway *gw, const cJSON *spec, gw_err *err) {
    const gw_conn_kind *k;
    cJSON *config, *schema;
    if (!validate_spec(gw, spec, NULL, &k, &config, &schema, err)) return false;
    cJSON_Delete(config);
    cJSON_Delete(schema);
    return true;
}

void gw_conns_remove(gw_gateway *gw, const char *id) {
    gw_conn *c = gw_conn_find(gw, id);
    if (!c) return;
    cJSON *routes = gw_routes_using_connector(gw, id), *bridges = gw_bridges_using_connector(gw, id);
    const cJSON *it;
    cJSON_ArrayForEach(it, bridges) gw_bridges_delete(gw, it->valuestring, true, NULL);
    cJSON_ArrayForEach(it, routes) gw_routes_delete(gw, it->valuestring, true, NULL);
    cJSON_Delete(routes);
    cJSON_Delete(bridges);
    conn_stop(c);
    remove_conn(gw, c);
    cJSON_DeleteItemFromObject(gw->state->connector_store, c->id);
    destroy(c);
}

gw_conn *gw_conns_put(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err) {
    const char *id = gw_json_str(spec, "id", NULL);
    gw_conn *c = id ? gw_conn_find(gw, id) : NULL;
    if (!c) return gw_conns_create(gw, spec, origin, err);
    if (!gw_str_eq(c->origin, origin)) {
        char *what = gw_printf("connector '%s'", id);
        gw_already_exists(err, what);
        free(what);
        return NULL;
    }
    if (!gw_str_eq(gw_json_str(spec, "kind", ""), c->kind->kind)) {
        gw_conns_remove(gw, id);
        return gw_conns_create(gw, spec, origin, err);
    }
    const cJSON *cfg = cJSON_GetObjectItem(spec, "config");
    cJSON *empty = cJSON_CreateObject();
    bool same = cJSON_Compare(cJSON_IsObject(cfg) ? cfg : empty, c->config, true) &&
                gw_json_bool(spec, "enabled", true) == c->enabled;
    cJSON_Delete(empty);
    return same ? c : replace(gw, c, spec, err);
}

/* ------------------------------------------------------------------ hooks */

bool gw_conns_load(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err) {
    return gw_conns_create(gw, spec, origin, err) != NULL;
}

void gw_conns_readiness(gw_gateway *gw, cJSON *failing) {
    gw_conns *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++) {
        gw_conn *c = m->v[i];
        if (!c->enabled || gw_conn_active(c)) continue;
        cJSON *f = cJSON_CreateObject();
        char *comp = gw_printf("connector:%s", c->id);
        cJSON_AddStringToObject(f, "component", comp);
        free(comp);
        cJSON_AddStringToObject(f, "state", gw_conn_state_name(c->state));
        if (c->last_error) cJSON_AddStringToObject(f, "error", c->last_error);
        else cJSON_AddNullToObject(f, "error");
        cJSON_AddItemToArray(failing, f);
    }
}

void gw_conns_snapshot(gw_gateway *gw, cJSON *doc) {
    cJSON *a = cJSON_AddArrayToObject(doc, "connectors");
    gw_conns *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++) {
        gw_conn *c = m->v[i];
        if (!gw_state_is_kept(gw->state, GW_K_CONNECTORS, c->id, c->origin)) continue;
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", c->id);
        cJSON_AddStringToObject(o, "kind", c->kind->kind);
        cJSON_AddBoolToObject(o, "enabled", c->enabled);
        if (c->description) cJSON_AddStringToObject(o, "description", c->description);
        else cJSON_AddNullToObject(o, "description");
        cJSON_AddItemToObject(o, "config", cJSON_Duplicate(c->config, true));
        cJSON_AddItemToArray(a, o);
    }
}

/* The builtin "local" connector: an OPC UA client of this very server. */
cJSON *gw_local_connector_config(gw_gateway *gw); /* gw_kinds.c; NULL when unavailable */

void gw_conns_init(gw_gateway *gw) {
    mgr(gw);
    if (!gw_conn_kind_get("opcua")) return;
    cJSON *cfg = gw_local_connector_config(gw);
    if (!cfg) return;
    cJSON *spec = cJSON_CreateObject();
    cJSON_AddStringToObject(spec, "id", GW_BUILTIN_LOCAL_ID);
    cJSON_AddStringToObject(spec, "kind", "opcua");
    cJSON_AddStringToObject(spec, "description", "The local OPC UA server");
    cJSON_AddItemToObject(spec, "config", cfg);
    gw_err err = {0};
    if (!gw_conns_create(gw, spec, "builtin", &err))
        GW_ERROR("cannot create the builtin local connector: %s", err.message ? err.message : "");
    gw_err_clear(&err);
    cJSON_Delete(spec);
}

void gw_conns_shutdown(gw_gateway *gw) {
    gw_conns *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++) conn_stop(m->v[i]);
    while (m->n) {
        gw_conn *c = m->v[--m->n];
        destroy(c);
    }
    free(m->v);
    free(m);
    gw->conns = NULL;
}
