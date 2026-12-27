/* The OPC UA source of the opcua-to-* bridges (see gw_bridge_ua.h).
 *
 * Items are the Variables below the configured roots. The key of an item (its
 * "source name", used by write_back.allow) is its browse path including the
 * root's BrowseName, e.g. Demo/Sine.
 *
 * Change detection: the bridge subscribes to model change events on the Server
 * object; servers that emit them trigger a rescan right away. Tag creation and
 * deletion on the gateway's own server ("local" connector) trigger one too
 * (gw_bridges.c), and every rescan_interval_s in any case. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bridge_ua.h"
#include "gw_conns.h"

#define EVENT_RETRY_MS 1000

static gw_uasrc *src_of(gw_bridge *b) { return b->st; }

/* ------------------------------------------------------------ status names */

static const char *status_in(const char *msg) {
    static __thread char word[64];
    for (const char *p = msg ? msg : ""; *p; p++) {
        if ((p == msg || p[-1] == ' ' || p[-1] == ':' || p[-1] == '(') &&
            (!strncmp(p, "Bad", 3) || !strncmp(p, "Uncertain", 9))) {
            size_t n = 0;
            while (p[n] && (p[n] == '_' || (p[n] >= 'A' && p[n] <= 'Z') || (p[n] >= 'a' && p[n] <= 'z') ||
                            (p[n] >= '0' && p[n] <= '9')) && n < sizeof word - 1)
                n++;
            memcpy(word, p, n);
            word[n] = 0;
            return word;
        }
    }
    return NULL;
}

const char *gw_uasrc_status_of(const gw_err *err) {
    const char *st = err->extra ? gw_json_str(err->extra, "status", NULL) : NULL;
    if (st) return st;
    static const char *const MAP[][2] = {{"invalid_arguments", "BadArgumentsMissing"},
                                         {"type_mismatch", "BadTypeMismatch"},
                                         {"method_timeout", "BadTimeout"},
                                         {"forbidden", "BadUserAccessDenied"},
                                         {"not_found", "BadMethodInvalid"},
                                         {"connector_unavailable", "BadServerNotConnected"}};
    for (size_t i = 0; i < sizeof MAP / sizeof MAP[0]; i++)
        if (gw_str_eq(err->code, MAP[i][0])) return MAP[i][1];
    const char *w = status_in(err->message);
    if (w) return w;
    return gw_str_eq(err->code, GW_E_IO) ? "BadCommunicationError" : "BadInternalError";
}

/* ------------------------------------------------------------ setup */

void gw_uasrc_init(gw_uasrc *s, gw_bridge *b, const gw_uasrc_hooks *h) {
    memset(s, 0, sizeof *s);
    s->b = b;
    s->h = h;
    s->methods = gw_map_new();
    s->sigs = gw_map_new();
    s->inflight = gw_map_new();
    b->scans = true;
}

static void free_values(gw_map *m) {
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(m, &i, &k, &v);) cJSON_Delete(v);
}

static void queue_clear(gw_uasrc *s) {
    for (size_t i = 0; i < s->qlen; i++) {
        gw_uaevent *e = &s->q[(s->qhead + i) % s->qcap];
        free(e->name);
        gw_value_clear(&e->rec);
    }
    s->qhead = s->qlen = 0;
}

void gw_uasrc_fini(gw_uasrc *s) {
    free_values(s->methods);
    gw_map_free(s->methods);
    free_values(s->sigs);
    gw_map_free(s->sigs);
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(s->inflight, &i, &k, &v);) free(v);
    gw_map_free(s->inflight);
    queue_clear(s);
    free(s->q);
}

