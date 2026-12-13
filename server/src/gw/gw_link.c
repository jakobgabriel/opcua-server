#define _GNU_SOURCE
#include "gw_link.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "gw_loop.h"

struct gw_link {
    gw_gateway *gw;
    char *name, *client_id;
    cJSON *broker;
    gw_mqtt_will will;
    char *will_topic, *will_payload;
    gw_strv filters;
    gw_link_handlers h;
    void *ctx;
    gw_loop *io;          /* connects and reconnects */
    pthread_mutex_t mu;   /* c, connected, last_error, since */
    gw_mqtt *c;
    bool connected;
    char *last_error;
    int64_t since;
    int backoff_ms;
    uint64_t gen;         /* connection generation (io loop) */
    atomic_bool stopped;  /* gateway thread callbacks stop */
    atomic_int pending;   /* closures posted to the gateway loop and not yet run */
};

typedef struct {
    gw_link *l;
    int what; /* 0 up, 1 down, 2 message */
    char *topic, *payload, *reason;
    int len;
    bool retain;
} event;

static void run_event(void *arg) {
    event *e = arg;
    gw_link *l = e->l;
    if (!atomic_load(&l->stopped)) {
        if (e->what == 0 && l->h.up) l->h.up(l->gw, l->ctx);
        else if (e->what == 1 && l->h.down) l->h.down(l->gw, l->ctx, e->reason);
        else if (e->what == 2 && l->h.message) l->h.message(l->gw, l->ctx, e->topic, e->payload, e->len, e->retain);
    }
    atomic_fetch_sub(&l->pending, 1);
    free(e->topic);
    free(e->payload);
    free(e->reason);
    free(e);
}

static void post(gw_link *l, event *e) {
    e->l = l;
    atomic_fetch_add(&l->pending, 1);
    gw_loop_post(l->gw->loop, run_event, e);
}

static void set_error(gw_link *l, const char *msg) {
    pthread_mutex_lock(&l->mu);
    free(l->last_error);
    l->last_error = gw_strdup(msg);
    pthread_mutex_unlock(&l->mu);
}

static void attempt(void *arg);

static void schedule(gw_link *l) {
    if (atomic_load(&l->stopped)) return;
    int d = l->backoff_ms ? l->backoff_ms : 500;
    l->backoff_ms = d * 2 > 30000 ? 30000 : d * 2;
    gw_loop_timer(l->io, d, 0, attempt, l, NULL);
}

/* network thread */
static void on_message(void *ctx, const char *topic, const void *payload, int len, bool retain,
                       const mosquitto_property *props) {
    (void)props;
    gw_link *l = ctx;
    if (len < 0) return;
    event *e = calloc(1, sizeof *e);
    e->what = 2;
    e->topic = strdup(topic);
    e->payload = malloc((size_t)len + 1);
    if (len) memcpy(e->payload, payload, (size_t)len);
    e->payload[len] = 0;
    e->len = len;
    e->retain = retain;
    post(l, e);
}

typedef struct {
    gw_link *l;
    uint64_t gen;
    char *reason;
} lost_ctx;

static void lost_on_io(void *arg) {
    lost_ctx *x = arg;
    gw_link *l = x->l;
    if (x->gen == l->gen && !atomic_load(&l->stopped)) {
        pthread_mutex_lock(&l->mu);
        gw_mqtt *c = l->c;
        l->c = NULL;
        l->connected = false;
        l->since = gw_now_ms();
        free(l->last_error);
        l->last_error = gw_strdup(x->reason);
        pthread_mutex_unlock(&l->mu);
        gw_mqtt_close(c);
        GW_WARN("%s: connection to the broker lost: %s", l->name, x->reason);
        event *e = calloc(1, sizeof *e);
        e->what = 1;
        e->reason = gw_strdup(x->reason);
        post(l, e);
        l->backoff_ms = 0;
        schedule(l);
    }
    free(x->reason);
    free(x);
}

/* network thread */
static void on_lost(void *ctx, const char *reason) {
    gw_link *l = ctx;
    lost_ctx *x = calloc(1, sizeof *x);
    x->l = l;
    x->gen = __atomic_load_n(&l->gen, __ATOMIC_SEQ_CST);
    x->reason = gw_strdup(reason ? reason : "connection lost");
    gw_loop_post(l->io, lost_on_io, x);
}

