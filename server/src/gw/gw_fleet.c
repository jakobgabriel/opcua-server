#define _GNU_SOURCE
#include "gw_fleet.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gw_api.h"
#include "gw_bridge.h"
#include "gw_conn.h"
#include "gw_core.h"
#include "gw_edge.h"
#include "gw_fleet_deploy.h"
#include "gw_http.h"
#include "gw_kube.h"
#include "gw_link.h"
#include "gw_schema.h"
#include "gw_sign.h"
#include "gw_state.h"
#include "gw_ua.h"

#define MAX_STATUS 65536
#define DEFAULT_DEVICE "PLC"
#define UNS_TEMPLATE "{uns}"

typedef struct {
    char *id;
    cJSON *entry;      /* the stored file: the entry, version, updated (deleted: a tombstone) */
    bool deleted;
    char *message;     /* the signed config message of the current version */
    cJSON *status;     /* the last status message of the edge, or NULL */
    int64_t last_seen; /* ms; 0: never */
    bool online;       /* its Sparkplug edge node */
    char *birth_group;
    gw_strv birth_metrics; /* metric names of the last DBIRTH of its device */
    bool has_birth;
    gw_strv folders;       /* machine folders carrying its properties */
    /* deployment (hub.fleet.kubernetes) */
    cJSON *dep;     /* {state, reason, message, ready, restarts, pod, phase}, NULL: none */
    char *dep_hash; /* digest of the objects last applied */
    bool dep_busy;  /* an apply or delete is in flight */
    bool dep_again; /* reconcile again when it is done */
} fedge;

struct gw_fleet {
    gw_gateway *gw;
    char *dir, *key_file, *priv, *pub, *sp_conn;
    cJSON *broker;
    gw_link *link;
    gw_map *edges; /* id -> fedge* (tombstones included) */
    uint64_t sub, check_timer, rebuild_timer;
    gw_map *moved;          /* ids of edges whose UNS path changed, until relocate_now */
    const void *sub_conn; /* the connector the subscription was made on (compared, never dereferenced) */
    /* deployments */
    cJSON *kcfg;      /* hub.fleet.kubernetes, NULL: not configured */
    gw_kube *kube;    /* NULL with kubernetes.apply false */
    char *fleet_id, *kube_ns;
    uint64_t kube_timer, kube_soon_timer;
    bool kube_listing;
    int kube_pending;
    cJSON *kube_lists[4];   /* deployments, pods, configmaps, persistentvolumeclaims */
    bool kube_list_failed;
    char *kube_error;       /* the last API error of a list, NULL after a good resync */
    int64_t kube_synced;    /* ms of the last good resync */
};

/* ------------------------------------------------------------ files */

static bool mkdirs(const char *path) {
    char *p = strdup(path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            mkdir(p, 0755);
            *s = '/';
        }
    bool ok = mkdir(p, 0755) == 0 || errno == EEXIST;
    free(p);
    return ok;
}

static char *read_file(const char *path, size_t max) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    gw_sb sb = {0};
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0 && sb.len <= max) gw_sb_addn(&sb, buf, n);
    fclose(f);
    if (sb.len > max) {
        gw_sb_free(&sb);
        return NULL;
    }
    return gw_sb_take(&sb);
}

static char *edge_path(gw_fleet *f, const char *id) { return gw_printf("%s/%s.json", f->dir, id); }

static bool load_key(gw_fleet *f, const cJSON *cfg, gw_err *err) {
    const char *k = gw_json_str(cfg, "private_key", NULL);
    if (k) {
        if (!gw_sign_is_key(k))
            return gw_fail_ptr(err, "invalid_config", 422, "/hub/fleet/private_key", "invalid key",
                               "hub.fleet.private_key must be ed25519:<base64 of 32 bytes>");
        f->priv = strdup(k);
    } else {
        char *text = read_file(f->key_file, 4096);
        if (text) {
            char *nl = strpbrk(text, "\r\n");
            if (nl) *nl = 0;
            if (!gw_sign_is_key(text)) {
                free(text);
                return gw_fail(err, "invalid_config", 422, "%s does not hold an ed25519 key", f->key_file);
            }
            f->priv = text;
        } else {
            f->priv = gw_sign_keygen();
            char *dir = strdup(f->key_file);
            char *slash = strrchr(dir, '/');
            if (slash && slash != dir) {
                *slash = 0;
                mkdirs(dir);
            }
            free(dir);
            int fd = f->priv ? open(f->key_file, O_WRONLY | O_CREAT | O_EXCL, 0600) : -1;
            bool ok = fd >= 0 && write(fd, f->priv, strlen(f->priv)) == (ssize_t)strlen(f->priv) &&
                      write(fd, "\n", 1) == 1;
            if (fd >= 0) close(fd);
            if (!ok) return gw_fail(err, "internal", 500, "cannot write the signing key %s: %s", f->key_file, strerror(errno));
            GW_INFO("fleet: generated the signing key %s", f->key_file);
        }
    }
    f->pub = gw_sign_public(f->priv);
    if (!f->pub) return gw_fail(err, "internal", 500, "cannot derive the public key");
    return true;
}

/* ------------------------------------------------------------ entries */

static const char *device_of(const cJSON *entry) { return gw_json_str(entry, "device_id", DEFAULT_DEVICE); }

/* The config document an edge receives. */
static cJSON *config_doc(const fedge *e) {
    const cJSON *en = e->entry;
    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "edge_id", e->id);
    cJSON_AddNumberToObject(d, "version", gw_json_num(en, "version", 1));
    cJSON_AddStringToObject(d, "issued", gw_json_str(en, "updated", ""));
    const char *uns = gw_json_str(en, "uns_path", NULL);
    if (uns) cJSON_AddStringToObject(d, "uns_path", uns);
    cJSON *sp = cJSON_AddObjectToObject(d, "sparkplug");
    cJSON_AddStringToObject(sp, "group_id", gw_json_str(en, "group_id", ""));
    cJSON_AddStringToObject(sp, "device_id", device_of(en));
    static const char *const KEYS[] = {"connector", "source", "points", "options"};
    for (size_t i = 0; i < 4; i++) {
        const cJSON *v = cJSON_GetObjectItem(en, KEYS[i]);
        if (v) cJSON_AddItemToObject(d, KEYS[i], cJSON_Duplicate(v, true));
    }
    return d;
}

static void seal(gw_fleet *f, fedge *e) {
    free(e->message);
    e->message = NULL;
    if (e->deleted) return;
    cJSON *doc = config_doc(e);
    e->message = gw_edge_seal(doc, f->priv);
    cJSON_Delete(doc);
}

static void publish_config(gw_fleet *f, fedge *e) {
    if (!f->link || !gw_link_connected(f->link)) return;
    char *topic = gw_edge_topic(e->id, "config");
    gw_err err = {0};
    const char *m = e->deleted ? "" : e->message;
    if (m && !gw_link_publish(f->link, topic, m, (int)strlen(m), true, &err))
        GW_WARN("fleet: cannot publish %s: %s", topic, err.message ? err.message : "?");
    gw_err_clear(&err);
    free(topic);
}

static void fedge_free(fedge *e) {
    if (!e) return;
    free(e->id);
    cJSON_Delete(e->entry);
    free(e->message);
    cJSON_Delete(e->status);
    free(e->birth_group);
    gw_strv_free(&e->birth_metrics);
    gw_strv_free(&e->folders);
    cJSON_Delete(e->dep);
    free(e->dep_hash);
    free(e);
}

static fedge *fedge_new(const char *id, cJSON *entry /* owned */) {
    fedge *e = calloc(1, sizeof *e);
    e->id = strdup(id);
    e->entry = entry;
    e->deleted = gw_json_bool(entry, "deleted", false);
    return e;
}

