#define _GNU_SOURCE
#include "gw_wqueue.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

typedef struct entry {
    gw_op *op;
    bool keep;
    uint64_t epoch; /* of the queue when it came: a barrier starts a new one */
    struct entry *prev, *next;
} entry;

struct gw_wqueue {
    pthread_mutex_t mu;
    entry *head, *tail;
    gw_map *last; /* address -> the newest entry for it */
    uint64_t epoch;
    bool coalesce, first;
    cJSON *ordered; /* address patterns */
};

gw_wqueue *gw_wqueue_new(const cJSON *config) {
    gw_wqueue *q = calloc(1, sizeof *q);
    pthread_mutex_init(&q->mu, NULL);
    q->last = gw_map_new();
    gw_wqueue_configure(q, config);
    return q;
}

void gw_wqueue_free(gw_wqueue *q) {
    if (!q) return;
    for (gw_op *op; (op = gw_wqueue_take(q));) gw_op_free(op);
    gw_map_free(q->last);
    cJSON_Delete(q->ordered);
    pthread_mutex_destroy(&q->mu);
    free(q);
}

void gw_wqueue_configure(gw_wqueue *q, const cJSON *config) {
    const cJSON *w = cJSON_GetObjectItemCaseSensitive(config, "writes");
    const cJSON *ordered = cJSON_GetObjectItemCaseSensitive(w, "ordered");
    pthread_mutex_lock(&q->mu);
    q->coalesce = gw_json_bool(w, "coalesce", false);
    q->first = !strcmp(gw_json_str(w, "priority", "fair"), "writes");
    cJSON_Delete(q->ordered);
    q->ordered = ordered ? cJSON_Duplicate(ordered, true) : NULL;
    pthread_mutex_unlock(&q->mu);
}

/* A value that may be a pulse. The runtime does not know the type at the address: 0 and 1 may be
 * written to a coil. An array or structure counts when one of its members does. */
static bool is_switch(const cJSON *v) {
    if (cJSON_IsBool(v)) return true;
    if (cJSON_IsNumber(v)) return v->valuedouble == 0 || v->valuedouble == 1;
    if (cJSON_IsString(v)) {
        static const char *const W[] = {"0", "1", "true", "false", "on", "off"};
        for (size_t i = 0; i < sizeof W / sizeof *W; i++)
            if (!strcasecmp(v->valuestring, W[i])) return true;
        return false;
    }
    const cJSON *it;
    cJSON_ArrayForEach(it, v) if (is_switch(it)) return true;
    return false;
}

static bool same_options(const cJSON *a, const cJSON *b) {
    if (!cJSON_GetArraySize(a) || !cJSON_GetArraySize(b)) return !cJSON_GetArraySize(a) && !cJSON_GetArraySize(b);
    return cJSON_Compare(a, b, true);
}

/* Take e out of the list and the index; its operation. */
static gw_op *unlink_entry(gw_wqueue *q, entry *e) {
    *(e->prev ? &e->prev->next : &q->head) = e->next;
    *(e->next ? &e->next->prev : &q->tail) = e->prev;
    gw_op *op = e->op;
    if (op->type == GW_OP_WRITE && gw_map_get(q->last, op->address) == e) gw_map_del(q->last, op->address);
    free(e);
    return op;
}

gw_op *gw_wqueue_push(gw_wqueue *q, gw_op *op, bool keep) {
    entry *e = calloc(1, sizeof *e);
    e->op = op;
    e->keep = keep;
    gw_op *dropped = NULL;
    pthread_mutex_lock(&q->mu);
    bool write = op->type == GW_OP_WRITE;
    if (!write || is_switch(op->value.value) || gw_glob_any(q->ordered, op->address)) {
        q->epoch++;
        e->keep = true;
    } else if (q->coalesce) {
        entry *old = gw_map_get(q->last, op->address);
        if (old && !old->keep && old->epoch == q->epoch && same_options(old->op->options, op->options))
            dropped = unlink_entry(q, old);
    }
    e->epoch = q->epoch;
    e->prev = q->tail;
    *(q->tail ? &q->tail->next : &q->head) = e;
    q->tail = e;
    if (write) gw_map_set(q->last, op->address, e);
    pthread_mutex_unlock(&q->mu);
    return dropped;
}

gw_op *gw_wqueue_take(gw_wqueue *q) {
    pthread_mutex_lock(&q->mu);
    gw_op *op = q->head ? unlink_entry(q, q->head) : NULL;
    pthread_mutex_unlock(&q->mu);
    return op;
}

bool gw_wqueue_first(gw_wqueue *q) {
    pthread_mutex_lock(&q->mu);
    bool first = q->first;
    pthread_mutex_unlock(&q->mu);
    return first;
}

cJSON *gw_wqueue_schema(void) {
    return cJSON_Parse(
        "{\"type\":\"object\",\"additionalProperties\":false,"
        "\"description\":\"What happens to writes that wait for the device\",\"properties\":{"
        "\"coalesce\":{\"type\":\"boolean\",\"default\":false,"
        "\"description\":\"A newer write drops the one that still waits for the same address. true, false, 0 and 1 are "
        "always sent, in order\"},"
        "\"ordered\":{\"type\":\"array\",\"maxItems\":10000,\"items\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":512},"
        "\"description\":\"Address patterns (* and ?) of which every write is sent as well, e.g. command words and counters\"},"
        "\"priority\":{\"enum\":[\"fair\",\"writes\"],\"default\":\"fair\","
        "\"description\":\"fair: in the order of arrival with the reads; writes: before the next read\"}}}");
}
