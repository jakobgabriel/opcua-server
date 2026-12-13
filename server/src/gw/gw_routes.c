/* Routes: move values from one endpoint to another, with optional transforms.
 *
 * An endpoint is "tag:<name>" or "<connector-id>:<address>"; at least one end of
 * a route is a tag. Each route has its own bounded queue (latest values win), so
 * a slow target never blocks other routes. Everything runs on the gateway thread;
 * connector writes and polls complete asynchronously. */
#define _GNU_SOURCE
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "gw_api.h"
#include "gw_bus.h"
#include "gw_conn.h"
#include "gw_core.h"


static const char *const ROUTE_KEYS[] = {"id", "enabled", "description", "source", "target", "mode",
                                         "poll_interval_ms", "create_tag", "tag_template", "extract", "scale",
                                         "deadband", "min_interval_ms", "source_loss", NULL};

typedef struct {
    char *raw, *tag, *conn, *address;
} endpoint;

typedef struct last_fwd {
    char *address;
    int64_t t;
    cJSON *value;
    char *origin;   /* of the last value written to a target tag */
    bool lost;      /* marked by source_loss: the next value passes the deadband */
    uint64_t pending_timer;
    struct last_fwd *next;
} last_fwd;

typedef struct {
    char *address;
    gw_value v;
} item;

typedef struct route {
    uint64_t uid;
    char *id;
    cJSON *spec;
    endpoint src, dst;
    char *mode; /* "subscribe" | "poll" | NULL for tag sources */
    char *origin;
    bool enabled;
    uint64_t forwarded, dropped;
    char *last_error;
    int64_t last_error_ts;
    /* running */
    bool running;
    uint64_t sub_key;
    uint64_t poll_timer;
    bool poll_inflight;
    item *q;
    size_t qhead, qlen, qcap; /* qcap: hub.limits.route_queue when the queue was allocated */
    bool drain_posted, write_inflight;
    last_fwd *last;
} route;

struct gw_routes {
    route **v;
    size_t n;
    uint64_t next_uid;
    gw_bus_sub *conn_events;
};

static gw_routes *mgr(gw_gateway *gw) {
    if (!gw->routes) {
        gw->routes = calloc(1, sizeof *gw->routes);
        gw->routes->next_uid = 1;
    }
    return gw->routes;
}

/* Lookups never create the manager: a poll or event that ends after gw_routes_shutdown
 * would otherwise leave a new, never-freed one behind. */
static route *find(gw_gateway *gw, const char *id) {
    gw_routes *m = gw->routes;
    if (!m) return NULL;
    for (size_t i = 0; i < m->n; i++)
        if (!strcmp(m->v[i]->id, id)) return m->v[i];
    return NULL;
}

static route *by_uid(gw_gateway *gw, uint64_t uid) {
    gw_routes *m = gw->routes;
    if (!m) return NULL;
    for (size_t i = 0; i < m->n; i++)
        if (m->v[i]->uid == uid) return m->v[i];
    return NULL;
}

static route *get(gw_gateway *gw, const char *id, gw_err *err) {
    route *r = find(gw, id);
    if (!r) {
        char *w = gw_printf("route '%s'", id);
        gw_not_found(err, w);
        free(w);
    }
    return r;
}

static bool invalid_route(gw_err *err, const char *pointer, const char *msg) {
    if (pointer) return gw_fail_ptr(err, "invalid_route", 422, pointer, msg, "%s", msg);
    return gw_fail(err, "invalid_route", 422, "%s", msg);
}

static void route_error(route *r, const char *msg) {
    free(r->last_error);
    r->last_error = strdup(msg);
    r->last_error_ts = gw_now_ms();
}

static void endpoint_clear(endpoint *e) {
    free(e->raw);
    free(e->tag);
    free(e->conn);
    free(e->address);
    memset(e, 0, sizeof *e);
}

static bool endpoint_parse(const cJSON *raw, const char *pointer, endpoint *e, gw_err *err) {
    memset(e, 0, sizeof *e);
    if (!cJSON_IsString(raw) || !strchr(raw->valuestring, ':'))
        return invalid_route(err, pointer, "an endpoint is 'tag:<name>' or '<connector-id>:<address>'");
    const char *s = raw->valuestring, *colon = strchr(s, ':');
    bool is_tag = (size_t)(colon - s) == 3 && !strncmp(s, "tag", 3);
    /* an empty connector address is up to the kind (websocket: raw messages) */
    if (!colon[1] && is_tag) return invalid_route(err, pointer, "endpoint address is empty");
    e->raw = strdup(s);
    if (is_tag) {
        e->tag = strdup(colon + 1);
    } else {
        e->conn = strndup(s, (size_t)(colon - s));
        e->address = strdup(colon + 1);
    }
    return true;
}

static bool valid_id(const char *s) {
    if (!s || !*s || strlen(s) > 63) return false;
    if (!((*s >= 'a' && *s <= 'z') || (*s >= '0' && *s <= '9'))) return false;
    for (const char *p = s + 1; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '_')) return false;
    return true;
}

static bool is_num(const cJSON *v) { return cJSON_IsNumber(v); }

