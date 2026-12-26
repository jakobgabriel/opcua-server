/* The "sparkplug" connector kind: Eclipse Sparkplug B 3.0 over MQTT.
 *
 * Roles: host (a host application consuming edge nodes), edge (the gateway is
 * an edge node publishing metrics) or both (two MQTT sessions, because each has
 * its own last will: STATE for the host, NDEATH for the edge).
 *
 * Addresses are <group>/<edge node>[/<device>]:<metric>. In source addresses +
 * may stand for a group, node or device id, and the metric may be # (all
 * metrics) or end in /# (a metric folder).
 *
 * Threads. All session state (nodes, devices, metrics, sequence numbers, gap
 * timers, the edge's own metrics) belongs to the connector's I/O thread. The
 * MQTT network threads only copy each message and post it there; a message from
 * a client that has since been replaced (generation) or after stop is dropped.
 * stop() frees the instance with a task posted behind every pending message. */
#define _GNU_SOURCE
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_conn.h"
#include "gw_mqtt.h"
#include "gw_sp_codec.h"

#define STALE "stale"
#define STOP_WAIT_MS 2000
#define CMD_WAIT_MS 5000

/* ---------------------------------------------------------------- addresses */

typedef struct {
    char *group, *node, *device, *metric; /* device NULL: node level */
} sp_addr;

static void addr_clear(sp_addr *a) {
    free(a->group);
    free(a->node);
    free(a->device);
    free(a->metric);
    memset(a, 0, sizeof *a);
}

static bool addr_parse(const char *address, sp_addr *a, const char **why) {
    memset(a, 0, sizeof *a);
    const char *colon = strchr(address, ':');
    if (!colon || !colon[1]) {
        *why = "expected <group>/<node>[/<device>]:<metric>";
        return false;
    }
    char *head = strndup(address, (size_t)(colon - address));
    gw_strv ids = gw_split(head, '/', false);
    free(head);
    bool ok = ids.n == 2 || ids.n == 3;
    for (size_t i = 0; ok && i < ids.n; i++) ok = *ids.v[i] != 0;
    if (!ok) {
        gw_strv_free(&ids);
        *why = "expected <group>/<node>[/<device>] before ':'";
        return false;
    }
    a->group = strdup(ids.v[0]);
    a->node = strdup(ids.v[1]);
    a->device = ids.n == 3 ? strdup(ids.v[2]) : NULL;
    a->metric = strdup(colon + 1);
    gw_strv_free(&ids);
    return true;
}

static char *addr_str(const char *group, const char *node, const char *device, const char *metric) {
    return device ? gw_printf("%s/%s/%s:%s", group, node, device, metric) : gw_printf("%s/%s:%s", group, node, metric);
}

static bool metric_wild(const char *m) { return !strcmp(m, "#") || gw_ends_with(m, "/#"); }

static bool addr_wild(const sp_addr *a) {
    return !strcmp(a->group, "+") || !strcmp(a->node, "+") || (a->device && !strcmp(a->device, "+")) ||
           metric_wild(a->metric);
}

static bool id_match(const char *p, const char *v) {
    if (!p || !v) return !p && !v;
    return !strcmp(p, "+") || !strcmp(p, v);
}

static bool metric_match(const char *p, const char *name) {
    if (!strcmp(p, "#")) return true;
    if (gw_ends_with(p, "/#")) return !strncmp(name, p, strlen(p) - 1);
    return !strcmp(p, name);
}

static bool addr_match(const sp_addr *p, const char *group, const char *node, const char *device, const char *metric) {
    return id_match(p->group, group) && id_match(p->node, node) && id_match(p->device, device) &&
           metric_match(p->metric, metric);
}

/* ---------------------------------------------------------------- state */

typedef struct {
    char *name;
    int datatype;
    bool has_alias;
    uint64_t alias;
    cJSON *properties;
    gw_value rec;
} sp_hmetric;

typedef struct {
    sp_hmetric *v;
    size_t n;
} sp_hset;

typedef struct {
    char *name;
    bool online;
    int64_t last_birth;
    sp_hset m;
} sp_hdevice;

typedef struct {
    char *device; /* NULL: node level */
    char type[8];
    uint8_t *payload;
    size_t len;
    bool used;
} sp_slot;

typedef struct sp sp;

typedef struct {
    sp *s;
    char *group, *node;
    bool online;
    bool has_bd;
    int64_t bd_seq;
    int seq; /* -1: none */
    sp_hset m;
    sp_hdevice *dev;
    size_t ndev;
    sp_slot buf[256];
    size_t nbuf;
    uint64_t gap_timer;
    int64_t last_rebirth;
    int64_t last_birth;
} sp_node;

typedef struct {
    char *name;
    int datatype;
    gw_value rec;
    bool has_rec;
    cJSON *properties;
    bool writable;
    uint64_t alias;
    gw_quality last_q;
    char *owner; /* node metrics: who declared it */
} sp_emetric;

typedef struct {
    sp_emetric *v;
    size_t n;
} sp_eset;

typedef struct {
    char *name;
    bool alive;
    sp_eset m;
} sp_edevice;

typedef struct {
    uint64_t key;
    sp_addr pattern;
    bool events; /* format "events": births, data and deaths of every scope, for bridges */
    bool commands; /* format "commands": only NCMD/DCMD to this edge node (no host data) */
} sp_sub;

typedef struct {
    gw_mqtt *cl;
    unsigned gen;
} sp_session;

struct sp {
    gw_conn_ctx *x;
    unsigned long long instance; /* tells bridges a new session from the last one; an address can come again */
    gw_loop *io;
    cJSON *config;
    bool dead;
    /* host */
    bool host_role;
    sp_session host;
    char *host_id;
    gw_strv groups;
    int reorder_ms, rebirth_ms;
    char *quality_prop;
    int64_t online_ts;
    sp_node **nodes;
    size_t nnodes;
    int rebirth_requests;
    /* edge */
    bool edge_role;
    sp_session edge;
    char *group, *node, *primary;
    int64_t bd_seq;
    int seq;
    bool born;
    bool primary_online;
    int64_t primary_ts;
    sp_eset node_metrics;
    sp_edevice *devs;
    size_t ndevs;
    int births;
    /* subscriptions */
    sp_sub *subs;
    size_t nsubs;
};

/* ---------------------------------------------------------------- host sets */

static void hset_clear(sp_hset *s) {
    for (size_t i = 0; i < s->n; i++) {
        free(s->v[i].name);
        cJSON_Delete(s->v[i].properties);
        gw_value_clear(&s->v[i].rec);
    }
    free(s->v);
    memset(s, 0, sizeof *s);
}

static sp_hmetric *hset_find(sp_hset *s, const char *name) {
    for (size_t i = 0; s && name && i < s->n; i++)
        if (!strcmp(s->v[i].name, name)) return &s->v[i];
    return NULL;
}

static sp_hmetric *hset_alias(sp_hset *s, uint64_t alias) {
    for (size_t i = 0; s && i < s->n; i++)
        if (s->v[i].has_alias && s->v[i].alias == alias) return &s->v[i];
    return NULL;
}

static sp_hdevice *node_device(sp_node *n, const char *device, bool create) {
    for (size_t i = 0; i < n->ndev; i++)
        if (!strcmp(n->dev[i].name, device)) return &n->dev[i];
    if (!create) return NULL;
    n->dev = realloc(n->dev, (n->ndev + 1) * sizeof *n->dev);
    sp_hdevice *d = &n->dev[n->ndev++];
    memset(d, 0, sizeof *d);
    d->name = strdup(device);
    return d;
}

static sp_hset *node_scope(sp_node *n, const char *device) {
    if (!device) return &n->m;
    sp_hdevice *d = node_device(n, device, false);
    return d ? &d->m : NULL;
}

static void slot_clear(sp_slot *sl) {
    free(sl->device);
    free(sl->payload);
    memset(sl, 0, sizeof *sl);
}

static void node_clear_buffer(sp_node *n) {
    for (int i = 0; i < 256; i++)
        if (n->buf[i].used) slot_clear(&n->buf[i]);
    n->nbuf = 0;
    gw_loop_cancel(n->s->io, n->gap_timer);
    n->gap_timer = 0;
}

static void node_free(sp_node *n) {
    node_clear_buffer(n);
    hset_clear(&n->m);
    for (size_t i = 0; i < n->ndev; i++) {
        free(n->dev[i].name);
        hset_clear(&n->dev[i].m);
    }
    free(n->dev);
    free(n->group);
    free(n->node);
    free(n);
}

static sp_node *find_node(sp *s, const char *group, const char *node, bool create) {
    for (size_t i = 0; i < s->nnodes; i++)
        if (!strcmp(s->nodes[i]->group, group) && !strcmp(s->nodes[i]->node, node)) return s->nodes[i];
    if (!create) return NULL;
    sp_node *n = calloc(1, sizeof *n);
    n->s = s;
    n->group = strdup(group);
    n->node = strdup(node);
    n->seq = -1;
    s->nodes = realloc(s->nodes, (s->nnodes + 1) * sizeof *s->nodes);
    s->nodes[s->nnodes++] = n;
    return n;
}

/* ---------------------------------------------------------------- delivery */

static void deliver_to(sp *s, bool command, const char *group, const char *node, const char *device,
                       const char *metric, const gw_value *rec) {
    char *addr = NULL;
    for (size_t i = 0; i < s->nsubs; i++) {
        if (s->subs[i].events || (s->subs[i].commands && !command) || !addr_match(&s->subs[i].pattern, group, node, device, metric)) continue;
        if (!addr) addr = addr_str(group, node, device, metric);
        gw_value v;
        gw_value_copy(&v, rec);
        gw_conn_deliver(s->x, s->subs[i].key, addr, &v);
    }
    free(addr);
}

static void deliver(sp *s, const char *group, const char *node, const char *device, const char *metric,
                    const gw_value *rec) {
    deliver_to(s, false, group, node, device, metric, rec);
}

