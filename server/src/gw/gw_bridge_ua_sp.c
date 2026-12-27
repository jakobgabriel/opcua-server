/* opcua-to-sparkplug: OPC UA variables as Sparkplug B metrics
 * (spec bridges/opcua-to-sparkplug).
 *
 * The gateway is the edge node (the edge session of a sparkplug connector with
 * role edge or both, driven through its control operation). target.devices
 * groups the selected variables into devices; variables that match no device
 * become node-level metrics. Aliases are assigned and persisted by the edge
 * session, so they survive restarts.
 *
 * Values are reported by exception, batched per device for options.batch_ms.
 * While the source connector is down every device is dead (DDEATH); it is born
 * again on recovery. A rescan that adds or removes metrics of a device
 * republishes its DBIRTH.
 *
 * Methods (options.methods.allow) become command metrics
 * Methods/<name>/{In/<arg>, Execute, CallId, Out/<arg>, Status, Busy}; events
 * (options.events) become String metrics Events/<notifier> of the device
 * options.events.device (default "Events"). */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bridge_ua.h"
#include "gw_conns.h"
#include "gw_loop.h"
#include "gw_sp_codec.h"

#define NODE_SEG "$node" /* the mapper's device segment for node-level metrics */
#define NODE_KEY ""      /* device key of the node level */

typedef struct {
    char *key, *device, *name;
    gw_strv inputs, outputs;
    bool busy;
} sp_method;

typedef struct {
    gw_uasrc src; /* first */
    char *group, *node; /* the edge node's ids */
    char *instance;     /* the edge session the structure was published to */
    gw_map *published;  /* device key -> sorted metric names joined by '\n' (malloc'd) */
    gw_map *batch;      /* device key -> cJSON object metric -> record */
    gw_map *flush;      /* device key -> timer id (uint64_t*) */
    gw_map *extra;      /* device key -> cJSON object metric -> def (with "record") */
    gw_map *methods;    /* method key -> sp_method* */
    uint64_t cmd_subs[2];
    bool source_ok;
    bool structuring, again;
    unsigned gen;
} uasp;

static uasp *st_of(gw_bridge *b) { return b->st; }

static char *sp_seg(const char *s) { return gw_sanitize_segment(GW_SAN_SPARKPLUG, s); }

/* ------------------------------------------------------------ edge control */

typedef void (*ctl_cb)(gw_bridge *b, void *ctx, gw_op *op);

static void control(gw_bridge *b, const char *action, cJSON *args, ctl_cb cb, void *ctx, void (*ctx_free)(void *)) {
    gw_op *op = gw_op_new(GW_OP_CONTROL, NULL, NULL);
    op->address = strdup(action);
    op->args = args;
    gw_bridge_run(b, gw_bridge_dst_conn(b), op, cb, ctx, ctx_free);
}

static void warn_cb(gw_bridge *b, void *ctx, gw_op *op) {
    if (b && op->err.code && ctx)
        gw_bridge_warn(b, "forward_failed", NULL, "%s: %s", (const char *)ctx, op->err.message ? op->err.message : "failed");
}

/* ------------------------------------------------------------ placement */

/* (device or NULL, metric path segments) of a selected variable. */
static char *place(gw_bridge *b, const cJSON *node, gw_strv *segs) {
    const cJSON *devices = cJSON_GetObjectItem(b->target, "devices");
    const cJSON *path = cJSON_GetObjectItem(node, "path");
    int n = cJSON_GetArraySize(path);
    *segs = (gw_strv){0};
    if (cJSON_IsObject(devices)) {
        int depth = (int)gw_json_num(devices, "per_folder", 1);
        if (n > depth + 1) {
            for (int i = depth + 1; i < n; i++) gw_strv_push(segs, cJSON_GetArrayItem(path, i)->valuestring);
            return strdup(cJSON_GetArrayItem(path, depth)->valuestring);
        }
        for (int i = 0; i < n; i++) gw_strv_push(segs, cJSON_GetArrayItem(path, i)->valuestring);
        return NULL;
    }
    if (cJSON_IsArray(devices)) {
        gw_strv all = {0};
        for (int i = 0; i < n; i++) gw_strv_push(&all, cJSON_GetArrayItem(path, i)->valuestring);
        char *key = gw_join(&all, "/");
        gw_strv_free(&all);
        const cJSON *d;
        cJSON_ArrayForEach(d, devices) if (gw_glob_any(cJSON_GetObjectItem(d, "include"), key)) {
            free(key);
            for (int i = 1; i < n; i++) gw_strv_push(segs, cJSON_GetArrayItem(path, i)->valuestring);
            return strdup(gw_json_str(d, "device_id", ""));
        }
        free(key);
        for (int i = 0; i < n; i++) gw_strv_push(segs, cJSON_GetArrayItem(path, i)->valuestring);
        return NULL;
    }
    /* per_root */
    for (int i = 1; i < n; i++) gw_strv_push(segs, cJSON_GetArrayItem(path, i)->valuestring);
    return strdup(gw_json_str(node, "root_name", ""));
}

static const char *sp_type_of_tag(const char *datatype, bool *lossy) {
    gw_datatype dt;
    if (!gw_datatype_parse(datatype ? datatype : "json", &dt)) gw_datatype_parse("json", &dt);
    return gw_sp_type_name(gw_sp_type_for_tag(dt, lossy));
}