static void load_dir(gw_fleet *f) {
    DIR *d = opendir(f->dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d))) {
        size_t n = strlen(de->d_name);
        if (n < 6 || strcmp(de->d_name + n - 5, ".json")) continue;
        char *id = strndup(de->d_name, n - 5);
        char *path = edge_path(f, id);
        char *text = gw_edge_valid_id(id) ? read_file(path, 64 * 1024 * 1024) : NULL;
        cJSON *entry = text ? cJSON_Parse(text) : NULL;
        if (!cJSON_IsObject(entry) || !gw_str_eq(gw_json_str(entry, "id", NULL), id) ||
            !gw_json_is_int(cJSON_GetObjectItem(entry, "version"))) {
            GW_ERROR("fleet: ignoring %s: not an edge entry", path);
            cJSON_Delete(entry);
        } else {
            fedge *e = fedge_new(id, entry);
            seal(f, e);
            gw_map_set(f->edges, id, e);
        }
        free(text);
        free(path);
        free(id);
    }
    closedir(d);
}

/* ------------------------------------------------------------ the namespace */

static void relocate_now(void *arg) {
    gw_fleet *f = arg;
    f->rebuild_timer = 0;
    gw_strv ids = gw_map_keys_sorted(f->moved);
    gw_map_free(f->moved);
    f->moved = gw_map_new();
    for (size_t i = 0; i < ids.n; i++) gw_bridges_relocate(f->gw, "sparkplug-to-opcua", UNS_TEMPLATE, ids.v[i]);
    gw_strv_free(&ids);
}

/* An edge's UNS path changed (added, moved, deleted): place its tags again, only its own
 * (debounced, an import changes many). */
static void relocate_soon(gw_fleet *f, const char *id) {
    gw_map_set(f->moved, id, f);
    if (f->rebuild_timer) return;
    f->rebuild_timer = gw_loop_timer(f->gw->loop, 300, 0, relocate_now, f, NULL);
}

/* ------------------------------------------------------------ machine folders */

typedef struct {
    const fedge *e;
    gw_strv *out;
} folders_ctx;

/* The folder a {uns} bridge puts the edge in: its template up to {uns}, expanded. */
static void visit_uns(void *ctx, const char *id, const cJSON *target, const char *tmpl) {
    (void)id;
    folders_ctx *c = ctx;
    const char *u = tmpl ? strstr(tmpl, UNS_TEMPLATE) : NULL;
    if (!u) return;
    char *prefix = strndup(tmpl, (size_t)(u - tmpl) + strlen(UNS_TEMPLATE));
    const cJSON *en = c->e->entry;
    cJSON *vals = cJSON_CreateObject();
    cJSON_AddStringToObject(vals, "root", gw_json_str(target, "root", "Sparkplug"));
    cJSON_AddStringToObject(vals, "group", c->e->birth_group ? c->e->birth_group : gw_json_str(en, "group_id", ""));
    cJSON_AddStringToObject(vals, "node", c->e->id);
    cJSON_AddStringToObject(vals, "device", device_of(en));
    cJSON_AddNullToObject(vals, "metric");
    cJSON_AddStringToObject(vals, "uns", gw_json_str(en, "uns_path", ""));
    char *missing = NULL;
    gw_strv segs = gw_bridge_expand(prefix, vals, &missing);
    if (!missing && segs.n) {
        char *path = gw_join(&segs, "/");
        bool dup = false;
        for (size_t i = 0; i < c->out->n && !dup; i++) dup = !strcmp(c->out->v[i], path);
        if (!dup) gw_strv_push(c->out, path);
        free(path);
    }
    free(missing);
    gw_strv_free(&segs);
    cJSON_Delete(vals);
    free(prefix);
}

static cJSON *typed(const char *type, cJSON *value) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "type", type);
    cJSON_AddItemToObject(o, "value", value ? value : cJSON_CreateNull());
    return o;
}

static cJSON *str_or_null(const char *s) { return s ? cJSON_CreateString(s) : cJSON_CreateNull(); }

/* The machine folder's properties (gw_ua_set_folder_props). */
static cJSON *edge_props(gw_fleet *f, const fedge *e) {
    const cJSON *en = e->entry, *st = e->status;
    cJSON *p = cJSON_CreateObject();
    cJSON_AddItemToObject(p, "EdgeId", typed("String", cJSON_CreateString(e->id)));
    cJSON_AddItemToObject(p, "Kind", typed("String", str_or_null(gw_json_str(cJSON_GetObjectItem(en, "connector"), "kind", NULL))));
    cJSON_AddItemToObject(p, "ConfigVersion", typed("Int64", cJSON_CreateNumber(gw_json_num(en, "version", 0))));
    const cJSON *a = cJSON_GetObjectItem(st, "applied");
    cJSON_AddItemToObject(p, "AppliedVersion", typed("Int64", gw_json_is_int(a) ? cJSON_CreateNumber(a->valuedouble) : NULL));
    cJSON_AddItemToObject(p, "State", typed("String", cJSON_CreateString(gw_json_str(st, "state", "unknown"))));
    cJSON_AddItemToObject(p, "Online", typed("Boolean", cJSON_CreateBool(e->online)));
    cJSON_AddItemToObject(p, "PlcState", typed("String", str_or_null(gw_json_str(st, "plc", NULL))));
    /* to the second: the value is rewritten when it changes, not on every message */
    cJSON_AddItemToObject(p, "LastSeen",
                          typed("DateTime", e->last_seen ? cJSON_CreateNumber((double)(e->last_seen / 1000 * 1000)) : NULL));
    if (f->kcfg) cJSON_AddItemToObject(p, "Deployment", typed("String", cJSON_CreateString(e->dep ? gw_json_str(e->dep, "state", "unknown") : "not_deployed")));
    return p;
}

/* Put the edge's properties on its machine folders, and take them off folders it left. */
static void place(gw_fleet *f, fedge *e) {
    gw_strv now = {0};
    if (!e->deleted && gw_json_str(e->entry, "uns_path", NULL)) {
        folders_ctx c = {e, &now};
        gw_bridges_visit(f->gw, "sparkplug-to-opcua", visit_uns, &c);
    }
    for (size_t i = 0; i < e->folders.n; i++) {
        bool kept = false;
        for (size_t j = 0; j < now.n && !kept; j++) kept = !strcmp(e->folders.v[i], now.v[j]);
        if (!kept) gw_ua_set_folder_props(f->gw->ua, e->folders.v[i], NULL);
    }
    if (now.n) {
        cJSON *props = edge_props(f, e);
        for (size_t i = 0; i < now.n; i++) gw_ua_set_folder_props(f->gw->ua, now.v[i], props);
        cJSON_Delete(props);
    }
    gw_strv_free(&e->folders);
    e->folders = now;
}

static void place_all(gw_fleet *f) {
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(f->edges, &i, &k, &v);) place(f, v);
}

const char *gw_fleet_uns_path(gw_gateway *gw, const char *group, const char *node) {
    (void)group; /* the path follows the edge, whatever its Sparkplug group */
    gw_fleet *f = gw->fleet;
    fedge *e = f && node ? gw_map_get(f->edges, node) : NULL;
    return e && !e->deleted ? gw_json_str(e->entry, "uns_path", NULL) : NULL;
}

/* ------------------------------------------------------------ status and drift */

cJSON *gw_fleet_parse_status(const char *payload, size_t len) {
    if (len == 0 || len > MAX_STATUS) return NULL;
    cJSON *s = cJSON_ParseWithLength(payload, len);
    const cJSON *st = cJSON_GetObjectItem(s, "state");
    if (!cJSON_IsObject(s) || !cJSON_IsString(st)) {
        cJSON_Delete(s);
        return NULL;
    }
    const cJSON *a = cJSON_GetObjectItem(s, "applied");
    if (a && !cJSON_IsNull(a) && !gw_json_is_int(a)) {
        cJSON_Delete(s);
        return NULL;
    }
    return s;
}