static void deliver_set(sp *s, sp_node *n, const char *device, sp_hset *set) {
    for (size_t i = 0; set && i < set->n; i++) deliver(s, n->group, n->node, device, set->v[i].name, &set->v[i].rec);
}

/* Structured events for "events" subscriptions. The address is the scope
 * <group>/<node>[/<device>]; the value is {"event": "birth"|"data"|"death", ...}. */
static void ev_send(sp *s, const char *group, const char *node, const char *device, cJSON *ev) {
    char *addr = device ? gw_printf("%s/%s/%s", group, node, device) : gw_printf("%s/%s", group, node);
    for (size_t i = 0; i < s->nsubs; i++) {
        sp_sub *sb = &s->subs[i];
        if (!sb->events || !id_match(sb->pattern.group, group) || !id_match(sb->pattern.node, node)) continue;
        gw_value v;
        gw_value_init(&v, cJSON_Duplicate(ev, true), GW_Q_GOOD);
        gw_conn_deliver(s->x, sb->key, addr, &v);
    }
    free(addr);
    cJSON_Delete(ev);
}

static cJSON *ev_new(const char *event, const char *group, const char *node, const char *device) {
    cJSON *ev = cJSON_CreateObject();
    cJSON_AddStringToObject(ev, "event", event);
    cJSON_AddStringToObject(ev, "group", group);
    cJSON_AddStringToObject(ev, "node", node);
    if (device) cJSON_AddStringToObject(ev, "device", device);
    else cJSON_AddNullToObject(ev, "device");
    return ev;
}

static bool has_event_subs(sp *s) {
    for (size_t i = 0; i < s->nsubs; i++)
        if (s->subs[i].events) return true;
    return false;
}

static cJSON *ev_birth(const sp_node *n, const char *device, const sp_hset *set, int64_t last_birth, bool online) {
    cJSON *ev = ev_new("birth", n->group, n->node, device);
    char ts[32];
    if (last_birth) cJSON_AddStringToObject(ev, "last_birth", gw_ts_format(last_birth, ts));
    else cJSON_AddNullToObject(ev, "last_birth");
    cJSON_AddBoolToObject(ev, "online", online);
    cJSON *ms = cJSON_AddArrayToObject(ev, "metrics");
    for (size_t i = 0; i < set->n; i++) {
        const sp_hmetric *hm = &set->v[i];
        cJSON *m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "name", hm->name);
        cJSON_AddStringToObject(m, "sparkplug_type", gw_sp_type_name(hm->datatype));
        const char *dt = gw_sp_tag_datatype(hm->datatype);
        if (dt) cJSON_AddStringToObject(m, "datatype", dt);
        else cJSON_AddNullToObject(m, "datatype");
        if (hm->has_alias) cJSON_AddNumberToObject(m, "alias", (double)hm->alias);
        else cJSON_AddNullToObject(m, "alias");
        cJSON_AddItemToObject(m, "properties", hm->properties ? cJSON_Duplicate(hm->properties, true) : cJSON_CreateObject());
        cJSON_AddItemToObject(m, "record", gw_value_to_json(&hm->rec));
        cJSON_AddItemToArray(ms, m);
    }
    return ev;
}

static void ev_scope_birth(sp *s, sp_node *n, const char *device) {
    if (!has_event_subs(s)) return;
    if (device) {
        sp_hdevice *d = node_device(n, device, false);
        if (d) ev_send(s, n->group, n->node, device, ev_birth(n, device, &d->m, d->last_birth, d->online));
    } else {
        ev_send(s, n->group, n->node, NULL, ev_birth(n, NULL, &n->m, n->last_birth, n->online));
    }
}

static void ev_death(sp *s, sp_node *n, const char *device) {
    if (has_event_subs(s)) ev_send(s, n->group, n->node, device, ev_new("death", n->group, n->node, device));
}

/* Replays what the session knows to a new events subscription. */
static void ev_replay(sp *s, uint64_t key, const sp_addr *pattern) {
    for (size_t i = 0; i < s->nnodes; i++) {
        sp_node *n = s->nodes[i];
        if (!id_match(pattern->group, n->group) || !id_match(pattern->node, n->node)) continue;
        char *addr = gw_printf("%s/%s", n->group, n->node);
        gw_value v;
        if (n->online || n->m.n) {
            gw_value_init(&v, ev_birth(n, NULL, &n->m, n->last_birth, n->online), GW_Q_GOOD);
            gw_conn_deliver(s->x, key, addr, &v);
        }
        for (size_t k = 0; k < n->ndev; k++) {
            sp_hdevice *d = &n->dev[k];
            char *daddr = gw_printf("%s/%s/%s", n->group, n->node, d->name);
            gw_value_init(&v, ev_birth(n, d->name, &d->m, d->last_birth, d->online), GW_Q_GOOD);
            gw_conn_deliver(s->x, key, daddr, &v);
            free(daddr);
        }
        free(addr);
    }
}

/* ---------------------------------------------------------------- host: commands */

static bool host_send(sp *s, const char *group, const char *node, const char *device, const gw_sp_out *m, size_t n,
                      int qos, gw_err *err) {
    if (!s->host.cl) return gw_fail(err, GW_E_IO, 0, "not connected");
    const char *mt = device ? "DCMD" : "NCMD";
    char *why = NULL;
    size_t len = 0;
    uint8_t *payload = gw_sp_encode(m, n, -1, 0, &len, &why);
    if (!payload) {
        bool r = gw_fail(err, "invalid_value", 422, "%s", why);
        free(why);
        return r;
    }
    char *topic = gw_sp_topic_str(mt, group, node, device);
    bool ok = qos ? gw_mqtt_publish_wait(s->host.cl, topic, payload, (int)len, qos, false, CMD_WAIT_MS, err)
                  : gw_mqtt_publish(s->host.cl, topic, payload, (int)len, 0, false, NULL, err);
    if (!ok && err) {
        char *msg = gw_printf("cannot publish %s: %s", mt, err->message);
        gw_err_clear(err);
        gw_fail(err, GW_E_IO, 0, "%s", msg);
        free(msg);
    }
    free(topic);
    free(payload);
    return ok;
}

static bool request_rebirth(sp *s, const char *group, const char *node) {
    sp_node *n = find_node(s, group, node, true);
    int64_t now = gw_now_ms();
    if (n->last_rebirth && now - n->last_rebirth < s->rebirth_ms) return false;
    n->last_rebirth = now;
    s->rebirth_requests++;
    cJSON *t = cJSON_CreateTrue();
    gw_sp_out m = {.name = GW_SP_REBIRTH, .datatype = GW_SP_BOOLEAN, .value = t};
    gw_err err = {0};
    if (!host_send(s, group, node, NULL, &m, 1, 0, &err))
        gw_conn_log(s->x, GW_LOG_WARN, "cannot request a rebirth of %s/%s: %s", group, node, err.message);
    gw_err_clear(&err);
    cJSON_Delete(t);
    return true;
}

/* ---------------------------------------------------------------- host: messages */

static void birth_metrics(sp *s, sp_node *n, const char *device, const gw_sp_payload *p, sp_hset *out) {
    hset_clear(out);
    for (size_t i = 0; i < p->n; i++) {
        const gw_sp_metric *mv = &p->m[i];
        if (!mv->name || mv->datatype < 0) continue;
        if (!device && !strcmp(mv->name, GW_SP_BDSEQ)) continue;
        if (gw_sp_unsupported(mv->datatype)) {
            gw_conn_log(s->x, GW_LOG_WARN, "%s/%s metric %s has unsupported type %s (ignored)", n->group, n->node,
                        mv->name, gw_sp_type_name(mv->datatype));
            continue;
        }
        sp_hmetric *hm = hset_find(out, mv->name);
        if (!hm) {
            out->v = realloc(out->v, (out->n + 1) * sizeof *out->v);
            hm = &out->v[out->n++];
        } else {
            free(hm->name);
            cJSON_Delete(hm->properties);
            gw_value_clear(&hm->rec);
        }
        hm->name = strdup(mv->name);
        hm->datatype = mv->datatype;
        hm->has_alias = mv->has_alias;
        hm->alias = mv->alias;
        hm->properties = cJSON_Duplicate(mv->properties, true);
        gw_sp_metric_record(mv, s->quality_prop, &hm->rec);
        gw_value_stamp(&hm->rec);
    }
}

static void on_nbirth(sp *s, const char *group, const char *node, const uint8_t *payload, size_t len) {
    gw_sp_payload p;
    if (!gw_sp_decode(payload, len, NULL, NULL, &p)) {
        gw_conn_log(s->x, GW_LOG_WARN, "undecodable NBIRTH from %s/%s", group, node);
        return;
    }
    sp_node *n = find_node(s, group, node, true);
    node_clear_buffer(n);
    n->has_bd = false;
    for (size_t i = 0; i < p.n; i++)
        if (p.m[i].name && !strcmp(p.m[i].name, GW_SP_BDSEQ) && cJSON_IsNumber(p.m[i].value)) {
            n->has_bd = true;
            n->bd_seq = (int64_t)p.m[i].value->valuedouble;
        }
    n->seq = p.seq >= 0 ? p.seq : 0;
    n->online = true;
    for (size_t i = 0; i < n->ndev; i++) n->dev[i].online = false; /* devices are reborn after an NBIRTH */
    birth_metrics(s, n, NULL, &p, &n->m);
    n->last_birth = p.ts ? p.ts : gw_now_ms();
    gw_sp_payload_clear(&p);
    deliver_set(s, n, NULL, &n->m);
    ev_scope_birth(s, n, NULL);
}

static int lookup_type(void *ctx, const char *name, bool has_alias, uint64_t alias) {
    sp_hset *set = ctx;
    sp_hmetric *hm = name ? hset_find(set, name) : has_alias ? hset_alias(set, alias) : NULL;
    return hm ? hm->datatype : -1;
}