bool gw_uasrc_validate(gw_gateway *gw, const cJSON *spec, gw_err *err) {
    const cJSON *src = cJSON_GetObjectItem(spec, "source");
    gw_conn *c = gw_conn_find(gw, gw_json_str(src, "connector", ""));
    if (!c) return true; /* reported by the framework */
    int i = 0;
    const cJSON *r;
    cJSON_ArrayForEach(r, cJSON_GetObjectItem(src, "roots")) {
        gw_err e = {0};
        if (!cJSON_IsString(r) || !gw_conn_validate_address(c, r->valuestring, GW_ADDR_SOURCE, &e)) {
            char ptr[48];
            snprintf(ptr, sizeof ptr, "/source/roots/%d", i);
            gw_fail_ptr(err, "invalid_bridge", 422, ptr, e.message ? e.message : "invalid NodeId", "%s",
                        e.message ? e.message : "invalid NodeId");
            gw_err_clear(&e);
            return false;
        }
        i++;
    }
    return true;
}

typedef struct {
    gw_uasrc *s;
    unsigned gen;
    char *name;
} ev_ctx;

static void ev_ctx_free(void *arg) {
    ev_ctx *c = arg;
    free(c->name);
    free(c);
}

static void on_model_event(gw_gateway *gw, void *ctx, const char *address, gw_value *v, const char *error) {
    (void)gw;
    (void)address;
    gw_uasrc *s = ctx;
    if (!v || error || !s->b->running) return;
    const char *t = gw_json_str(v->value, "EventType", "");
    if (!strcmp(t, "i=2132") || !strcmp(t, "i=2133")) gw_bridge_resync_soon(s->b, 500);
}

static void pump(gw_uasrc *s);

static void retry_fire(void *arg) {
    gw_gateway *gw = ((void **)arg)[0];
    gw_bridge *b = gw_bridge_by_uid(gw, (uint64_t)(uintptr_t)((void **)arg)[1]);
    if (!b || !b->st) return;
    gw_uasrc *s = src_of(b);
    s->retry_timer = 0;
    pump(s);
}

static void pump(gw_uasrc *s) {
    if (s->sending || !s->qlen || s->retry_timer || !s->b->running) return;
    s->sending = true;
    gw_uaevent *e = &s->q[s->qhead];
    s->h->send_event(s->b, e->name, &e->rec);
}

void gw_uasrc_event_sent(gw_bridge *b, bool ok) {
    gw_uasrc *s = src_of(b);
    s->sending = false;
    if (!s->qlen) return;
    if (!ok) { /* the target is down: keep the event and retry */
        void **arg = malloc(2 * sizeof *arg);
        arg[0] = b->gw;
        arg[1] = (void *)(uintptr_t)b->uid;
        s->retry_timer = gw_loop_timer(b->gw->loop, EVENT_RETRY_MS, 0, retry_fire, arg, free);
        return;
    }
    gw_uaevent *e = &s->q[s->qhead];
    free(e->name);
    gw_value_clear(&e->rec);
    s->qhead = (s->qhead + 1) % s->qcap;
    s->qlen--;
    pump(s);
}

static void on_event(gw_gateway *gw, void *ctx, const char *address, gw_value *v, const char *error) {
    (void)gw;
    (void)address;
    ev_ctx *c = ctx;
    gw_uasrc *s = c->s;
    gw_bridge *b = s->b;
    if (!v || error || !b->running || c->gen != s->gen) return;
    size_t max = (size_t)gw_json_num(cJSON_GetObjectItem(b->options, "events"), "max_queue", 1000);
    if (!max) {
        b->events_dropped++;
        return;
    }
    if (s->qcap < max) { /* grow the ring (keeps the order) */
        size_t ncap = max < 64 ? max : (s->qcap ? s->qcap * 2 : 64);
        if (ncap > max) ncap = max;
        gw_uaevent *nq = calloc(ncap, sizeof *nq);
        for (size_t i = 0; i < s->qlen; i++) nq[i] = s->q[(s->qhead + i) % s->qcap];
        free(s->q);
        s->q = nq;
        s->qhead = 0;
        s->qcap = ncap;
    }
    if (s->qlen == s->qcap) {
        if (s->sending && s->qlen == 1) { /* the one in flight stays */
            b->events_dropped++;
            return;
        }
        size_t drop = s->sending ? (s->qhead + 1) % s->qcap : s->qhead;
        gw_uaevent *old = &s->q[drop];
        free(old->name);
        gw_value_clear(&old->rec);
        if (s->sending) { /* close the gap after the in-flight head */
            for (size_t i = 1; i + 1 < s->qlen; i++)
                s->q[(s->qhead + i) % s->qcap] = s->q[(s->qhead + i + 1) % s->qcap];
        } else {
            s->qhead = (s->qhead + 1) % s->qcap;
        }
        s->qlen--;
        b->events_dropped++;
    }
    gw_uaevent *e = &s->q[(s->qhead + s->qlen) % s->qcap];
    e->name = strdup(c->name);
    gw_value_copy(&e->rec, v);
    s->qlen++;
    pump(s);
}