/* Validate a spec; on success fills src, dst and mode (malloc'd or NULL). */
static bool validate(gw_gateway *gw, const cJSON *spec, endpoint *src, endpoint *dst, char **mode_out, gw_err *err) {
    *mode_out = NULL;
    memset(src, 0, sizeof *src);
    memset(dst, 0, sizeof *dst);
    if (!valid_id(gw_json_str(spec, "id", NULL)))
        return invalid_route(err, "/id", "id must match [a-z0-9][a-z0-9-_]{0,62}");
    if (!endpoint_parse(cJSON_GetObjectItem(spec, "source"), "/source", src, err)) return false;
    if (!endpoint_parse(cJSON_GetObjectItem(spec, "target"), "/target", dst, err)) goto fail;
    if (!strcmp(src->raw, dst->raw)) {
        invalid_route(err, "/target", "source and target are the same endpoint");
        goto fail;
    }
    if (!src->tag && !dst->tag) {
        invalid_route(err, "/target",
                      "a route links a connector to a tag; to connect two connectors, route the first into a tag and "
                      "the tag into the second");
        goto fail;
    }
    if (src->tag) {
        if (!gw_tags_find(gw->tags, src->tag)) {
            char *m = gw_printf("source tag '%s' does not exist", src->tag);
            invalid_route(err, "/source", m);
            free(m);
            goto fail;
        }
    } else {
        gw_conn *c = gw_conn_find(gw, src->conn);
        if (!c) {
            char *m = gw_printf("unknown connector '%s'", src->conn);
            invalid_route(err, "/source", m);
            free(m);
            goto fail;
        }
        if (!gw_conn_validate_address(c, src->address, GW_ADDR_SOURCE, err)) goto fail;
        bool has_sub = gw_conn_has(c, GW_CAP_SUBSCRIBE), can_sub = has_sub || gw_conn_has(c, GW_CAP_INBOUND);
        bool can_poll = gw_conn_has(c, GW_CAP_READ);
        /* real subscriptions, then polling; webhook-only (inbound) sources last */
        const char *def = has_sub ? "subscribe" : can_poll ? "poll" : can_sub ? "subscribe" : NULL;
        const char *mode = gw_json_str(spec, "mode", NULL);
        if (!mode || !*mode) mode = def;
        if (!mode || (strcmp(mode, "subscribe") && strcmp(mode, "poll"))) {
            gw_fail(err, "capability_not_supported", 422, "connector '%s' can neither subscribe nor be polled",
                    src->conn);
            goto fail;
        }
        if ((!strcmp(mode, "subscribe") && !can_sub) || (!strcmp(mode, "poll") && !can_poll)) {
            gw_fail(err, "capability_not_supported", 422, "connector '%s' (kind %s) cannot serve mode '%s'",
                    src->conn, gw_conn_kind_name(c), mode);
            goto fail;
        }
        const cJSON *iv = cJSON_GetObjectItem(spec, "poll_interval_ms");
        if (iv && (!gw_json_is_int(iv) || iv->valuedouble < 50)) {
            invalid_route(err, "/poll_interval_ms", "poll_interval_ms must be an integer >= 50");
            goto fail;
        }
        *mode_out = strdup(mode);
    }
    if (dst->tag) {
        if (!gw_tags_find(gw->tags, dst->tag) && !gw_json_bool(spec, "create_tag", true)) {
            char *m = gw_printf("target tag '%s' does not exist and create_tag is false", dst->tag);
            invalid_route(err, "/target", m);
            free(m);
            goto fail;
        }
        if (!gw_tag_valid_name(dst->tag)) { /* a wildcard source maps to several tags: check the base */
            char *m = gw_printf("invalid target tag name '%s'", dst->tag);
            invalid_route(err, "/target", m);
            free(m);
            goto fail;
        }
    } else {
        gw_conn *c = gw_conn_find(gw, dst->conn);
        if (!c) {
            char *m = gw_printf("unknown connector '%s'", dst->conn);
            invalid_route(err, "/target", m);
            free(m);
            goto fail;
        }
        if (!gw_conn_has(c, GW_CAP_WRITE | GW_CAP_PUBLISH)) {
            gw_fail(err, "capability_not_supported", 422, "connector '%s' (kind %s) cannot write or publish",
                    dst->conn, gw_conn_kind_name(c));
            goto fail;
        }
        if (!gw_conn_validate_address(c, dst->address, GW_ADDR_TARGET, err)) goto fail;
    }
    const cJSON *ex = cJSON_GetObjectItem(spec, "extract");
    if (ex && !(cJSON_IsString(ex) && (!*ex->valuestring || ex->valuestring[0] == '/'))) {
        invalid_route(err, "/extract", "extract must be a JSON pointer");
        goto fail;
    }
    const cJSON *sc = cJSON_GetObjectItem(spec, "scale");
    if (sc) {
        const cJSON *f = cJSON_GetObjectItem(sc, "factor"), *o = cJSON_GetObjectItem(sc, "offset");
        if (!cJSON_IsObject(sc) || (f && !is_num(f)) || (o && !is_num(o))) {
            invalid_route(err, "/scale", "scale is {factor, offset}");
            goto fail;
        }
    }
    const cJSON *db = cJSON_GetObjectItem(spec, "deadband");
    if (db) {
        bool ok = cJSON_IsObject(db) && cJSON_GetArraySize(db) == 1 && db->child &&
                  (!strcmp(db->child->string, "absolute") || !strcmp(db->child->string, "percent")) &&
                  is_num(db->child);
        if (!ok) {
            invalid_route(err, "/deadband", "deadband is {absolute: n} or {percent: n}");
            goto fail;
        }
    }
    const cJSON *sl = cJSON_GetObjectItem(spec, "source_loss");
    if (sl && !(cJSON_IsString(sl) && (!strcmp(sl->valuestring, "uncertain") || !strcmp(sl->valuestring, "bad") ||
                                       !strcmp(sl->valuestring, "keep")))) {
        invalid_route(err, "/source_loss", "source_loss is \"uncertain\", \"bad\" or \"keep\"");
        goto fail;
    }
    const cJSON *mi = cJSON_GetObjectItem(spec, "min_interval_ms");
    if (mi && (!gw_json_is_int(mi) || mi->valuedouble < 0)) {
        invalid_route(err, "/min_interval_ms", "min_interval_ms must be a non-negative integer");
        goto fail;
    }
    return true;
fail:
    endpoint_clear(src);
    endpoint_clear(dst);
    free(*mode_out);
    *mode_out = NULL;
    return false;
}

