/* Address quarantine (see gw_quarantine.h). */
#define _GNU_SOURCE
#include "gw_quarantine.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

#define PERIOD_MAX_MS (3600 * 1000)
#define FORGET_MS (15 * 60 * 1000) /* an address no longer polled (its route is gone) is dropped */
#define SWEEP_MS 60000
#define LISTED 20

typedef struct {
    char *why;
    int64_t until, period, seen; /* monotonic ms */
} entry;

struct gw_quar {
    pthread_mutex_t mu; /* the I/O thread reads, the gateway thread asks for the status */
    gw_map *m;          /* address -> entry */
    int64_t base_ms;    /* 0: off */
    int64_t swept;
};

static void entry_free(entry *e) {
    if (e) free(e->why);
    free(e);
}

static void drop_all(gw_quar *q) {
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(q->m, &i, &k, &v);) entry_free(v);
    gw_map_free(q->m);
    q->m = gw_map_new();
}

gw_quar *gw_quar_new(void) {
    gw_quar *q = calloc(1, sizeof *q);
    pthread_mutex_init(&q->mu, NULL);
    q->m = gw_map_new();
    return q;
}

void gw_quar_free(gw_quar *q) {
    if (!q) return;
    drop_all(q);
    gw_map_free(q->m);
    pthread_mutex_destroy(&q->mu);
    free(q);
}

void gw_quar_start(gw_quar *q, const cJSON *config) {
    pthread_mutex_lock(&q->mu);
    drop_all(q);
    q->base_ms = (int64_t)(gw_json_num(config, "quarantine_s", 60) * 1000);
    pthread_mutex_unlock(&q->mu);
}

void gw_quar_clear(gw_quar *q) {
    pthread_mutex_lock(&q->mu);
    if (gw_map_count(q->m)) drop_all(q);
    pthread_mutex_unlock(&q->mu);
}

void gw_quar_written(gw_quar *q, const char *address) {
    pthread_mutex_lock(&q->mu);
    entry_free(gw_map_del(q->m, address));
    pthread_mutex_unlock(&q->mu);
}

/* Drop the addresses nobody polls any more; locked. */
static void sweep(gw_quar *q, int64_t now) {
    if (now - q->swept < SWEEP_MS) return;
    q->swept = now;
    gw_strv old = {0};
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(q->m, &i, &k, &v);)
        if (now - ((entry *)v)->seen > FORGET_MS) gw_strv_push(&old, k);
    for (size_t i = 0; i < old.n; i++) entry_free(gw_map_del(q->m, old.v[i]));
    gw_strv_free(&old);
}

void gw_quar_status(gw_quar *q, cJSON *status) {
    pthread_mutex_lock(&q->mu);
    int64_t now = gw_mono_ms(), wall = gw_now_ms();
    sweep(q, now);
    size_t n = gw_map_count(q->m), listed = 0;
    cJSON_AddNumberToObject(status, "quarantined", (double)n);
    cJSON *list = n ? cJSON_AddArrayToObject(status, "quarantined_addresses") : NULL;
    const char *k;
    void *v;
    for (size_t i = 0; listed < LISTED && gw_map_next(q->m, &i, &k, &v); listed++) {
        const entry *e = v;
        char ts[32];
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "address", k);
        cJSON_AddStringToObject(o, "reason", e->why);
        cJSON_AddStringToObject(o, "retry_at", gw_ts_format(wall + (e->until > now ? e->until - now : 0), ts));
        cJSON_AddItemToArray(list, o);
    }
    pthread_mutex_unlock(&q->mu);
}

/* ---- around a read (I/O thread) */

/* Which addresses to ask for: at[0..return) are their indexes; the others get their bad value. When
 * all are quarantined, one is asked anyway: a poll without any request would not notice that the
 * connection is gone. Locked. */
static size_t choose(gw_quar *q, const gw_op *op, size_t *at) {
    int64_t now = gw_mono_ms(), soonest = INT64_MAX;
    size_t m = 0, probe = 0;
    for (size_t i = 0; i < op->addresses.n; i++) {
        entry *e = gw_map_get(q->m, op->addresses.v[i]);
        if (e) e->seen = now;
        if (!e || now >= e->until) {
            at[m++] = i;
            continue;
        }
        if (e->until < soonest) {
            soonest = e->until;
            probe = i;
        }
        gw_value *v = &op->values[i];
        gw_value_init(v, NULL, GW_Q_BAD);
        v->status_detail = strdup(e->why);
        v->refused = true;
    }
    if (!m && op->addresses.n) {
        gw_value_clear(&op->values[probe]);
        at[m++] = probe;
    }
    return m;
}