static cJSON *drift_json(const fedge *e) {
    if (!e->has_birth) return cJSON_CreateNull();
    cJSON *o = cJSON_CreateObject();
    cJSON *missing = cJSON_CreateArray();
    const cJSON *p;
    cJSON_ArrayForEach(p, cJSON_GetObjectItem(e->entry, "points")) {
        const char *name = gw_json_str(p, "name", "");
        bool expand = gw_json_bool(p, "expand", false), found = false;
        char *prefix = gw_printf("%s/", name);
        for (size_t i = 0; !found && i < e->birth_metrics.n; i++)
            found = !strcmp(e->birth_metrics.v[i], name) || (expand && gw_starts_with(e->birth_metrics.v[i], prefix));
        free(prefix);
        if (!found) cJSON_AddItemToArray(missing, cJSON_CreateString(name));
    }
    const char *group = gw_json_str(e->entry, "group_id", "");
    bool group_ok = gw_str_eq(e->birth_group, group);
    cJSON_AddBoolToObject(o, "drifted", cJSON_GetArraySize(missing) > 0 || !group_ok);
    cJSON_AddItemToObject(o, "missing", missing);
    if (!group_ok) cJSON_AddStringToObject(o, "group", e->birth_group);
    return o;
}

static cJSON *status_json(const fedge *e) {
    cJSON *o = cJSON_CreateObject();
    double wanted = gw_json_num(e->entry, "version", 0);
    cJSON_AddNumberToObject(o, "wanted", wanted);
    const cJSON *applied = cJSON_GetObjectItem(e->status, "applied");
    if (gw_json_is_int(applied)) cJSON_AddNumberToObject(o, "applied", applied->valuedouble);
    else cJSON_AddNullToObject(o, "applied");
    cJSON_AddBoolToObject(o, "up_to_date", gw_json_is_int(applied) && applied->valuedouble == wanted);
    cJSON_AddStringToObject(o, "state", gw_json_str(e->status, "state", "unknown"));
    const cJSON *errs = cJSON_GetObjectItem(e->status, "errors");
    cJSON_AddItemToObject(o, "errors", cJSON_IsArray(errs) ? cJSON_Duplicate(errs, true) : cJSON_CreateArray());
    const cJSON *rej = cJSON_GetObjectItem(e->status, "rejected");
    if (gw_json_is_int(rej)) cJSON_AddNumberToObject(o, "rejected", rej->valuedouble);
    const char *plc = gw_json_str(e->status, "plc", NULL);
    if (plc) cJSON_AddStringToObject(o, "plc", plc);
    char ts[32];
    if (e->last_seen) cJSON_AddStringToObject(o, "last_seen", gw_ts_format(e->last_seen, ts));
    else cJSON_AddNullToObject(o, "last_seen");
    cJSON_AddBoolToObject(o, "online", e->online);
    cJSON_AddItemToObject(o, "drift", drift_json(e));
    if (e->dep) cJSON_AddItemToObject(o, "deployment", cJSON_Duplicate(e->dep, true));
    return o;
}

static void on_status(gw_fleet *f, const char *id, const char *payload, int len) {
    fedge *e = gw_map_get(f->edges, id);
    if (!e || e->deleted || len <= 0) return;
    cJSON *s = gw_fleet_parse_status(payload, (size_t)len);
    if (!s) {
        GW_DEBUG("fleet: ignoring a status message of '%s' that is not one", id);
        return;
    }
    cJSON_Delete(e->status);
    e->status = s;
    e->last_seen = gw_now_ms();
    place(f, e);
}

static void on_sp_event(gw_gateway *gw, void *ctx, const char *address, gw_value *v, const char *error) {
    (void)gw;
    (void)address;
    gw_fleet *f = ctx;
    if (!v || error || !cJSON_IsObject(v->value)) return;
    const cJSON *ev = v->value;
    const char *type = gw_json_str(ev, "event", ""), *g = gw_json_str(ev, "group", NULL),
               *n = gw_json_str(ev, "node", NULL), *d = gw_json_str(ev, "device", NULL);
    fedge *e = n ? gw_map_get(f->edges, n) : NULL;
    if (!e || e->deleted || !g) return;
    e->last_seen = gw_now_ms();
    if (!strcmp(type, "birth")) {
        bool online = gw_json_bool(ev, "online", true);
        if (!d) e->online = online;
        else if (gw_str_eq(d, device_of(e->entry))) {
            gw_strv_free(&e->birth_metrics);
            const cJSON *m;
            cJSON_ArrayForEach(m, cJSON_GetObjectItem(ev, "metrics")) gw_strv_push(&e->birth_metrics, gw_json_str(m, "name", ""));
            free(e->birth_group);
            e->birth_group = strdup(g);
            e->has_birth = true;
        }
        place(f, e);
    } else if (!strcmp(type, "death") && !d) {
        e->online = false;
        place(f, e);
    }
}

static void check_sub(void *arg) {
    gw_fleet *f = arg;
    place_all(f); /* bridges come and go, LastSeen moves */
    if (!f->sp_conn) return;
    gw_conn *c = gw_conn_find(f->gw, f->sp_conn);
    if (c == f->sub_conn && (f->sub || !c)) return;
    if (f->sub) gw_conn_unsubscribe(f->gw, f->sub);
    f->sub = 0;
    f->sub_conn = c;
    if (!c) return;
    cJSON *opts = cJSON_CreateObject();
    cJSON_AddStringToObject(opts, "format", "events");
    gw_err err = {0};
    f->sub = gw_conn_subscribe(c, "+/+:#", opts, on_sp_event, f, &err);
    if (!f->sub) GW_WARN("fleet: cannot follow the BIRTHs of connector '%s': %s", f->sp_conn, err.message);
    gw_err_clear(&err);
    cJSON_Delete(opts);
}

/* ------------------------------------------------------------ deployments (hub.fleet.kubernetes) */

#define APPLY_QUERY "?fieldManager=opcua-server&force=true"
#define APPLY_TYPE "application/apply-patch+yaml"

static bool deploy_enabled(const fedge *e) {
    return !e->deleted && gw_json_bool(cJSON_GetObjectItem(e->entry, "deploy"), "enabled", false);
}

static void set_dep(gw_fleet *f, fedge *e, const char *state, const char *reason, const char *message) {
    cJSON_Delete(e->dep);
    e->dep = NULL;
    if (state) {
        e->dep = cJSON_CreateObject();
        cJSON_AddStringToObject(e->dep, "state", state);
        if (reason) cJSON_AddStringToObject(e->dep, "reason", reason);
        if (message) cJSON_AddStringToObject(e->dep, "message", message);
    }
    place(f, e);
}

/* The host id the edges wait for: kubernetes.host_id, else that of the Sparkplug connector. */
static const char *edge_host_id(gw_fleet *f) {
    const char *h = gw_json_str(f->kcfg, "host_id", NULL);
    if (h || !f->sp_conn) return h;
    gw_conn *c = gw_conn_find(f->gw, f->sp_conn);
    return c ? gw_json_str(gw_conn_config(c), "host_id", NULL) : NULL;
}

static cJSON *render(gw_fleet *f, const fedge *e, char **hash, char **why) {
    gw_fleet_kube_in in = {
        .edge_id = e->id,
        .entry = e->entry,
        .kcfg = f->kcfg,
        .ns = f->kube_ns,
        .public_key = f->pub,
        .host_id = edge_host_id(f),
        .broker_url = gw_json_str(f->kcfg, "broker_url", gw_json_str(f->broker, "broker_url", NULL)),
        .fleet_id = f->fleet_id,
    };
    return gw_fleet_kube_manifests(&in, hash, why);
}