static cJSON *route_options(const route *r) {
    cJSON *o = cJSON_CreateObject();
    const cJSON *it;
    cJSON_ArrayForEach(it, r->spec) {
        bool known = false;
        for (const char *const *k = ROUTE_KEYS; *k; k++)
            if (!strcmp(*k, it->string)) known = true;
        if (!known) cJSON_AddItemToObject(o, it->string, cJSON_Duplicate(it, true));
    }
    return o;
}

static cJSON *route_to_json(const route *r) {
    cJSON *o = cJSON_Duplicate(r->spec, true);
    const char *keys[] = {"id", "enabled", "origin", "mode", "forwarded", "dropped", "last_error"};
    for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) cJSON_DeleteItemFromObject(o, keys[i]);
    cJSON_AddStringToObject(o, "id", r->id);
    cJSON_AddBoolToObject(o, "enabled", r->enabled);
    cJSON_AddStringToObject(o, "origin", r->origin);
    if (r->mode) cJSON_AddStringToObject(o, "mode", r->mode);
    else cJSON_AddNullToObject(o, "mode");
    cJSON_AddNumberToObject(o, "forwarded", (double)r->forwarded);
    cJSON_AddNumberToObject(o, "dropped", (double)r->dropped);
    if (r->last_error) {
        char ts[32];
        cJSON *e = cJSON_AddObjectToObject(o, "last_error");
        cJSON_AddStringToObject(e, "message", r->last_error);
        cJSON_AddStringToObject(e, "ts", gw_ts_format(r->last_error_ts, ts));
    } else {
        cJSON_AddNullToObject(o, "last_error");
    }
    return o;
}

/* ---------------------------------------------------------------- pipeline */

static void drain(void *arg);

typedef struct {
    gw_gateway *gw;
    uint64_t uid;
} uid_ref;

static void post_drain(gw_gateway *gw, route *r) {
    if (r->drain_posted || r->write_inflight || !r->qlen) return;
    r->drain_posted = true;
    uid_ref *u = malloc(sizeof *u);
    u->gw = gw;
    u->uid = r->uid;
    gw_loop_post(gw->loop, drain, u);
}

static void feed(gw_gateway *gw, route *r, const char *address, const gw_value *v) {
    if (!r->running) return;
    if (!r->q) {
        r->qcap = gw_limits.route_queue ? gw_limits.route_queue : 1;
        r->q = calloc(r->qcap, sizeof *r->q);
    }
    if (r->qlen == r->qcap) { /* latest value wins */
        item *old = &r->q[r->qhead];
        free(old->address);
        gw_value_clear(&old->v);
        r->qhead = (r->qhead + 1) % r->qcap;
        r->qlen--;
        r->dropped++;
    }
    item *it = &r->q[(r->qhead + r->qlen) % r->qcap];
    it->address = strdup(address);
    gw_value_copy(&it->v, v);
    r->qlen++;
    post_drain(gw, r);
}

static last_fwd *last_of(route *r, const char *address, bool create) {
    for (last_fwd *l = r->last; l; l = l->next)
        if (!strcmp(l->address, address)) return l;
    if (!create) return NULL;
    last_fwd *l = calloc(1, sizeof *l);
    l->address = strdup(address);
    l->next = r->last;
    r->last = l;
    return l;
}

static bool is_null(const cJSON *v) { return !v || cJSON_IsNull(v); }

