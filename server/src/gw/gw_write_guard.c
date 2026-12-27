#define _GNU_SOURCE
#include "gw_write_guard.h"

#include "gw_audit_events.h"
#include "gw_scopes.h"

#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "gw_state.h"
#include "gw_write_holds.h"

#define MAX_LAST 4096      /* addresses remembered for per_address_ms before old ones are dropped */
#define MAX_LAST_HARD 262144
#define LOCAL_TTL_MS 10000 /* a write through "local" is back well before this */
#define MAX_LOCAL 4096

struct gw_writes {
    gw_audit *audit;
    bool events; /* also as OPC UA events */
    atomic_bool frozen;
    int64_t since;
    char *by, *reason;
    gw_map *local; /* tag -> local_write* */
};

struct gw_wguard {
    bool device;
    bool (*call_writes)(const char *method);
    gw_wpol *policy;
    double tokens;    /* of rate.per_second */
    int64_t refilled; /* monotonic ms, 0: never */
    gw_map *last;     /* address -> monotonic ms of its last write (as a pointer) */
    size_t prune_at;  /* size of last at which expired addresses are dropped */
};

struct gw_op_guard { /* of one write or call to a device, from admission to the audit */
    char *conn;
    gw_wpol_io io;
    gw_value previous, read_back;
    bool refused, verified;
    bool may_hold;
    char *confirmed_by; /* a second person, or NULL */
    char *hold_id;
    cJSON *hold;        /* it waits for one: what the API answers */
};

/* ----------------------------------------------------------------- freeze */

static void set_text(char **dst, const char *s) {
    free(*dst);
    *dst = gw_strdup(s);
}

bool gw_writes_init(gw_gateway *gw, gw_err *err) {
    struct gw_writes *w = gw->writes = calloc(1, sizeof *w);
    w->local = gw_map_new();
    const cJSON *audit = cJSON_GetObjectItem(cJSON_GetObjectItem(gw->doc, "hub"), "audit");
    w->events = gw_json_bool(audit, "opcua_events", false);
    w->audit = gw_audit_new(audit, err);
    if (!w->audit) return false;
    const cJSON *f = cJSON_GetObjectItem(cJSON_GetObjectItem(gw->state->loaded, "extra"), "writes_frozen");
    if (!cJSON_IsObject(f)) return true;
    atomic_store(&w->frozen, true);
    w->since = (int64_t)gw_json_num(f, "since", 0);
    w->by = gw_strdup(gw_json_str(f, "by", NULL));
    w->reason = gw_strdup(gw_json_str(f, "reason", NULL));
    GW_WARN("writes to devices are frozen (%s); POST /api/v1/writes/unfreeze ends it", w->reason ? w->reason : "");
    return true;
}

typedef struct {
    char *by;
    int64_t at;
} local_write;

static void local_free(local_write *l) {
    if (!l) return;
    free(l->by);
    free(l);
}

void gw_writes_free(gw_gateway *gw) {
    struct gw_writes *w = gw->writes;
    gw_wholds_free(gw);
    if (!w) return;
    gw_audit_free(w->audit);
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(w->local, &i, &k, &v);) local_free(v);
    gw_map_free(w->local);
    free(w->by);
    free(w->reason);
    free(w);
    gw->writes = NULL;
}

bool gw_writes_frozen(gw_gateway *gw) { return gw->writes && atomic_load(&gw->writes->frozen); }

static cJSON *frozen_json(const struct gw_writes *w) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "since", (double)w->since);
    if (w->by) cJSON_AddStringToObject(o, "by", w->by);
    if (w->reason) cJSON_AddStringToObject(o, "reason", w->reason);
    return o;
}

void gw_writes_snapshot(gw_gateway *gw, cJSON *extra) {
    if (gw_writes_frozen(gw)) cJSON_AddItemToObject(extra, "writes_frozen", frozen_json(gw->writes));
}

static cJSON *open_connectors(gw_gateway *gw) {
    cJSON *a = cJSON_CreateArray();
    for (size_t i = 0; i < gw_conn_count(gw); i++) {
        gw_conn *c = gw_conn_at(gw, i);
        if (gw_conn_is_device(c) && !gw_conn_write_policy(c))
            cJSON_AddItemToArray(a, cJSON_CreateString(gw_conn_id(c)));
    }
    return a;
}