static void on_dbirth(sp *s, sp_node *n, const char *device, const uint8_t *payload, size_t len) {
    gw_sp_payload p;
    if (!gw_sp_decode(payload, len, NULL, NULL, &p)) return;
    sp_hdevice *d = node_device(n, device, true);
    birth_metrics(s, n, device, &p, &d->m);
    d->online = true;
    d->last_birth = p.ts ? p.ts : gw_now_ms();
    gw_sp_payload_clear(&p);
    deliver_set(s, n, device, &d->m);
    ev_scope_birth(s, n, device);
}

static void on_data(sp *s, sp_node *n, const char *device, const uint8_t *payload, size_t len) {
    if (device) {
        sp_hdevice *d = node_device(n, device, false);
        if (!d || !d->online) {
            request_rebirth(s, n->group, n->node);
            return;
        }
    }
    sp_hset *scope = node_scope(n, device);
    gw_sp_payload p;
    if (!gw_sp_decode(payload, len, lookup_type, scope, &p)) return;
    bool unknown = false;
    cJSON *ev = has_event_subs(s) ? ev_new("data", n->group, n->node, device) : NULL;
    cJSON *ups = ev ? cJSON_AddArrayToObject(ev, "updates") : NULL;
    for (size_t i = 0; i < p.n; i++) {
        gw_sp_metric *mv = &p.m[i];
        sp_hmetric *hm = mv->name ? hset_find(scope, mv->name) : mv->has_alias ? hset_alias(scope, mv->alias) : NULL;
        if (!hm) {
            unknown = true;
            continue;
        }
        gw_value rec;
        gw_sp_metric_record(mv, s->quality_prop, &rec);
        gw_value_stamp(&rec);
        if (!mv->is_historical) {
            gw_value_clear(&hm->rec);
            gw_value_copy(&hm->rec, &rec);
            deliver(s, n->group, n->node, device, hm->name, &rec);
        }
        if (ups) {
            cJSON *u = gw_value_to_json(&rec);
            cJSON_AddStringToObject(u, "name", hm->name);
            cJSON_AddBoolToObject(u, "historical", mv->is_historical);
            cJSON_AddItemToArray(ups, u);
        }
        gw_value_clear(&rec);
    }
    gw_sp_payload_clear(&p);
    if (ev) {
        if (cJSON_GetArraySize(ups)) ev_send(s, n->group, n->node, device, ev);
        else cJSON_Delete(ev);
    }
    if (unknown) request_rebirth(s, n->group, n->node);
}

static void mark_stale(sp_hset *set) {
    for (size_t i = 0; set && i < set->n; i++) {
        gw_value *r = &set->v[i].rec;
        r->quality = GW_Q_UNCERTAIN;
        free(r->status_detail);
        r->status_detail = strdup(STALE);
        int64_t src = r->source_ts;
        gw_value_stamp(r);
        r->source_ts = src;
    }
}

static void on_ndeath(sp *s, const char *group, const char *node, const uint8_t *payload, size_t len) {
    sp_node *n = find_node(s, group, node, false);
    if (!n || !n->online) return;
    gw_sp_payload p;
    if (gw_sp_decode(payload, len, NULL, NULL, &p)) {
        for (size_t i = 0; i < p.n; i++)
            if (p.m[i].name && !strcmp(p.m[i].name, GW_SP_BDSEQ) && cJSON_IsNumber(p.m[i].value) && n->has_bd &&
                (int64_t)p.m[i].value->valuedouble != n->bd_seq) {
                gw_conn_log(s->x, GW_LOG_INFO, "ignoring NDEATH of %s/%s from an older session (bdSeq %lld != %lld)",
                            group, node, (long long)p.m[i].value->valuedouble, (long long)n->bd_seq);
                gw_sp_payload_clear(&p);
                return;
            }
        gw_sp_payload_clear(&p);
    }
    n->online = false;
    n->seq = -1;
    node_clear_buffer(n);
    mark_stale(&n->m);
    deliver_set(s, n, NULL, &n->m);
    for (size_t i = 0; i < n->ndev; i++) {
        n->dev[i].online = false;
        mark_stale(&n->dev[i].m);
        deliver_set(s, n, n->dev[i].name, &n->dev[i].m);
    }
    ev_death(s, n, NULL); /* an NDEATH also ends every device of the node */
}

static void on_ddeath(sp *s, sp_node *n, const char *device) {
    sp_hdevice *d = device ? node_device(n, device, false) : NULL;
    if (!d) return;
    d->online = false;
    mark_stale(&d->m);
    deliver_set(s, n, device, &d->m);
    ev_death(s, n, device);
}

static void process(sp *s, sp_node *n, const char *type, const char *device, const uint8_t *payload, size_t len) {
    if (!strcmp(type, "DBIRTH")) on_dbirth(s, n, device, payload, len);
    else if (!strcmp(type, "NDATA") || !strcmp(type, "DDATA")) on_data(s, n, device, payload, len);
    else if (!strcmp(type, "DDEATH")) on_ddeath(s, n, device);
}

static void drain(sp *s, sp_node *n) {
    while (n->seq >= 0 && n->buf[(n->seq + 1) % 256].used) {
        int nxt = (n->seq + 1) % 256;
        sp_slot sl = n->buf[nxt];
        memset(&n->buf[nxt], 0, sizeof n->buf[nxt]);
        n->nbuf--;
        process(s, n, sl.type, sl.device, sl.payload, sl.len);
        n->seq = nxt;
        slot_clear(&sl);
    }
    if (!n->nbuf && n->gap_timer) {
        gw_loop_cancel(s->io, n->gap_timer);
        n->gap_timer = 0;
    }
}

static void gap_timeout(void *arg) {
    sp_node *n = arg;
    sp *s = n->s;
    n->gap_timer = 0;
    if (!n->nbuf) return;
    gw_conn_log(s->x, GW_LOG_WARN, "seq gap from %s/%s not filled in time; requesting rebirth", n->group, n->node);
    request_rebirth(s, n->group, n->node);
    /* keep the data flowing: continue from the buffered messages in order */
    int base = n->seq >= 0 ? (n->seq + 1) % 256 : 0;
    for (int k = 0; k < 256; k++) {
        int i = (base + k) % 256;
        if (!n->buf[i].used) continue;
        sp_slot sl = n->buf[i];
        memset(&n->buf[i], 0, sizeof n->buf[i]);
        n->nbuf--;
        process(s, n, sl.type, sl.device, sl.payload, sl.len);
        n->seq = i;
        slot_clear(&sl);
    }
}

static void sequenced(sp *s, sp_node *n, const gw_sp_topic *t, const uint8_t *payload, size_t len, int seq) {
    int expected = n->seq >= 0 ? (n->seq + 1) % 256 : seq;
    if (seq == expected) {
        process(s, n, t->type, t->device, payload, len);
        n->seq = seq;
        drain(s, n);
        return;
    }
    sp_slot *sl = &n->buf[seq];
    if (sl->used) slot_clear(sl);
    else n->nbuf++;
    sl->used = true;
    snprintf(sl->type, sizeof sl->type, "%s", t->type);
    sl->device = t->device ? strdup(t->device) : NULL;
    sl->payload = malloc(len ? len : 1);
    if (len) memcpy(sl->payload, payload, len);
    sl->len = len;
    if (!n->gap_timer) n->gap_timer = gw_loop_timer(s->io, s->reorder_ms, 0, gap_timeout, n, NULL);
}

static void publish_state(sp *s, bool online, int64_t ts, bool wait) {
    char *topic = gw_sp_state_topic(s->host_id), *payload = gw_sp_state_payload(online, ts);
    gw_err err = {0};
    bool ok = wait ? gw_mqtt_publish_wait(s->host.cl, topic, payload, (int)strlen(payload), 1, true, STOP_WAIT_MS, &err)
                   : gw_mqtt_publish(s->host.cl, topic, payload, (int)strlen(payload), 1, true, NULL, &err);
    if (!ok) gw_conn_log(s->x, GW_LOG_WARN, "cannot publish STATE: %s", err.message);
    gw_err_clear(&err);
    free(topic);
    free(payload);
}

static bool group_wanted(sp *s, const char *group) {
    if (!s->groups.n) return true;
    for (size_t i = 0; i < s->groups.n; i++)
        if (!strcmp(s->groups.v[i], group)) return true;
    return false;
}

static void host_dispatch(sp *s, const char *topic, const uint8_t *payload, size_t len) {
    gw_sp_topic t;
    if (!gw_sp_parse_topic(topic, &t)) return;
    if (!strcmp(t.type, "STATE")) {
        if (!strcmp(t.host_id, s->host_id)) {
            char *txt = gw_bytes_str((const char *)payload, len);
            cJSON *doc = cJSON_Parse(txt);
            free(txt);
            if (doc && !cJSON_IsTrue(cJSON_GetObjectItem(doc, "online"))) publish_state(s, true, s->online_ts, false);
            cJSON_Delete(doc); /* someone overwrote our STATE: say online again */
        }
    } else if (!group_wanted(s, t.group) || !strcmp(t.type, "NCMD") || !strcmp(t.type, "DCMD")) {
        /* other groups; commands (ours or another host's) are not data */
    } else if (!strcmp(t.type, "NBIRTH")) {
        on_nbirth(s, t.group, t.node, payload, len);
    } else if (!strcmp(t.type, "NDEATH")) {
        on_ndeath(s, t.group, t.node, payload, len);
    } else {
        sp_node *n = find_node(s, t.group, t.node, false);
        if (!n || !n->online) {
            gw_conn_log(s->x, GW_LOG_INFO, "%s from %s/%s before NBIRTH", t.type, t.group, t.node);
            request_rebirth(s, t.group, t.node);
        } else {
            int seq = gw_sp_peek_seq(payload, len);
            if (seq < 0) gw_conn_log(s->x, GW_LOG_WARN, "undecodable payload on %s", topic);
            else sequenced(s, n, &t, payload, len, seq);
        }
    }
    gw_sp_topic_clear(&t);
}