/* Apply extract and scale; false with *why on failure. */
static bool transform(route *r, gw_value *v, char **why) {
    if (is_null(v->value)) return true;
    const cJSON *ex = cJSON_GetObjectItem(r->spec, "extract");
    if (cJSON_IsString(ex)) {
        cJSON *doc = v->value, *parsed = NULL;
        if (cJSON_IsString(doc) && (parsed = cJSON_Parse(doc->valuestring))) doc = parsed;
        cJSON *found = gw_json_pointer(doc, ex->valuestring);
        if (!found) {
            cJSON_Delete(parsed);
            *why = gw_printf("extract: pointer %s not found", ex->valuestring);
            return false;
        }
        gw_value_set(v, cJSON_Duplicate(found, true));
        cJSON_Delete(parsed);
    }
    const cJSON *sc = cJSON_GetObjectItem(r->spec, "scale");
    if (cJSON_IsObject(sc) && cJSON_GetArraySize(sc) > 0 && !is_null(v->value)) {
        double x;
        if (cJSON_IsString(v->value)) {
            char *end;
            const char *s = v->value->valuestring;
            x = strtod(s, &end);
            while (*end == ' ' || *end == '\t' || *end == '\n') end++;
            if (end == s || *end) {
                *why = gw_printf("scale: value '%.40s' is not numeric", s);
                return false;
            }
        } else if (cJSON_IsNumber(v->value)) {
            x = v->value->valuedouble;
        } else {
            char *p = gw_json_print(v->value);
            *why = gw_printf("scale: value %.40s is not numeric", p);
            free(p);
            return false;
        }
        bool fl = !cJSON_IsNumber(v->value) || gw_json_is_float(v->value) ||
                  gw_json_is_float(cJSON_GetObjectItem(sc, "factor")) || gw_json_is_float(cJSON_GetObjectItem(sc, "offset"));
        x = x * gw_json_num(sc, "factor", 1) + gw_json_num(sc, "offset", 0);
        gw_value_set(v, fl ? gw_json_float(x) : cJSON_CreateNumber(x));
    }
    return true;
}

static bool passes_deadband(route *r, const char *address, const cJSON *value) {
    const cJSON *db = cJSON_GetObjectItem(r->spec, "deadband");
    last_fwd *l = last_of(r, address, false);
    if (!cJSON_IsObject(db) || !db->child || !l || l->lost) return true;
    const cJSON *prev = l->value;
    if (!cJSON_IsNumber(value) || !cJSON_IsNumber(prev)) return !gw_json_equal(value, prev);
    double diff = fabs(value->valuedouble - prev->valuedouble);
    if (!strcmp(db->child->string, "absolute")) return diff >= db->child->valuedouble;
    return diff >= fabs(prev->valuedouble) * db->child->valuedouble / 100;
}

