#define _GNU_SOURCE
#include "gw_write_holds.h"

#include <stdlib.h>
#include <string.h>

#include "gw_core.h"
#include "gw_scopes.h"
#include "gw_write_guard.h"

#define MAX_HOLDS 200
#define MAX_PER_WRITER 20 /* one token cannot keep the others from asking */

typedef struct {
    gw_gateway *gw;
    char id[33];
    uint64_t conn_uid; /* a connector made anew under the same id is another one */
    char *conn;
    gw_op *op;         /* address, value (with who wrote it) and options; never run itself */
    int64_t since, until; /* wall clock, for people */
    int64_t deadline;     /* monotonic */
    uint64_t timer;
} hold;

struct gw_wholds {
    hold *v[MAX_HOLDS]; /* in the order they came */
    size_t n;
};

static void hold_free(hold *h) {
    gw_loop_cancel(h->gw->loop, h->timer);
    gw_op_free(h->op);
    free(h->conn);
    free(h);
}

/* Off the list; it is the caller's then. */
static void take(hold *h) {
    struct gw_wholds *w = h->gw->wholds;
    for (size_t i = 0; i < w->n; i++) {
        if (w->v[i] != h) continue;
        memmove(&w->v[i], &w->v[i + 1], (--w->n - i) * sizeof w->v[0]);
        return;
    }
}

static void record(const hold *h, const char *result, const char *rejected_by, const char *message) {
    gw_audit_rec r = {.op = "write", .connector = h->conn, .address = h->op->address, .by = h->op->value.by,
                      .result = result, .message = message, .value = h->op->value.value, .hold_id = h->id,
                      .rejected_by = rejected_by};
    gw_writes_record(h->gw, &r);
}

static void on_expired(void *arg) {
    hold *h = arg;
    take(h);
    record(h, "expired", NULL, NULL);
    hold_free(h);
}

static cJSON *to_json(const hold *h) {
    char ts[32];
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "hold_id", h->id);
    cJSON_AddStringToObject(o, "connector", h->conn);
    cJSON_AddStringToObject(o, "address", h->op->address);
    cJSON_AddItemToObject(o, "value", gw_json_dup(h->op->value.value));
    cJSON_AddStringToObject(o, "by", h->op->value.by);
    cJSON_AddStringToObject(o, "since", gw_ts_format(h->since, ts));
    cJSON_AddStringToObject(o, "expires_at", gw_ts_format(h->until, ts));
    return o;
}

cJSON *gw_wholds_add(gw_gateway *gw, const char *conn_id, const gw_op *op, double within_s, gw_err *err) {
    if (!gw->wholds) gw->wholds = calloc(1, sizeof *gw->wholds);
    struct gw_wholds *w = gw->wholds;
    size_t own = 0;
    for (size_t i = 0; i < w->n; i++) own += gw_str_eq(w->v[i]->op->value.by, op->value.by);
    if (w->n >= MAX_HOLDS || own >= MAX_PER_WRITER) {
        gw_fail(err, "too_many_holds", 429, "%zu writes are waiting for a second person already",
                own >= MAX_PER_WRITER ? own : w->n);
        return NULL;
    }
    hold *h = calloc(1, sizeof *h);
    h->gw = gw;
    gw_random_hex(h->id, 16);
    h->conn_uid = op->conn_uid;
    h->conn = strdup(conn_id);
    h->op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    h->op->address = strdup(op->address);
    gw_value_copy(&h->op->value, &op->value);
    /* confirmed for now, not for when the PLC is back some day */
    h->op->options = cJSON_IsObject(op->options) ? cJSON_Duplicate(op->options, true) : cJSON_CreateObject();
    cJSON_DeleteItemFromObject(h->op->options, "queue");
    cJSON_AddFalseToObject(h->op->options, "queue");
    int64_t ms = (int64_t)(within_s * 1000);
    h->since = gw_now_ms();
    h->until = h->since + ms;
    h->deadline = gw_mono_ms() + ms;
    h->timer = gw_loop_timer(gw->loop, ms, 0, on_expired, h, NULL);
    w->v[w->n++] = h;
    return to_json(h);
}

cJSON *gw_wholds_list(gw_gateway *gw) {
    cJSON *a = cJSON_CreateArray();
    for (size_t i = 0; gw->wholds && i < gw->wholds->n; i++) cJSON_AddItemToArray(a, to_json(gw->wholds->v[i]));
    return a;
}

size_t gw_wholds_count(gw_gateway *gw) { return gw->wholds ? gw->wholds->n : 0; }

/* The hold, when the token may decide about it. */
static hold *get(gw_gateway *gw, const char *id, const char *token, gw_err *err) {
    hold *h = NULL;
    for (size_t i = 0; gw->wholds && i < gw->wholds->n && !h; i++)
        if (!strcmp(gw->wholds->v[i]->id, id)) h = gw->wholds->v[i];
    if (!h || gw_mono_ms() >= h->deadline) { /* past it: its timer is about to fire */
        gw_fail(err, "not_found", 404, "no write is waiting under this id: it was confirmed, rejected or has expired");
        return NULL;
    }
    return gw_scope_second_ok(gw, h->conn, h->op, token, err) ? h : NULL;
}

bool gw_wholds_confirm(gw_gateway *gw, const char *id, const char *token, gw_op_done done, void *ctx, gw_err *err) {
    hold *h = get(gw, id, token, err);
    if (!h) return false;
    char *by = gw_printf("api:%s", token);
    if (gw_str_eq(by, h->op->value.by)) {
        free(by);
        return gw_fail(err, "own_write", 403, "token '%s' asked for this write: another one has to confirm it", token);
    }
    take(h);
    gw_conn *c = gw_conn_by_uid(gw, h->conn_uid);
    if (!c) {
        record(h, "expired", NULL, "the connector was removed");
        hold_free(h);
        free(by);
        return gw_fail(err, "connector_unavailable", 503, "the connector was removed");
    }
    gw_op *op = h->op;
    h->op = NULL;
    op->done = done;
    op->ctx = ctx;
    gw_op_confirmed(op, by, h->id);
    hold_free(h);
    free(by);
    gw_conn_run(c, op);
    return true;
}

bool gw_wholds_reject(gw_gateway *gw, const char *id, const char *token, const char *reason, gw_err *err) {
    hold *h = get(gw, id, token, err);
    if (!h) return false;
    char *by = gw_printf("api:%s", token);
    take(h);
    record(h, "rejected", by, reason);
    free(by);
    hold_free(h);
    return true;
}

void gw_wholds_free(gw_gateway *gw) {
    if (!gw->wholds) return;
    for (size_t i = 0; i < gw->wholds->n; i++) hold_free(gw->wholds->v[i]);
    free(gw->wholds);
    gw->wholds = NULL;
}