cJSON *gw_writes_status(gw_gateway *gw) {
    char ts[32];
    const struct gw_writes *w = gw->writes;
    bool frozen = gw_writes_frozen(gw);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "frozen", frozen);
    if (frozen) {
        cJSON_AddStringToObject(o, "since", gw_ts_format(w->since, ts));
        if (w->by) cJSON_AddStringToObject(o, "by", w->by);
        if (w->reason) cJSON_AddStringToObject(o, "reason", w->reason);
    }
    cJSON_AddBoolToObject(o, "survives_restart", gw->state->enabled);
    cJSON_AddNumberToObject(o, "waiting", (double)gw_wholds_count(gw));
    cJSON_AddItemToObject(o, "without_policy", open_connectors(gw));
    return o;
}

void gw_writes_warn_open(gw_gateway *gw) {
    cJSON *a = open_connectors(gw);
    if (cJSON_GetArraySize(a)) {
        char *s = gw_json_print(a);
        GW_WARN("connectors without a write_policy accept every write: %s", s);
        free(s);
    }
    cJSON_Delete(a);
}

void gw_writes_refused_command(gw_gateway *gw, const char *conn_id, const char *topic, const char *why) {
    gw_audit_rec r = {.op = "command", .connector = conn_id, .address = topic, .by = "edge_command:unverified",
                      .result = "refused", .code = "command_refused", .message = why};
    gw_writes_record(gw, &r);
}

void gw_writes_set_frozen(gw_gateway *gw, bool frozen, const char *by, const char *reason) {
    struct gw_writes *w = gw->writes;
    atomic_store(&w->frozen, frozen);
    w->since = gw_now_ms();
    set_text(&w->by, by);
    set_text(&w->reason, reason);
    gw_audit_rec r = {.op = frozen ? "freeze" : "unfreeze", .by = by, .result = "done", .message = reason};
    gw_writes_record(gw, &r);
    GW_WARN("writes to devices are %s by %s%s%s", frozen ? "frozen" : "allowed again", by, reason ? ": " : "",
            reason ? reason : "");
    gw_state_flush(gw->state); /* not debounced: it has to hold after a crash too */
}

void gw_writes_record(gw_gateway *gw, const gw_audit_rec *r) {
    if (!gw->writes) return;
    gw_audit_add(gw->writes->audit, r);
    if (gw->writes->events) gw_audit_event(gw, r);
}

cJSON *gw_writes_audit(gw_gateway *gw, const gw_audit_query *q) { return gw_audit_find(gw->writes->audit, q); }

/* ---------------------------------------------------------- who wrote it */

/* "<kind>:<name>" of a value: who wrote it, else where it came from. */
static char *writer_of(const gw_op *op) {
    if (op->value.by) return strdup(op->value.by);
    const char *o = op->value.origin;
    if (!o || !*o) return strdup(op->via ? op->via : "gateway");
    if (!strcmp(o, "api") || gw_starts_with(o, "method:") || gw_starts_with(o, "bridge:")) return strdup(o);
    return gw_printf("connector:%s", o); /* a value another connector delivered: "<id>:<address>" */
}

void gw_writes_local_put(gw_gateway *gw, const char *address, const gw_op *op) {
    const char *s = address ? strstr(address, ";s=") : NULL; /* "nsu=...;s=<tag>" */
    if (!s || !gw->writes) return;
    s += 3;
    gw_map *m = gw->writes->local;
    if (gw_map_count(m) >= MAX_LOCAL) return; /* the audit then names the gateway's own user */
    local_write *l = calloc(1, sizeof *l);
    l->by = writer_of(op);
    l->at = gw_mono_ms();
    local_free(gw_map_del(m, s));
    gw_map_set(m, s, l);
}

char *gw_writes_local_take(gw_gateway *gw, const char *tag) {
    local_write *l = gw->writes ? gw_map_del(gw->writes->local, tag) : NULL;
    if (!l) return NULL;
    char *by = gw_mono_ms() - l->at < LOCAL_TTL_MS ? l->by : NULL;
    if (by) l->by = NULL;
    local_free(l);
    return by;
}

/* ---------------------------------------------------------- per connector */

gw_wguard *gw_wguard_new(const gw_conn_kind *kind, const cJSON *config) {
    gw_wguard *g = calloc(1, sizeof *g);
    g->device = kind->device;
    g->call_writes = kind->call_writes;
    g->last = gw_map_new();
    g->prune_at = MAX_LAST;
    gw_wguard_configure(g, config);
    return g;
}

