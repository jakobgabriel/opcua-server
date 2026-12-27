/* Connector operations of a bridge: the completion finds the bridge again by uid, since it may
 * have been stopped or deleted meanwhile. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "gw_bridges.h"
#include "gw_tags.h"

/* ------------------------------------------------------------ connector operations */

typedef struct {
    gw_gateway *gw;
    uint64_t uid;
    gw_bridge_op_cb cb;
    void *ctx;
    void (*ctx_free)(void *);
} op_tramp;

static void op_done(gw_gateway *gw, gw_op *op) {
    op_tramp *t = op->ctx;
    gw_bridge *b = gw_bridge_by_uid(t->gw, t->uid);
    if (b && !b->running) b = NULL;
    if (t->cb) t->cb(b, t->ctx, op);
    if (t->ctx_free) t->ctx_free(t->ctx);
    free(t);
}

void gw_bridge_run(gw_bridge *b, const char *conn_id, gw_op *op, gw_bridge_op_cb cb, void *ctx, void (*ctx_free)(void *)) {
    op_tramp *t = calloc(1, sizeof *t);
    *t = (op_tramp){b->gw, b->uid, cb, ctx, ctx_free};
    op->done = op_done;
    op->ctx = t;
    op->gw = b->gw;
    if (!op->via) op->via = strdup(b->origin_tag);
    gw_conn *c = conn_id ? gw_conn_find(b->gw, conn_id) : NULL;
    if (!c) {
        gw_conn_unavailable(&op->err, conn_id ? conn_id : "", "is not defined");
        op_done(b->gw, op);
        gw_op_free(op);
        return;
    }
    gw_conn_run(c, op);
}

typedef struct {
    char *key;
    uint64_t token;
    gw_value rec;
} fwd_ctx;

static void fwd_free(void *arg) {
    fwd_ctx *f = arg;
    free(f->key);
    gw_value_clear(&f->rec);
    free(f);
}

static void fwd_cb(gw_bridge *b, void *ctx, gw_op *op) {
    fwd_ctx *f = ctx;
    if (!b) return;
    gw_bridge_forward_done(b->gw, b->uid, f->key, f->token, &f->rec, !op->err.code, op->err.message);
}

void gw_bridge_forward_write(gw_bridge *b, gw_bitem *item, const char *conn_id, const char *address,
                             const gw_value *v, cJSON *options, uint64_t token) {
    fwd_ctx *f = calloc(1, sizeof *f);
    f->key = strdup(item->key);
    f->token = token;
    gw_value_copy(&f->rec, v);
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    op->address = strdup(address);
    gw_value_copy(&op->value, v);
    op->options = options;
    gw_bridge_run(b, conn_id, op, fwd_cb, f, fwd_free);
}

static void write_cb(gw_bridge *b, void *ctx, gw_op *op) {
    if (b && op->err.code && ctx)
        gw_bridge_warn(b, ctx, op->address, "%s: %s", op->address, op->err.message ? op->err.message : "failed");
}

void gw_bridge_write(gw_bridge *b, const char *conn_id, const char *address, const gw_value *v, cJSON *options,
                     const char *warn_code) {
    gw_op *op = gw_op_new(GW_OP_WRITE, NULL, NULL);
    op->address = strdup(address);
    gw_value_copy(&op->value, v);
    op->options = options;
    gw_bridge_run(b, conn_id, op, write_cb, (void *)warn_code, NULL);
}

/* ------------------------------------------------------------ tags, for connector modules */

gw_tag *gw_bridge_find_tag(gw_bridge *b, const char *name) { return gw_tags_find(b->gw->tags, name); }

bool gw_bridge_replace_tag(gw_bridge *b, const char *name, cJSON *spec, gw_err *err) {
    return gw_tags_replace(b->gw->tags, name, spec, err) != NULL;
}
