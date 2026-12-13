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
#include "gw_conn.h"
#include "gw_core.h"
#include "gw_edge.h"
#include "gw_http.h"
#include "gw_link.h"
#include "gw_schema.h"
#include "gw_sign.h"
#include "gw_state.h"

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
} fedge;

struct gw_fleet {
    gw_gateway *gw;
    char *dir, *key_file, *priv, *pub, *sp_conn;
    cJSON *broker;
    gw_link *link;
    gw_map *edges; /* id -> fedge* (tombstones included) */
    uint64_t sub, check_timer, rebuild_timer;
    const void *sub_conn; /* the connector the subscription was made on (compared, never dereferenced) */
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

static void rebuild_now(void *arg) {
    gw_fleet *f = arg;
    f->rebuild_timer = 0;
    gw_bridges_rebuild_matching(f->gw, "sparkplug-to-opcua", UNS_TEMPLATE);
}

/* UNS paths changed: place the edges again (debounced, an import changes many). */
static void rebuild_soon(gw_fleet *f) {
    if (f->rebuild_timer) return;
    f->rebuild_timer = gw_loop_timer(f->gw->loop, 300, 0, rebuild_now, f, NULL);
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
    } else if (!strcmp(type, "death") && !d) {
        e->online = false;
    }
}

static void check_sub(void *arg) {
    gw_fleet *f = arg;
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
    return true;
}

void gw_fleet_shutdown(gw_gateway *gw) {
    gw_fleet *f = gw->fleet;
    if (!f) return;
    gw_loop_cancel(gw->loop, f->check_timer);
    gw_loop_cancel(gw->loop, f->rebuild_timer);
    f->check_timer = f->rebuild_timer = 0;
    if (f->sub) gw_conn_unsubscribe(gw, f->sub);
    f->sub = 0;
    gw_link_stop(f->link);
}

void gw_fleet_free(gw_gateway *gw) {
    gw_fleet *f = gw->fleet;
    if (!f) return;
    gw_link_free(f->link);
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(f->edges, &i, &k, &v);) fedge_free(v);
    gw_map_free(f->edges);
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

static bool same_content(const cJSON *a, const cJSON *b) {
    cJSON *x = cJSON_Duplicate(a, true), *y = cJSON_Duplicate(b, true);
    static const char *const META[] = {"version", "updated", "deleted"};
    for (size_t i = 0; i < 3; i++) {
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
    if (old && !old->deleted && same_content(old->entry, entry)) {
        cJSON_Delete(entry);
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
    if (moved) rebuild_soon(f);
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
    rebuild_soon(f);
    gw_http_respond(req, 204, NULL, NULL, 0);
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
    {NULL, NULL, 0, NULL},
};
