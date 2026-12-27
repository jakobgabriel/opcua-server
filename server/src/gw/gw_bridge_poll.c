#define _GNU_SOURCE
#include "gw_bridge_poll.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A connector answers one read after the other. So that a slow group with many points does not hold
 * up a fast one, all groups but the fastest are read in parts that take about as long as the fastest
 * interval (at least PART_MS). How many points that are depends on the device and on how scattered
 * they are, so it is learned from part to part. */
#define PART_MS 100
#define PART_FIRST 128
#define PART_MIN 16
#define PART_MAX 10000

typedef struct {
    char *name;
    int64_t interval_ms;
    uint64_t timer;
    int64_t part_ms;  /* read in parts of about this time; 0: at once */
    size_t part;      /* points in a part */
    int64_t part_began;
    bool busy;        /* a poll is running */
    bool again;       /* poll once more when it ends */
    size_t pos;       /* the part being read starts here */
    int64_t began;
    uint64_t polls, errors, overruns;
    int64_t last_ms;  /* how long the last poll took */
    /* the points of the group, as of generation `gen` of the bridge's items */
    gw_bitem **items;
    size_t n, cap;
} group;

struct gw_poll {
    gw_bridge *b;
    group *g;
    size_t ng;
    uint64_t run;     /* of start: completions of an earlier one are dropped */
    uint64_t gen;     /* of the items the groups were made from */
    bool started, reading_back;
    gw_map *back;     /* keys written and not read back yet */
};

bool gw_poll_check(const cJSON *source, gw_err *err) {
    const cJSON *rates = cJSON_GetObjectItemCaseSensitive(source, "rates"), *p;
    int i = 0;
    cJSON_ArrayForEach(p, cJSON_GetObjectItemCaseSensitive(source, "points")) {
        const char *rate = gw_json_str(p, "rate", NULL);
        if (rate && !cJSON_GetObjectItemCaseSensitive(rates, rate)) {
            char ptr[64];
            snprintf(ptr, sizeof ptr, "/source/points/%d/rate", i);
            return gw_fail_ptr(err, "invalid_bridge", 422, ptr, "not in source.rates", "point '%s': rate '%s' is not in source.rates",
                               gw_json_str(p, "name", ""), rate);
        }
        i++;
    }
    return true;
}

gw_poll *gw_poll_new(gw_bridge *b) {
    gw_poll *p = calloc(1, sizeof *p);
    p->b = b;
    p->back = gw_map_new();
    const cJSON *rates = cJSON_GetObjectItemCaseSensitive(b->source, "rates"), *r;
    p->ng = 1 + (size_t)cJSON_GetArraySize(rates);
    p->g = calloc(p->ng, sizeof *p->g);
    p->g[0].name = strdup("default"); /* the points without a rate; its interval is known at start */
    size_t i = 1;
    cJSON_ArrayForEach(r, rates) {
        p->g[i].name = strdup(r->string);
        p->g[i++].interval_ms = (int64_t)r->valuedouble;
    }
    return p;
}

void gw_poll_free(gw_poll *p) {
    if (!p) return;
    gw_poll_stop(p);
    for (size_t i = 0; i < p->ng; i++) {
        free(p->g[i].name);
        free(p->g[i].items);
    }
    free(p->g);
    gw_map_free(p->back);
    free(p);
}

/* ------------------------------------------------------------ groups */

static group *group_of(gw_poll *p, const gw_bitem *it) {
    const char *rate = gw_json_str(it->spec, "rate", NULL);
    for (size_t i = 1; rate && i < p->ng; i++)
        if (!strcmp(p->g[i].name, rate)) return &p->g[i];
    return &p->g[0];
}

static const char *address_of(const gw_poll *p, const gw_bitem *it) { return p->b->type->poll_point(it).address; }

/* Neighbours in the device into the same part, where they share a request. */
static int by_address(const void *a, const void *b, void *arg) {
    return strverscmp(address_of(arg, *(gw_bitem *const *)a), address_of(arg, *(gw_bitem *const *)b));
}

