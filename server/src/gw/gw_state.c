#define _GNU_SOURCE
#include "gw_state.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gw_util.h"

static const char *KNAMES[] = {"connectors", "tags", "routes", "bridges"};
const char *gw_kind_name(gw_kind k) { return KNAMES[k]; }
const char *gw_kind_key(gw_kind k) { return k == GW_K_TAGS ? "name" : "id"; }

static bool has(const gw_strv *v, const char *s) {
    for (size_t i = 0; i < v->n; i++)
        if (!strcmp(v->v[i], s)) return true;
    return false;
}

static void add(gw_strv *v, const char *s) {
    if (s && !has(v, s)) gw_strv_push(v, s);
}

static void del(gw_strv *v, const char *s) {
    for (size_t i = 0; i < v->n; i++)
        if (!strcmp(v->v[i], s)) {
            free(v->v[i]);
            v->v[i] = v->v[--v->n];
            return;
        }
}

static cJSON *read_json(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    gw_sb sb = {0};
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) gw_sb_addn(&sb, buf, n);
    fclose(f);
    char *t = gw_sb_take(&sb);
    cJSON *doc = cJSON_Parse(t);
    free(t);
    return doc;
}

gw_state *gw_state_new(gw_gateway *gw) {
    gw_state *s = calloc(1, sizeof *s);
    s->gw = gw;
    s->path = gw_strdup(gw->cfg.state_file);
    s->enabled = gw->cfg.persist && s->path;
    s->loaded = cJSON_CreateObject();
    if (gw->cfg.persist && s->path && access(s->path, F_OK) == 0) {
        cJSON *doc = read_json(s->path);
        if (!doc) GW_ERROR("cannot read state file %s; starting from config only", s->path);
        else {
            cJSON_Delete(s->loaded);
            s->loaded = doc;
        }
    }
    const cJSON *extra = cJSON_GetObjectItem(s->loaded, "extra");
    const cJSON *cs = cJSON_GetObjectItem(extra, "connector_state"), *bs = cJSON_GetObjectItem(extra, "bridge_state");
    s->connector_store = cJSON_IsObject(cs) ? cJSON_Duplicate(cs, true) : cJSON_CreateObject();
    s->bridge_store = cJSON_IsObject(bs) ? cJSON_Duplicate(bs, true) : cJSON_CreateObject();
    const cJSON *deleted = cJSON_GetObjectItem(s->loaded, "deleted");
    for (int k = 0; k < GW_K__COUNT; k++) {
        const cJSON *it;
        cJSON_ArrayForEach(it, cJSON_GetObjectItem(deleted, KNAMES[k])) if (cJSON_IsString(it)) add(&s->deleted[k], it->valuestring);
    }
    return s;
}

void gw_state_free(gw_state *s) {
    if (!s) return;
    gw_loop_cancel(s->gw->loop, s->timer);
    for (int k = 0; k < GW_K__COUNT; k++) {
        gw_strv_free(&s->edited[k]);
        gw_strv_free(&s->deleted[k]);
    }
    cJSON_Delete(s->loaded);
    cJSON_Delete(s->connector_store);
    cJSON_Delete(s->bridge_store);
    free(s->path);
    free(s);
}

cJSON *gw_state_merge(gw_state *s, gw_kind k, const cJSON *config_items) {
    const char *key = gw_kind_key(k);
    const cJSON *state_items = cJSON_GetObjectItem(s->loaded, KNAMES[k]);
    cJSON *out = cJSON_CreateArray();
    gw_strv declared = {0};
    const cJSON *item;
    cJSON_ArrayForEach(item, config_items) {
        const char *id = gw_json_str(item, key, NULL);
        if (id) gw_strv_push(&declared, id);
    }
    /* config objects that also appear in the state file were edited through the API */
    cJSON_ArrayForEach(item, state_items) {
        const char *id = gw_json_str(item, key, NULL);
        if (id && has(&declared, id)) add(&s->edited[k], id);
    }
    gw_strv seen = {0};
    cJSON_ArrayForEach(item, config_items) {
        const char *id = gw_json_str(item, key, NULL);
        if (id && has(&s->deleted[k], id)) continue;
        if (id) gw_strv_push(&seen, id);
        const cJSON *override = NULL, *st;
        cJSON_ArrayForEach(st, state_items) if (id && gw_str_eq(gw_json_str(st, key, NULL), id)) override = st;
        cJSON *pair = cJSON_CreateArray();
        cJSON_AddItemToArray(pair, cJSON_Duplicate(override ? override : item, true));
        cJSON_AddItemToArray(pair, cJSON_CreateString("config"));
        cJSON_AddItemToArray(out, pair);
    }
    cJSON_ArrayForEach(item, state_items) {
        const char *id = gw_json_str(item, key, NULL);
        if (id && has(&seen, id)) continue;
        cJSON *pair = cJSON_CreateArray();
        cJSON_AddItemToArray(pair, cJSON_Duplicate(item, true));
        cJSON_AddItemToArray(pair, cJSON_CreateString("api"));
        cJSON_AddItemToArray(out, pair);
    }
    gw_strv_free(&declared);
    gw_strv_free(&seen);
    return out;
}

bool gw_state_is_kept(gw_state *s, gw_kind k, const char *key, const char *origin) {
    return gw_str_eq(origin, "api") || (gw_str_eq(origin, "config") && has(&s->edited[k], key));
}

bool gw_write_atomic(const char *path, const cJSON *doc) {
    char *dir_copy = strdup(path);
    char *dir = dirname(dir_copy);
    mkdir(dir, 0755);
    char *tmp = gw_printf("%s/.state-XXXXXX", dir);
    free(dir_copy);
    int fd = mkstemp(tmp);
    if (fd < 0) {
        free(tmp);
        return false;
    }
    char *text = cJSON_Print(doc);
    size_t len = strlen(text), off = 0;
    bool ok = true;
    while (off < len) {
        ssize_t n = write(fd, text + off, len - off);
        if (n <= 0) {
            ok = false;
            break;
        }
        off += (size_t)n;
    }
    free(text);
    ok = ok && write(fd, "\n", 1) == 1 && fsync(fd) == 0;
    close(fd);
    if (ok && rename(tmp, path) != 0) ok = false;
    if (!ok) unlink(tmp);
    free(tmp);
    return ok;
}

void gw_state_flush(gw_state *s) {
    if (s->timer) {
        gw_loop_cancel(s->gw->loop, s->timer);
        s->timer = 0;
    }
    if (!s->enabled) return;
    cJSON *doc = gw_snapshot(s->gw);
    if (!gw_write_atomic(s->path, doc)) GW_ERROR("cannot write state file %s: %s", s->path, strerror(errno));
    cJSON_Delete(doc);
}

static void save_later(void *arg) {
    gw_state *s = arg;
    s->timer = 0;
    gw_state_flush(s);
}

void gw_state_changed(gw_state *s) {
    if (!s->enabled || s->timer) return;
    s->timer = gw_loop_timer(s->gw->loop, gw_limits.state_save_delay_ms, 0, save_later, s, NULL);
}

void gw_state_edited(gw_state *s, gw_kind k, const char *key, const char *origin) {
    if (gw_str_eq(origin, "config")) add(&s->edited[k], key);
    gw_state_changed(s);
}

void gw_state_deleted(gw_state *s, gw_kind k, const char *key, const char *origin) {
    del(&s->edited[k], key);
    if (gw_str_eq(origin, "config")) add(&s->deleted[k], key);
    gw_state_changed(s);
}
