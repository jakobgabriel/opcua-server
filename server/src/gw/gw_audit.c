#define _GNU_SOURCE
#include "gw_audit.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gw_loop.h"
#include "gw_util.h"
#include "gw_write_policy.h"

#define MAX_VALUE 1024      /* bytes of JSON kept of one value */
#define MAX_FILE_QUEUE 10000 /* lines waiting for the file; more are lost (and counted) */
#define LOG_PER_SECOND 20

typedef struct {
    uint64_t seq;
    int64_t ts;
    char *json, *connector, *address, *by;
    const char *result; /* a literal */
} entry;

typedef enum { LOG_OFF, LOG_REFUSED, LOG_ALL } log_mode;

struct gw_audit {
    entry *ring;
    size_t cap, head, len;
    uint64_t next_seq;
    log_mode log;
    int64_t log_window;
    int logged, unlogged;
    /* file: owned by the writer thread, except the counters */
    gw_loop *writer;
    char *path;
    int fd;
    off_t size, max_bytes;
    int keep;
    bool failing;
    atomic_int queued;
    atomic_uint_fast64_t lost;
};

/* ------------------------------------------------------------------- file */

static bool open_file(gw_audit *a) {
    a->fd = open(a->path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640);
    if (a->fd < 0) return false;
    struct stat st;
    a->size = fstat(a->fd, &st) == 0 ? st.st_size : 0;
    return true;
}

static void rotate(gw_audit *a) {
    close(a->fd);
    a->fd = -1;
    for (int i = a->keep; i > 0; i--) { /* file -> file.1 -> ... -> file.<keep> */
        char *from = i > 1 ? gw_printf("%s.%d", a->path, i - 1) : strdup(a->path), *to = gw_printf("%s.%d", a->path, i);
        if (rename(from, to) && errno != ENOENT) GW_WARN("audit file: cannot rename %s: %s", from, strerror(errno));
        free(from);
        free(to);
    }
    if (!a->keep && truncate(a->path, 0)) GW_WARN("audit file: cannot truncate %s: %s", a->path, strerror(errno));
}

typedef struct {
    gw_audit *a;
    char *line; /* with its newline */
} file_line;

static void write_line(void *arg) {
    file_line *f = arg;
    gw_audit *a = f->a;
    size_t n = strlen(f->line), done = 0;
    if (a->fd >= 0 && a->size > 0 && a->size + (off_t)n > a->max_bytes) rotate(a);
    if (a->fd >= 0 || open_file(a)) {
        while (done < n) {
            ssize_t w = write(a->fd, f->line + done, n - done);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) break;
            done += (size_t)w;
        }
        a->size += (off_t)done;
    }
    if (done < n) {
        atomic_fetch_add(&a->lost, 1);
        if (!a->failing) GW_ERROR("audit file %s: %s", a->path, strerror(errno));
    }
    a->failing = done < n;
    atomic_fetch_sub(&a->queued, 1);
    free(f->line);
    free(f);
}

static void to_file(gw_audit *a, const char *json) {
    if (!a->writer) return;
    if (atomic_fetch_add(&a->queued, 1) >= MAX_FILE_QUEUE) { /* the disk does not keep up */
        atomic_fetch_sub(&a->queued, 1);
        atomic_fetch_add(&a->lost, 1);
        return;
    }
    file_line *f = malloc(sizeof *f);
    *f = (file_line){a, gw_printf("%s\n", json)};
    gw_loop_post(a->writer, write_line, f);
}

/* -------------------------------------------------------------- lifecycle */

gw_audit *gw_audit_new(const cJSON *config, gw_err *err) {
    gw_audit *a = calloc(1, sizeof *a);
    a->cap = (size_t)gw_json_num(config, "max_records", 10000);
    a->ring = calloc(a->cap ? a->cap : 1, sizeof *a->ring);
    a->next_seq = 1;
    a->fd = -1;
    const char *log = gw_json_str(config, "log", "refused");
    a->log = !strcmp(log, "all") ? LOG_ALL : !strcmp(log, "off") ? LOG_OFF : LOG_REFUSED;
    const char *path = gw_json_str(config, "file", NULL);
    if (!path || !*path) return a;
    a->path = strdup(path);
    a->max_bytes = (off_t)gw_json_num(config, "max_bytes", 10.0 * 1024 * 1024);
    a->keep = (int)gw_json_num(config, "keep", 5);
    if (!open_file(a)) {
        gw_fail_ptr(err, "invalid_config", 422, "/hub/audit/file", "cannot be opened", "cannot open the audit file %s: %s",
                    path, strerror(errno));
        gw_audit_free(a);
        return NULL;
    }
    a->writer = gw_loop_new();
    gw_loop_start(a->writer);
    return a;
}

static void entry_clear(entry *e) {
    free(e->json);
    free(e->connector);
    free(e->address);
    free(e->by);
    memset(e, 0, sizeof *e);
}

void gw_audit_free(gw_audit *a) {
    if (!a) return;
    if (a->writer) {
        gw_loop_stop(a->writer);
        gw_loop_free(a->writer);
    }
    if (a->fd >= 0) close(a->fd);
    for (size_t i = 0; i < a->len; i++) entry_clear(&a->ring[(a->head + i) % a->cap]);
    free(a->ring);
    free(a->path);
    free(a);
}