/* Sparkplug type for an OPC UA builtin type name (String for anything else). */
static const char *sp_type_of_ua(const char *ua) {
    static const char *const MAP[][2] = {{"Boolean", "bool"},  {"SByte", "int8"},     {"Int16", "int16"},
                                         {"Int32", "int32"},   {"Int64", "int64"},    {"Byte", "uint8"},
                                         {"UInt16", "uint16"}, {"UInt32", "uint32"},  {"UInt64", "uint64"},
                                         {"Float", "float"},   {"Double", "double"},  {"String", "string"},
                                         {"DateTime", "datetime"}, {"Guid", "guid"},  {"ByteString", "bytes"},
                                         {"LocalizedText", "string"}, {"QualifiedName", "string"},
                                         {"NodeId", "string"}, {"StatusCode", "uint32"}};
    const char *tag = "json";
    for (size_t i = 0; ua && i < sizeof MAP / sizeof MAP[0]; i++)
        if (!strcmp(ua, MAP[i][0])) tag = MAP[i][1];
    bool lossy;
    return sp_type_of_tag(tag, &lossy);
}

static cJSON *edge_def(gw_bridge *b, const char *key, const cJSON *node, const char *metric) {
    bool lossy = false;
    const char *spt = sp_type_of_tag(gw_json_str(node, "datatype", "json"), &lossy);
    if (lossy) {
        const char *ua = gw_json_str(node, "ua_datatype", NULL);
        gw_bridge_warn(b, "lossy_type", key, "%s is sent as String (JSON)", ua ? ua : "structure");
    }
    cJSON *props = cJSON_CreateObject();
    const char *unit = gw_json_str(node, "unit", NULL), *desc = gw_json_str(node, "description", NULL);
    if (unit) cJSON_AddStringToObject(props, gw_json_str(b->options, "eng_unit_property", "engUnit"), unit);
    const cJSON *eu = cJSON_GetObjectItem(node, "eu_range");
    if (eu) {
        cJSON_AddNumberToObject(props, "engLow", gw_json_num(eu, "low", 0));
        cJSON_AddNumberToObject(props, "engHigh", gw_json_num(eu, "high", 0));
    }
    if (desc) cJSON_AddStringToObject(props, "description", desc);
    bool can_write = false;
    const cJSON *a;
    cJSON_ArrayForEach(a, cJSON_GetObjectItem(node, "access")) can_write |= gw_str_eq(a->valuestring, "write");
    bool writable = can_write && gw_bridge_write_allowed(b, key);
    if (!writable) cJSON_AddTrueToObject(props, "readOnly");
    cJSON *def = cJSON_CreateObject();
    cJSON_AddStringToObject(def, "name", metric);
    cJSON_AddStringToObject(def, "datatype", spt);
    cJSON_AddItemToObject(def, "properties", props);
    cJSON_AddBoolToObject(def, "writable", writable);
    return def;
}

/* ------------------------------------------------------------ structure (BIRTHs) */

static void publish_structure(gw_bridge *b);

static int cmp_strp(const void *x, const void *y) { return strcmp(*(char *const *)x, *(char *const *)y); }

typedef struct {
    char *devkey;
    char *names;
    char *prev; /* published before (to restore on failure), NULL: none */
} pub_ctx;

static void pub_free(void *arg) {
    pub_ctx *p = arg;
    free(p->devkey);
    free(p->names);
    free(p->prev);
    free(p);
}

static void published_cb(gw_bridge *b, void *ctx, gw_op *op) {
    pub_ctx *p = ctx;
    if (!b || !op->err.code) return;
    uasp *t = st_of(b);
    gw_bridge_warn(b, "forward_failed", NULL, "BIRTH for %s: %s", *p->devkey ? p->devkey : "the edge node",
                   op->err.message ? op->err.message : "failed");
    free(gw_map_del(t->published, p->devkey)); /* try again with the next rescan */
}

static void define_all(gw_bridge *b) {
    uasp *t = st_of(b);
    gw_map *devs = gw_map_new(); /* device key -> cJSON array of defs */
    cJSON *holder = cJSON_CreateObject();
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);) {
        gw_bitem *it = v;
        gw_uaitem *ui = it->data;
        if (!ui || !ui->def) continue;
        cJSON *arr = gw_map_get(devs, ui->device);
        if (!arr) {
            arr = cJSON_AddArrayToObject(holder, ui->device[0] ? ui->device : "\x01node");
            gw_map_set(devs, ui->device, arr);
        }
        cJSON *d = cJSON_Duplicate(ui->def, true);
        if (ui->rec) cJSON_AddItemToObject(d, "record", cJSON_Duplicate(ui->rec, true));
        cJSON_AddItemToArray(arr, d);
    }
    for (size_t i = 0; gw_map_next(t->extra, &i, &k, &v);) {
        cJSON *arr = gw_map_get(devs, k);
        if (!arr) {
            arr = cJSON_AddArrayToObject(holder, *k ? k : "\x01node");
            gw_map_set(devs, k, arr);
        }
        const cJSON *d;
        cJSON_ArrayForEach(d, (cJSON *)v) cJSON_AddItemToArray(arr, cJSON_Duplicate(d, true));
    }
    gw_map *all = gw_map_new();
    for (size_t i = 0; gw_map_next(t->published, &i, &k, &v);) gw_map_set(all, k, all);
    for (size_t i = 0; gw_map_next(devs, &i, &k, &v);) gw_map_set(all, k, all);
    gw_strv keys = gw_map_keys_sorted(all);
    gw_map_free(all);
    for (size_t i = 0; i < keys.n; i++) {
        const char *dk = keys.v[i];
        cJSON *arr = gw_map_get(devs, dk);
        size_t n = (size_t)cJSON_GetArraySize(arr);
        char **names = calloc(n + 1, sizeof *names);
        size_t j = 0;
        const cJSON *d;
        cJSON_ArrayForEach(d, arr) names[j++] = (char *)gw_json_str(d, "name", "");
        qsort(names, n, sizeof *names, cmp_strp);
        gw_sb sb = {0};
        for (j = 0; j < n; j++) {
            if (j) gw_sb_add(&sb, "\n");
            gw_sb_add(&sb, names[j]);
        }
        free(names);
        char *joined = gw_sb_take(&sb);
        const char *prev = gw_map_get(t->published, dk);
        if (prev && !strcmp(prev, joined)) {
            free(joined);
            continue;
        }
        pub_ctx *p = calloc(1, sizeof *p);
        p->devkey = strdup(dk);
        p->names = joined;
        free(gw_map_del(t->published, dk));
        if (n) gw_map_set(t->published, dk, strdup(joined));
        cJSON *args = cJSON_CreateObject();
        if (!*dk) {
            cJSON_AddStringToObject(args, "owner", b->origin_tag);
            cJSON_AddItemToObject(args, "metrics", arr ? cJSON_Duplicate(arr, true) : cJSON_CreateArray());
            control(b, "set_node_metrics", args, published_cb, p, pub_free);
        } else if (n) {
            cJSON_AddStringToObject(args, "device", dk);
            cJSON_AddItemToObject(args, "metrics", cJSON_Duplicate(arr, true));
            cJSON_AddBoolToObject(args, "alive", t->source_ok);
            control(b, "define_device", args, published_cb, p, pub_free);
        } else {
            cJSON_AddStringToObject(args, "device", dk);
            control(b, "remove_device", args, published_cb, p, pub_free);
        }
    }
    gw_strv_free(&keys);
    gw_map_free(devs);
    cJSON_Delete(holder);
}