typedef struct {
    size_t n;
    size_t first; /* index of one of them, for the log */
    int64_t period;
} tally;

static void refused(gw_quar *q, const gw_op *op, size_t i, int64_t now, tally *fresh, tally *again) {
    const char *address = op->addresses.v[i], *why = op->values[i].status_detail;
    entry *e = gw_map_get(q->m, address);
    if (e && now < e->until) return; /* only a probe, or the address twice in one poll */
    tally *t = e ? again : fresh;
    if (e) {
        e->period = e->period * 2 < PERIOD_MAX_MS ? e->period * 2 : PERIOD_MAX_MS;
    } else {
        e = calloc(1, sizeof *e);
        e->period = q->base_ms;
        gw_map_set(q->m, address, e);
    }
    free(e->why);
    e->why = strdup(why ? why : "the device refused the address");
    e->seen = now;
    e->until = now + e->period;
    if (!t->n++) {
        t->first = i;
        t->period = e->period;
    }
}

static void report(gw_conn_ctx *x, const gw_op *op, const tally *t, bool again) {
    if (!t->n || !x) return;
    const char *why = op->values[t->first].status_detail;
    gw_conn_log(x, again ? GW_LOG_INFO : GW_LOG_WARN, "%zu address%s %srefused, left out of the polls for %lld s: %s%s (%s)",
                t->n, t->n == 1 ? "" : "es", again ? "still " : "", (long long)(t->period / 1000),
                op->addresses.v[t->first], t->n > 1 ? " and others" : "", why ? why : "no reason given");
}

/* What the device said about the addresses asked. */
static void settle(gw_quar *q, gw_conn_ctx *x, const gw_op *op, const size_t *at, size_t m) {
    tally fresh = {0}, again = {0};
    pthread_mutex_lock(&q->mu);
    int64_t now = gw_mono_ms();
    bool any = gw_map_count(q->m) > 0;
    if (any) sweep(q, now);
    for (size_t k = 0; k < m; k++) {
        size_t i = at ? at[k] : k;
        const gw_value *v = &op->values[i];
        if (v->refused) {
            if (op->poll && q->base_ms) refused(q, op, i, now, &fresh, &again);
        } else if (any && v->quality != GW_Q_BAD) {
            entry_free(gw_map_del(q->m, op->addresses.v[i]));
        }
    }
    pthread_mutex_unlock(&q->mu);
    report(x, op, &fresh, false);
    report(x, op, &again, true);
}

bool gw_quar_read(gw_quar *q, gw_conn_ctx *x, const gw_conn_kind *k, void *d, gw_op *op) {
    size_t n = op->addresses.n, m = n, *at = NULL;
    op->nvalues = n;
    op->values = calloc(n ? n : 1, sizeof *op->values);
    pthread_mutex_lock(&q->mu);
    if (op->poll && gw_map_count(q->m)) {
        at = calloc(n ? n : 1, sizeof *at);
        m = choose(q, op, at);
    }
    pthread_mutex_unlock(&q->mu);
    bool ok;
    if (m == n) {
        ok = k->read(d, (const char *const *)op->addresses.v, n, op->values, &op->err);
    } else {
        const char **ask = calloc(m, sizeof *ask);
        gw_value *got = calloc(m, sizeof *got);
        for (size_t i = 0; i < m; i++) ask[i] = op->addresses.v[at[i]];
        ok = k->read(d, ask, m, got, &op->err);
        for (size_t i = 0; i < m; i++) op->values[at[i]] = got[i];
        free(ask);
        free(got);
    }
    if (ok) {
        settle(q, x, op, at, m);
    } else {
        for (size_t i = 0; i < n; i++) gw_value_clear(&op->values[i]);
        op->nvalues = 0;
        if (!op->err.code) gw_fail(&op->err, GW_E_IO, 502, "read failed");
    }
    free(at);
    return ok;
}
