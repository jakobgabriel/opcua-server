#define _GNU_SOURCE
#include "gw_outbox.h"

#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

typedef struct {
    char *address;
    gw_value v;
    cJSON *options;
    char *via;
} item;

struct gw_outbox {
    item *v; /* ring */
    size_t head, len, cap;
};

gw_outbox *gw_outbox_new(void) { return calloc(1, sizeof(gw_outbox)); }

static item *at(const gw_outbox *o, size_t i) { return &o->v[(o->head + i) % o->cap]; }

static void drop_oldest(gw_outbox *o) {
    item *it = at(o, 0);
    free(it->address);
    gw_value_clear(&it->v);
    cJSON_Delete(it->options);
    free(it->via);
    o->head = (o->head + 1) % o->cap;
    o->len--;
}

void gw_outbox_free(gw_outbox *o) {
    if (!o) return;
    while (o->len) drop_oldest(o);
    free(o->v);
    free(o);
}

size_t gw_outbox_len(const gw_outbox *o) { return o->len; }

bool gw_outbox_push(gw_outbox *o, gw_op *op, size_t limit) {
    if (o->cap != limit) { /* the config changed: keep the newest */
        while (o->len > limit) drop_oldest(o);
        item *v = calloc(limit, sizeof *v);
        for (size_t i = 0; i < o->len; i++) v[i] = *at(o, i);
        free(o->v);
        o->v = v;
        o->cap = limit;
        o->head = 0;
    }
    bool full = o->len == o->cap;
    if (full) drop_oldest(o);
    item *it = at(o, o->len++);
    it->address = strdup(op->address);
    gw_value_copy(&it->v, &op->value);
    it->options = op->options;
    op->options = NULL;
    it->via = gw_strdup(op->via);
    return full;
}

bool gw_outbox_pop(gw_outbox *o, gw_op *op) {
    if (!o->len) return false;
    item *it = at(o, 0);
    op->address = it->address;
    op->value = it->v;
    op->options = it->options;
    op->via = it->via;
    o->head = (o->head + 1) % o->cap;
    o->len--;
    return true;
}