typedef struct {
    unsigned gen;
    gw_strv keys; /* items whose value was read */
} rd_ctx;

static void rd_free(void *arg) {
    rd_ctx *r = arg;
    gw_strv_free(&r->keys);
    free(r);
}

static void structure_done(gw_bridge *b) {
    uasp *t = st_of(b);
    define_all(b);
    t->structuring = false;
    if (t->again) {
        t->again = false;
        publish_structure(b);
    }
}

static void read_done(gw_bridge *b, void *ctx, gw_op *op) {
    rd_ctx *r = ctx;
    if (!b) return;
    uasp *t = st_of(b);
    if (r->gen != t->gen) {
        t->structuring = false;
        return;
    }
    for (size_t i = 0; !op->err.code && i < r->keys.n && i < op->nvalues; i++) {
        gw_bitem *it = gw_bridge_item(b, r->keys.v[i]);
        gw_uaitem *ui = it ? it->data : NULL;
        if (ui && !ui->rec && op->values[i].quality != GW_Q_BAD) ui->rec = gw_value_to_json(&op->values[i]);
    }
    structure_done(b);
}

typedef struct {
    unsigned gen;
} st_ctx;

static void status_done(gw_bridge *b, void *ctx, gw_op *op) {
    st_ctx *c = ctx;
    if (!b) return;
    uasp *t = st_of(b);
    if (c->gen != t->gen) {
        t->structuring = false;
        return;
    }
    if (op->err.code) { /* the edge session is not there: next rescan */
        t->structuring = false;
        return;
    }
    const char *inst = gw_json_str(op->result, "instance", "");
    if (!gw_str_eq(inst, t->instance)) { /* a new edge session: define everything again */
        free(t->instance);
        t->instance = strdup(inst);
        const char *k;
        void *v;
        for (size_t i = 0; gw_map_next(t->published, &i, &k, &v);) free(v);
        gw_map_free(t->published);
        t->published = gw_map_new();
    }
    /* a BIRTH carries current values: read those the subscriptions have not delivered yet */
    rd_ctx *r = calloc(1, sizeof *r);
    r->gen = t->gen;
    gw_strv addrs = {0};
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);) {
        gw_uaitem *ui = ((gw_bitem *)v)->data;
        if (ui && !ui->rec) {
            gw_strv_push(&r->keys, k);
            gw_strv_push(&addrs, gw_json_str(ui->node, "address", ""));
        }
    }
    if (!addrs.n) {
        rd_free(r);
        structure_done(b);
        return;
    }
    gw_op *rop = gw_op_new(GW_OP_READ, NULL, NULL);
    rop->addresses = addrs;
    gw_bridge_run(b, gw_bridge_src_conn(b), rop, read_done, r, rd_free);
}

/* (Re)define every device whose metric set changed since its last BIRTH. */
static void publish_structure(gw_bridge *b) {
    uasp *t = st_of(b);
    if (!b->running || !b->set_up) return;
    if (t->structuring) {
        t->again = true;
        return;
    }
    t->structuring = true;
    st_ctx *c = calloc(1, sizeof *c);
    c->gen = t->gen;
    control(b, "status", cJSON_CreateObject(), status_done, c, free);
}

/* ------------------------------------------------------------ items */

static bool add_item(gw_bridge *b, gw_bitem *it, const cJSON *node, gw_err *err) {
    gw_strv segs;
    char *device = place(b, node, &segs);
    gw_strv full = {0};
    char *dseg = device ? sp_seg(device) : NULL;
    gw_strv_push(&full, dseg ? dseg : NODE_SEG);
    free(dseg);
    for (size_t i = 0; i < segs.n; i++) gw_strv_push(&full, segs.v[i]);
    gw_strv_free(&segs);
    free(device);
    const gw_mapped *m = gw_bridge_assign(b, it->key, &full);
    gw_strv_free(&full);
    const char *slash = strchr(m->name, '/');
    if (!slash || !slash[1]) /* a root that is itself a variable: nothing to name it by */
        return gw_fail(err, "invalid_bridge", 422, "%s is a root variable; select its parent instead", it->key);
    char *dev = strndup(m->name, (size_t)(slash - m->name));
    char *node_seg = sp_seg(NODE_SEG);
    bool node_level = !strcmp(dev, node_seg);
    free(node_seg);
    gw_uaitem *ui = gw_uasrc_new_item(it, node);
    ui->device = node_level ? strdup(NODE_KEY) : dev;
    if (node_level) free(dev);
    ui->metric = strdup(slash + 1);
    it->target = *ui->device ? gw_printf("%s:%s", ui->device, ui->metric) : strdup(ui->metric);
    it->meta = gw_uasrc_meta(node);
    ui->def = edge_def(b, it->key, node, ui->metric);
    gw_uasrc_watch(b, it);
    return true;
}