static void ev_subscribe(gw_uasrc *s, ev_ctx *c, const char *notifier) {
    gw_bridge *b = s->b;
    const cJSON *ev = cJSON_GetObjectItem(b->options, "events");
    if (s->h->events_added) s->h->events_added(b, c->name);
    cJSON *opts = cJSON_CreateObject();
    cJSON_AddNumberToObject(opts, "min_severity", gw_json_num(ev, "min_severity", 0));
    const cJSON *f = cJSON_GetObjectItem(ev, "fields");
    if (cJSON_GetArraySize(f)) cJSON_AddItemToObject(opts, "fields", cJSON_Duplicate(f, true));
    char *addr = gw_printf("events:%s", notifier);
    uint64_t key = gw_bridge_subscribe(b, gw_bridge_src_conn(b), addr, opts, on_event, c);
    free(addr);
    cJSON_Delete(opts);
    s->ev_subs = realloc(s->ev_subs, (s->nev + 1) * sizeof *s->ev_subs);
    s->ev_names = realloc(s->ev_names, (s->nev + 1) * sizeof *s->ev_names);
    s->ev_subs[s->nev] = key;
    s->ev_names[s->nev++] = (char *)c; /* the ctx, freed with the subscription */
}

typedef struct {
    unsigned gen;
    char *notifier;
} nm_ctx;

static void nm_free(void *arg) {
    nm_ctx *n = arg;
    free(n->notifier);
    free(n);
}

static void notifier_named(gw_bridge *b, void *ctx, gw_op *op) {
    nm_ctx *n = ctx;
    if (!b) return;
    gw_uasrc *s = src_of(b);
    if (n->gen != s->gen || !b->set_up) return;
    const char *bn = op->err.code ? NULL : gw_json_str(op->result, "browse_name", NULL);
    ev_ctx *c = calloc(1, sizeof *c);
    c->s = s;
    c->gen = s->gen;
    if (bn && *bn) {
        c->name = strdup(bn);
    } else {
        c->name = strdup(n->notifier);
        for (char *p = c->name; *p; p++)
            if (*p == '/' || *p == ';' || *p == '=') *p = '_';
    }
    ev_subscribe(s, c, n->notifier);
}

void gw_uasrc_setup(gw_bridge *b) {
    gw_uasrc *s = src_of(b);
    s->gen++;
    cJSON *opts = cJSON_CreateObject();
    cJSON *fields = cJSON_AddArrayToObject(opts, "fields");
    cJSON_AddItemToArray(fields, cJSON_CreateString("EventType"));
    /* servers without events: periodic rescans only (gw_bridge_subscribe warns quietly) */
    gw_conn *c = gw_conn_find(b->gw, gw_bridge_src_conn(b));
    gw_err e = {0};
    s->model_sub = c ? gw_conn_subscribe(c, "events:i=2253", opts, on_model_event, s, &e) : 0;
    gw_err_clear(&e);
    cJSON_Delete(opts);
    const cJSON *n;
    cJSON_ArrayForEach(n, cJSON_GetObjectItem(cJSON_GetObjectItem(b->options, "events"), "notifiers")) {
        if (!cJSON_IsString(n)) continue;
        nm_ctx *nc = calloc(1, sizeof *nc);
        nc->gen = s->gen;
        nc->notifier = strdup(n->valuestring);
        gw_op *op = gw_op_new(GW_OP_DESCRIBE, NULL, NULL);
        op->address = strdup(n->valuestring);
        gw_bridge_run(b, gw_bridge_src_conn(b), op, notifier_named, nc, nm_free);
    }
}