/* ---------------------------------------------------------------- edge */

static void eset_clear(sp_eset *s) {
    for (size_t i = 0; i < s->n; i++) {
        free(s->v[i].name);
        free(s->v[i].owner);
        cJSON_Delete(s->v[i].properties);
        if (s->v[i].has_rec) gw_value_clear(&s->v[i].rec);
    }
    free(s->v);
    memset(s, 0, sizeof *s);
}

static sp_emetric *eset_find(sp_eset *s, const char *name) {
    for (size_t i = 0; s && name && i < s->n; i++)
        if (!strcmp(s->v[i].name, name)) return &s->v[i];
    return NULL;
}

static sp_emetric *eset_alias(sp_eset *s, uint64_t alias) {
    for (size_t i = 0; s && i < s->n; i++)
        if (s->v[i].alias == alias) return &s->v[i];
    return NULL;
}

static sp_edevice *edge_device(sp *s, const char *name) {
    for (size_t i = 0; name && i < s->ndevs; i++)
        if (!strcmp(s->devs[i].name, name)) return &s->devs[i];
    return NULL;
}

static sp_eset *edge_scope(sp *s, const char *device) {
    if (!device) return &s->node_metrics;
    sp_edevice *d = edge_device(s, device);
    return d ? &d->m : NULL;
}

/* Aliases are kept in the store, so they survive restarts. */
static uint64_t edge_alias(sp *s, const char *device, const char *name) {
    cJSON *store = gw_conn_store(s->x);
    cJSON *aliases = cJSON_GetObjectItem(store, "aliases");
    if (!cJSON_IsObject(aliases)) {
        cJSON_DeleteItemFromObject(store, "aliases");
        aliases = cJSON_AddObjectToObject(store, "aliases");
    }
    char *key = gw_printf("%s:%s", device ? device : "", name);
    const cJSON *a = cJSON_GetObjectItem(aliases, key);
    uint64_t alias;
    if (cJSON_IsNumber(a)) {
        alias = (uint64_t)a->valuedouble;
    } else {
        alias = (uint64_t)gw_json_num(store, "next_alias", 1);
        cJSON_AddNumberToObject(aliases, key, (double)alias);
        cJSON_DeleteItemFromObject(store, "next_alias");
        cJSON_AddNumberToObject(store, "next_alias", (double)(alias + 1));
        gw_conn_store_changed(s->x);
    }
    free(key);
    return alias;
}

static void emetric_out(sp_emetric *m, bool birth, gw_sp_out *o, cJSON **props_out) {
    cJSON *props = birth && m->properties ? cJSON_Duplicate(m->properties, true) : cJSON_CreateObject();
    gw_quality q = m->has_rec ? m->rec.quality : GW_Q_GOOD;
    if (q != GW_Q_GOOD) {
        cJSON_DeleteItemFromObject(props, "Quality");
        cJSON_AddNumberToObject(props, "Quality", gw_sp_quality_code(q));
    } else if (m->last_q != GW_Q_GOOD && !birth) {
        cJSON_AddNumberToObject(props, "Quality", gw_sp_quality_code(GW_Q_GOOD));
    }
    m->last_q = q;
    if (birth && !m->writable && !cJSON_GetObjectItem(props, "readOnly")) cJSON_AddTrueToObject(props, "readOnly");
    memset(o, 0, sizeof *o);
    o->name = birth ? m->name : NULL;
    o->datatype = m->datatype;
    o->value = m->has_rec ? m->rec.value : NULL;
    o->has_alias = true;
    o->alias = m->alias;
    o->ts = m->has_rec ? (m->rec.source_ts ? m->rec.source_ts : m->rec.server_ts) : 0;
    o->properties = props;
    o->without_type = !birth;
    *props_out = props;
}

static bool edge_publish(sp *s, const char *mt, const char *device, const gw_sp_out *m, size_t n, int seq,
                         gw_err *err) {
    if (!s->edge.cl) return gw_fail(err, GW_E_IO, 0, "not connected");
    char *why = NULL;
    size_t len = 0;
    uint8_t *payload = gw_sp_encode(m, n, seq, 0, &len, &why);
    if (!payload) {
        bool r = gw_fail(err, "invalid_value", 422, "%s", why);
        free(why);
        return r;
    }
    char *topic = gw_sp_topic_str(mt, s->group, s->node, device);
    gw_err e = {0};
    bool ok = gw_mqtt_publish(s->edge.cl, topic, payload, (int)len, 0, false, NULL, &e);
    if (!ok) gw_fail(err, GW_E_IO, 0, "cannot publish %s: %s", mt, e.message);
    gw_err_clear(&e);
    free(topic);
    free(payload);
    return ok;
}

static bool edge_publish_set(sp *s, const char *mt, const char *device, sp_emetric **ms, size_t n, bool birth,
                             const gw_sp_out *head, size_t nhead, int seq, gw_err *err) {
    gw_sp_out *o = calloc(nhead + n + 1, sizeof *o);
    cJSON **props = calloc(n + 1, sizeof *props);
    for (size_t i = 0; i < nhead; i++) o[i] = head[i];
    for (size_t i = 0; i < n; i++) emetric_out(ms[i], birth, &o[nhead + i], &props[i]);
    bool ok = edge_publish(s, mt, device, o, nhead + n, seq, err);
    for (size_t i = 0; i < n; i++) cJSON_Delete(props[i]);
    free(props);
    free(o);
    return ok;
}

static int next_seq(sp *s) {
    s->seq = (s->seq + 1) % 256;
    return s->seq;
}

static bool edge_dbirth(sp *s, sp_edevice *d, gw_err *err) {
    sp_emetric **ms = calloc(d->m.n + 1, sizeof *ms);
    for (size_t i = 0; i < d->m.n; i++) ms[i] = &d->m.v[i];
    bool ok = edge_publish_set(s, "DBIRTH", d->name, ms, d->m.n, true, NULL, 0, next_seq(s), err);
    free(ms);
    return ok;
}

static bool edge_ddeath(sp *s, const char *device, gw_err *err) {
    return edge_publish(s, "DDEATH", device, NULL, 0, next_seq(s), err);
}

/* NBIRTH with seq 0, then a DBIRTH for every live device. */
static bool birth_all(sp *s, gw_err *err) {
    if (!s->edge.cl || (s->primary && !s->primary_online)) return true;
    cJSON *bd = cJSON_CreateNumber((double)s->bd_seq), *f = cJSON_CreateFalse();
    gw_sp_out head[2] = {{.name = GW_SP_BDSEQ, .datatype = GW_SP_INT64, .value = bd},
                         {.name = GW_SP_REBIRTH, .datatype = GW_SP_BOOLEAN, .value = f}};
    sp_emetric **ms = calloc(s->node_metrics.n + 1, sizeof *ms);
    for (size_t i = 0; i < s->node_metrics.n; i++) ms[i] = &s->node_metrics.v[i];
    s->seq = 0;
    bool ok = edge_publish_set(s, "NBIRTH", NULL, ms, s->node_metrics.n, true, head, 2, 0, err);
    free(ms);
    cJSON_Delete(bd);
    cJSON_Delete(f);
    if (!ok) return false;
    s->born = true;
    s->births++;
    /* DBIRTHs in device name order */
    size_t *order = calloc(s->ndevs + 1, sizeof *order);
    for (size_t i = 0; i < s->ndevs; i++) order[i] = i;
    for (size_t i = 1; i < s->ndevs; i++)
        for (size_t j = i; j > 0 && strcmp(s->devs[order[j - 1]].name, s->devs[order[j]].name) > 0; j--) {
            size_t t = order[j];
            order[j] = order[j - 1];
            order[j - 1] = t;
        }
    for (size_t i = 0; ok && i < s->ndevs; i++)
        if (s->devs[order[i]].alive) ok = edge_dbirth(s, &s->devs[order[i]], err);
    free(order);
    return ok;
}

static void emetric_init(sp *s, sp_emetric *m, const char *device, const char *name, int datatype, const gw_value *v) {
    memset(m, 0, sizeof *m);
    m->name = strdup(name);
    m->datatype = datatype;
    m->alias = edge_alias(s, device, name);
    m->last_q = GW_Q_GOOD;
    if (v) {
        gw_value_copy(&m->rec, v);
        m->has_rec = true;
    }
}

/* A value for one of the gateway's own edge metrics; a new metric is born first
 * (node level: a full rebirth; device level: its DBIRTH). */
static bool publish_own(sp *s, const sp_addr *a, const gw_value *value, gw_err *err) {
    gw_value rec;
    gw_value_copy(&rec, value);
    if (!rec.server_ts) gw_value_stamp(&rec);
    sp_eset *scope = edge_scope(s, a->device);
    sp_emetric *em = eset_find(scope, a->metric);
    if (em) {
        gw_value_clear(&em->rec);
        em->rec = rec;
        em->has_rec = true;
        bool live = !a->device || edge_device(s, a->device)->alive;
        if (!s->born || !live) return true;
        return edge_publish_set(s, a->device ? "DDATA" : "NDATA", a->device, &em, 1, false, NULL, 0, next_seq(s), err);
    }
    bool lossy;
    int dt = gw_sp_type_for_tag(gw_infer_datatype(rec.value), &lossy);
    if (!a->device) {
        s->node_metrics.v = realloc(s->node_metrics.v, (s->node_metrics.n + 1) * sizeof *s->node_metrics.v);
        em = &s->node_metrics.v[s->node_metrics.n++];
        emetric_init(s, em, NULL, a->metric, dt, &rec);
        em->owner = strdup("api");
        gw_value_clear(&rec);
        return s->born ? birth_all(s, err) : true;
    }
    sp_edevice *d = edge_device(s, a->device);
    if (!d) {
        s->devs = realloc(s->devs, (s->ndevs + 1) * sizeof *s->devs);
        d = &s->devs[s->ndevs++];
        memset(d, 0, sizeof *d);
        d->name = strdup(a->device);
        d->alive = true;
    }
    d->m.v = realloc(d->m.v, (d->m.n + 1) * sizeof *d->m.v);
    emetric_init(s, &d->m.v[d->m.n++], a->device, a->metric, dt, &rec);
    gw_value_clear(&rec);
    if (!s->born || !d->alive) return true;
    return edge_dbirth(s, d, err);
}