void gw_wguard_free(gw_wguard *g) {
    if (!g) return;
    gw_wpol_free(g->policy);
    gw_map_free(g->last);
    free(g);
}

void gw_wguard_configure(gw_wguard *g, const cJSON *config) {
    gw_wpol_free(g->policy);
    g->policy = g->device ? gw_wpol_new(cJSON_GetObjectItemCaseSensitive(config, "write_policy")) : NULL;
    g->tokens = fmax(1, gw_wpol_per_second(g->policy));
    g->refilled = 0;
}

const gw_wpol *gw_wguard_policy(const gw_wguard *g) { return g->policy; }

/* Room in the map for another address: those whose time is over are dropped. */
static void prune(gw_wguard *g, int64_t now, double ms) {
    gw_map *keep = gw_map_new();
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(g->last, &i, &k, &v);)
        if ((double)(now - (int64_t)(intptr_t)v) < ms) gw_map_set(keep, k, v);
    gw_map_free(g->last);
    g->last = keep;
    g->prune_at = gw_map_count(keep) * 2 > MAX_LAST ? gw_map_count(keep) * 2 : MAX_LAST;
}

static bool rate_ok(gw_wguard *g, const char *address, gw_err *err) {
    double ps = gw_wpol_per_second(g->policy), ms = gw_wpol_per_address_ms(g->policy);
    int64_t now = gw_mono_ms();
    if (ms > 0) {
        void *at = gw_map_get(g->last, address);
        if (at && (double)(now - (int64_t)(intptr_t)at) < ms)
            return gw_fail(err, "rate_limited", 429, "%s was written less than %g ms ago (write_policy)", address, ms);
        if (!at && gw_map_count(g->last) >= g->prune_at) {
            prune(g, now, ms);
            if (gw_map_count(g->last) >= MAX_LAST_HARD)
                return gw_fail(err, "rate_limited", 429, "too many addresses written within %g ms (write_policy)", ms);
        }
    }
    if (ps > 0) {
        double burst = fmax(1, ps);
        if (g->refilled) g->tokens = fmin(burst, g->tokens + (double)(now - g->refilled) * ps / 1000);
        g->refilled = now;
        if (g->tokens < 1)
            return gw_fail(err, "rate_limited", 429, "more than %g writes per second (write_policy)", ps);
        g->tokens -= 1;
    }
    if (ms > 0) gw_map_set(g->last, address, (void *)(intptr_t)(now ? now : 1));
    return true;
}

static bool frozen_err(gw_err *err) {
    return gw_fail(err, "writes_frozen", 403, "writes to devices are frozen (GET /api/v1/writes says why)");
}

/* A second person has confirmed it, or it is put on hold until one does. */
static bool confirmed(gw_gateway *gw, const gw_wguard *g, const char *conn_id, gw_op *op) {
    gw_op_guard *o = op->guard;
    if (o->confirmed_by || !gw_wpol_four_eyes(g->policy, op->address, op->value.value)) return true;
    if (!o->may_hold)
        return gw_fail(&op->err, "needs_confirmation", 403,
                       "%s: a second person has to confirm it, so only POST /connectors/{id}/write can ask for it "
                       "(write_policy)", op->address);
    o->hold = gw_wholds_add(gw, conn_id, op, gw_wpol_confirm_within(g->policy), &op->err);
    if (o->hold) o->hold_id = strdup(gw_json_str(o->hold, "hold_id", ""));
    return false;
}

static bool check(gw_gateway *gw, gw_wguard *g, const char *conn_id, gw_op *op, bool again) {
    const char *why = NULL;
    if (gw_writes_frozen(gw)) return frozen_err(&op->err);
    if (op->type == GW_OP_CALL) {
        if (!gw_wpol_may_call(g->policy, op->address, &why))
            return gw_fail(&op->err, "write_refused", 403, "%s: %s (write_policy)", op->address, why);
        return again || rate_ok(g, op->address, &op->err);
    }
    if (!gw_wpol_may_write(g->policy, op->address, &why))
        return gw_fail(&op->err, "write_refused", 403, "%s: %s (write_policy)", op->address, why);
    return gw_wpol_value_ok(g->policy, op->address, op->value.value, &op->err) && confirmed(gw, g, conn_id, op) &&
           (again || rate_ok(g, op->address, &op->err));
}