static void update_item(gw_bridge *b, gw_bitem *it, const cJSON *node) {
    uasp *t = st_of(b);
    gw_uaitem *ui = it->data;
    bool moved = !gw_str_eq(gw_json_str(node, "address", ""), gw_json_str(ui->node, "address", ""));
    cJSON *def = edge_def(b, it->key, node, ui->metric);
    if (!cJSON_Compare(def, ui->def, true)) {
        cJSON_Delete(ui->def);
        ui->def = def;
        free(gw_map_del(t->published, ui->device)); /* its BIRTH must change */
    } else {
        cJSON_Delete(def);
    }
    cJSON_Delete(ui->node);
    ui->node = cJSON_Duplicate(node, true);
    cJSON_Delete(it->meta);
    it->meta = gw_uasrc_meta(node);
    if (moved) {
        gw_uasrc_unwatch(b, it);
        gw_uasrc_watch(b, it);
    }
}

static void remove_item(gw_bridge *b, gw_bitem *it) { gw_uasrc_unwatch(b, it); }

static void after_rescan(gw_bridge *b) { publish_structure(b); }

/* ------------------------------------------------------------ data */

typedef struct {
    char *devkey;
    size_t n;
} batch_ctx;

static void batch_free(void *arg) {
    batch_ctx *c = arg;
    free(c->devkey);
    free(c);
}

static void batch_sent(gw_bridge *b, void *ctx, gw_op *op) {
    batch_ctx *c = ctx;
    if (!b || !op->err.code) return;
    b->dropped += c->n;
    cJSON *last = cJSON_GetArrayItem(b->warnings, cJSON_GetArraySize(b->warnings) - 1);
    if (!gw_str_eq(gw_json_str(last, "code", NULL), "forward_failed"))
        gw_bridge_warn(b, "forward_failed", NULL, "DATA for %s: %s", *c->devkey ? c->devkey : "the edge node",
                       op->err.message ? op->err.message : "failed");
}

static void send_batch(gw_bridge *b, const char *devkey) {
    uasp *t = st_of(b);
    uint64_t *timer = gw_map_del(t->flush, devkey);
    free(timer);
    cJSON *vals = gw_map_del(t->batch, devkey);
    if (!vals) return;
    cJSON *args = cJSON_CreateObject();
    if (*devkey) cJSON_AddStringToObject(args, "device", devkey);
    cJSON *arr = cJSON_AddArrayToObject(args, "values");
    size_t n = 0;
    const cJSON *v;
    cJSON_ArrayForEach(v, vals) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "name", v->string);
        cJSON_AddItemToObject(e, "record", cJSON_Duplicate(v, true));
        cJSON_AddItemToArray(arr, e);
        n++;
    }
    cJSON_Delete(vals);
    batch_ctx *c = calloc(1, sizeof *c);
    c->devkey = strdup(devkey);
    c->n = n;
    control(b, "update", args, batch_sent, c, batch_free);
}

typedef struct {
    gw_gateway *gw;
    uint64_t uid;
    char *devkey;
} flush_ctx;

static void flush_free(void *arg) {
    flush_ctx *f = arg;
    free(f->devkey);
    free(f);
}

static void flush_fire(void *arg) {
    flush_ctx *f = arg;
    gw_bridge *b = gw_bridge_by_uid(f->gw, f->uid);
    if (!b || !b->st || !b->running) return;
    uint64_t *timer = gw_map_get(st_of(b)->flush, f->devkey);
    if (timer) *timer = 0;
    send_batch(b, f->devkey);
}

static bool forward(gw_bridge *b, gw_bitem *it, const gw_value *rec, uint64_t token, gw_err *err) {
    (void)token;
    (void)err;
    uasp *t = st_of(b);
    gw_uaitem *ui = it->data;
    cJSON_Delete(ui->rec);
    ui->rec = gw_value_to_json(rec);
    if (!gw_map_has(t->published, ui->device)) return true; /* goes out with the next BIRTH */
    cJSON *batch = gw_map_get(t->batch, ui->device);
    if (!batch) {
        batch = cJSON_CreateObject();
        gw_map_set(t->batch, ui->device, batch);
    }
    cJSON_DeleteItemFromObject(batch, ui->metric);
    cJSON_AddItemToObject(batch, ui->metric, gw_value_to_json(rec));
    int delay = (int)gw_bridge_opt_num(b, "batch_ms", 100);
    if (delay <= 0) {
        send_batch(b, ui->device);
    } else if (!gw_map_has(t->flush, ui->device)) {
        flush_ctx *f = calloc(1, sizeof *f);
        f->gw = b->gw;
        f->uid = b->uid;
        f->devkey = strdup(ui->device);
        uint64_t *timer = malloc(sizeof *timer);
        *timer = gw_loop_timer(b->gw->loop, delay, 0, flush_fire, f, flush_free);
        gw_map_set(t->flush, ui->device, timer);
    }
    return true;
}

/* ------------------------------------------------------------ methods as command metrics */

static cJSON *extra_of(uasp *t, const char *devkey) {
    cJSON *e = gw_map_get(t->extra, devkey);
    if (!e) {
        e = cJSON_CreateArray();
        gw_map_set(t->extra, devkey, e);
    }
    return e;
}