void gw_uasrc_teardown(gw_bridge *b) {
    gw_uasrc *s = src_of(b);
    s->gen++;
    if (s->model_sub) gw_conn_unsubscribe(b->gw, s->model_sub);
    s->model_sub = 0;
    for (size_t i = 0; i < s->nev; i++) {
        if (s->ev_subs[i]) gw_conn_unsubscribe(b->gw, s->ev_subs[i]);
        ev_ctx_free(s->ev_names[i]);
    }
    free(s->ev_subs);
    free(s->ev_names);
    s->ev_subs = NULL;
    s->ev_names = NULL;
    s->nev = 0;
    gw_loop_cancel(b->gw->loop, s->retry_timer);
    s->retry_timer = 0;
    queue_clear(s);
    s->sending = false;
}

/* ------------------------------------------------------------ discovery */

static char *join_path(const cJSON *path) {
    gw_strv sv = {0};
    const cJSON *p;
    cJSON_ArrayForEach(p, path) if (cJSON_IsString(p)) gw_strv_push(&sv, p->valuestring);
    char *s = gw_join(&sv, "/");
    gw_strv_free(&sv);
    return s;
}

typedef struct {
    unsigned gen;
} scan_ctx;

static void scanned(gw_bridge *b, void *ctx, gw_op *op) {
    scan_ctx *sc = ctx;
    if (!b) return;
    gw_uasrc *s = src_of(b);
    if (sc->gen != s->gen) {
        gw_bridge_scan_done(b, NULL);
        return;
    }
    if (op->err.code) {
        if (!gw_str_eq(op->err.code, "connector_unavailable") && !gw_str_eq(op->err.code, GW_E_IO))
            gw_bridge_warn(b, "scan_failed", NULL, "%s", op->err.message ? op->err.message : op->err.code);
        gw_bridge_scan_done(b, NULL); /* keep what we have */
        return;
    }
    cJSON *found = cJSON_CreateObject();
    free_values(s->methods);
    gw_map_free(s->methods);
    s->methods = gw_map_new();
    const cJSON *n;
    cJSON_ArrayForEach(n, cJSON_GetObjectItem(op->result, "nodes")) {
        char *key = join_path(cJSON_GetObjectItem(n, "path"));
        if (gw_str_eq(gw_json_str(n, "node_class", ""), "Method")) {
            if (!gw_map_has(s->methods, key)) gw_map_set(s->methods, key, cJSON_Duplicate(n, true));
        } else if (!cJSON_GetObjectItem(found, key)) {
            cJSON_AddItemToObject(found, key, cJSON_Duplicate(n, true));
        }
        free(key);
    }
    if (s->h->methods_changed) s->h->methods_changed(b);
    gw_bridge_scan_done(b, found);
    cJSON_Delete(found);
}

void gw_uasrc_scan(gw_bridge *b) {
    gw_uasrc *s = src_of(b);
    const cJSON *src = b->source;
    cJSON *req = cJSON_CreateObject();
    cJSON_AddItemToObject(req, "roots", cJSON_Duplicate(cJSON_GetObjectItem(src, "roots"), true));
    cJSON_AddNumberToObject(req, "max_depth", gw_json_num(src, "max_depth", 10));
    if (cJSON_GetObjectItem(src, "include"))
        cJSON_AddItemToObject(req, "include", cJSON_Duplicate(cJSON_GetObjectItem(src, "include"), true));
    if (cJSON_GetObjectItem(src, "exclude"))
        cJSON_AddItemToObject(req, "exclude", cJSON_Duplicate(cJSON_GetObjectItem(src, "exclude"), true));
    cJSON_AddNumberToObject(req, "max_nodes_per_browse", gw_json_num(src, "max_nodes_per_browse", 1000));
    cJSON_AddBoolToObject(req, "methods",
                          s->select_methods || cJSON_GetArraySize(cJSON_GetObjectItem(gw_uasrc_method_options(b), "allow")));
    gw_op *op = gw_op_new(GW_OP_SELECT, NULL, NULL);
    op->args = req;
    scan_ctx *sc = calloc(1, sizeof *sc);
    sc->gen = s->gen;
    gw_bridge_run(b, gw_bridge_src_conn(b), op, scanned, sc, free);
}