static char *object_path(gw_fleet *f, const char *kind, const char *name) {
    if (!strcmp(kind, "Deployment")) return gw_printf("/apis/apps/v1/namespaces/%s/deployments/%s", f->kube_ns, name);
    if (!strcmp(kind, "ConfigMap")) return gw_printf("/api/v1/namespaces/%s/configmaps/%s", f->kube_ns, name);
    return gw_printf("/api/v1/namespaces/%s/persistentvolumeclaims/%s", f->kube_ns, name);
}

typedef struct {
    gw_fleet *f;
    char *id;   /* the edge; NULL for a lone delete (prune) */
    cJSON *objs; /* [{kind, name, body?}] */
    int i;
    bool remove;
    char *hash;
} kjob;

static void kjob_free(kjob *j) {
    free(j->id);
    cJSON_Delete(j->objs);
    free(j->hash);
    free(j);
}

static void reconcile_edge(gw_fleet *f, fedge *e, const cJSON *states, bool force);
static void kube_soon(gw_fleet *f, int ms);

static void job_step(gw_fleet *f, kjob *j);

static void kjob_free_any(void *j) { kjob_free(j); }

static void on_job(gw_gateway *gw, void *ctx, long status, cJSON *body, const char *error) {
    (void)gw;
    kjob *j = ctx;
    gw_fleet *f = j->f;
    fedge *e = j->id ? gw_map_get(f->edges, j->id) : NULL;
    const cJSON *o = cJSON_GetArrayItem(j->objs, j->i);
    bool ok = j->remove ? (status >= 200 && status < 300) || status == 404 : status >= 200 && status < 300;
    if (!ok) {
        const char *msg = error ? error : gw_fleet_kube_message(body);
        char *m = msg ? gw_printf("%s %s: %s", gw_json_str(o, "kind", ""), gw_json_str(o, "name", ""), msg)
                      : gw_printf("%s %s: HTTP %ld", gw_json_str(o, "kind", ""), gw_json_str(o, "name", ""), status);
        GW_WARN("fleet: %s of %s failed: %s", j->remove ? "removing" : "applying", j->id ? j->id : "an object", m);
        if (e) {
            e->dep_busy = false;
            set_dep(f, e, "error", status ? "api_error" : "unreachable", m);
        }
        free(m);
        cJSON_Delete(body);
        bool again = e && e->dep_again;
        if (e) e->dep_again = false;
        kjob_free(j);
        if (again) reconcile_edge(f, e, NULL, false);
        return;
    }
    cJSON_Delete(body);
    j->i++;
    if (j->i < cJSON_GetArraySize(j->objs)) {
        job_step(f, j);
        return;
    }
    if (e) {
        e->dep_busy = false;
        if (j->remove) {
            free(e->dep_hash);
            e->dep_hash = NULL;
            set_dep(f, e, deploy_enabled(e) ? "pending" : NULL, NULL, NULL);
        } else {
            free(e->dep_hash);
            e->dep_hash = j->hash;
            j->hash = NULL;
            set_dep(f, e, "progressing", NULL, NULL);
            GW_INFO("fleet: applied the objects of edge '%s'", e->id);
        }
        bool again = e->dep_again;
        e->dep_again = false;
        if (again) reconcile_edge(f, e, NULL, false);
    }
    kjob_free(j);
    kube_soon(f, 1000);
}

static void job_step(gw_fleet *f, kjob *j) {
    const cJSON *o = cJSON_GetArrayItem(j->objs, j->i);
    char *path = object_path(f, gw_json_str(o, "kind", ""), gw_json_str(o, "name", ""));
    if (j->remove) {
        char *p = gw_printf("%s?propagationPolicy=Background", path);
        gw_kube_request(f->kube, "DELETE", p, NULL, NULL, on_job, j, kjob_free_any);
        free(p);
    } else {
        char *p = gw_printf("%s" APPLY_QUERY, path);
        char *body = cJSON_PrintUnformatted(cJSON_GetObjectItem(o, "body"));
        gw_kube_request(f->kube, "PATCH", p, APPLY_TYPE, body, on_job, j, kjob_free_any);
        free(body);
        free(p);
    }
    free(path);
}

static void add_obj(cJSON *objs, const char *kind, const char *name, const cJSON *body) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "kind", kind);
    cJSON_AddStringToObject(o, "name", name);
    if (body) cJSON_AddItemToObject(o, "body", cJSON_Duplicate(body, true));
    cJSON_AddItemToArray(objs, o);
}

static void kube_apply(gw_fleet *f, fedge *e) {
    if (!f->kube) return;
    if (e->dep_busy) {
        e->dep_again = true;
        return;
    }
    char *hash = NULL, *why = NULL;
    cJSON *list = render(f, e, &hash, &why);
    if (!list) {
        set_dep(f, e, "error", "invalid", why);
        free(why);
        return;
    }
    kjob *j = calloc(1, sizeof *j);
    j->f = f;
    j->id = strdup(e->id);
    j->hash = hash;
    j->objs = cJSON_CreateArray();
    const cJSON *o;
    cJSON_ArrayForEach(o, list) {
        add_obj(j->objs, gw_json_str(o, "kind", ""), gw_json_str(cJSON_GetObjectItem(o, "metadata"), "name", ""), o);
    }
    cJSON_Delete(list);
    e->dep_busy = true;
    set_dep(f, e, "applying", NULL, NULL);
    job_step(f, j);
}

static void kube_remove(gw_fleet *f, fedge *e) {
    if (!f->kube) {
        set_dep(f, e, NULL, NULL, NULL);
        return;
    }
    if (e->dep_busy) {
        e->dep_again = true;
        return;
    }
    char *name = gw_fleet_kube_name(e->id);
    kjob *j = calloc(1, sizeof *j);
    j->f = f;
    j->id = strdup(e->id);
    j->remove = true;
    j->objs = cJSON_CreateArray();
    add_obj(j->objs, "Deployment", name, NULL);
    add_obj(j->objs, "ConfigMap", name, NULL);
    add_obj(j->objs, "PersistentVolumeClaim", name, NULL);
    free(name);
    e->dep_busy = true;
    set_dep(f, e, "removing", NULL, NULL);
    job_step(f, j);
}

/* Deploy or remove as the entry says; with states (a resync), also see what the cluster runs. */
static void reconcile_edge(gw_fleet *f, fedge *e, const cJSON *states, bool force) {
    if (!f->kcfg || e->dep_busy) {
        if (e->dep_busy) e->dep_again = true;
        return;
    }
    if (!deploy_enabled(e)) {
        if (e->dep && f->kube) kube_remove(f, e);
        else if (e->dep) set_dep(f, e, NULL, NULL, NULL);
        return;
    }
    if (!f->kube) { /* manifests only */
        set_dep(f, e, "manifests_only", NULL, NULL);
        return;
    }
    char *hash = NULL, *why = NULL;
    cJSON *list = render(f, e, &hash, &why);
    cJSON_Delete(list);
    if (!hash) {
        set_dep(f, e, "error", "invalid", why);
        free(why);
        return;
    }
    const cJSON *st = states ? cJSON_GetObjectItem(states, e->id) : NULL;
    bool changed = !e->dep_hash || strcmp(e->dep_hash, hash);
    free(hash);
    if (force || changed || (states && !st)) {
        kube_apply(f, e);
        return;
    }
    if (st) {
        cJSON_Delete(e->dep);
        e->dep = cJSON_Duplicate(st, true);
        place(f, e);
    }
}

static void prune_obj(gw_gateway *gw, void *ctx, long status, cJSON *body, const char *error) {
    (void)gw;
    char *what = ctx;
    if (!(status >= 200 && status < 300) && status != 404)
        GW_WARN("fleet: cannot delete %s: %s", what, error ? error : gw_fleet_kube_message(body) ? gw_fleet_kube_message(body) : "?");
    else
        GW_INFO("fleet: deleted %s (its edge is not deployed)", what);
    cJSON_Delete(body);
    free(what);
}