/* ---------------------------------------------------------------- records */

static void add_value(cJSON *o, const char *key, const cJSON *v) {
    if (!v) return;
    char *s = gw_json_print(v);
    size_t n = strlen(s);
    if (n <= MAX_VALUE) {
        cJSON_AddItemToObject(o, key, cJSON_Duplicate(v, true));
    } else { /* a large array or structure: its size only, so that the ring stays small */
        char *k = gw_printf("%s_bytes", key);
        cJSON_AddNumberToObject(o, k, (double)n);
        free(k);
    }
    free(s);
}

static void add_origin(cJSON *o, const char *by) {
    const char *colon = strchr(by, ':');
    cJSON *j = cJSON_AddObjectToObject(o, "origin");
    char *kind = colon ? strndup(by, (size_t)(colon - by)) : strdup(by);
    cJSON_AddStringToObject(j, "kind", kind);
    if (colon && colon[1]) cJSON_AddStringToObject(j, "name", colon + 1);
    free(kind);
}

static void to_log(gw_audit *a, const char *json, bool good) {
    if (a->log == LOG_OFF || (good && a->log != LOG_ALL)) return;
    int64_t now = gw_mono_ms();
    if (now - a->log_window >= 1000) {
        if (a->unlogged) GW_WARN("audit: %d more records were not logged", a->unlogged);
        a->log_window = now;
        a->logged = a->unlogged = 0;
    }
    if (a->logged++ < LOG_PER_SECOND) gw_log_write(good ? "info" : "warn", "gateway", "audit", json);
    else a->unlogged++;
}

bool gw_audit_good(const char *result) {
    return strcmp(result, "refused") && strcmp(result, "failed") && strcmp(result, "mismatch");
}

void gw_audit_add(gw_audit *a, const gw_audit_rec *r) {
    if (!a) return;
    char ts[32];
    int64_t now = gw_now_ms();
    uint64_t seq = a->next_seq++;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "seq", (double)seq);
    cJSON_AddStringToObject(o, "ts", gw_ts_format(now, ts));
    cJSON_AddStringToObject(o, "op", r->op);
    if (r->connector) cJSON_AddStringToObject(o, "connector", r->connector);
    if (r->address) cJSON_AddStringToObject(o, "address", r->address);
    add_value(o, "value", r->value);
    add_value(o, "previous", r->previous);
    add_value(o, "read_back", r->read_back);
    const char *by = r->by && *r->by ? r->by : "unknown";
    add_origin(o, by);
    if (r->via) cJSON_AddStringToObject(o, "via", r->via);
    cJSON_AddStringToObject(o, "result", r->result);
    if (r->hold_id) cJSON_AddStringToObject(o, "hold_id", r->hold_id);
    if (r->confirmed_by) cJSON_AddStringToObject(o, "confirmed_by", r->confirmed_by);
    if (r->rejected_by) cJSON_AddStringToObject(o, "rejected_by", r->rejected_by);
    if (r->code) cJSON_AddStringToObject(o, "code", r->code);
    if (r->message) cJSON_AddStringToObject(o, "message", r->message);
    char *json = gw_json_print(o);
    cJSON_Delete(o);
    to_log(a, json, gw_audit_good(r->result));
    to_file(a, json);
    if (!a->cap) {
        free(json);
        return;
    }
    if (a->len == a->cap) {
        entry_clear(&a->ring[a->head]);
        a->head = (a->head + 1) % a->cap;
        a->len--;
    }
    a->ring[(a->head + a->len++) % a->cap] =
        (entry){seq, now, json, gw_strdup(r->connector), gw_strdup(r->address), strdup(by), r->result};
}

static bool matches(const entry *e, const gw_audit_query *q) {
    if (q->connector && !gw_str_eq(e->connector, q->connector)) return false;
    if (q->address && !(e->address && gw_wpol_match(q->address, e->address))) return false;
    if (q->origin && !gw_wpol_match(q->origin, e->by)) return false;
    if (q->result && strcmp(e->result, q->result)) return false;
    return (!q->from || e->ts >= q->from) && (!q->to || e->ts <= q->to);
}

cJSON *gw_audit_find(const gw_audit *a, const gw_audit_query *q) {
    cJSON *out = cJSON_CreateObject(), *items = cJSON_AddArrayToObject(out, "items");
    uint64_t last = 0;
    int n = 0;
    bool more = false;
    for (size_t i = a->len; i-- > 0 && !more;) {
        const entry *e = &a->ring[(a->head + i) % a->cap];
        if ((q->before && e->seq >= q->before) || !matches(e, q)) continue;
        if (n == q->limit) {
            more = true;
        } else {
            cJSON_AddItemToArray(items, cJSON_Parse(e->json));
            last = e->seq;
            n++;
        }
    }
    if (more) {
        char *c = gw_printf("%llu", (unsigned long long)last);
        cJSON_AddStringToObject(out, "next_cursor", c);
        free(c);
    } else {
        cJSON_AddNullToObject(out, "next_cursor");
    }
    cJSON_AddNumberToObject(out, "kept", (double)a->len);
    cJSON_AddNumberToObject(out, "file_lost", (double)atomic_load(&a->lost));
    return out;
}