/* ------------------------------------------------------------ items */

gw_uaitem *gw_uasrc_new_item(gw_bitem *it, const cJSON *node) {
    gw_uaitem *ui = calloc(1, sizeof *ui);
    ui->node = cJSON_Duplicate(node, true);
    it->data = ui;
    return ui;
}

void gw_uasrc_item_free(void *data) {
    gw_uaitem *ui = data;
    if (!ui) return;
    cJSON_Delete(ui->node);
    free(ui->meta_sent);
    free(ui->device);
    free(ui->metric);
    cJSON_Delete(ui->def);
    cJSON_Delete(ui->rec);
    free(ui->sub_ctx);
    free(ui);
}

cJSON *gw_uasrc_meta(const cJSON *node) {
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "node_id", gw_json_str(node, "address", ""));
    const cJSON *dt = cJSON_GetObjectItem(node, "ua_datatype");
    cJSON_AddItemToObject(m, "datatype", dt ? cJSON_Duplicate(dt, true) : cJSON_CreateNull());
    const cJSON *acc = cJSON_GetObjectItem(node, "access");
    cJSON_AddItemToObject(m, "access", acc ? cJSON_Duplicate(acc, true) : cJSON_CreateArray());
    static const char *const OPT[] = {"unit", "description", "eu_range", NULL};
    for (size_t i = 0; OPT[i]; i++) {
        const cJSON *v = cJSON_GetObjectItem(node, OPT[i]);
        if (v) cJSON_AddItemToObject(m, OPT[i], cJSON_Duplicate(v, true));
    }
    if (gw_json_num(node, "value_rank", -1) >= 0) cJSON_AddNumberToObject(m, "value_rank", gw_json_num(node, "value_rank", -1));
    return m;
}

typedef struct {
    gw_bridge *b;
    char *key;
} val_ctx;

static void on_value(gw_gateway *gw, void *ctx, const char *address, gw_value *v, const char *error) {
    (void)gw;
    (void)address;
    val_ctx *c = ctx;
    if (!v || error || !c->b->running) return;
    gw_bitem *it = gw_bridge_item(c->b, c->key);
    if (it && !it->missing_since) gw_bridge_feed(c->b, it, v);
}

void gw_uasrc_watch(gw_bridge *b, gw_bitem *it) {
    gw_uaitem *ui = it->data;
    cJSON *opts = cJSON_CreateObject();
    cJSON_AddNumberToObject(opts, "sampling_interval_ms", gw_bridge_opt_num(b, "sampling_interval_ms", 0));
    const cJSON *db = cJSON_GetObjectItem(b->options, "deadband");
    if (db) cJSON_AddItemToObject(opts, "deadband", cJSON_Duplicate(db, true));
    val_ctx *c = calloc(1, sizeof *c);
    c->b = b;
    c->key = strdup(it->key);
    ui->sub = gw_bridge_subscribe(b, gw_bridge_src_conn(b), gw_json_str(ui->node, "address", ""), opts, on_value, c);
    cJSON_Delete(opts);
    ui->sub_ctx = c;
}

void gw_uasrc_unwatch(gw_bridge *b, gw_bitem *it) {
    gw_uaitem *ui = it->data;
    if (!ui) return;
    if (ui->sub) gw_conn_unsubscribe(b->gw, ui->sub);
    ui->sub = 0;
    val_ctx *c = ui->sub_ctx;
    if (c) {
        free(c->key);
        free(c);
    }
    ui->sub_ctx = NULL;
}

/* ------------------------------------------------------------ methods */

const cJSON *gw_uasrc_method_options(gw_bridge *b) { return cJSON_GetObjectItem(b->options, "methods"); }

bool gw_uasrc_method_allowed(gw_bridge *b, const char *key) {
    return gw_glob_any(cJSON_GetObjectItem(gw_uasrc_method_options(b), "allow"), key);
}