static void attempt(void *arg) {
    gw_link *l = arg;
    if (atomic_load(&l->stopped) || l->c) return;
    gw_err err = {0};
    __atomic_add_fetch(&l->gen, 1, __ATOMIC_SEQ_CST);
    gw_mqtt *c = gw_mqtt_open(l->broker, l->client_id, false, true, l->will.topic ? &l->will : NULL, on_message,
                              on_lost, l, &err);
    bool ok = c != NULL;
    for (size_t i = 0; ok && i < l->filters.n; i++) ok = gw_mqtt_subscribe(c, l->filters.v[i], 1, &err);
    if (!ok) {
        const char *m = err.message ? err.message : "cannot connect";
        GW_DEBUG("%s: %s", l->name, m);
        set_error(l, m);
        gw_err_clear(&err);
        gw_mqtt_close(c);
        schedule(l);
        return;
    }
    pthread_mutex_lock(&l->mu);
    l->c = c;
    l->connected = true;
    l->since = gw_now_ms();
    free(l->last_error);
    l->last_error = NULL;
    pthread_mutex_unlock(&l->mu);
    l->backoff_ms = 0;
    GW_INFO("%s: connected to %s", l->name, gw_json_str(l->broker, "broker_url", "?"));
    event *e = calloc(1, sizeof *e);
    e->what = 0;
    post(l, e);
}

gw_link *gw_link_start(gw_gateway *gw, const char *name, const cJSON *broker, const char *client_id,
                       const gw_mqtt_will *will, const char *const *filters, gw_link_handlers h, void *ctx) {
    gw_link *l = calloc(1, sizeof *l);
    l->gw = gw;
    l->name = strdup(name);
    l->client_id = strdup(client_id);
    l->broker = cJSON_Duplicate(broker, true);
    if (will && will->topic) {
        l->will_topic = strdup(will->topic);
        l->will_payload = malloc((size_t)will->len + 1);
        memcpy(l->will_payload, will->payload, (size_t)will->len);
        l->will = *will;
        l->will.topic = l->will_topic;
        l->will.payload = l->will_payload;
    }
    for (size_t i = 0; filters && filters[i]; i++) gw_strv_push(&l->filters, filters[i]);
    l->h = h;
    l->ctx = ctx;
    pthread_mutex_init(&l->mu, NULL);
    l->since = gw_now_ms();
    l->io = gw_loop_new();
    gw_loop_start(l->io);
    gw_loop_post(l->io, attempt, l);
    return l;
}

bool gw_link_publish(gw_link *l, const char *topic, const void *payload, int len, bool retain, gw_err *err) {
    pthread_mutex_lock(&l->mu);
    bool ok = l->c && l->connected;
    if (ok) ok = gw_mqtt_publish(l->c, topic, payload, len, 1, retain, NULL, err);
    else gw_fail(err, "not_connected", 503, "not connected to the broker");
    pthread_mutex_unlock(&l->mu);
    return ok;
}

bool gw_link_connected(gw_link *l) {
    pthread_mutex_lock(&l->mu);
    bool c = l->connected;
    pthread_mutex_unlock(&l->mu);
    return c;
}

cJSON *gw_link_status(gw_link *l) {
    cJSON *o = cJSON_CreateObject();
    pthread_mutex_lock(&l->mu);
    cJSON_AddBoolToObject(o, "connected", l->connected);
    char ts[32];
    cJSON_AddStringToObject(o, "since", gw_ts_format(l->since, ts));
    if (l->last_error) cJSON_AddStringToObject(o, "last_error", l->last_error);
    else cJSON_AddNullToObject(o, "last_error");
    pthread_mutex_unlock(&l->mu);
    return o;
}

static void close_on_io(void *arg) {
    gw_link *l = arg;
    pthread_mutex_lock(&l->mu);
    gw_mqtt *c = l->c;
    l->c = NULL;
    l->connected = false;
    pthread_mutex_unlock(&l->mu);
    gw_mqtt_close(c);
}

void gw_link_stop(gw_link *l) {
    if (!l || atomic_exchange(&l->stopped, true)) return;
    gw_loop_call(l->io, close_on_io, l);
    gw_loop_stop(l->io);
}

void gw_link_free(gw_link *l) {
    if (!l) return;
    gw_link_stop(l);
    gw_loop_free(l->io);
    pthread_mutex_destroy(&l->mu);
    free(l->name);
    free(l->client_id);
    cJSON_Delete(l->broker);
    free(l->will_topic);
    free(l->will_payload);
    gw_strv_free(&l->filters);
    free(l->last_error);
    free(l);
}