/* Objects of this fleet whose edge is gone or not deployed. */
static void prune(gw_fleet *f, const cJSON *list, const char *kind) {
    const cJSON *o;
    cJSON_ArrayForEach(o, cJSON_GetObjectItem(list, "items")) {
        const cJSON *meta = cJSON_GetObjectItem(o, "metadata");
        const char *name = gw_json_str(meta, "name", NULL);
        const char *id = gw_json_str(cJSON_GetObjectItem(meta, "annotations"), GW_KUBE_ANN_EDGE_ID, NULL);
        if (!name || cJSON_GetObjectItem(meta, "deletionTimestamp")) continue;
        fedge *e = id ? gw_map_get(f->edges, id) : NULL;
        if (e && (deploy_enabled(e) || e->dep_busy)) continue;
        char *path = object_path(f, kind, name);
        char *p = gw_printf("%s?propagationPolicy=Background", path);
        gw_kube_request(f->kube, "DELETE", p, NULL, NULL, prune_obj, gw_printf("%s %s", kind, name), free);
        free(p);
        free(path);
    }
}

static void reconcile_all(gw_fleet *f) {
    cJSON *states = gw_fleet_kube_states(f->kube_lists[0], f->kube_lists[1]);
    const char *k;
    void *v;
    bool settling = false;
    for (size_t i = 0; gw_map_next(f->edges, &i, &k, &v);) {
        fedge *e = v;
        reconcile_edge(f, e, states, false);
        const char *st = e->dep ? gw_json_str(e->dep, "state", "") : "";
        settling |= deploy_enabled(e) && (!strcmp(st, "progressing") || !strcmp(st, "pending"));
    }
    cJSON_Delete(states);
    if (settling) kube_soon(f, 2000); /* while pods start, look again sooner than resync_s */
    if (gw_json_bool(f->kcfg, "prune", true)) {
        prune(f, f->kube_lists[0], "Deployment");
        prune(f, f->kube_lists[2], "ConfigMap");
        prune(f, f->kube_lists[3], "PersistentVolumeClaim");
    }
}

typedef struct {
    gw_fleet *f;
    int slot;
} lctx;

static void on_list(gw_gateway *gw, void *ctx, long status, cJSON *body, const char *error) {
    (void)gw;
    lctx *c = ctx;
    gw_fleet *f = c->f;
    if (status == 200 && cJSON_IsArray(cJSON_GetObjectItem(body, "items"))) {
        cJSON_Delete(f->kube_lists[c->slot]);
        f->kube_lists[c->slot] = body;
        body = NULL;
    } else {
        f->kube_list_failed = true;
        const char *msg = error ? error : gw_fleet_kube_message(body);
        free(f->kube_error);
        f->kube_error = msg ? strdup(msg) : gw_printf("listing failed: HTTP %ld", status);
    }
    cJSON_Delete(body);
    free(c);
    if (--f->kube_pending > 0) return;
    f->kube_listing = false;
    if (f->kube_list_failed) {
        GW_WARN("fleet: Kubernetes API: %s", f->kube_error);
        return; /* never prune on a partial view */
    }
    free(f->kube_error);
    f->kube_error = NULL;
    f->kube_synced = gw_now_ms();
    reconcile_all(f);
}

static void kube_resync(void *arg) {
    gw_fleet *f = arg;
    if (!f->kube || f->kube_listing) return;
    f->kube_listing = true;
    f->kube_list_failed = false;
    char *sel = gw_fleet_kube_selector(f->fleet_id);
    static const char *const FMT[] = {"/apis/apps/v1/namespaces/%s/deployments?labelSelector=%s",
                                      "/api/v1/namespaces/%s/pods?labelSelector=%s",
                                      "/api/v1/namespaces/%s/configmaps?labelSelector=%s",
                                      "/api/v1/namespaces/%s/persistentvolumeclaims?labelSelector=%s"};
    f->kube_pending = 4;
    for (int i = 0; i < 4; i++) {
        lctx *c = calloc(1, sizeof *c);
        c->f = f;
        c->slot = i;
        char *path = gw_printf(FMT[i], f->kube_ns, sel);
        gw_kube_request(f->kube, "GET", path, NULL, NULL, on_list, c, free);
        free(path);
    }
    free(sel);
}

static void kube_soon_fire(void *arg) {
    gw_fleet *f = arg;
    f->kube_soon_timer = 0;
    kube_resync(f);
}

static void kube_soon(gw_fleet *f, int ms) {
    if (!f->kube || f->kube_soon_timer) return;
    f->kube_soon_timer = gw_loop_timer(f->gw->loop, ms, 0, kube_soon_fire, f, NULL);
}

static bool kube_start(gw_fleet *f, const cJSON *cfg, gw_err *err) {
    const cJSON *k = cJSON_GetObjectItem(cfg, "kubernetes");
    if (!cJSON_IsObject(k) || !gw_json_bool(k, "enabled", true)) return true;
    f->kcfg = cJSON_Duplicate(k, true);
    f->fleet_id = gw_fleet_kube_fleet_id(f->pub);
    const char *ns = gw_json_str(k, "namespace", NULL);
    f->kube_ns = ns ? strdup(ns) : gw_kube_sa_namespace();
    if (!f->kube_ns) f->kube_ns = strdup("default");
    if (!gw_json_bool(k, "apply", true)) {
        GW_INFO("fleet: Kubernetes manifests only (kubernetes.apply is false)");
        return true;
    }
    f->kube = gw_kube_start(f->gw, k, err);
    if (!f->kube) return false;
    const char *key;
    void *v;
    for (size_t i = 0; gw_map_next(f->edges, &i, &key, &v);)
        if (deploy_enabled(v)) set_dep(f, v, "pending", NULL, NULL);
    int resync = (int)gw_json_num(k, "resync_s", 30);
    if (resync < 5) resync = 5;
    f->kube_timer = gw_loop_timer(f->gw->loop, 500, (int64_t)resync * 1000, kube_resync, f, NULL);
    GW_INFO("fleet: deploys edges to namespace %s at %s (fleet %s)", f->kube_ns, gw_kube_url(f->kube), f->fleet_id);
    return true;
}

static cJSON *kube_json(gw_fleet *f) {
    if (!f->kcfg) return cJSON_CreateNull();
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "namespace", f->kube_ns);
    cJSON_AddStringToObject(o, "fleet_id", f->fleet_id);
    cJSON_AddBoolToObject(o, "apply", f->kube != NULL);
    if (f->kube) cJSON_AddStringToObject(o, "api_url", gw_kube_url(f->kube));
    char ts[32];
    if (f->kube_synced) cJSON_AddStringToObject(o, "synced", gw_ts_format(f->kube_synced, ts));
    else cJSON_AddNullToObject(o, "synced");
    if (f->kube_error) cJSON_AddStringToObject(o, "last_error", f->kube_error);
    else cJSON_AddNullToObject(o, "last_error");
    return o;
}

/* ------------------------------------------------------------ link */

static void on_up(gw_gateway *gw, void *ctx) {
    (void)gw;
    gw_fleet *f = ctx;
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(f->edges, &i, &k, &v);)
        if (!((fedge *)v)->deleted) publish_config(f, v);
}

static void on_message(gw_gateway *gw, void *ctx, const char *topic, const char *payload, int len, bool retain) {
    (void)gw;
    (void)retain;
    gw_strv parts = gw_split(topic, '/', false);
    if (parts.n == 4 && !strcmp(parts.v[3], "status")) on_status(ctx, parts.v[2], payload, len);
    gw_strv_free(&parts);
}

/* ------------------------------------------------------------ lifecycle */