static char *target_tag(gw_gateway *gw, route *r, const char *address) {
    if (r->src.tag) return strdup(r->dst.tag);
    gw_conn *c = gw_conn_find(gw, r->src.conn);
    gw_strv parts = c ? gw_conn_wildcard_parts(c, r->src.address, address) : (gw_strv){0};
    if (!parts.n) {
        gw_strv_free(&parts);
        return strdup(r->dst.tag);
    }
    gw_strv segs = {0};
    for (size_t i = 0; i < parts.n; i++) {
        char *s = strdup(*parts.v[i] ? parts.v[i] : "_");
        for (char *p = s; *p; p++)
            if (!((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '_' ||
                  *p == '-'))
                *p = '_';
        gw_strv_push(&segs, s);
        free(s);
    }
    gw_strv_free(&parts);
    char *joined = gw_join(&segs, "/");
    gw_sb sb = {0};
    const char *t = gw_json_str(r->spec, "tag_template", "{tag}/{wildcards}");
    while (*t) {
        if (*t == '{') {
            const char *close = strchr(t, '}');
            if (close) {
                size_t n = (size_t)(close - t - 1);
                if (n == 3 && !strncmp(t + 1, "tag", 3)) {
                    gw_sb_add(&sb, r->dst.tag);
                    t = close + 1;
                    continue;
                }
                if (n == 9 && !strncmp(t + 1, "wildcards", 9)) {
                    gw_sb_add(&sb, joined);
                    t = close + 1;
                    continue;
                }
                char *endp;
                long idx = strtol(t + 1, &endp, 10);
                if (endp == close && idx >= 1 && (size_t)idx <= segs.n) {
                    gw_sb_add(&sb, segs.v[idx - 1]);
                    t = close + 1;
                    continue;
                }
            }
        }
        gw_sb_addc(&sb, *t++);
    }
    free(joined);
    gw_strv_free(&segs);
    return gw_sb_take(&sb);
}

static void write_done(gw_gateway *gw, gw_op *op) {
    uint64_t uid = (uint64_t)(uintptr_t)op->ctx;
    route *r = by_uid(gw, uid);
    if (!r) return;
    if (op->err.code) {
        r->dropped++;
        char *m = gw_printf("target: %s", op->err.message ? op->err.message : "failed");
        route_error(r, m);
        free(m);
    } else {
        r->forwarded++;
    }
    r->write_inflight = false;
    post_drain(gw, r);
}

/* Returns true when a connector write is in flight (the queue waits for it). */
static bool deliver(gw_gateway *gw, route *r, const char *address, const gw_value *v) {
    last_fwd *l = last_of(r, address, true);
    l->t = gw_mono_ms();
    cJSON_Delete(l->value);
    l->value = v->value ? cJSON_Duplicate(v->value, true) : cJSON_CreateNull();
    if (r->dst.tag) {
        gw_err err = {0};
        char *name = target_tag(gw, r, address);
        bool ok = true;
        if (!gw_tags_find(gw->tags, name)) {
            cJSON *spec = cJSON_CreateObject();
            cJSON_AddStringToObject(spec, "name", name);
            gw_datatype dt = gw_infer_datatype(v->value);
            char *dn = gw_datatype_name(dt);
            cJSON_AddStringToObject(spec, "datatype", dn);
            free(dn);
            char *origin = gw_printf("route:%s", r->id);
            ok = gw_tags_create(gw->tags, spec, origin, &err) != NULL;
            free(origin);
            cJSON_Delete(spec);
        }
        if (ok) {
            gw_value rec;
            gw_value_copy(&rec, v);
            if (!rec.origin || !*rec.origin) gw_value_set_origin(&rec, r->src.raw);
            free(l->origin);
            l->origin = strdup(rec.origin);
            l->lost = false;
            ok = gw_tags_write(gw->tags, name, &rec, &err) != NULL;
            gw_value_clear(&rec);
        }
        free(name);
        if (ok) {
            r->forwarded++;
        } else {
            r->dropped++;
            char *m = gw_printf("target: %s", err.message ? err.message : "failed");
            route_error(r, m);
            free(m);
        }
        gw_err_clear(&err);
        return false;
    }
    if (gw_str_eq(v->origin, r->dst.raw)) return false; /* never echo a value back to where it came from */
    gw_conn *c = gw_conn_find(gw, r->dst.conn);
    if (!c) {
        r->dropped++;
        route_error(r, "target: connector not found");
        return false;
    }
    gw_op *op = gw_op_new(GW_OP_WRITE, write_done, (void *)(uintptr_t)r->uid);
    op->address = strdup(r->dst.address);
    gw_value_copy(&op->value, v);
    op->options = route_options(r);
    r->write_inflight = true;
    gw_conn_run(c, op); /* write_done may run before this returns */
    return r->write_inflight;
}

typedef struct {
    gw_gateway *gw;
    uint64_t uid;
    char *address;
    gw_value v;
} pending_fire;

static void pending_cleanup(void *arg) {
    pending_fire *p = arg;
    free(p->address);
    gw_value_clear(&p->v);
    free(p);
}

static void pending_fired(void *arg) {
    pending_fire *p = arg;
    route *r = by_uid(p->gw, p->uid);
    if (!r) return;
    last_fwd *l = last_of(r, p->address, false);
    if (l) l->pending_timer = 0;
    deliver(p->gw, r, p->address, &p->v);
}

/* deadband and min_interval: returns 0 deliver, 1 dropped, 2 held back */
static int rate_limit(gw_gateway *gw, route *r, const char *address, const gw_value *v) {
    if (v->quality == GW_Q_GOOD && !passes_deadband(r, address, v->value)) return 1;
    double mi = gw_json_num(r->spec, "min_interval_ms", 0);
    last_fwd *l = last_of(r, address, false);
    int64_t now = gw_mono_ms();
    if (mi > 0 && l && l->t && (double)(now - l->t) < mi) {
        if (l->pending_timer) { /* keep only the latest value */
            gw_loop_cancel(gw->loop, l->pending_timer);
            l->pending_timer = 0;
            r->dropped++;
        }
        pending_fire *p = calloc(1, sizeof *p);
        p->gw = gw;
        p->uid = r->uid;
        p->address = strdup(address);
        gw_value_copy(&p->v, v);
        l->pending_timer = gw_loop_timer(gw->loop, (int64_t)(mi - (double)(now - l->t)), 0, pending_fired, p,
                                         pending_cleanup);
        return 2;
    }
    return 0;
}

static void drain(void *arg) {
    uid_ref *u = arg;
    gw_gateway *gw = u->gw;
    route *r = by_uid(gw, u->uid);
    free(u);
    if (!r) return;
    r->drain_posted = false;
    while (r->qlen && !r->write_inflight && r->running) {
        item it = r->q[r->qhead];
        r->qhead = (r->qhead + 1) % r->qcap;
        r->qlen--;
        char *why = NULL;
        if (!transform(r, &it.v, &why)) {
            r->dropped++;
            route_error(r, why);
            free(why);
        } else {
            int rl = rate_limit(gw, r, it.address, &it.v);
            if (rl == 1) r->dropped++;
            else if (rl == 0) deliver(gw, r, it.address, &it.v);
        }
        free(it.address);
        gw_value_clear(&it.v);
        /* the route may have been replaced or deleted by a tag listener */
        if (!(r = by_uid(gw, r->uid))) return;
    }
}

/* ---------------------------------------------------------------- sources */

/* The source of a connector -> tag route is lost (connector down, poll failed): the target tags keep
 * their last value with the quality of "source_loss" (default uncertain: OPC UA UncertainLastUsableValue;
 * bad: BadCommunicationError), so nobody reads a frozen value as good. The next value from the source
 * restores the quality. */
static void mark_source_loss(gw_gateway *gw, route *r, const char *why) {
    if (!r->running || !r->dst.tag || r->src.tag) return;
    const char *policy = gw_json_str(r->spec, "source_loss", "uncertain");
    if (!strcmp(policy, "keep")) return;
    bool bad = !strcmp(policy, "bad");
    gw_quality q = bad ? GW_Q_BAD : GW_Q_UNCERTAIN;
    for (last_fwd *l = r->last; l; l = l->next) {
        char *name = target_tag(gw, r, l->address);
        gw_tag *t = gw_tags_find(gw->tags, name);
        /* only values this route wrote, and only once: a bad value stays bad */
        l->lost = true;
        if (t && t->cur.quality == GW_Q_GOOD && gw_str_eq(t->cur.origin, l->origin)) {
            gw_value v;
            gw_value_init(&v, t->cur.value ? cJSON_Duplicate(t->cur.value, true) : NULL, q);
            int64_t src = t->cur.source_ts;
            gw_value_stamp(&v);
            if (src) v.source_ts = src;
            v.status_detail = strdup(bad ? "BadCommunicationError" : "UncertainLastUsableValue");
            gw_value_set_origin(&v, l->origin);
            gw_err err = {0};
            if (!gw_tags_write(gw->tags, name, &v, &err)) GW_WARN("route %s: cannot mark %s: %s", r->id, name, err.message);
            gw_err_clear(&err);
            gw_value_clear(&v);
        }
        free(name);
        if (!(r = by_uid(gw, r->uid))) return; /* a tag listener may have replaced the route */
    }
    (void)why;
}

static bool conn_event_filter(void *ctx, const char *type, const cJSON *data) {
    (void)ctx;
    (void)data;
    return !strcmp(type, "connector");
}

static void conn_event(void *ctx, const char *type, const cJSON *data) {
    gw_gateway *gw = ctx;
    (void)type;
    const char *id = gw_json_str(data, "id", NULL), *state = gw_json_str(data, "state", "");
    if (!id) return;
    bool lost = !strcmp(state, "reconnecting") || !strcmp(state, "failed") || !strcmp(state, "stopped");
    if (!lost) return;
    gw_routes *m = gw->routes;
    if (!m) return;
    uint64_t *uids = malloc((m->n ? m->n : 1) * sizeof *uids);
    size_t n = 0;
    for (size_t i = 0; i < m->n; i++)
        if (m->v[i]->running && gw_str_eq(m->v[i]->src.conn, id)) uids[n++] = m->v[i]->uid;
    for (size_t i = 0; i < n; i++) {
        route *r = by_uid(gw, uids[i]);
        if (r) mark_source_loss(gw, r, state);
    }
    free(uids);
}

static void conn_sink(gw_gateway *gw, void *ctx, const char *address, gw_value *v, const char *error) {
    route *r = by_uid(gw, (uint64_t)(uintptr_t)ctx);
    if (!r) return;
    if (!v) {
        r->dropped++;
        route_error(r, error ? error : "delivery error");
        return;
    }
    char *origin = gw_printf("%s:%s", r->src.conn, address);
    gw_value_set_origin(v, origin);
    free(origin);
    feed(gw, r, address, v);
}

static void on_tag_value(void *ctx, gw_tag *tag, const gw_value *rec) {
    gw_gateway *gw = ctx;
    gw_routes *m = gw->routes;
    if (!m) return;
    for (size_t i = 0; i < m->n; i++) {
        route *r = m->v[i];
        if (!r->running || !r->src.tag || strcmp(r->src.tag, tag->name)) continue;
        if (rec->origin && *rec->origin) {
            feed(gw, r, r->src.raw, rec);
        } else {
            gw_value v;
            gw_value_copy(&v, rec);
            gw_value_set_origin(&v, "api");
            feed(gw, r, r->src.raw, &v);
            gw_value_clear(&v);
        }
    }
}

static void poll_done(gw_gateway *gw, gw_op *op) {
    route *r = by_uid(gw, (uint64_t)(uintptr_t)op->ctx);
    if (!r) return;
    r->poll_inflight = false;
    if (op->err.code) {
        r->dropped++;
        char *m = gw_printf("poll: %s", op->err.message ? op->err.message : "failed");
        route_error(r, m);
        free(m);
        mark_source_loss(gw, r, "poll failed");
        return;
    }
    if (op->nvalues) {
        char *origin = gw_printf("%s:%s", r->src.conn, r->src.address);
        gw_value_set_origin(&op->values[0], origin);
        free(origin);
        feed(gw, r, r->src.address, &op->values[0]);
    }
}

static void poll_tick(void *arg) {
    uid_ref *u = arg;
    route *r = by_uid(u->gw, u->uid);
    if (!r || r->poll_inflight) return;
    gw_conn *c = gw_conn_find(u->gw, r->src.conn);
    if (!c) return;
    r->poll_inflight = true;
    gw_op *op = gw_op_new(GW_OP_READ, poll_done, (void *)(uintptr_t)r->uid);
    gw_strv_push(&op->addresses, r->src.address);
    gw_conn_run(c, op);
}

/* --------------------------------------------------------------- lifecycle */

static bool start(gw_gateway *gw, route *r, gw_err *err) {
    r->running = true;
    if (r->src.tag) return true;
    gw_conn *c = gw_conn_find(gw, r->src.conn);
    if (!c) return true;
    if (!strcmp(r->mode, "subscribe")) {
        cJSON *opts = route_options(r);
        const cJSON *db = cJSON_GetObjectItem(r->spec, "deadband");
        /* the connector may push the deadband down (e.g. an OPC UA DataChangeFilter); the route applies it again */
        if (db && !cJSON_GetObjectItem(r->spec, "extract") && !cJSON_GetObjectItem(r->spec, "scale"))
            cJSON_AddItemToObject(opts, "deadband", cJSON_Duplicate(db, true));
        r->sub_key = gw_conn_subscribe(c, r->src.address, opts, conn_sink, (void *)(uintptr_t)r->uid, err);
        cJSON_Delete(opts);
        if (!r->sub_key) {
            r->running = false;
            return false;
        }
    } else {
        uid_ref *u = malloc(sizeof *u);
        u->gw = gw;
        u->uid = r->uid;
        /* the route's interval, else the connector's default (modbus), else 1 s */
        double iv = gw_json_num(r->spec, "poll_interval_ms", gw_json_num(gw_conn_config(c), "poll_interval_ms", 1000));
        r->poll_timer = gw_loop_timer(gw->loop, 0, (int64_t)iv, poll_tick, u, free);
    }
    return true;
}

static void stop(gw_gateway *gw, route *r) {
    r->running = false;
    gw_conn_unsubscribe(gw, r->sub_key);
    r->sub_key = 0;
    gw_loop_cancel(gw->loop, r->poll_timer);
    r->poll_timer = 0;
    for (last_fwd *l = r->last; l; l = l->next) {
        gw_loop_cancel(gw->loop, l->pending_timer);
        l->pending_timer = 0;
    }
    while (r->qlen) {
        item *it = &r->q[r->qhead];
        free(it->address);
        gw_value_clear(&it->v);
        r->qhead = (r->qhead + 1) % r->qcap;
        r->qlen--;
    }
}

static void route_free(gw_gateway *gw, route *r) {
    if (!r) return;
    stop(gw, r);
    while (r->last) {
        last_fwd *l = r->last;
        r->last = l->next;
        free(l->address);
        free(l->origin);
        cJSON_Delete(l->value);
        free(l);
    }
    free(r->q);
    free(r->id);
    cJSON_Delete(r->spec);
    endpoint_clear(&r->src);
    endpoint_clear(&r->dst);
    free(r->mode);
    free(r->origin);
    free(r->last_error);
    free(r);
}

static cJSON *clean_spec(const cJSON *in) {
    cJSON *s = cJSON_CreateObject();
    const cJSON *it;
    cJSON_ArrayForEach(it, in) if (!cJSON_IsNull(it)) cJSON_AddItemToObject(s, it->string, cJSON_Duplicate(it, true));
    return s;
}

static route *build(gw_gateway *gw, const cJSON *spec_in, const char *origin, gw_err *err) {
    cJSON *spec = clean_spec(spec_in);
    route *r = calloc(1, sizeof *r);
    if (!validate(gw, spec, &r->src, &r->dst, &r->mode, err)) {
        cJSON_Delete(spec);
        free(r);
        return NULL;
    }
    r->uid = mgr(gw)->next_uid++;
    r->id = strdup(gw_json_str(spec, "id", ""));
    r->spec = spec;
    r->origin = strdup(origin);
    r->enabled = gw_json_bool(spec, "enabled", true);
    return r;
}

static void insert_sorted(gw_routes *m, route *r) {
    m->v = realloc(m->v, (m->n + 1) * sizeof *m->v);
    size_t i = m->n;
    while (i > 0 && strcmp(m->v[i - 1]->id, r->id) > 0) {
        m->v[i] = m->v[i - 1];
        i--;
    }
    m->v[i] = r;
    m->n++;
}

static void remove_route(gw_routes *m, route *r) {
    for (size_t i = 0; i < m->n; i++)
        if (m->v[i] == r) {
            memmove(&m->v[i], &m->v[i + 1], (m->n - i - 1) * sizeof *m->v);
            m->n--;
            return;
        }
}

static route *create(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err) {
    const char *id = gw_json_str(spec, "id", NULL);
    if (id && find(gw, id)) {
        char *w = gw_printf("route '%s'", id);
        gw_already_exists(err, w);
        free(w);
        return NULL;
    }
    route *r = build(gw, spec, origin, err);
    if (!r) return NULL;
    insert_sorted(mgr(gw), r);
    if (r->enabled && !start(gw, r, err)) {
        remove_route(mgr(gw), r);
        route_free(gw, r);
        return NULL;
    }
    return r;
}

/* ------------------------------------------------------------------- API */

bool gw_routes_load(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err) {
    return create(gw, spec, origin, err) != NULL;
}

void gw_routes_init(gw_gateway *gw) {
    mgr(gw);
    gw_tag_listener l = {.ctx = gw, .value = on_tag_value};
    gw_tags_add_listener(gw->tags, &l);
    mgr(gw)->conn_events = gw_bus_subscribe(gw->bus, conn_event_filter, conn_event, gw);
}

void gw_routes_shutdown(gw_gateway *gw) {
    gw_routes *m = gw->routes;
    if (!m) return;
    if (m->conn_events) gw_bus_unsubscribe(gw->bus, m->conn_events);
    for (size_t i = 0; i < m->n; i++) route_free(gw, m->v[i]);
    free(m->v);
    free(m);
    gw->routes = NULL;
}

void gw_routes_snapshot(gw_gateway *gw, cJSON *doc) {
    cJSON *a = cJSON_AddArrayToObject(doc, "routes");
    gw_routes *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++) {
        route *r = m->v[i];
        if (!gw_state_is_kept(gw->state, GW_K_ROUTES, r->id, r->origin)) continue;
        cJSON *o = cJSON_Duplicate(r->spec, true);
        cJSON_DeleteItemFromObject(o, "enabled");
        cJSON_AddBoolToObject(o, "enabled", r->enabled);
        cJSON_AddItemToArray(a, o);
    }
}