static cJSON *extra_find(uasp *t, const char *devkey, const char *name) {
    cJSON *e = gw_map_get(t->extra, devkey), *d;
    cJSON_ArrayForEach(d, e) if (gw_str_eq(gw_json_str(d, "name", NULL), name)) return d;
    return NULL;
}

static void extra_remove_prefix(uasp *t, const char *devkey, const char *prefix) {
    cJSON *e = gw_map_get(t->extra, devkey);
    if (!e) return;
    for (int i = cJSON_GetArraySize(e) - 1; i >= 0; i--)
        if (gw_starts_with(gw_json_str(cJSON_GetArrayItem(e, i), "name", ""), prefix)) cJSON_DeleteItemFromArray(e, i);
    if (!cJSON_GetArraySize(e)) cJSON_Delete(gw_map_del(t->extra, devkey));
}

static void extra_set(uasp *t, const char *devkey, const char *name, cJSON *value /* owned */) {
    cJSON *d = extra_find(t, devkey, name);
    if (!d) {
        cJSON_Delete(value);
        return;
    }
    gw_value v;
    gw_value_init(&v, value, GW_Q_GOOD);
    gw_value_stamp(&v);
    cJSON_DeleteItemFromObject(d, "record");
    cJSON_AddItemToObject(d, "record", gw_value_to_json(&v));
    gw_value_clear(&v);
}

static void method_free(sp_method *m) {
    free(m->key);
    free(m->device);
    free(m->name);
    gw_strv_free(&m->inputs);
    gw_strv_free(&m->outputs);
    free(m);
}

/* DATA for some metrics of a method */
static void method_update(gw_bridge *b, sp_method *m, const char *const *suffixes, size_t n) {
    uasp *t = st_of(b);
    if (!gw_map_has(t->published, m->device)) return;
    cJSON *args = cJSON_CreateObject();
    if (*m->device) cJSON_AddStringToObject(args, "device", m->device);
    cJSON *arr = cJSON_AddArrayToObject(args, "values");
    for (size_t i = 0; i < n; i++) {
        char *name = gw_printf("Methods/%s/%s", m->name, suffixes[i]);
        const cJSON *d = extra_find(t, m->device, name);
        const cJSON *rec = cJSON_GetObjectItem(d, "record");
        if (rec) {
            cJSON *e = cJSON_CreateObject();
            cJSON_AddStringToObject(e, "name", name);
            cJSON_AddItemToObject(e, "record", cJSON_Duplicate(rec, true));
            cJSON_AddItemToArray(arr, e);
        }
        free(name);
    }
    control(b, "update", args, warn_cb, NULL, NULL);
}

static void method_set(uasp *t, sp_method *m, const char *suffix, cJSON *value) {
    char *name = gw_printf("Methods/%s/%s", m->name, suffix);
    extra_set(t, m->device, name, value);
    free(name);
}

typedef struct {
    char *key;
} exec_ctx;

static void exec_free(void *arg) {
    exec_ctx *e = arg;
    free(e->key);
    free(e);
}

static void executed(gw_bridge *b, void *ctx, const cJSON *res) {
    exec_ctx *e = ctx;
    uasp *t = st_of(b);
    sp_method *m = gw_map_get(t->methods, e->key);
    if (!m) return;
    m->busy = false;
    const cJSON *outs = cJSON_GetObjectItem(res, "outputs");
    gw_strv sfx = {0};
    for (size_t i = 0; i < m->outputs.n; i++) {
        const cJSON *o = cJSON_GetObjectItem(outs, m->outputs.v[i]);
        if (!o) continue;
        char *s = gw_printf("Out/%s", m->outputs.v[i]);
        method_set(t, m, s, cJSON_Duplicate(o, true));
        gw_strv_push(&sfx, s);
        free(s);
    }
    method_set(t, m, "Status", cJSON_CreateString(gw_json_str(res, "status", "BadInternalError")));
    method_set(t, m, "Execute", cJSON_CreateFalse());
    method_set(t, m, "Busy", cJSON_CreateFalse());
    static const char *const TAIL[] = {"Status", "CallId", "Execute", "Busy"};
    for (size_t i = 0; i < 4; i++) gw_strv_push(&sfx, TAIL[i]);
    method_update(b, m, (const char *const *)sfx.v, sfx.n);
    gw_strv_free(&sfx);
}

static void execute(gw_bridge *b, sp_method *m) {
    uasp *t = st_of(b);
    if (m->busy) {
        method_set(t, m, "Status", cJSON_CreateString("BadTooManyOperations"));
        static const char *const S[] = {"Status", "CallId"};
        method_update(b, m, S, 2);
        return;
    }
    m->busy = true;
    method_set(t, m, "Busy", cJSON_CreateTrue());
    method_set(t, m, "Execute", cJSON_CreateTrue());
    static const char *const S[] = {"Busy", "Execute"};
    method_update(b, m, S, 2);
    cJSON *args = cJSON_CreateObject();
    for (size_t i = 0; i < m->inputs.n; i++) {
        char *name = gw_printf("Methods/%s/In/%s", m->name, m->inputs.v[i]);
        const cJSON *rec = cJSON_GetObjectItem(extra_find(t, m->device, name), "record");
        const cJSON *v = cJSON_GetObjectItem(rec, "value");
        cJSON_AddItemToObject(args, m->inputs.v[i], v ? cJSON_Duplicate(v, true) : cJSON_CreateNull());
        free(name);
    }
    exec_ctx *e = calloc(1, sizeof *e);
    e->key = strdup(m->key);
    gw_uasrc_call(b, m->key, args, executed, e, exec_free);
    cJSON_Delete(args);
}