static void edge_on_command(sp *s, const char *device, const uint8_t *payload, size_t len) {
    sp_eset *scope = edge_scope(s, device);
    if (!scope) return;
    /* the datatype of metrics sent without one (by alias, or by name) */
    sp_hset types = {0};
    types.v = calloc(scope->n + 2, sizeof *types.v);
    for (size_t i = 0; i < scope->n; i++)
        types.v[types.n++] = (sp_hmetric){.name = scope->v[i].name, .datatype = scope->v[i].datatype,
                                          .has_alias = true, .alias = scope->v[i].alias};
    if (!device) types.v[types.n++] = (sp_hmetric){.name = GW_SP_REBIRTH, .datatype = GW_SP_BOOLEAN};
    gw_sp_payload p;
    bool ok = gw_sp_decode(payload, len, lookup_type, &types, &p);
    free(types.v);
    if (!ok) return;
    for (size_t i = 0; i < p.n; i++) {
        gw_sp_metric *mv = &p.m[i];
        if (!device && mv->name && !strcmp(mv->name, GW_SP_REBIRTH)) {
            if (cJSON_IsTrue(mv->value)) {
                gw_conn_log(s->x, GW_LOG_INFO, "rebirth requested");
                gw_err err = {0};
                if (!birth_all(s, &err)) gw_conn_log(s->x, GW_LOG_WARN, "rebirth failed: %s", err.message);
                gw_err_clear(&err);
            }
            continue;
        }
        sp_emetric *em = mv->name ? eset_find(scope, mv->name) : mv->has_alias ? eset_alias(scope, mv->alias) : NULL;
        if (!em) {
            if (mv->name) gw_conn_log(s->x, GW_LOG_WARN, "command for unknown metric %s/%s", device ? device : "", mv->name);
            else gw_conn_log(s->x, GW_LOG_WARN, "command for unknown alias %llu", (unsigned long long)mv->alias);
            continue;
        }
        gw_value v;
        gw_value_init(&v, cJSON_IsNull(mv->value) ? NULL : cJSON_Duplicate(mv->value, true), GW_Q_GOOD);
        gw_value_stamp(&v);
        deliver_to(s, true, s->group, s->node, device, em->name, &v);
        gw_value_clear(&v);
    }
    gw_sp_payload_clear(&p);
}

static bool edge_connect(sp *s, gw_err *err);
static void edge_disconnect(sp *s, bool announce);

static void edge_on_primary_state(sp *s, const uint8_t *payload, size_t len) {
    char *txt = gw_bytes_str((const char *)payload, len);
    cJSON *doc = cJSON_Parse(txt);
    free(txt);
    if (!cJSON_IsObject(doc)) {
        cJSON_Delete(doc);
        return;
    }
    double tsd = gw_json_num(doc, "timestamp", 0);
    int64_t ts = gw_ts_ok(tsd) ? (int64_t)tsd : 0;
    bool online = cJSON_IsTrue(cJSON_GetObjectItem(doc, "online"));
    cJSON_Delete(doc);
    if (ts < s->primary_ts) return; /* older than what we have seen */
    s->primary_ts = ts;
    gw_err err = {0};
    if (online && !s->primary_online) {
        s->primary_online = true;
        gw_conn_degraded(s->x, NULL);
        if (!birth_all(s, &err)) gw_conn_lost(s->x, "%s", err.message);
    } else if (!online && s->primary_online) {
        s->primary_online = false;
        if (s->born) {
            gw_conn_log(s->x, GW_LOG_INFO, "primary host %s went offline; NDEATH and reconnect", s->primary);
            edge_disconnect(s, true);
            if (!edge_connect(s, &err)) gw_conn_lost(s->x, "%s", err.message);
        }
        char *why = gw_printf("waiting for primary host '%s'", s->primary);
        gw_conn_degraded(s->x, why);
        free(why);
    }
    gw_err_clear(&err);
}

static void edge_dispatch(sp *s, const char *topic, const uint8_t *payload, size_t len) {
    gw_sp_topic t;
    if (!gw_sp_parse_topic(topic, &t)) return;
    if (!strcmp(t.type, "STATE")) {
        if (s->primary && !strcmp(t.host_id, s->primary)) edge_on_primary_state(s, payload, len);
    } else if ((!strcmp(t.type, "NCMD") || !strcmp(t.type, "DCMD")) && !strcmp(t.group, s->group) &&
               !strcmp(t.node, s->node)) {
        edge_on_command(s, t.device, payload, len);
    }
    gw_sp_topic_clear(&t);
}

/* ---------------------------------------------------------------- MQTT -> I/O thread */

typedef struct {
    sp *s;
    bool host;
    unsigned gen;
    char *topic;
    uint8_t *payload;
    size_t len;
} sp_msg;

typedef struct {
    sp *s;
    bool host;
    unsigned gen;
} sp_cbctx;

static void run_msg(void *arg) {
    sp_msg *m = arg;
    sp *s = m->s;
    if (!s->dead) {
        sp_session *ss = m->host ? &s->host : &s->edge;
        if (ss->cl && ss->gen == m->gen) (m->host ? host_dispatch : edge_dispatch)(s, m->topic, m->payload, m->len);
    }
    free(m->topic);
    free(m->payload);
    free(m);
}

static void on_message(void *ctx, const char *topic, const void *payload, int len, bool retain,
                       const gw_mqtt_props *props) {
    sp_cbctx *c = ctx;
    sp_msg *m = calloc(1, sizeof *m);
    m->s = c->s;
    m->host = c->host;
    m->gen = c->gen;
    m->topic = strdup(topic);
    m->len = len > 0 ? (size_t)len : 0;
    m->payload = malloc(m->len ? m->len : 1);
    if (m->len) memcpy(m->payload, payload, m->len);
    gw_loop_post(c->s->io, run_msg, m);
}

static void on_lost(void *ctx, const char *reason) {
    sp_cbctx *c = ctx;
    gw_conn_lost(c->s->x, "%s session: %s", c->host ? "host" : "edge", reason);
}

/* The callback contexts live as long as the instance (one per connect). */
typedef struct cbnode {
    sp_cbctx c;
    struct cbnode *next;
} cbnode;

static sp_cbctx *new_cbctx(sp *s, bool host, unsigned gen, cbnode **list) {
    cbnode *n = calloc(1, sizeof *n);
    n->c = (sp_cbctx){s, host, gen};
    n->next = *list;
    *list = n;
    return &n->c;
}

typedef struct {
    sp s;
    cbnode *ctxs;
} sp_box;

static const char *client_id_of(sp *s, const char *suffix, char **owned) {
    const char *cid = gw_json_str(s->config, "client_id", NULL);
    if (cid) return cid;
    *owned = gw_printf("opcua-hub-%s-%s", gw_conn_ctx_id(s->x), suffix);
    return *owned;
}

static bool v5_of(sp *s) { return gw_str_eq(gw_json_str(s->config, "protocol_version", "3.1.1"), "5"); }

static uint8_t *ndeath_payload(sp *s, size_t *len) {
    cJSON *bd = cJSON_CreateNumber((double)s->bd_seq);
    gw_sp_out m = {.name = GW_SP_BDSEQ, .datatype = GW_SP_INT64, .value = bd};
    char *why = NULL;
    uint8_t *p = gw_sp_encode(&m, 1, -1, 0, len, &why);
    free(why);
    cJSON_Delete(bd);
    return p;
}

static bool edge_connect(sp *s, gw_err *err) {
    sp_box *box = (sp_box *)s;
    cJSON *store = gw_conn_store(s->x);
    s->bd_seq = ((int64_t)gw_json_num(store, "bdSeq", -1) + 1) % 256;
    cJSON_DeleteItemFromObject(store, "bdSeq");
    cJSON_AddNumberToObject(store, "bdSeq", (double)s->bd_seq);
    gw_conn_store_changed(s->x);
    s->primary_online = false;
    size_t wlen = 0;
    uint8_t *wp = ndeath_payload(s, &wlen);
    char *wtopic = gw_sp_topic_str("NDEATH", s->group, s->node, NULL);
    gw_mqtt_will will = {.topic = wtopic, .payload = (const char *)wp, .len = (int)wlen, .qos = 1, .retain = false};
    char *owned = NULL;
    const char *cid = client_id_of(s, "edge", &owned);
    unsigned gen = s->edge.gen + 1;
    s->edge.cl = gw_mqtt_open(s->config, cid, v5_of(s), true, &will, on_message, on_lost,
                              new_cbctx(s, false, gen, &box->ctxs), err);
    s->edge.gen = gen;
    free(owned);
    free(wtopic);
    free(wp);
    if (!s->edge.cl) return false;
    char *ncmd = gw_sp_topic_str("NCMD", s->group, s->node, NULL), *dcmd = gw_sp_topic_str("DCMD", s->group, s->node, "+");
    char *state = s->primary ? gw_sp_state_topic(s->primary) : NULL;
    bool ok = gw_mqtt_subscribe(s->edge.cl, ncmd, 1, err) && gw_mqtt_subscribe(s->edge.cl, dcmd, 1, err) &&
              (!state || gw_mqtt_subscribe(s->edge.cl, state, 1, err));
    free(ncmd);
    free(dcmd);
    free(state);
    if (!ok) {
        gw_mqtt_close(s->edge.cl);
        s->edge.cl = NULL;
        return false;
    }
    if (s->primary) {
        char *why = gw_printf("waiting for primary host '%s'", s->primary);
        gw_conn_degraded(s->x, why);
        free(why);
        return true;
    }
    return birth_all(s, err);
}