bool gw_fleet_start(gw_gateway *gw, gw_err *err) {
    const cJSON *cfg = cJSON_GetObjectItem(cJSON_GetObjectItem(gw->doc, "hub"), "fleet");
    if (!cJSON_IsObject(cfg) || !gw_json_bool(cfg, "enabled", true)) return true;
    gw_fleet *f = calloc(1, sizeof *f);
    f->gw = gw;
    gw->fleet = f;
    f->edges = gw_map_new();
    f->moved = gw_map_new();
    char *base = NULL;
    if (gw->cfg.state_file) {
        base = strdup(gw->cfg.state_file);
        char *slash = strrchr(base, '/');
        if (slash) *slash = 0;
        else strcpy(base, ".");
    } else {
        base = strdup("/data");
    }
    char *ddir = gw_printf("%s/edges", base), *dkey = gw_printf("%s/fleet-signing.key", base);
    f->dir = strdup(gw_json_str(cfg, "dir", ddir));
    f->key_file = strdup(gw_json_str(cfg, "key_file", dkey));
    free(ddir);
    free(dkey);
    free(base);
    f->sp_conn = gw_strdup(gw_json_str(cfg, "sparkplug_connector", NULL));
    f->broker = cJSON_Duplicate(cJSON_GetObjectItem(cfg, "broker"), true);
    if (!mkdirs(f->dir)) return gw_fail(err, "internal", 500, "cannot create %s: %s", f->dir, strerror(errno));
    if (!load_key(f, cfg, err)) return false;
    load_dir(f);
    GW_INFO("fleet: %zu edges in %s; public key %s", gw_map_count(f->edges), f->dir, f->pub);
    if (cJSON_IsObject(f->broker)) {
        const char *filters[] = {GW_EDGE_TOPIC_PREFIX "+/status", NULL};
        char *cid = gw_printf("%s-fleet", gw_json_str(cfg, "client_id", "opcua-server"));
        gw_link_handlers h = {.up = on_up, .message = on_message};
        f->link = gw_link_start(gw, "fleet", f->broker, cid, NULL, filters, h, f);
        free(cid);
    }
    check_sub(f);
    f->check_timer = gw_loop_timer(gw->loop, 2000, 2000, check_sub, f, NULL);
    return kube_start(f, cfg, err);
}

void gw_fleet_shutdown(gw_gateway *gw) {
    gw_fleet *f = gw->fleet;
    if (!f) return;
    gw_loop_cancel(gw->loop, f->check_timer);
    gw_loop_cancel(gw->loop, f->rebuild_timer);
    gw_loop_cancel(gw->loop, f->kube_timer);
    gw_loop_cancel(gw->loop, f->kube_soon_timer);
    f->check_timer = f->rebuild_timer = f->kube_timer = f->kube_soon_timer = 0;
    gw_kube_stop(f->kube);
    if (f->sub) gw_conn_unsubscribe(gw, f->sub);
    f->sub = 0;
    gw_link_stop(f->link);
}

void gw_fleet_free(gw_gateway *gw) {
    gw_fleet *f = gw->fleet;
    if (!f) return;
    gw_link_free(f->link);
    gw_kube_free(f->kube);
    cJSON_Delete(f->kcfg);
    free(f->fleet_id);
    free(f->kube_ns);
    free(f->kube_error);
    for (int i = 0; i < 4; i++) cJSON_Delete(f->kube_lists[i]);
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(f->edges, &i, &k, &v);) fedge_free(v);
    gw_map_free(f->edges);
    gw_map_free(f->moved);
    free(f->dir);
    free(f->key_file);
    if (f->priv) memset(f->priv, 0, strlen(f->priv));
    free(f->priv);
    free(f->pub);
    free(f->sp_conn);
    cJSON_Delete(f->broker);
    free(f);
    gw->fleet = NULL;
}

/* ------------------------------------------------------------ API */

static gw_fleet *need_fleet(gw_gateway *gw, gw_req *req) {
    if (gw->fleet) return gw->fleet;
    gw_err err = {0};
    gw_fail(&err, "fleet_disabled", 404, "this server holds no edge registry (hub.fleet)");
    gw_http_respond_err(req, &err);
    return NULL;
}

static fedge *get_or_404(gw_fleet *f, gw_req *req, const char *id) {
    fedge *e = gw_map_get(f->edges, id);
    if (e && !e->deleted) return e;
    gw_err err = {0};
    char *what = gw_printf("edge '%s'", id);
    gw_not_found(&err, what);
    free(what);
    gw_http_respond_err(req, &err);
    return NULL;
}

static cJSON *edge_json(const fedge *e, bool full) {
    cJSON *o = cJSON_CreateObject();
    const cJSON *it;
    cJSON_ArrayForEach(it, e->entry) {
        if (!full && (!strcmp(it->string, "points") || !strcmp(it->string, "connector") ||
                      !strcmp(it->string, "source") || !strcmp(it->string, "options")))
            continue;
        cJSON_AddItemToObject(o, it->string, cJSON_Duplicate(it, true));
    }
    if (!full) {
        const cJSON *conn = cJSON_GetObjectItem(e->entry, "connector");
        cJSON_AddStringToObject(o, "kind", gw_json_str(conn, "kind", ""));
        cJSON_AddNumberToObject(o, "points", cJSON_GetArraySize(cJSON_GetObjectItem(e->entry, "points")));
    } else {
        /* secret references stay as they are; literal secrets are refused anyway */
    }
    cJSON_AddItemToObject(o, "status", status_json(e));
    return o;
}

typedef struct {
    gw_fleet *f;
    gw_strv ids;
} list_ctx;

static cJSON *list_item(void *ctx, size_t i) {
    list_ctx *c = ctx;
    return edge_json(gw_map_get(c->f->edges, c->ids.v[i]), false);
}

static void h_list(gw_gateway *gw, gw_req *req, char **p) {
    (void)p;
    gw_fleet *f = need_fleet(gw, req);
    if (!f) return;
    list_ctx c = {f, {0}};
    gw_strv all = gw_map_keys_sorted(f->edges);
    for (size_t i = 0; i < all.n; i++)
        if (!((fedge *)gw_map_get(f->edges, all.v[i]))->deleted) gw_strv_push(&c.ids, all.v[i]);
    gw_strv_free(&all);
    gw_api_list(req, (const char *const *)c.ids.v, c.ids.n, list_item, &c);
    gw_strv_free(&c.ids);
}

static void h_get(gw_gateway *gw, gw_req *req, char **p) {
    gw_fleet *f = need_fleet(gw, req);
    fedge *e = f ? get_or_404(f, req, p[0]) : NULL;
    if (e) gw_http_respond_json(req, 200, edge_json(e, true));
}

static void h_message(gw_gateway *gw, gw_req *req, char **p) {
    gw_fleet *f = need_fleet(gw, req);
    fedge *e = f ? get_or_404(f, req, p[0]) : NULL;
    if (e) gw_http_respond_json(req, 200, cJSON_Parse(e->message ? e->message : "null"));
}

static void h_fleet(gw_gateway *gw, gw_req *req, char **p) {
    (void)p;
    gw_fleet *f = need_fleet(gw, req);
    if (!f) return;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "public_key", f->pub);
    cJSON_AddStringToObject(o, "dir", f->dir);
    size_t n = 0, up = 0, online = 0;
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(f->edges, &i, &k, &v);) {
        fedge *e = v;
        if (e->deleted) continue;
        n++;
        online += e->online;
        const cJSON *a = cJSON_GetObjectItem(e->status, "applied");
        up += gw_json_is_int(a) && a->valuedouble == gw_json_num(e->entry, "version", 0);
    }
    cJSON_AddNumberToObject(o, "edges", (double)n);
    cJSON_AddNumberToObject(o, "up_to_date", (double)up);
    cJSON_AddNumberToObject(o, "online", (double)online);
    if (f->sp_conn) cJSON_AddStringToObject(o, "sparkplug_connector", f->sp_conn);
    cJSON_AddItemToObject(o, "broker", f->link ? gw_link_status(f->link) : cJSON_CreateNull());
    cJSON_AddItemToObject(o, "kubernetes", kube_json(f));
    gw_http_respond_json(req, 200, o);
}