typedef struct {
    gw_gateway *gw;
    uint64_t uid;
    char *key;
} later_ctx;

static void later_free(void *arg) {
    later_ctx *l = arg;
    free(l->key);
    free(l);
}

static void execute_later(void *arg) {
    later_ctx *l = arg;
    gw_bridge *b = gw_bridge_by_uid(l->gw, l->uid);
    if (!b || !b->st || !b->running) return;
    sp_method *m = gw_map_get(st_of(b)->methods, l->key);
    if (m) execute(b, m);
}

/* A command for a method metric; true when it was one. */
static bool method_command(gw_bridge *b, const char *devkey, const char *metric, const gw_value *v) {
    uasp *t = st_of(b);
    if (!gw_starts_with(metric, "Methods/")) return false;
    const char *k;
    void *mv;
    for (size_t i = 0; gw_map_next(t->methods, &i, &k, &mv);) {
        sp_method *m = mv;
        size_t pl = strlen(m->name);
        if (strcmp(m->device, devkey) || strncmp(metric + 8, m->name, pl) || metric[8 + pl] != '/') continue;
        const char *suffix = metric + 8 + pl + 1;
        if (gw_starts_with(suffix, "In/") || !strcmp(suffix, "CallId")) {
            method_set(t, m, suffix, v->value ? cJSON_Duplicate(v->value, true) : cJSON_CreateNull());
            method_update(b, m, &suffix, 1);
        } else if (!strcmp(suffix, "Execute") && cJSON_IsTrue(v->value)) {
            /* after the other metrics of the same DCMD are stored */
            later_ctx *l = calloc(1, sizeof *l);
            l->gw = b->gw;
            l->uid = b->uid;
            l->key = strdup(m->key);
            gw_loop_timer(b->gw->loop, 0, 0, execute_later, l, later_free);
        }
        return true;
    }
    return false;
}

static void add_method_metric(uasp *t, sp_method *m, const char *suffix, const char *type, cJSON *initial, bool writable,
                              const char *description) {
    cJSON *d = cJSON_CreateObject();
    char *name = gw_printf("Methods/%s/%s", m->name, suffix);
    cJSON_AddStringToObject(d, "name", name);
    free(name);
    cJSON_AddStringToObject(d, "datatype", type);
    cJSON *props = cJSON_AddObjectToObject(d, "properties");
    if (description) cJSON_AddStringToObject(props, "description", description);
    cJSON_AddBoolToObject(d, "writable", writable);
    if (initial) {
        gw_value v;
        gw_value_init(&v, initial, GW_Q_GOOD);
        gw_value_stamp(&v);
        cJSON_AddItemToObject(d, "record", gw_value_to_json(&v));
        gw_value_clear(&v);
    }
    cJSON_AddItemToArray(extra_of(t, m->device), d);
}

typedef struct {
    char *key;
} msig_ctx;

static void msig_free(void *arg) {
    msig_ctx *c = arg;
    free(c->key);
    free(c);
}

static void method_signed(gw_bridge *b, void *ctx, const cJSON *sig, const char *error) {
    msig_ctx *c = ctx;
    uasp *t = st_of(b);
    if (!sig) {
        gw_bridge_warn(b, "method_failed", c->key, "cannot read the signature of %s: %s", c->key, error);
        return;
    }
    const cJSON *node = gw_map_get(t->src.methods, c->key);
    if (!node || gw_map_has(t->methods, c->key) || !gw_uasrc_method_allowed(b, c->key)) return;
    gw_strv segs;
    char *device = place(b, node, &segs);
    sp_method *m = calloc(1, sizeof *m);
    m->key = strdup(c->key);
    char *ds = device ? sp_seg(device) : NULL;
    m->device = ds ? ds : strdup(NODE_KEY);
    free(device);
    gw_strv san = {0};
    for (size_t i = 0; i < segs.n; i++) {
        char *x = sp_seg(segs.v[i]);
        gw_strv_push(&san, x);
        free(x);
    }
    if (!san.n) {
        const cJSON *path = cJSON_GetObjectItem(node, "path");
        gw_strv_push(&san, cJSON_GetArrayItem(path, cJSON_GetArraySize(path) - 1)->valuestring);
    }
    m->name = gw_join(&san, "/");
    gw_strv_free(&san);
    gw_strv_free(&segs);
    const cJSON *a;
    const char *desc = gw_json_str(sig, "description", NULL);
    cJSON_ArrayForEach(a, cJSON_GetObjectItem(sig, "inputs")) {
        const char *n = gw_json_str(a, "name", "");
        gw_strv_push(&m->inputs, n);
        char *s = gw_printf("In/%s", n);
        add_method_metric(t, m, s, sp_type_of_ua(gw_json_str(a, "datatype", NULL)), NULL, true, NULL);
        free(s);
    }
    add_method_metric(t, m, "Execute", "Boolean", cJSON_CreateFalse(), true, desc);
    add_method_metric(t, m, "CallId", "Int64", cJSON_CreateNumber(0), true, NULL);
    cJSON_ArrayForEach(a, cJSON_GetObjectItem(sig, "outputs")) {
        const char *n = gw_json_str(a, "name", "");
        gw_strv_push(&m->outputs, n);
        char *s = gw_printf("Out/%s", n);
        add_method_metric(t, m, s, sp_type_of_ua(gw_json_str(a, "datatype", NULL)), NULL, false, NULL);
        free(s);
    }
    add_method_metric(t, m, "Status", "String", cJSON_CreateString(""), false, NULL);
    add_method_metric(t, m, "Busy", "Boolean", cJSON_CreateFalse(), false, NULL);
    gw_map_set(t->methods, m->key, m);
    publish_structure(b);
}