static void edge_disconnect(sp *s, bool announce) {
    s->born = false;
    if (!s->edge.cl) return;
    if (announce) { /* a clean disconnect does not fire the will */
        size_t len = 0;
        uint8_t *p = ndeath_payload(s, &len);
        char *topic = gw_sp_topic_str("NDEATH", s->group, s->node, NULL);
        gw_err err = {0};
        if (!gw_mqtt_publish_wait(s->edge.cl, topic, p, (int)len, 1, false, STOP_WAIT_MS, &err))
            gw_conn_log(s->x, GW_LOG_WARN, "cannot publish NDEATH: %s", err.message);
        gw_err_clear(&err);
        free(topic);
        free(p);
    }
    gw_mqtt_close(s->edge.cl);
    s->edge.cl = NULL;
}

static bool host_connect(sp *s, gw_err *err) {
    sp_box *box = (sp_box *)s;
    s->online_ts = gw_now_ms();
    char *wtopic = gw_sp_state_topic(s->host_id), *wpayload = gw_sp_state_payload(false, s->online_ts);
    gw_mqtt_will will = {.topic = wtopic, .payload = wpayload, .len = (int)strlen(wpayload), .qos = 1, .retain = true};
    char *owned = NULL;
    const char *cid = client_id_of(s, "host", &owned);
    unsigned gen = s->host.gen + 1;
    s->host.cl = gw_mqtt_open(s->config, cid, v5_of(s), true, &will, on_message, on_lost,
                              new_cbctx(s, true, gen, &box->ctxs), err);
    s->host.gen = gen;
    free(owned);
    free(wpayload);
    if (!s->host.cl) {
        free(wtopic);
        return false;
    }
    bool ok = true;
    if (!s->groups.n) {
        ok = gw_mqtt_subscribe(s->host.cl, GW_SP_NAMESPACE "/+/#", 1, err);
    } else {
        for (size_t i = 0; ok && i < s->groups.n; i++) {
            char *f = gw_printf("%s/%s/#", GW_SP_NAMESPACE, s->groups.v[i]);
            ok = gw_mqtt_subscribe(s->host.cl, f, 1, err);
            free(f);
        }
    }
    ok = ok && gw_mqtt_subscribe(s->host.cl, wtopic, 1, err);
    free(wtopic);
    if (ok) publish_state(s, true, s->online_ts, false);
    if (!ok) {
        char *msg = gw_printf("host session setup failed: %s", err ? err->message : "");
        if (err) {
            gw_err_clear(err);
            gw_fail(err, GW_E_IO, 0, "%s", msg);
        }
        free(msg);
        gw_mqtt_close(s->host.cl);
        s->host.cl = NULL;
    }
    return ok;
}

static void host_disconnect(sp *s) {
    if (!s->host.cl) return;
    publish_state(s, false, 0, true); /* a clean disconnect does not fire the will */
    gw_mqtt_close(s->host.cl);
    s->host.cl = NULL;
}

/* ---------------------------------------------------------------- config */

static void add_err(cJSON *errs, const char *pointer, const char *fmt, const char *arg) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer);
    char *msg = gw_printf(fmt, arg);
    cJSON_AddStringToObject(e, "message", msg);
    free(msg);
    cJSON_AddItemToArray(errs, e);
}

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = gw_mqtt_check_broker_config(config);
    const char *role = gw_json_str(config, "role", "");
    bool host = !strcmp(role, "host") || !strcmp(role, "both"), edge = !strcmp(role, "edge") || !strcmp(role, "both");
    const char *need[3];
    size_t nneed = 0;
    if (host) need[nneed++] = "host_id";
    if (edge) need[nneed++] = "group_id", need[nneed++] = "edge_node_id";
    for (size_t i = 0; i < nneed; i++) {
        const char *v = gw_json_str(config, need[i], NULL);
        if (!v || !*v) {
            char *p = gw_printf("/%s", need[i]);
            add_err(errs, p, "required for role '%s'", role);
            free(p);
        }
    }
    static const char *ids[] = {"host_id", "group_id", "edge_node_id", "primary_host_id"};
    for (size_t i = 0; i < 4; i++) {
        const char *v = gw_json_str(config, ids[i], NULL);
        const char *why = v && *v ? gw_sp_check_id(v) : NULL;
        if (why) {
            char *p = gw_printf("/%s", ids[i]);
            add_err(errs, p, "%s", why);
            free(p);
        }
    }
    int i = 0;
    const cJSON *g;
    cJSON_ArrayForEach(g, cJSON_GetObjectItem(config, "groups")) {
        const char *why = cJSON_IsString(g) ? gw_sp_check_id(g->valuestring) : "must be a string";
        if (why) {
            char *p = gw_printf("/groups/%d", i);
            add_err(errs, p, "%s", why);
            free(p);
        }
        i++;
    }
    if (!strcmp(role, "both") && cJSON_GetObjectItem(config, "client_id"))
        add_err(errs, "/client_id", "%s", "role 'both' uses two sessions; leave client_id unset");
    return errs;
}

static unsigned caps(const cJSON *config) {
    unsigned c = GW_CAP_SUBSCRIBE | GW_CAP_WRITE | GW_CAP_BROWSE | GW_CAP_READ;
    const char *role = gw_json_str(config, "role", "");
    if (!strcmp(role, "edge") || !strcmp(role, "both")) c |= GW_CAP_PUBLISH;
    return c;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    sp_addr a;
    const char *why;
    if (!addr_parse(address, &a, &why)) return gw_invalid_address(err, address, "%s", why);
    const char *ids[3] = {a.group, a.node, a.device};
    bool ok = true;
    for (int i = 0; ok && i < 3; i++) {
        if (!ids[i] || (!strcmp(ids[i], "+") && role == GW_ADDR_SOURCE)) continue;
        if ((why = gw_sp_check_id(ids[i]))) ok = gw_invalid_address(err, address, "id '%s' %s", ids[i], why);
    }
    if (ok && role == GW_ADDR_TARGET && addr_wild(&a))
        ok = gw_invalid_address(err, address, "wildcards are only allowed in source addresses");
    addr_clear(&a);
    return ok;
}

static bool has_wildcards(const cJSON *config, const char *address) {
    sp_addr a;
    const char *why;
    if (!addr_parse(address, &a, &why)) return false;
    bool w = addr_wild(&a);
    addr_clear(&a);
    return w;
}

static bool matches(const cJSON *config, const char *pattern, const char *address) {
    sp_addr p, a;
    const char *why;
    if (!addr_parse(pattern, &p, &why)) return false;
    bool m = false;
    if (addr_parse(address, &a, &why)) {
        m = addr_match(&p, a.group, a.node, a.device, a.metric);
        addr_clear(&a);
    }
    addr_clear(&p);
    return m;
}

static void push_levels(gw_strv *out, const char *s) {
    gw_strv lv = gw_split(s, '/', false);
    for (size_t i = 0; i < lv.n; i++) gw_strv_push(out, lv.v[i]);
    gw_strv_free(&lv);
}

static gw_strv wildcard_parts(const cJSON *config, const char *pattern, const char *address) {
    gw_strv out = {0};
    sp_addr p, a;
    const char *why;
    if (!addr_parse(pattern, &p, &why)) return out;
    if (!addr_parse(address, &a, &why)) {
        addr_clear(&p);
        return out;
    }
    if (addr_wild(&p) && addr_match(&p, a.group, a.node, a.device, a.metric)) {
        if (!strcmp(p.group, "+")) gw_strv_push(&out, a.group);
        if (!strcmp(p.node, "+")) gw_strv_push(&out, a.node);
        if (p.device && !strcmp(p.device, "+")) gw_strv_push(&out, a.device);
        if (!strcmp(p.metric, "#")) push_levels(&out, a.metric);
        else if (gw_ends_with(p.metric, "/#")) push_levels(&out, a.metric + strlen(p.metric) - 1);
    }
    addr_clear(&p);
    addr_clear(&a);
    return out;
}

/* ---------------------------------------------------------------- lifecycle */

static void instance_free(void *arg) {
    sp_box *box = arg;
    sp *s = &box->s;
    for (size_t i = 0; i < s->nnodes; i++) node_free(s->nodes[i]);
    free(s->nodes);
    eset_clear(&s->node_metrics);
    for (size_t i = 0; i < s->ndevs; i++) {
        free(s->devs[i].name);
        eset_clear(&s->devs[i].m);
    }
    free(s->devs);
    for (size_t i = 0; i < s->nsubs; i++) addr_clear(&s->subs[i].pattern);
    free(s->subs);
    gw_strv_free(&s->groups);
    free(s->host_id);
    free(s->quality_prop);
    free(s->group);
    free(s->node);
    free(s->primary);
    cJSON_Delete(s->config);
    while (box->ctxs) {
        cbnode *n = box->ctxs;
        box->ctxs = n->next;
        free(n);
    }
    free(box);
}

static void stop(void *d) {
    sp *s = d;
    edge_disconnect(s, true);
    host_disconnect(s); /* both join their network threads: no callbacks after this */
    for (size_t i = 0; i < s->nnodes; i++) node_clear_buffer(s->nodes[i]);
    s->dead = true;
    gw_loop_post(s->io, instance_free, s); /* behind every message already posted */
}

static char *dup_or_null(const char *v) { return v && *v ? strdup(v) : NULL; }