bool gw_routes_check_connector(gw_gateway *gw, const char *id, gw_err *err) {
    gw_routes *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++) {
        route *r = m->v[i];
        if (!gw_str_eq(r->src.conn, id) && !gw_str_eq(r->dst.conn, id)) continue;
        endpoint s, d;
        char *mode = NULL;
        gw_err e = {0};
        if (!validate(gw, r->spec, &s, &d, &mode, &e)) {
            gw_fail(err, "in_use", 409, "route '%s' would no longer work: %s", r->id, e.message ? e.message : "invalid");
            gw_err_clear(&e);
            return false;
        }
        endpoint_clear(&s);
        endpoint_clear(&d);
        free(mode);
    }
    return true;
}

cJSON *gw_routes_using_connector(gw_gateway *gw, const char *id) {
    cJSON *a = cJSON_CreateArray();
    gw_routes *m = mgr(gw);
    for (size_t i = 0; i < m->n; i++) {
        route *r = m->v[i];
        if (gw_str_eq(r->src.conn, id) || gw_str_eq(r->dst.conn, id)) cJSON_AddItemToArray(a, cJSON_CreateString(r->id));
    }
    return a;
}

bool gw_routes_delete(gw_gateway *gw, const char *id, bool force, gw_err *err) {
    route *r = get(gw, id, err);
    if (!r) return false;
    if (!force) {
        char *what = gw_printf("route '%s'", id);
        bool ok = gw_check_deletable(gw, GW_K_ROUTES, r->origin, what, err);
        free(what);
        if (!ok) return false;
    }
    char *rid = strdup(r->id), *origin = strdup(r->origin);
    remove_route(mgr(gw), r);
    route_free(gw, r);
    gw_state_deleted(gw->state, GW_K_ROUTES, rid, origin);
    free(rid);
    free(origin);
    return true;
}