static void h_edge(gw_gateway *gw, gw_req *req, char **p) {
    (void)p;
    cJSON *s = gw_edge_status(gw);
    if (s) {
        gw_http_respond_json(req, 200, s);
        return;
    }
    gw_err err = {0};
    gw_fail(&err, "edge_disabled", 404, "this server does not run in edge mode (hub.edge)");
    gw_http_respond_err(req, &err);
}

/* The same entry apart from its version (and, with skip_deploy, its deploy settings). */
static bool same_content(const cJSON *a, const cJSON *b, bool skip_deploy) {
    cJSON *x = cJSON_Duplicate(a, true), *y = cJSON_Duplicate(b, true);
    static const char *const META[] = {"version", "updated", "deleted", "deploy"};
    for (size_t i = 0; i < (skip_deploy ? 4u : 3u); i++) {
        cJSON_DeleteItemFromObject(x, META[i]);
        cJSON_DeleteItemFromObject(y, META[i]);
    }
    bool same = cJSON_Compare(x, y, true);
    cJSON_Delete(x);
    cJSON_Delete(y);
    return same;
}

/* Validate a new entry for id, store it with the next version and publish it.
 * Returns 200/201, or 0 with err. *out: the edge. */
static int store(gw_fleet *f, const char *id, const cJSON *body, bool create, fedge **out, gw_err *err) {
    if (!cJSON_IsObject(body)) return gw_fail(err, "invalid_request", 422, "an edge is an object"), 0;
    if (!gw_edge_valid_id(id))
        return gw_fail_ptr(err, "invalid_request", 422, "/id", "invalid edge id",
                           "an edge id is 1 to 128 of A-Z a-z 0-9 - _ ."), 0;
    const char *bid = gw_json_str(body, "id", NULL);
    if (bid && strcmp(bid, id)) return gw_fail_ptr(err, "invalid_request", 422, "/id", "differs", "the id cannot change"), 0;
    fedge *old = gw_map_get(f->edges, id);
    if (create && old && !old->deleted) {
        char *what = gw_printf("edge '%s'", id);
        gw_already_exists(err, what);
        free(what);
        return 0;
    }
    cJSON *entry = cJSON_Duplicate(body, true);
    static const char *const DROP[] = {"id", "version", "updated", "status", "deleted"};
    for (size_t i = 0; i < sizeof DROP / sizeof DROP[0]; i++) cJSON_DeleteItemFromObject(entry, DROP[i]);
    cJSON_AddStringToObject(entry, "id", id);
    const cJSON *def = gw_json_pointer((cJSON *)gw_main_schema(), "/$defs/edge_entry");
    cJSON *errors = gw_schema_validate(gw_main_schema(), def, entry, "");
    if (cJSON_GetArraySize(errors)) {
        gw_fail(err, "invalid_edge", 422, "the edge does not match the schema");
        err->errors = errors;
        cJSON_Delete(entry);
        return 0;
    }
    cJSON_Delete(errors);
    const char *uns = gw_json_str(entry, "uns_path", NULL);
    const char *k;
    void *v;
    for (size_t i = 0; uns && gw_map_next(f->edges, &i, &k, &v);) {
        const fedge *o = v;
        if (o->deleted || !strcmp(o->id, id) || !gw_str_eq(gw_json_str(o->entry, "uns_path", NULL), uns)) continue;
        gw_fail_ptr(err, "uns_path_in_use", 409, "/uns_path", "in use", "edge '%s' is at UNS path '%s' already", o->id, uns);
        cJSON_Delete(entry);
        return 0;
    }
    if (old && !old->deleted && same_content(old->entry, entry, false)) {
        cJSON_Delete(entry);
        *out = old;
        return 200;
    }
    if (old && !old->deleted && same_content(old->entry, entry, true)) {
        /* only deploy changed: the edge's config and its version stay */
        cJSON_AddNumberToObject(entry, "version", gw_json_num(old->entry, "version", 1));
        cJSON_AddStringToObject(entry, "updated", gw_json_str(old->entry, "updated", ""));
        char *path = edge_path(f, id);
        bool ok = gw_write_atomic(path, entry);
        free(path);
        if (!ok) {
            cJSON_Delete(entry);
            return gw_fail(err, "internal", 500, "cannot write the edge's file: %s", strerror(errno)), 0;
        }
        cJSON_Delete(old->entry);
        old->entry = entry;
        reconcile_edge(f, old, NULL, false);
        *out = old;
        return 200;
    }
    double version = old ? gw_json_num(old->entry, "version", 0) + 1 : 1;
    char ts[32];
    cJSON_AddNumberToObject(entry, "version", version);
    cJSON_AddStringToObject(entry, "updated", gw_ts_format(gw_now_ms(), ts));
    fedge tmp = {.id = (char *)id, .entry = entry};
    cJSON *doc = config_doc(&tmp);
    cJSON *problems = gw_edge_check_config(f->gw, doc);
    cJSON_Delete(doc);
    if (cJSON_GetArraySize(problems)) {
        gw_fail(err, "invalid_edge", 422, "the edge's config would be rejected by the edge");
        err->errors = cJSON_CreateArray();
        const cJSON *x;
        cJSON_ArrayForEach(x, problems) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "pointer", "");
            cJSON_AddStringToObject(o, "message", x->valuestring);
            cJSON_AddItemToArray(err->errors, o);
        }
        cJSON_Delete(problems);
        cJSON_Delete(entry);
        return 0;
    }
    cJSON_Delete(problems);
    char *path = edge_path(f, id);
    bool ok = gw_write_atomic(path, entry);
    free(path);
    if (!ok) {
        cJSON_Delete(entry);
        return gw_fail(err, "internal", 500, "cannot write the edge's file: %s", strerror(errno)), 0;
    }
    bool moved = !old || old->deleted ||
                 !gw_str_eq(gw_json_str(old->entry, "uns_path", NULL), gw_json_str(entry, "uns_path", NULL));
    if (!old) {
        old = fedge_new(id, entry);
        gw_map_set(f->edges, id, old);
    } else {
        cJSON_Delete(old->entry);
        old->entry = entry;
        old->deleted = false;
    }
    seal(f, old);
    publish_config(f, old);
    place(f, old);
    reconcile_edge(f, old, NULL, false);
    if (moved) relocate_soon(f, id);
    GW_INFO("fleet: edge '%s' is at version %.0f", id, version);
    *out = old;
    return create ? 201 : 200;
}

static void h_create(gw_gateway *gw, gw_req *req, char **p) {
    (void)p;
    gw_fleet *f = need_fleet(gw, req);
    if (!f) return;
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    fedge *e = NULL;
    int status = body ? store(f, gw_json_str(body, "id", ""), body, true, &e, &err) : 0;
    if (!status) gw_http_respond_err(req, &err);
    else gw_http_respond_json(req, status, edge_json(e, true));
}

static void h_replace(gw_gateway *gw, gw_req *req, char **p) {
    gw_fleet *f = need_fleet(gw, req);
    if (!f) return;
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    fedge *e = NULL;
    fedge *old = gw_map_get(f->edges, p[0]);
    int status = body ? store(f, p[0], body, false, &e, &err) : 0;
    if (status && (!old || old->deleted)) status = 201;
    if (!status) gw_http_respond_err(req, &err);
    else gw_http_respond_json(req, status, edge_json(e, true));
}

static void h_points(gw_gateway *gw, gw_req *req, char **p) {
    gw_fleet *f = need_fleet(gw, req);
    fedge *e = f ? get_or_404(f, req, p[0]) : NULL;
    if (e) gw_http_respond_json(req, 200, cJSON_Duplicate(cJSON_GetObjectItem(e->entry, "points"), true));
}