static void *start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    sp_box *box = calloc(1, sizeof *box);
    sp *s = &box->s;
    s->x = x;
    static atomic_ullong instances;
    s->instance = atomic_fetch_add(&instances, 1) + 1;
    s->io = gw_conn_ctx_loop(x);
    s->config = cJSON_Duplicate(config, true);
    const char *role = gw_json_str(config, "role", "");
    s->host_role = !strcmp(role, "host") || !strcmp(role, "both");
    s->edge_role = !strcmp(role, "edge") || !strcmp(role, "both");
    s->host_id = dup_or_null(gw_json_str(config, "host_id", NULL));
    const cJSON *g;
    cJSON_ArrayForEach(g, cJSON_GetObjectItem(config, "groups")) if (cJSON_IsString(g))
        gw_strv_push(&s->groups, g->valuestring);
    s->reorder_ms = (int)gw_json_num(config, "reorder_timeout_ms", 2000);
    s->rebirth_ms = (int)gw_json_num(config, "rebirth_min_interval_ms", 5000);
    s->quality_prop = strdup(gw_json_str(config, "quality_property", "Quality"));
    s->group = dup_or_null(gw_json_str(config, "group_id", NULL));
    s->node = dup_or_null(gw_json_str(config, "edge_node_id", NULL));
    s->primary = dup_or_null(gw_json_str(config, "primary_host_id", NULL));
    bool ok = (!s->host_role || host_connect(s, err)) && (!s->edge_role || edge_connect(s, err));
    if (!ok) {
        edge_disconnect(s, false);
        host_disconnect(s);
        s->dead = true;
        gw_loop_post(s->io, instance_free, s);
        return NULL;
    }
    return s;
}

/* ---------------------------------------------------------------- operations */

static bool is_own(sp *s, const sp_addr *a) {
    return s->edge_role && !strcmp(a->group, s->group) && !strcmp(a->node, s->node);
}

static bool subscribe(void *d, uint64_t key, const char *address, const cJSON *options, gw_err *err) {
    sp *s = d;
    sp_addr a;
    const char *why;
    if (!addr_parse(address, &a, &why)) return gw_invalid_address(err, address, "%s", why);
    s->subs = realloc(s->subs, (s->nsubs + 1) * sizeof *s->subs);
    const char *fmt = gw_json_str(options, "format", NULL);
    bool events = gw_str_eq(fmt, "events"), commands = gw_str_eq(fmt, "commands");
    s->subs[s->nsubs++] = (sp_sub){key, a, events, commands};
    if (commands) {
        if (!s->edge_role) {
            addr_clear(&s->subs[--s->nsubs].pattern);
            return gw_fail(err, "invalid_options", 422, "commands need a sparkplug connector with role edge or both");
        }
        return true;
    }
    if (events) {
        if (!s->host_role) {
            addr_clear(&s->subs[--s->nsubs].pattern);
            return gw_fail(err, "invalid_options", 422, "events need a sparkplug connector with role host or both");
        }
        ev_replay(s, key, &a);
        return true;
    }
    /* deliver what is already known, like a retained message */
    for (size_t i = 0; i < s->nnodes; i++) {
        sp_node *n = s->nodes[i];
        for (size_t j = 0; j < n->m.n; j++)
            if (addr_match(&a, n->group, n->node, NULL, n->m.v[j].name)) {
                char *addr = addr_str(n->group, n->node, NULL, n->m.v[j].name);
                gw_value v;
                gw_value_copy(&v, &n->m.v[j].rec);
                gw_conn_deliver(s->x, key, addr, &v);
                free(addr);
            }
        for (size_t k = 0; k < n->ndev; k++)
            for (size_t j = 0; j < n->dev[k].m.n; j++)
                if (addr_match(&a, n->group, n->node, n->dev[k].name, n->dev[k].m.v[j].name)) {
                    char *addr = addr_str(n->group, n->node, n->dev[k].name, n->dev[k].m.v[j].name);
                    gw_value v;
                    gw_value_copy(&v, &n->dev[k].m.v[j].rec);
                    gw_conn_deliver(s->x, key, addr, &v);
                    free(addr);
                }
    }
    return true;
}

static void unsubscribe(void *d, uint64_t key) {
    sp *s = d;
    for (size_t i = 0; i < s->nsubs; i++)
        if (s->subs[i].key == key) {
            addr_clear(&s->subs[i].pattern);
            s->subs[i] = s->subs[--s->nsubs];
            return;
        }
}

static bool read_values(void *d, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    sp *s = d;
    for (size_t i = 0; i < n; i++) {
        sp_addr a;
        const char *why;
        if (!addr_parse(addresses[i], &a, &why)) return gw_invalid_address(err, addresses[i], "%s", why);
        const gw_value *rec = NULL;
        if (is_own(s, &a)) {
            sp_emetric *em = eset_find(edge_scope(s, a.device), a.metric);
            if (em && em->has_rec) rec = &em->rec;
        } else if (s->host_role) {
            sp_node *nd = find_node(s, a.group, a.node, false);
            sp_hmetric *hm = nd ? hset_find(node_scope(nd, a.device), a.metric) : NULL;
            if (hm) rec = &hm->rec;
        }
        gw_value_clear(&out[i]);
        if (rec) {
            gw_value_copy(&out[i], rec);
        } else {
            gw_value_init(&out[i], NULL, GW_Q_BAD);
            out[i].status_detail = strdup("BadNodeIdUnknown");
        }
        addr_clear(&a);
    }
    return true;
}

static bool truthy_json(const cJSON *v) {
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v);
    if (cJSON_IsNumber(v)) return v->valuedouble != 0;
    if (cJSON_IsString(v)) return *v->valuestring != 0;
    return false;
}

static bool host_command(sp *s, const sp_addr *a, const cJSON *value, gw_err *err) {
    const char *dev = a->device;
    if (!dev && !strcmp(a->metric, GW_SP_REBIRTH)) {
        cJSON *b = cJSON_CreateBool(truthy_json(value));
        gw_sp_out m = {.name = GW_SP_REBIRTH, .datatype = GW_SP_BOOLEAN, .value = b};
        bool ok = host_send(s, a->group, a->node, NULL, &m, 1, 0, err);
        cJSON_Delete(b);
        return ok;
    }
    sp_node *n = find_node(s, a->group, a->node, false);
    if (!n || !n->online) return gw_fail(err, "target_offline", 503, "edge node %s/%s is offline", a->group, a->node);
    if (dev) {
        sp_hdevice *d = node_device(n, dev, false);
        if (!d || !d->online)
            return gw_fail(err, "target_offline", 503, "device %s/%s/%s is offline", a->group, a->node, dev);
    }
    sp_hmetric *hm = hset_find(node_scope(n, dev), a->metric);
    if (!hm)
        return gw_fail(err, "unknown_metric", 404, "metric '%s' is not in the BIRTH of %s/%s%s%s", a->metric, a->group,
                       a->node, dev ? "/" : "", dev ? dev : "");
    gw_sp_out m = {.name = hm->name, .datatype = hm->datatype, .value = value, .has_alias = hm->has_alias,
                   .alias = hm->alias};
    /* QoS 1 so the write waits for the broker's acknowledgement */
    return host_send(s, a->group, a->node, dev, &m, 1, 1, err);
}