bool gw_wguard_admit(gw_gateway *gw, gw_wguard *g, const char *conn_id, gw_op *op, bool again) {
    if (op->type != GW_OP_WRITE && op->type != GW_OP_CALL) return true;
    gw_op_guard *o = op->guard;
    bool in_scope = gw_scope_op_ok(gw, conn_id, op, &op->err) &&
                    (!o || !o->confirmed_by || gw_scope_second_ok(gw, conn_id, op, o->confirmed_by + 4, &op->err));
    if (!g->device || (op->type == GW_OP_CALL && g->call_writes && !g->call_writes(op->address))) {
        gw_op_guard_free(o); /* nothing to guard on the connection */
        op->guard = NULL;
        return in_scope;
    }
    if (!o) o = op->guard = calloc(1, sizeof *o);
    o->conn = strdup(conn_id);
    if (op->type == GW_OP_WRITE) o->io = gw_wpol_io_for(g->policy, op->address);
    bool ok = in_scope && check(gw, g, conn_id, op, again);
    o->refused = !ok && !o->hold;
    return ok;
}

static gw_op_guard *guard_of(gw_op *op) {
    if (!op->guard) op->guard = calloc(1, sizeof *op->guard);
    return op->guard;
}

void gw_op_may_hold(gw_op *op) { guard_of(op)->may_hold = true; }

cJSON *gw_op_take_hold(gw_op *op) {
    cJSON *h = op->guard ? op->guard->hold : NULL;
    if (h) op->guard->hold = NULL;
    return h;
}

void gw_op_confirmed(gw_op *op, const char *by, const char *hold_id) {
    set_text(&guard_of(op)->confirmed_by, by);
    set_text(&op->guard->hold_id, hold_id);
}

void gw_op_guard_free(gw_op_guard *o) {
    if (!o) return;
    free(o->conn);
    free(o->confirmed_by);
    free(o->hold_id);
    cJSON_Delete(o->hold);
    gw_value_clear(&o->previous);
    gw_value_clear(&o->read_back);
    free(o);
}

void gw_wguard_done(gw_gateway *gw, gw_op *op) {
    gw_op_guard *o = op->guard;
    if (!o || !o->conn || !gw->writes) return; /* without a connector: it did not come to a check */
    char *by = writer_of(op);
    const char *code = op->err.code;
    bool call = op->type == GW_OP_CALL;
    gw_audit_rec r = {
        .op = call ? "call" : "write",
        .connector = o->conn,
        .address = op->address,
        .by = by,
        .via = op->via,
        .result = o->hold                                             ? "held"
                  : o->refused                                        ? "refused"
                  : code && !strcmp(code, "verify_failed") ? "mismatch"
                  : code                                              ? "failed"
                  : op->queued                                        ? "queued"
                  : o->verified                                       ? "verified"
                                                                      : "written",
        .code = code,
        .message = code ? op->err.message : NULL,
        .value = call ? op->args : op->value.value,
        .previous = o->previous.value,
        .read_back = o->read_back.value,
        .hold_id = o->hold_id,
        .confirmed_by = o->confirmed_by,
    };
    gw_writes_record(gw, &r);
    free(by);
}

/* ------------------------------------------------------------- I/O thread */

static bool read_one(const gw_conn_kind *k, void *d, const char *address, gw_value *out, gw_err *err) {
    if (!k->read) return gw_fail(err, "capability_not_supported", 409, "the connector cannot read");
    if (!k->read(d, &address, 1, out, err)) return err->code ? false : gw_fail(err, GW_E_IO, 502, "read failed");
    if (out->quality == GW_Q_BAD || !out->value)
        return gw_fail(err, GW_E_IO, 502, "%s", out->status_detail ? out->status_detail : "no value");
    return true;
}

/* The freeze counts up to the last moment: writes may have waited behind slow reads. */
static bool still_allowed(gw_op *op) {
    if (!op->guard || !gw_writes_frozen(op->gw)) return true;
    op->guard->refused = true;
    return frozen_err(&op->err);
}

bool gw_wguard_io_call_ok(gw_op *op) { return still_allowed(op); }

/* Asked for every write: what the last poll saw may be old, and a connector nobody reads from never polls. */
static bool state_ok(const gw_conn_kind *k, void *d, gw_op *op) {
    unsigned refuse = op->guard ? op->guard->io.refuse_when : 0;
    if (!refuse || !k->plc_state) return true;
    int state = k->plc_state(d);
    if (state < 0) return gw_fail(&op->err, GW_E_IO, 502, "the state of the PLC for refuse_when cannot be read");
    unsigned hit = (unsigned)state & refuse;
    if (!hit) return true;
    op->guard->refused = true;
    return gw_fail(&op->err, "plc_state", 409, "%s (write_policy refuses writes then)",
                   hit & GW_PLC_FAULT     ? "the PLC reports a fault"
                   : hit & GW_PLC_PROGRAM ? "the PLC is not in RUN"
                                          : "the PLC does not report its state");
}