static void h_put_points(gw_gateway *gw, gw_req *req, char **p) {
    gw_fleet *f = need_fleet(gw, req);
    fedge *e = f ? get_or_404(f, req, p[0]) : NULL;
    if (!e) return;
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    if (body && !cJSON_IsArray(body)) gw_fail(&err, "invalid_request", 422, "the points are an array");
    if (!body || !cJSON_IsArray(body)) {
        gw_http_respond_err(req, &err);
        return;
    }
    cJSON *entry = cJSON_Duplicate(e->entry, true);
    cJSON_DeleteItemFromObject(entry, "points");
    cJSON_AddItemToObject(entry, "points", cJSON_Duplicate(body, true));
    fedge *out = NULL;
    int status = store(f, p[0], entry, false, &out, &err);
    cJSON_Delete(entry);
    if (!status) gw_http_respond_err(req, &err);
    else gw_http_respond_json(req, 200, edge_json(out, true));
}

static void h_delete(gw_gateway *gw, gw_req *req, char **p) {
    gw_fleet *f = need_fleet(gw, req);
    fedge *e = f ? get_or_404(f, req, p[0]) : NULL;
    if (!e) return;
    /* a tombstone keeps the version, so a new edge of that id continues above it */
    cJSON *t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "id", e->id);
    cJSON_AddNumberToObject(t, "version", gw_json_num(e->entry, "version", 0));
    cJSON_AddBoolToObject(t, "deleted", true);
    char *path = edge_path(f, e->id);
    bool ok = gw_write_atomic(path, t);
    free(path);
    if (!ok) {
        cJSON_Delete(t);
        gw_err err = {0};
        gw_fail(&err, "internal", 500, "cannot write the edge's file: %s", strerror(errno));
        gw_http_respond_err(req, &err);
        return;
    }
    cJSON_Delete(e->entry);
    e->entry = t;
    e->deleted = true;
    seal(f, e);
    publish_config(f, e); /* clears the retained config */
    cJSON_Delete(e->status);
    e->status = NULL;
    e->has_birth = false;
    place(f, e);
    reconcile_edge(f, e, NULL, false); /* removes its objects */
    kube_soon(f, 2000);                /* and prunes what is left */
    relocate_soon(f, e->id);
    gw_http_respond(req, 204, NULL, NULL, 0);
}

static bool need_kube(gw_fleet *f, gw_req *req) {
    if (f->kcfg) return true;
    gw_err err = {0};
    gw_fail(&err, "kubernetes_disabled", 409, "this registry does not deploy edges (hub.fleet.kubernetes)");
    gw_http_respond_err(req, &err);
    return false;
}

static void h_deploy(gw_gateway *gw, gw_req *req, char **p) {
    gw_fleet *f = need_fleet(gw, req);
    fedge *e = f ? get_or_404(f, req, p[0]) : NULL;
    if (!e || !need_kube(f, req)) return;
    gw_err err = {0};
    cJSON *body = NULL;
    size_t blen = 0;
    gw_req_body(req, &blen);
    if (blen) {
        body = gw_req_json(req, &err);
        if (body && !cJSON_IsObject(body)) gw_fail(&err, "invalid_request", 422, "the body is an object (deploy settings)");
        if (!body || !cJSON_IsObject(body)) {
            gw_http_respond_err(req, &err);
            return;
        }
    }
    cJSON *entry = cJSON_Duplicate(e->entry, true);
    cJSON *dep = cJSON_GetObjectItem(entry, "deploy");
    if (!cJSON_IsObject(dep)) {
        cJSON_DeleteItemFromObject(entry, "deploy");
        dep = cJSON_AddObjectToObject(entry, "deploy");
    }
    const cJSON *it;
    cJSON_ArrayForEach(it, body) {
        cJSON_DeleteItemFromObject(dep, it->string);
        cJSON_AddItemToObject(dep, it->string, cJSON_Duplicate(it, true));
    }
    cJSON_DeleteItemFromObject(dep, "enabled");
    cJSON_AddBoolToObject(dep, "enabled", true);
    fedge *out = NULL;
    int status = store(f, p[0], entry, false, &out, &err);
    cJSON_Delete(entry);
    if (!status) {
        gw_http_respond_err(req, &err);
        return;
    }
    if (f->kube && !out->dep_busy) kube_apply(f, out); /* a click applies, changed or not */
    gw_http_respond_json(req, 202, edge_json(out, true));
}

static void h_undeploy(gw_gateway *gw, gw_req *req, char **p) {
    gw_fleet *f = need_fleet(gw, req);
    fedge *e = f ? get_or_404(f, req, p[0]) : NULL;
    if (!e || !need_kube(f, req)) return;
    cJSON *entry = cJSON_Duplicate(e->entry, true);
    cJSON *dep = cJSON_GetObjectItem(entry, "deploy");
    if (cJSON_IsObject(dep)) {
        cJSON_DeleteItemFromObject(dep, "enabled");
        cJSON_AddBoolToObject(dep, "enabled", false);
    }
    gw_err err = {0};
    fedge *out = NULL;
    int status = store(f, p[0], entry, false, &out, &err);
    cJSON_Delete(entry);
    if (!status) {
        gw_http_respond_err(req, &err);
        return;
    }
    if (f->kube && !out->dep && !out->dep_busy) kube_remove(f, out); /* also objects left from before a restart */
    gw_http_respond_json(req, 202, edge_json(out, true));
}

static void h_manifests(gw_gateway *gw, gw_req *req, char **p) {
    gw_fleet *f = need_fleet(gw, req);
    fedge *e = f ? get_or_404(f, req, p[0]) : NULL;
    if (!e || !need_kube(f, req)) return;
    char *hash = NULL, *why = NULL;
    cJSON *items = render(f, e, &hash, &why);
    free(hash);
    if (!items) {
        gw_err err = {0};
        gw_fail(&err, "invalid_edge", 422, "%s", why);
        free(why);
        gw_http_respond_err(req, &err);
        return;
    }
    cJSON *list = cJSON_CreateObject();
    cJSON_AddStringToObject(list, "apiVersion", "v1");
    cJSON_AddStringToObject(list, "kind", "List");
    cJSON_AddItemToObject(list, "items", items);
    gw_http_respond_json(req, 200, list);
}

const gw_api_route gw_api_fleet_routes[] = {
    {"GET", "/api/v1/fleet", GW_ROLE_VIEWER, h_fleet},
    {"GET", "/api/v1/edge", GW_ROLE_VIEWER, h_edge},
    {"GET", "/api/v1/edges", GW_ROLE_VIEWER, h_list},
    {"POST", "/api/v1/edges", GW_ROLE_ADMIN, h_create},
    {"GET", "/api/v1/edges/{id}", GW_ROLE_VIEWER, h_get},
    {"PUT", "/api/v1/edges/{id}", GW_ROLE_ADMIN, h_replace},
    {"DELETE", "/api/v1/edges/{id}", GW_ROLE_ADMIN, h_delete},
    {"GET", "/api/v1/edges/{id}/points", GW_ROLE_VIEWER, h_points},
    {"PUT", "/api/v1/edges/{id}/points", GW_ROLE_ADMIN, h_put_points},
    {"GET", "/api/v1/edges/{id}/config", GW_ROLE_ADMIN, h_message},
    {"POST", "/api/v1/edges/{id}/deploy", GW_ROLE_ADMIN, h_deploy},
    {"DELETE", "/api/v1/edges/{id}/deploy", GW_ROLE_ADMIN, h_undeploy},
    {"GET", "/api/v1/edges/{id}/manifests", GW_ROLE_ADMIN, h_manifests},
    {NULL, NULL, 0, NULL},
};