static bool write_value(void *d, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    sp *s = d;
    sp_addr a;
    const char *why;
    if (!addr_parse(address, &a, &why)) return gw_invalid_address(err, address, "%s", why);
    bool ok;
    if (is_own(s, &a)) ok = publish_own(s, &a, v, err);
    else if (!s->host_role)
        ok = gw_fail(err, GW_E_IO, 0, "'%s' is not this edge node and the connector has no host role", address);
    else ok = host_command(s, &a, v->value, err);
    addr_clear(&a);
    return ok;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static cJSON *browse(void *d, const char *node, gw_err *err) {
    sp *s = d;
    cJSON *items = cJSON_CreateArray();
    if (!s->host_role) return items;
    if (!node || !*node) {
        char **gs = calloc(s->nnodes + 1, sizeof *gs);
        size_t ng = 0;
        for (size_t i = 0; i < s->nnodes; i++) {
            bool seen = false;
            for (size_t j = 0; j < ng && !seen; j++) seen = !strcmp(gs[j], s->nodes[i]->group);
            if (!seen) gs[ng++] = s->nodes[i]->group;
        }
        qsort(gs, ng, sizeof *gs, cmp_str);
        for (size_t i = 0; i < ng; i++) cJSON_AddItemToArray(items, gw_browse_item(gs[i], gs[i], NULL, "Group", NULL, true));
        free(gs);
        return items;
    }
    gw_strv parts = gw_split(node, '/', false);
    if (parts.n == 1) {
        char **ns = calloc(s->nnodes + 1, sizeof *ns);
        size_t nn = 0;
        for (size_t i = 0; i < s->nnodes; i++)
            if (!strcmp(s->nodes[i]->group, parts.v[0])) ns[nn++] = s->nodes[i]->node;
        qsort(ns, nn, sizeof *ns, cmp_str);
        for (size_t i = 0; i < nn; i++) {
            sp_node *n = find_node(s, parts.v[0], ns[i], false);
            char *addr = gw_printf("%s/%s", n->group, n->node);
            cJSON *it = gw_browse_item(addr, n->node, NULL, "EdgeNode", NULL, true);
            cJSON_AddBoolToObject(it, "online", n->online);
            cJSON_AddItemToArray(items, it);
            free(addr);
        }
        free(ns);
    } else if (parts.n == 2 || parts.n == 3) {
        sp_node *n = find_node(s, parts.v[0], parts.v[1], false);
        const char *device = parts.n == 3 ? parts.v[2] : NULL;
        if (n && !device) {
            char **ds = calloc(n->ndev + 1, sizeof *ds);
            for (size_t i = 0; i < n->ndev; i++) ds[i] = n->dev[i].name;
            qsort(ds, n->ndev, sizeof *ds, cmp_str);
            for (size_t i = 0; i < n->ndev; i++) {
                sp_hdevice *dv = node_device(n, ds[i], false);
                char *addr = gw_printf("%s/%s/%s", n->group, n->node, dv->name);
                cJSON *it = gw_browse_item(addr, dv->name, NULL, "Device", NULL, true);
                cJSON_AddBoolToObject(it, "online", dv->online);
                cJSON_AddItemToArray(items, it);
                free(addr);
            }
            free(ds);
        }
        sp_hset *set = n ? node_scope(n, device) : NULL;
        if (set) {
            char **ms = calloc(set->n + 1, sizeof *ms);
            for (size_t i = 0; i < set->n; i++) ms[i] = set->v[i].name;
            qsort(ms, set->n, sizeof *ms, cmp_str);
            for (size_t i = 0; i < set->n; i++) {
                sp_hmetric *hm = hset_find(set, ms[i]);
                char *addr = addr_str(n->group, n->node, device, hm->name);
                const char *tdt = gw_sp_tag_datatype(hm->datatype);
                cJSON *it = gw_browse_item(addr, hm->name, NULL, "Metric", tdt ? tdt : gw_sp_type_name(hm->datatype),
                                           false);
                cJSON_AddStringToObject(it, "sparkplug_type", gw_sp_type_name(hm->datatype));
                if (hm->has_alias) cJSON_AddNumberToObject(it, "alias", (double)hm->alias);
                else cJSON_AddNullToObject(it, "alias");
                cJSON_AddItemToObject(it, "properties", cJSON_Duplicate(hm->properties, true));
                cJSON_AddItemToArray(items, it);
                free(addr);
            }
            free(ms);
        }
    }
    gw_strv_free(&parts);
    return items;
}

/* ---------------------------------------------------------------- edge control (bridges) */

/* opcua-to-sparkplug drives the edge node through these actions (gw_conn_kind.control):
 *   status                                  -> {born, instance}
 *   define_device {device, metrics, alive?} -> DBIRTH when born and alive
 *   remove_device {device}                  -> DDEATH when born and alive
 *   set_device_alive {device, alive}        -> DBIRTH / DDEATH
 *   set_node_metrics {owner, metrics}       -> the owner's node metrics; a full rebirth when born
 *   update {device, values: [{name, record}]} -> DATA when born and alive; {sent}
 * A metric is {name, datatype (Sparkplug type name), record?, properties?, writable?};
 * without a record it keeps the value it had. */

static bool emetrics_from(sp *s, const char *device, const cJSON *list, sp_eset *old, const char *owner, sp_eset *out,
                          gw_err *err) {
    memset(out, 0, sizeof *out);
    const cJSON *m;
    cJSON_ArrayForEach(m, list) {
        const char *name = gw_json_str(m, "name", NULL);
        int dt = gw_sp_type_code(gw_json_str(m, "datatype", ""));
        if (!name || !*name || dt < 0 || gw_sp_unsupported(dt)) {
            eset_clear(out);
            return gw_fail(err, "invalid_value", 422, "metric %s: needs a name and a supported datatype",
                           name ? name : "?");
        }
        if (eset_find(out, name)) continue;
        gw_value rec;
        bool has = false;
        const cJSON *r = cJSON_GetObjectItem(m, "record");
        if (r && !cJSON_IsNull(r)) {
            has = gw_value_from_record(r, &rec);
        } else if (old) {
            sp_emetric *o = eset_find(old, name);
            if (o && o->has_rec) {
                gw_value_copy(&rec, &o->rec);
                has = true;
            }
        }
        out->v = realloc(out->v, (out->n + 1) * sizeof *out->v);
        sp_emetric *em = &out->v[out->n++];
        emetric_init(s, em, device, name, dt, has ? &rec : NULL);
        if (has) gw_value_clear(&rec);
        const cJSON *props = cJSON_GetObjectItem(m, "properties");
        em->properties = cJSON_IsObject(props) && props->child ? cJSON_Duplicate(props, true) : NULL;
        em->writable = gw_json_bool(m, "writable", false);
        if (owner) em->owner = strdup(owner);
    }
    return true;
}

static cJSON *ok_result(sp *s) {
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "born", s->born);
    return r;
}

static cJSON *control(void *d, const char *action, const cJSON *args, gw_err *err) {
    sp *s = d;
    if (!s->edge_role) {
        gw_fail(err, "invalid_options", 409, "the connector has no edge role");
        return NULL;
    }
    const char *dev = gw_json_str(args, "device", NULL);
    if (!strcmp(action, "status")) {
        cJSON *r = ok_result(s);
        char id[32];
        snprintf(id, sizeof id, "%llu", s->instance);
        cJSON_AddStringToObject(r, "instance", id);
        return r;
    }
    if (!strcmp(action, "define_device")) {
        if (!dev || gw_sp_check_id(dev)) {
            gw_fail(err, "invalid_value", 422, "invalid device id");
            return NULL;
        }
        sp_edevice *dv = edge_device(s, dev);
        sp_eset fresh;
        if (!emetrics_from(s, dev, cJSON_GetObjectItem(args, "metrics"), dv ? &dv->m : NULL, NULL, &fresh, err))
            return NULL;
        if (!dv) {
            s->devs = realloc(s->devs, (s->ndevs + 1) * sizeof *s->devs);
            dv = &s->devs[s->ndevs++];
            memset(dv, 0, sizeof *dv);
            dv->name = strdup(dev);
            dv->alive = true;
        }
        eset_clear(&dv->m);
        dv->m = fresh;
        if (cJSON_IsBool(cJSON_GetObjectItem(args, "alive"))) dv->alive = gw_json_bool(args, "alive", true);
        if (s->born && dv->alive && !edge_dbirth(s, dv, err)) return NULL;
        return ok_result(s);
    }
    if (!strcmp(action, "remove_device")) {
        for (size_t i = 0; dev && i < s->ndevs; i++)
            if (!strcmp(s->devs[i].name, dev)) {
                bool ok = !(s->born && s->devs[i].alive) || edge_ddeath(s, dev, err);
                free(s->devs[i].name);
                eset_clear(&s->devs[i].m);
                s->devs[i] = s->devs[--s->ndevs];
                if (!ok) return NULL;
                break;
            }
        return ok_result(s);
    }
    if (!strcmp(action, "set_device_alive")) {
        sp_edevice *dv = edge_device(s, dev);
        if (!dv) {
            gw_fail(err, "not_found", 404, "no device %s", dev ? dev : "");
            return NULL;
        }
        bool alive = gw_json_bool(args, "alive", true);
        if (dv->alive == alive) return ok_result(s);
        dv->alive = alive;
        if (s->born && !(alive ? edge_dbirth(s, dv, err) : edge_ddeath(s, dev, err))) return NULL;
        return ok_result(s);
    }
    if (!strcmp(action, "set_node_metrics")) {
        const char *owner = gw_json_str(args, "owner", "");
        sp_eset fresh;
        if (!emetrics_from(s, NULL, cJSON_GetObjectItem(args, "metrics"), &s->node_metrics, owner, &fresh, err))
            return NULL;
        bool changed = false;
        size_t k = 0;
        for (size_t i = 0; i < s->node_metrics.n; i++) { /* drop the owner's old metrics */
            sp_emetric *em = &s->node_metrics.v[i];
            if (gw_str_eq(em->owner, owner)) {
                changed = true;
                free(em->name);
                free(em->owner);
                cJSON_Delete(em->properties);
                if (em->has_rec) gw_value_clear(&em->rec);
            } else {
                s->node_metrics.v[k++] = *em;
            }
        }
        s->node_metrics.n = k;
        for (size_t i = 0; i < fresh.n; i++) {
            if (eset_find(&s->node_metrics, fresh.v[i].name)) { /* someone else's metric of that name */
                gw_conn_log(s->x, GW_LOG_WARN, "node metric %s already exists; not redefined", fresh.v[i].name);
                free(fresh.v[i].name);
                free(fresh.v[i].owner);
                cJSON_Delete(fresh.v[i].properties);
                if (fresh.v[i].has_rec) gw_value_clear(&fresh.v[i].rec);
                continue;
            }
            s->node_metrics.v = realloc(s->node_metrics.v, (s->node_metrics.n + 1) * sizeof *s->node_metrics.v);
            s->node_metrics.v[s->node_metrics.n++] = fresh.v[i];
            changed = true;
        }
        free(fresh.v);
        if (changed && s->born && !birth_all(s, err)) return NULL;
        return ok_result(s);
    }
    if (!strcmp(action, "update")) {
        sp_eset *scope = edge_scope(s, dev);
        if (!scope) {
            gw_fail(err, "not_found", 404, "no device %s", dev ? dev : "");
            return NULL;
        }
        size_t n = (size_t)cJSON_GetArraySize(cJSON_GetObjectItem(args, "values")), k = 0;
        sp_emetric **ms = calloc(n + 1, sizeof *ms);
        const cJSON *v;
        cJSON_ArrayForEach(v, cJSON_GetObjectItem(args, "values")) {
            sp_emetric *em = eset_find(scope, gw_json_str(v, "name", NULL));
            gw_value rec;
            if (!em || !gw_value_from_record(cJSON_GetObjectItem(v, "record"), &rec)) continue;
            if (!rec.server_ts) gw_value_stamp(&rec);
            if (em->has_rec) gw_value_clear(&em->rec);
            em->rec = rec;
            em->has_rec = true;
            bool dup = false;
            for (size_t i = 0; i < k && !dup; i++) dup = ms[i] == em;
            if (!dup) ms[k++] = em;
        }
        bool live = !dev || edge_device(s, dev)->alive;
        bool sent = false;
        if (k && s->born && live) {
            if (!edge_publish_set(s, dev ? "DDATA" : "NDATA", dev, ms, k, false, NULL, 0, next_seq(s), err)) {
                free(ms);
                return NULL;
            }
            sent = true;
        }
        free(ms);
        cJSON *r = ok_result(s);
        cJSON_AddBoolToObject(r, "sent", sent);
        return r;
    }
    gw_fail(err, "invalid_options", 422, "unknown control action %s", action);
    return NULL;
}

const gw_conn_kind gw_kind_sparkplug = {
    .kind = "sparkplug",
    .caps = caps,
    .check_config = check_config,
    .validate_address = validate_address,
    .matches = matches,
    .wildcard_parts = wildcard_parts,
    .has_wildcards = has_wildcards,
    .start = start,
    .stop = stop,
    .read = read_values,
    .write = write_value,
    .subscribe = subscribe,
    .unsubscribe = unsubscribe,
    .browse = browse,
    .control = control,
};