static void methods_changed(gw_bridge *b) {
    uasp *t = st_of(b);
    gw_strv cur = gw_map_keys_sorted(t->methods);
    for (size_t i = 0; i < cur.n; i++) {
        if (gw_map_has(t->src.methods, cur.v[i]) && gw_uasrc_method_allowed(b, cur.v[i])) continue;
        sp_method *m = gw_map_del(t->methods, cur.v[i]);
        char *prefix = gw_printf("Methods/%s/", m->name);
        extra_remove_prefix(t, m->device, prefix);
        free(prefix);
        method_free(m);
    }
    gw_strv_free(&cur);
    gw_strv keys = gw_map_keys_sorted(t->src.methods);
    for (size_t i = 0; i < keys.n; i++) {
        if (gw_map_has(t->methods, keys.v[i]) || !gw_uasrc_method_allowed(b, keys.v[i])) continue;
        msig_ctx *c = calloc(1, sizeof *c);
        c->key = strdup(keys.v[i]);
        gw_uasrc_signature(b, keys.v[i], method_signed, c, msig_free);
    }
    gw_strv_free(&keys);
}

/* ------------------------------------------------------------ commands */

typedef struct {
    char *key;
} cmd_ctx;

static void cmd_free(void *arg) {
    cmd_ctx *c = arg;
    free(c->key);
    free(c);
}

static void command_written(gw_bridge *b, void *ctx, const char *status) {
    cmd_ctx *c = ctx;
    if (!strcmp(status, "Good")) {
        b->writes_forwarded++;
    } else {
        b->writes_rejected++;
        gw_bridge_warn(b, "write_failed", c->key, "command for '%s' failed: %s", c->key, status);
    }
}

static void on_command(gw_gateway *gw, void *ctx, const char *address, gw_value *v, const char *error) {
    (void)gw;
    gw_bridge *b = ctx;
    if (!v || error || !b->running || !b->st) return;
    uasp *t = st_of(b);
    /* <group>/<node>[/<device>]:<metric> */
    const char *colon = strchr(address, ':');
    if (!colon) return;
    char *head = strndup(address, (size_t)(colon - address));
    const char *metric = colon + 1;
    gw_strv ids = gw_split(head, '/', false);
    free(head);
    const char *devkey = ids.n == 3 ? ids.v[2] : NODE_KEY;
    if (method_command(b, devkey, metric, v)) {
        gw_strv_free(&ids);
        return;
    }
    const char *k;
    void *iv;
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &iv);) {
        gw_bitem *it = iv;
        gw_uaitem *ui = it->data;
        if (!ui || strcmp(ui->device, devkey) || strcmp(ui->metric, metric)) continue;
        if (!gw_json_bool(ui->def, "writable", false) || !gw_bridge_write_allowed(b, it->key)) {
            b->writes_rejected++;
            gw_log(GW_LOG_INFO, "bridge %s: command for %s rejected (not allow-listed)", b->id, it->key);
            break;
        }
        cmd_ctx *c = calloc(1, sizeof *c);
        c->key = strdup(it->key);
        gw_uasrc_write(b, it->key, v->value, command_written, c, cmd_free);
        break;
    }
    gw_strv_free(&ids);
    (void)t;
}

/* ------------------------------------------------------------ events */

static char *events_device(gw_bridge *b) {
    return sp_seg(gw_json_str(cJSON_GetObjectItem(b->options, "events"), "device", "Events"));
}

static void events_added(gw_bridge *b, const char *name) {
    uasp *t = st_of(b);
    char *dev = events_device(b);
    char *seg = sp_seg(name);
    char *metric = gw_printf("Events/%s", seg);
    if (!extra_find(t, dev, metric)) {
        cJSON *d = cJSON_CreateObject();
        cJSON_AddStringToObject(d, "name", metric);
        cJSON_AddStringToObject(d, "datatype", "String");
        cJSON_AddObjectToObject(d, "properties");
        cJSON_AddFalseToObject(d, "writable");
        cJSON_AddItemToArray(extra_of(t, dev), d);
    }
    free(metric);
    free(seg);
    free(dev);
    publish_structure(b);
}

static void event_sent(gw_bridge *b, void *ctx, gw_op *op) {
    (void)ctx;
    if (b) gw_uasrc_event_sent(b, !op->err.code && gw_json_bool(op->result, "sent", false));
}

static void send_event(gw_bridge *b, const char *name, const gw_value *rec) {
    uasp *t = st_of(b);
    char *dev = events_device(b);
    if (!gw_map_has(t->published, dev)) { /* not born yet: retried */
        free(dev);
        gw_uasrc_event_sent(b, false);
        return;
    }
    char *seg = sp_seg(name);
    cJSON *args = cJSON_CreateObject();
    cJSON_AddStringToObject(args, "device", dev);
    cJSON *arr = cJSON_AddArrayToObject(args, "values");
    cJSON *e = cJSON_CreateObject();
    char *metric = gw_printf("Events/%s", seg);
    cJSON_AddStringToObject(e, "name", metric);
    gw_value out;
    char *text = rec->value ? gw_json_print(rec->value) : strdup("null");
    gw_value_init(&out, cJSON_CreateString(text), GW_Q_GOOD);
    free(text);
    gw_value_stamp(&out);
    if (rec->source_ts) out.source_ts = rec->source_ts;
    cJSON_AddItemToObject(e, "record", gw_value_to_json(&out));
    gw_value_clear(&out);
    cJSON_AddItemToArray(arr, e);
    free(metric);
    free(seg);
    free(dev);
    control(b, "update", args, event_sent, NULL, NULL);
}

static const gw_uasrc_hooks HOOKS = {methods_changed, events_added, send_event};

/* ------------------------------------------------------------ lifecycle */