void gw_wguard_io_write(const gw_conn_kind *k, void *d, gw_op *op) {
    gw_err *err = &op->err;
    gw_op_guard *o = op->guard;
    if (!still_allowed(op) || !state_ok(k, d, op)) return;
    if (o && (o->io.step || o->io.previous)) {
        gw_err e = {0};
        bool ok = read_one(k, d, op->address, &o->previous, &e);
        if (!ok && o->io.step) { /* without the present value the limit cannot be checked: nothing is written */
            gw_fail(err, GW_E_IO, 502, "the present value for max_step cannot be read: %s", e.message ? e.message : "");
            gw_err_clear(&e);
            return;
        }
        gw_err_clear(&e);
        if (o->io.step && !gw_wpol_step_ok(o->io.max_step, op->address, o->previous.value, op->value.value, err)) {
            o->refused = true;
            return;
        }
    }
    if (!k->write(d, op->address, &op->value, op->options, err)) {
        if (!err->code) gw_fail(err, GW_E_IO, 502, "write failed");
        return;
    }
    if (!o || !o->io.verify) return;
    gw_err e = {0};
    if (!read_one(k, d, op->address, &o->read_back, &e)) {
        gw_fail(err, "verify_failed", 502, "%s was written, but cannot be read back: %s", op->address,
                e.message ? e.message : "");
    } else if (!gw_wpol_same(op->value.value, o->read_back.value)) {
        char *w = gw_json_print(op->value.value), *r = gw_json_print(o->read_back.value);
        gw_fail(err, "verify_failed", 502, "%s reads %.200s after writing %.200s", op->address, r, w);
        free(w);
        free(r);
        err->extra = cJSON_CreateObject();
        cJSON_AddItemToObject(err->extra, "written", gw_json_dup(op->value.value));
        cJSON_AddItemToObject(err->extra, "read", gw_json_dup(o->read_back.value));
    } else {
        o->verified = true;
    }
    gw_err_clear(&e);
}

/* ---------------------------------------------------------------- bridges */

/* What the policy allows an OPC UA client: a write that waits for a second person cannot be answered there. */
static bool point_ok(const gw_wpol *p, const char *address, const char **why) {
    if (!gw_wpol_may_write(p, address, why)) return false;
    if (!gw_wpol_four_eyes(p, address, NULL)) return true;
    if (why) *why = "a second person has to confirm writes to the address (four_eyes), which works in the REST API only";
    return false;
}

bool gw_bridge_point_writable(gw_bridge *b, const cJSON *point, bool warn) {
    if (!gw_json_bool(point, "writable", false)) return false;
    const char *why = NULL, *address = gw_json_str(point, "address", "");
    gw_conn *c = gw_conn_find(b->gw, gw_bridge_src_conn(b));
    if (!c || point_ok(gw_conn_write_policy(c), address, &why)) return true;
    if (warn) gw_bridge_warn(b, "read_only", gw_json_str(point, "name", address), "%s: %s (write_policy)", address, why);
    return false;
}

typedef struct {
    const char *conn;
    const gw_wpol *was, *now;
} policy_change;

static bool affected(const gw_bridge *b, void *ctx) {
    const policy_change *p = ctx;
    if (!b->type->owns_tags || !gw_str_eq(gw_bridge_src_conn(b), p->conn)) return false;
    const cJSON *pt;
    cJSON_ArrayForEach(pt, cJSON_GetObjectItem(b->source, "points")) {
        if (!gw_json_bool(pt, "writable", false)) continue;
        if (gw_json_bool(pt, "expand", false)) return true; /* the members' addresses are not known here */
        const char *a = gw_json_str(pt, "address", "");
        if (point_ok(p->was, a, NULL) != point_ok(p->now, a, NULL)) return true;
    }
    return false;
}

void gw_bridges_policy_changed(gw_gateway *gw, const char *conn_id, const gw_wpol *was, const gw_wpol *now) {
    policy_change p = {conn_id, was, now};
    gw_bridges_rebuild(gw, affected, &p);
}