static void sort_into_groups(gw_poll *p) {
    if (p->gen == p->b->items_gen) return;
    p->gen = p->b->items_gen;
    for (size_t i = 0; i < p->ng; i++) p->g[i].n = 0;
    gw_strv keys = gw_map_keys_sorted(p->b->items);
    for (size_t i = 0; i < keys.n; i++) {
        gw_bitem *it = gw_map_get(p->b->items, keys.v[i]);
        if (it->missing_since || !it->data) continue;
        group *g = group_of(p, it);
        if (g->n == g->cap) g->items = realloc(g->items, (g->cap = g->cap ? 2 * g->cap : 64) * sizeof *g->items);
        g->items[g->n++] = it;
    }
    gw_strv_free(&keys);
    int64_t fastest = INT64_MAX;
    for (size_t i = 0; i < p->ng; i++)
        if (p->g[i].n && p->g[i].interval_ms < fastest) fastest = p->g[i].interval_ms;
    for (size_t i = 0; i < p->ng; i++) {
        group *g = &p->g[i];
        g->part_ms = g->interval_ms <= fastest || g->n <= PART_MIN ? 0 : fastest > PART_MS ? fastest : PART_MS;
        if (!g->part) g->part = PART_FIRST;
        if (g->part_ms) qsort_r(g->items, g->n, sizeof *g->items, by_address, p);
    }
}

/* ------------------------------------------------------------ reading */

typedef struct {
    size_t group; /* or BACK */
    uint64_t run, gen;
    gw_strv keys;
} read_ctx;

#define BACK SIZE_MAX

static void read_ctx_free(void *arg) {
    read_ctx *r = arg;
    gw_strv_free(&r->keys);
    free(r);
}

static void deliver(gw_bridge *b, gw_bitem *it, gw_value *v) {
    gw_poll_point pt = b->type->poll_point(it);
    if (pt.transform && cJSON_IsNumber(v->value)) gw_value_set(v, cJSON_CreateNumber(v->value->valuedouble * pt.scale + pt.offset));
    gw_value_stamp(v);
    gw_bridge_feed(b, it, v);
}

static void read_part(gw_poll *p, group *g);
static void read_back(gw_poll *p);
static void poll_group(gw_poll *p, group *g);

static void read_done(gw_bridge *b, void *ctx, gw_op *op) {
    read_ctx *r = ctx;
    gw_poll *p = b ? b->poll : NULL;
    if (!p || p->run != r->run) return;
    if (!op->err.code) {
        for (size_t i = 0; i < r->keys.n && i < op->nvalues; i++) {
            gw_bitem *it = gw_bridge_item(b, r->keys.v[i]); /* it may be gone or another one meanwhile */
            if (it && !it->missing_since && it->data && gw_str_eq(address_of(p, it), op->addresses.v[i])) deliver(b, it, &op->values[i]);
        }
    }
    if (r->group == BACK) {
        p->reading_back = false;
        read_back(p);
        return;
    }
    group *g = &p->g[r->group];
    bool same = r->gen == p->gen && p->gen == b->items_gen; /* else the rest of this poll is of the old points */
    if (!op->err.code && same && g->pos < g->n) {
        int64_t took = gw_mono_ms() - g->part_began;
        size_t next = g->part * (size_t)g->part_ms / (size_t)(took > 0 ? took : 1);
        if (next > 2 * g->part) next = 2 * g->part; /* one quick answer does not make a fast device */
        g->part = next < PART_MIN ? PART_MIN : next > PART_MAX ? PART_MAX : next;
        read_part(p, g);
        return;
    }
    if (op->err.code) g->errors++; /* the connector reports its own state */
    g->busy = false;
    g->last_ms = gw_mono_ms() - g->began;
    if (g->again || (!same && !op->err.code)) poll_group(p, g);
}

static void run_read(gw_poll *p, gw_op *op, read_ctx *r) {
    r->run = p->run;
    r->gen = p->gen;
    gw_bridge_run(p->b, gw_bridge_src_conn(p->b), op, read_done, r, read_ctx_free);
}

static void read_part(gw_poll *p, group *g) {
    size_t end = g->part_ms && g->n - g->pos > g->part ? g->pos + g->part : g->n;
    g->part_began = gw_mono_ms();
    gw_op *op = gw_op_new(GW_OP_READ, NULL, NULL);
    op->poll = true;
    read_ctx *r = calloc(1, sizeof *r);
    r->group = (size_t)(g - p->g);
    for (; g->pos < end; g->pos++) {
        gw_strv_push(&r->keys, g->items[g->pos]->key);
        gw_strv_push(&op->addresses, address_of(p, g->items[g->pos]));
    }
    run_read(p, op, r);
}

static bool can_read(const gw_poll *p) {
    return p->started && p->b->running && gw_bridge_connector_active(p->b, gw_bridge_src_conn(p->b));
}