static bool validate(gw_gateway *gw, const cJSON *spec, gw_err *err) { return gw_uasrc_validate(gw, spec, err); }

static void init(gw_bridge *b) {
    uasp *t = calloc(1, sizeof *t);
    b->st = t;
    gw_uasrc_init(&t->src, b, &HOOKS);
    t->published = gw_map_new();
    t->batch = gw_map_new();
    t->flush = gw_map_new();
    t->extra = gw_map_new();
    t->methods = gw_map_new();
    t->source_ok = true;
}

static void devices_alive(gw_bridge *b, bool alive) {
    uasp *t = st_of(b);
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(t->published, &i, &k, &v);) {
        if (!*k) continue;
        cJSON *args = cJSON_CreateObject();
        cJSON_AddStringToObject(args, "device", k);
        cJSON_AddBoolToObject(args, "alive", alive);
        control(b, "set_device_alive", args, warn_cb, alive ? "DBIRTH" : "DDEATH", NULL);
    }
}

static void setup(gw_bridge *b) {
    uasp *t = st_of(b);
    t->gen++;
    gw_conn *c = gw_conn_find(b->gw, gw_bridge_dst_conn(b));
    const cJSON *cfg = c ? gw_conn_config(c) : NULL;
    free(t->group);
    free(t->node);
    t->group = strdup(gw_json_str(cfg, "group_id", ""));
    t->node = strdup(gw_json_str(cfg, "edge_node_id", ""));
    char *a1 = gw_printf("%s/%s:#", t->group, t->node), *a2 = gw_printf("%s/%s/+:#", t->group, t->node);
    cJSON *opts = cJSON_CreateObject();
    cJSON_AddStringToObject(opts, "format", "commands");
    t->cmd_subs[0] = gw_bridge_subscribe(b, gw_bridge_dst_conn(b), a1, opts, on_command, b);
    t->cmd_subs[1] = gw_bridge_subscribe(b, gw_bridge_dst_conn(b), a2, opts, on_command, b);
    cJSON_Delete(opts);
    free(a1);
    free(a2);
    t->source_ok = gw_bridge_connector_active(b, gw_bridge_src_conn(b));
    gw_uasrc_setup(b);
}

static void teardown(gw_bridge *b) {
    uasp *t = st_of(b);
    t->gen++;
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(t->flush, &i, &k, &v);) {
        gw_loop_cancel(b->gw->loop, *(uint64_t *)v);
        free(v);
    }
    gw_map_free(t->flush);
    t->flush = gw_map_new();
    for (size_t i = 0; gw_map_next(t->batch, &i, &k, &v);) cJSON_Delete(v);
    gw_map_free(t->batch);
    t->batch = gw_map_new();
    for (size_t i = 0; gw_map_next(t->published, &i, &k, &v);) {
        if (*k) {
            cJSON *args = cJSON_CreateObject();
            cJSON_AddStringToObject(args, "device", k);
            control(b, "remove_device", args, NULL, NULL, NULL);
        }
        free(v);
    }
    cJSON *args = cJSON_CreateObject();
    cJSON_AddStringToObject(args, "owner", b->origin_tag);
    cJSON_AddArrayToObject(args, "metrics");
    control(b, "set_node_metrics", args, NULL, NULL, NULL);
    gw_map_free(t->published);
    t->published = gw_map_new();
    free(t->instance);
    t->instance = NULL;
    for (int i = 0; i < 2; i++) {
        if (t->cmd_subs[i]) gw_conn_unsubscribe(b->gw, t->cmd_subs[i]);
        t->cmd_subs[i] = 0;
    }
    for (size_t i = 0; gw_map_next(t->methods, &i, &k, &v);) method_free(v);
    gw_map_free(t->methods);
    t->methods = gw_map_new();
    for (size_t i = 0; gw_map_next(t->extra, &i, &k, &v);) cJSON_Delete(v);
    gw_map_free(t->extra);
    t->extra = gw_map_new();
    for (size_t i = 0; gw_map_next(b->items, &i, &k, &v);) gw_uasrc_unwatch(b, v);
    t->structuring = t->again = false;
    gw_uasrc_teardown(b);
}

static void fini(gw_bridge *b) {
    uasp *t = st_of(b);
    gw_map_free(t->published);
    gw_map_free(t->batch);
    gw_map_free(t->flush);
    gw_map_free(t->extra);
    gw_map_free(t->methods);
    free(t->group);
    free(t->node);
    free(t->instance);
    gw_uasrc_fini(&t->src);
    free(t);
    b->st = NULL;
}

static void connectors_changed(gw_bridge *b, bool ok) {
    uasp *t = st_of(b);
    bool source_ok = gw_bridge_connector_active(b, gw_bridge_src_conn(b));
    if (source_ok != t->source_ok) {
        t->source_ok = source_ok;
        devices_alive(b, source_ok);
    }
    if (ok) publish_structure(b); /* a restarted edge session is defined again */
}

static void scan(gw_bridge *b) { gw_uasrc_scan(b); }

const gw_bridge_type gw_bridge_ua_sp = {
    .type = "opcua-to-sparkplug",
    .source_kinds = {"opcua", NULL},
    .target_kinds = {"sparkplug", NULL},
    .target_roles = {"edge", "both", NULL},
    .sanitize = GW_SAN_SPARKPLUG,
    .scans = true,
    .validate = validate,
    .init = init,
    .fini = fini,
    .setup = setup,
    .teardown = teardown,
    .scan = scan,
    .add_item = add_item,
    .update_item = update_item,
    .remove_item = remove_item,
    .item_free = gw_uasrc_item_free,
    .connectors_changed = connectors_changed,
    .forward = forward,
    .after_rescan = after_rescan,
};