static cJSON *result_status(const char *status, const char *error) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "status", status);
    cJSON_AddObjectToObject(r, "outputs");
    cJSON_AddArrayToObject(r, "output_list");
    if (error) cJSON_AddStringToObject(r, "error", error);
    return r;
}

typedef struct {
    char *key;
    gw_uasrc_result_cb cb;
    void *ctx;
    void (*ctx_free)(void *);
    bool counted;
} call_ctx;

static void call_ctx_free(void *arg) {
    call_ctx *c = arg;
    if (c->ctx_free) c->ctx_free(c->ctx);
    free(c->key);
    free(c);
}

static void called(gw_bridge *b, void *ctx, gw_op *op) {
    call_ctx *c = ctx;
    if (!b) return;
    gw_uasrc *s = src_of(b);
    int *n = gw_map_get(s->inflight, c->key);
    if (n && *n > 0) (*n)--;
    if (op->err.code) {
        cJSON *r = result_status(gw_uasrc_status_of(&op->err), op->err.message ? op->err.message : op->err.code);
        c->cb(b, c->ctx, r);
        cJSON_Delete(r);
        return;
    }
    cJSON *r = cJSON_IsObject(op->result) ? cJSON_Duplicate(op->result, true) : cJSON_CreateObject();
    if (!cJSON_GetObjectItem(r, "status")) cJSON_AddStringToObject(r, "status", "Good");
    if (!cJSON_GetObjectItem(r, "outputs")) cJSON_AddObjectToObject(r, "outputs");
    if (!cJSON_GetObjectItem(r, "output_list")) cJSON_AddArrayToObject(r, "output_list");
    c->cb(b, c->ctx, r);
    cJSON_Delete(r);
}

void gw_uasrc_call(gw_bridge *b, const char *key, const cJSON *args, gw_uasrc_result_cb cb, void *ctx,
                   void (*ctx_free)(void *)) {
    gw_uasrc *s = src_of(b);
    const cJSON *node = gw_map_get(s->methods, key);
    const char *refuse = NULL;
    int limit = (int)gw_json_num(gw_uasrc_method_options(b), "max_concurrent", 4);
    int *n = gw_map_get(s->inflight, key);
    if (!node || !gw_uasrc_method_allowed(b, key)) refuse = "BadNotSupported";
    else if (n && *n >= limit) refuse = "BadTooManyOperations";
    else if (args && !cJSON_IsNull(args) && !cJSON_IsArray(args) && !cJSON_IsObject(args)) refuse = "BadArgumentsMissing";
    if (refuse) {
        cJSON *r = result_status(refuse, NULL);
        cb(b, ctx, r);
        cJSON_Delete(r);
        if (ctx_free) ctx_free(ctx);
        return;
    }
    if (!n) {
        n = calloc(1, sizeof *n);
        gw_map_set(s->inflight, key, n);
    }
    (*n)++;
    gw_op *op = gw_op_new(GW_OP_CALL, NULL, NULL);
    op->address = strdup(gw_json_str(node, "address", ""));
    const char *parent = gw_json_str(node, "parent", NULL);
    op->object = parent ? strdup(parent) : NULL;
    op->args = args && !cJSON_IsNull(args) ? cJSON_Duplicate(args, true) : cJSON_CreateArray();
    op->options = cJSON_CreateObject();
    cJSON_AddNumberToObject(op->options, "timeout_ms", gw_json_num(gw_uasrc_method_options(b), "timeout_ms", 10000));
    call_ctx *c = calloc(1, sizeof *c);
    c->key = strdup(key);
    c->cb = cb;
    c->ctx = ctx;
    c->ctx_free = ctx_free;
    gw_bridge_run(b, gw_bridge_src_conn(b), op, called, c, call_ctx_free);
}

typedef struct {
    char *key;
    gw_uasrc_sig_cb cb;
    void *ctx;
    void (*ctx_free)(void *);
} sig_ctx;

static void sig_ctx_free(void *arg) {
    sig_ctx *c = arg;
    if (c->ctx_free) c->ctx_free(c->ctx);
    free(c->key);
    free(c);
}