static cJSON *route_json_at(void *ctx, size_t i) { return route_to_json(mgr(ctx)->v[i]); }

static void h_list(gw_gateway *gw, gw_req *req, char **p) {
    gw_routes *m = mgr(gw);
    const char **ids = malloc((m->n ? m->n : 1) * sizeof *ids);
    for (size_t i = 0; i < m->n; i++) ids[i] = m->v[i]->id;
    gw_api_list(req, ids, m->n, route_json_at, gw);
    free(ids);
}

static void h_create(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    route *r = body && gw_api_check_body(body, "RouteIn", &err) ? create(gw, body, "api", &err) : NULL;
    if (!r) {
        gw_http_respond_err(req, &err);
        return;
    }
    gw_state_changed(gw->state);
    gw_http_respond_json(req, 201, route_to_json(r));
}

static void h_get(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    route *r = get(gw, p[0], &err);
    if (!r) gw_http_respond_err(req, &err);
    else gw_http_respond_json(req, 200, route_to_json(r));
}

static void h_replace(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    cJSON *body = gw_req_json(req, &err);
    route *old = body && gw_api_check_body(body, "RouteIn", &err) ? get(gw, p[0], &err) : NULL;
    if (!old) {
        gw_http_respond_err(req, &err);
        return;
    }
    cJSON *spec = clean_spec(body);
    cJSON_DeleteItemFromObject(spec, "id");
    cJSON_AddStringToObject(spec, "id", old->id);
    route *r = build(gw, spec, old->origin, &err);
    cJSON_Delete(spec);
    if (!r) {
        gw_http_respond_err(req, &err);
        return;
    }
    stop(gw, old);
    remove_route(mgr(gw), old);
    insert_sorted(mgr(gw), r);
    if (r->enabled && !start(gw, r, &err)) { /* restore the old route */
        remove_route(mgr(gw), r);
        route_free(gw, r);
        insert_sorted(mgr(gw), old);
        if (old->enabled) {
            gw_err e2 = {0};
            start(gw, old, &e2);
            gw_err_clear(&e2);
        }
        gw_http_respond_err(req, &err);
        return;
    }
    route_free(gw, old);
    if (gw_str_eq(r->origin, "config")) gw_state_edited(gw->state, GW_K_ROUTES, r->id, r->origin);
    else gw_state_changed(gw->state);
    gw_http_respond_json(req, 200, route_to_json(r));
}

static void h_delete(gw_gateway *gw, gw_req *req, char **p) {
    gw_err err = {0};
    if (!gw_routes_delete(gw, p[0], false, &err)) gw_http_respond_err(req, &err);
    else gw_http_respond(req, 204, NULL, NULL, 0);
}

const gw_api_route gw_api_route_routes[] = {
    {"GET", "/api/v1/routes", GW_ROLE_VIEWER, h_list},
    {"POST", "/api/v1/routes", GW_ROLE_ADMIN, h_create},
    {"GET", "/api/v1/routes/{rid}", GW_ROLE_VIEWER, h_get},
    {"PUT", "/api/v1/routes/{rid}", GW_ROLE_ADMIN, h_replace},
    {"DELETE", "/api/v1/routes/{rid}", GW_ROLE_ADMIN, h_delete},
    {NULL, NULL, 0, NULL},
};