static void poll_group(gw_poll *p, group *g) {
    g->again = false;
    if (g->busy || !can_read(p)) return;
    if (p->b->type->before_poll) p->b->type->before_poll(p->b);
    sort_into_groups(p);
    if (!g->n) return;
    g->busy = true;
    g->pos = 0;
    g->began = gw_mono_ms();
    g->polls++;
    read_part(p, g);
}

static void read_back(gw_poll *p) {
    if (p->reading_back || !gw_map_count(p->back) || !can_read(p)) return;
    gw_op *op = gw_op_new(GW_OP_READ, NULL, NULL);
    read_ctx *r = calloc(1, sizeof *r);
    r->group = BACK;
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(p->back, &i, &k, &v);) {
        const gw_bitem *it = gw_bridge_item(p->b, k);
        if (!it || !it->data) continue;
        gw_strv_push(&r->keys, k);
        gw_strv_push(&op->addresses, address_of(p, it));
    }
    gw_map_free(p->back);
    p->back = gw_map_new();
    if (!r->keys.n) {
        gw_op_free(op);
        read_ctx_free(r);
        return;
    }
    p->reading_back = true;
    run_read(p, op, r);
}

void gw_poll_read_back(gw_poll *p, const gw_bitem *it) {
    if (!p->started) return;
    gw_map_set(p->back, it->key, p);
    read_back(p);
    poll_group(p, &p->g[0]); /* others may follow from it, e.g. a state from a command */
}

/* ------------------------------------------------------------ lifecycle */

typedef struct {
    gw_gateway *gw;
    uint64_t uid;
    size_t group;
} tick_ref;

static void tick(void *arg) {
    tick_ref *t = arg;
    gw_bridge *b = gw_bridge_by_uid(t->gw, t->uid);
    if (!b || !b->poll || !b->poll->started) return;
    group *g = &b->poll->g[t->group];
    if (g->busy) g->overruns++;
    else poll_group(b->poll, g);
}

void gw_poll_start(gw_poll *p) {
    gw_bridge *b = p->b;
    gw_poll_stop(p);
    p->started = true;
    p->run++;
    p->gen = b->items_gen - 1; /* sort anew */
    gw_conn *c = gw_conn_find(b->gw, gw_bridge_src_conn(b));
    double iv = gw_json_num(c ? gw_conn_config(c) : NULL, "poll_interval_ms", 1000);
    p->g[0].interval_ms = (int64_t)gw_json_num(b->source, "poll_interval_ms", iv);
    for (size_t i = 0; i < p->ng; i++) {
        tick_ref *t = malloc(sizeof *t);
        *t = (tick_ref){b->gw, b->uid, i};
        p->g[i].timer = gw_loop_timer(b->gw->loop, 0, p->g[i].interval_ms, tick, t, free);
    }
}

void gw_poll_stop(gw_poll *p) {
    for (size_t i = 0; i < p->ng; i++) {
        gw_loop_cancel(p->b->gw->loop, p->g[i].timer);
        p->g[i].timer = 0;
        p->g[i].busy = p->g[i].again = false;
    }
    gw_map_free(p->back);
    p->back = gw_map_new();
    p->started = p->reading_back = false;
    p->run++;
}

void gw_poll_connected(gw_poll *p, bool ok) {
    if (!p->started) return;
    if (ok) {
        for (size_t i = 0; i < p->ng; i++) {
            if (p->g[i].busy) p->g[i].again = true;
            else poll_group(p, &p->g[i]);
        }
        return;
    }
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(p->b->items, &i, &k, &v);)
        gw_bridge_mark_tag(p->b, ((gw_bitem *)v)->target, GW_Q_UNCERTAIN, "UncertainLastUsableValue");
}

cJSON *gw_poll_status(gw_poll *p) {
    cJSON *a = cJSON_CreateArray();
    if (p->started) sort_into_groups(p);
    for (size_t i = 0; i < p->ng; i++) {
        const group *g = &p->g[i];
        if (!i && p->ng > 1 && p->started && !g->n) continue; /* every point has a rate */
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "rate", g->name);
        cJSON_AddNumberToObject(o, "interval_ms", (double)g->interval_ms);
        cJSON_AddNumberToObject(o, "points", (double)g->n);
        cJSON_AddNumberToObject(o, "polls", (double)g->polls);
        cJSON_AddNumberToObject(o, "errors", (double)g->errors);
        cJSON_AddNumberToObject(o, "overruns", (double)g->overruns);
        cJSON_AddNumberToObject(o, "last_ms", (double)g->last_ms);
        cJSON_AddItemToArray(a, o);
    }
    return a;
}