static void described(gw_bridge *b, void *ctx, gw_op *op) {
    sig_ctx *c = ctx;
    if (!b) return;
    gw_uasrc *s = src_of(b);
    if (op->err.code) {
        c->cb(b, c->ctx, NULL, op->err.message ? op->err.message : op->err.code);
        return;
    }
    cJSON *sig = cJSON_CreateObject();
    cJSON_AddStringToObject(sig, "method", c->key);
    const cJSON *in = cJSON_GetObjectItem(op->result, "input_arguments"),
                *out = cJSON_GetObjectItem(op->result, "output_arguments"),
                *desc = cJSON_GetObjectItem(op->result, "description");
    cJSON_AddItemToObject(sig, "inputs", cJSON_IsArray(in) ? cJSON_Duplicate(in, true) : cJSON_CreateArray());
    cJSON_AddItemToObject(sig, "outputs", cJSON_IsArray(out) ? cJSON_Duplicate(out, true) : cJSON_CreateArray());
    cJSON_AddItemToObject(sig, "description", desc ? cJSON_Duplicate(desc, true) : cJSON_CreateNull());
    cJSON_Delete(gw_map_del(s->sigs, c->key));
    gw_map_set(s->sigs, c->key, sig);
    c->cb(b, c->ctx, sig, NULL);
}

void gw_uasrc_signature(gw_bridge *b, const char *key, gw_uasrc_sig_cb cb, void *ctx, void (*ctx_free)(void *)) {
    gw_uasrc *s = src_of(b);
    const cJSON *sig = gw_map_get(s->sigs, key);
    const cJSON *node = gw_map_get(s->methods, key);
    if (sig || !node) {
        cb(b, ctx, sig, sig ? NULL : "unknown method");
        if (ctx_free) ctx_free(ctx);
        return;
    }
    gw_op *op = gw_op_new(GW_OP_DESCRIBE, NULL, NULL);
    op->address = strdup(gw_json_str(node, "address", ""));
    sig_ctx *c = calloc(1, sizeof *c);
    c->key = strdup(key);
    c->cb = cb;
    c->ctx = ctx;
    c->ctx_free = ctx_free;
    gw_bridge_run(b, gw_bridge_src_conn(b), op, described, c, sig_ctx_free);
}

/* ------------------------------------------------------------ write-back */

typedef struct {
    gw_uasrc_status_cb cb;
    void *ctx;
    void (*ctx_free)(void *);
} wr_ctx;

static void wr_ctx_free(void *arg) {
    wr_ctx *c = arg;
    if (c->ctx_free) c->ctx_free(c->ctx);
    free(c);
}

static void written(gw_bridge *b, void *ctx, gw_op *op) {
    wr_ctx *c = ctx;
    if (!b) return;
    if (!op->err.code) {
        c->cb(b, c->ctx, "Good");
        return;
    }
    const char *st = op->err.extra ? gw_json_str(op->err.extra, "status", NULL) : NULL;
    if (!st) st = gw_str_eq(op->err.code, "type_mismatch") ? "BadTypeMismatch" : status_in(op->err.message);
    c->cb(b, c->ctx, st ? st : "BadCommunicationError");
}

void gw_uasrc_write(gw_bridge *b, const char *key, const cJSON *value, gw_uasrc_status_cb cb, void *ctx,
                    void (*ctx_free)(void *)) {
    gw_bitem *it = gw_bridge_item(b, key);
    gw_uaitem *ui = it ? it->data : NULL;
    if (!ui) {
        cb(b, ctx, "BadNodeIdUnknown");
        if (ctx_free) ctx_free(ctx);
        return;
    }
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    op->address = strdup(gw_json_str(ui->node, "address", ""));
    gw_value_init(&op->value, value ? cJSON_Duplicate(value, true) : NULL, GW_Q_GOOD);
    gw_value_stamp(&op->value);
    op->options = cJSON_CreateObject();
    cJSON_AddFalseToObject(op->options, "queue");
    wr_ctx *c = calloc(1, sizeof *c);
    c->cb = cb;
    c->ctx = ctx;
    c->ctx_free = ctx_free;
    gw_bridge_run(b, gw_bridge_src_conn(b), op, written, c, wr_ctx_free);
}
