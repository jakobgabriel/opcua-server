/* The "ads" connector kind: Beckhoff TwinCAT 2/3 runtimes over ADS (AMS/TCP, port
 * 48898). The codec is gw_ads.c; this file is the connection and the kind.
 *
 * Connection. One TCP connection to the target's AMS router. A reader thread
 * receives every frame: replies wake the I/O thread, which has at most one request
 * outstanding; device notifications are decoded and delivered from the reader
 * thread. A reply that does not come within timeout_ms ends the connection.
 * Optionally a route is registered on the target first (UDP 48899), as TwinCAT's
 * "Add Route" dialog does.
 *
 * Symbols. The symbol and datatype tables are uploaded once per connection; browse
 * and describe use them in memory. A read resolves each address once with
 * INFOBYNAMEEX (batched in sum requests) to its index group, offset, size and type,
 * then reads with sum read requests of up to max_sum variables. Structures and
 * arrays decode to JSON objects and arrays. A notification on the symbol version
 * tells when an online change or a download moved the symbols: the connection is
 * then rebuilt (the runtime subscribes again).
 *
 * Subscriptions use device notifications on change (cycle_time_ms) up to
 * max_notifications per connection; the rest are polled with sum reads every
 * poll_interval_ms and delivered when their bytes change.
 *
 * Quality. A variable the PLC refuses makes only that value bad. While the runtime
 * is not in RUN the connector is degraded and values are uncertain. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "gw_ads.h"
#include "gw_conn.h"

#define BROWSE_MAX 10000     /* elements listed of an array; the API pages them */
#define CACHE_MAX 50000      /* resolved addresses kept */
#define SUM_REPLY_MAX (1u << 20)
#define NEGATIVE_MS 30000    /* an unknown symbol is asked for again after this */

/* ------------------------------------------------------------------ config */

static void add_err(cJSON *errs, const char *pointer, const char *msg) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer);
    cJSON_AddStringToObject(e, "message", msg);
    cJSON_AddItemToArray(errs, e);
}

static cJSON *check_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    ads_netid id;
    const char *host = gw_json_str(config, "host", "");
    if (!*host) add_err(errs, "/host", "host is required");
    const char *t = gw_json_str(config, "ams_net_id", NULL);
    if (t && !ads_netid_parse(t, &id)) add_err(errs, "/ams_net_id", "an AMS NetId is six numbers, e.g. 192.168.0.10.1.1");
    struct in_addr a;
    if (!t && *host && inet_pton(AF_INET, host, &a) != 1)
        add_err(errs, "/ams_net_id", "set ams_net_id when host is not an IPv4 address");
    const char *l = gw_json_str(config, "local_ams_net_id", NULL);
    if (l && !ads_netid_parse(l, &id)) add_err(errs, "/local_ams_net_id", "an AMS NetId is six numbers, e.g. 192.168.0.20.1.1");
    const cJSON *r = cJSON_GetObjectItem(config, "route");
    if (r && (!*gw_json_str(r, "username", "") || !cJSON_IsString(cJSON_GetObjectItem(r, "password"))))
        add_err(errs, "/route", "a route needs username and password (the target's administrator)");
    return errs;
}

static bool validate_address(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    (void)config;
    (void)role;
    ads_addr a;
    char *why = NULL;
    if (!ads_parse_address(address, &a, &why)) {
        gw_invalid_address(err, address, "%s", why ? why : "invalid address");
        free(why);
        return false;
    }
    ads_addr_free(&a);
    return true;
}

/* --------------------------------------------------------------- instance */

/* An address resolved to where it lives and what it is. */
typedef struct {
    uint32_t ig, io, size, adst;
    char *type;
    char *symbol; /* the PLC's own spelling */
    char *comment;
    int64_t missing_at; /* > 0: the PLC did not know it (then; asked again after NEGATIVE_MS) */
    char *missing_why;
} res;

static void res_free(res *r) {
    if (!r) return;
    free(r->type);
    free(r->symbol);
    free(r->comment);
    free(r->missing_why);
    free(r);
}

typedef struct {
    uint64_t key;
    char *address;
    res r;            /* a copy (type duplicated) */
    uint32_t handle;  /* a notification, or 0 when polled */
    uint8_t *last;    /* the bytes last delivered (notified: written by the reader under mu) */
    uint32_t lastn;
    bool have_last;
} sub;

typedef struct {
    gw_conn_ctx *x;
    int fd;
    char *where;
    ads_netid target, source;
    uint16_t tport, sport;
    int timeout_ms, poll_ms, cycle_ms, max_delay_ms, state_ms;
    size_t max_notes, max_sum;
    bool no_sum; /* the target has no sum commands (old controllers) */

    /* reader thread and the one outstanding request; mu guards all of this, the
     * subscriptions and the catalog the reader decodes with */
    pthread_t reader;
    bool reader_started, stopping;
    pthread_mutex_t mu;
    pthread_cond_t cv;
    uint32_t invoke, want; /* want: the invoke id awaited, 0 none */
    bool got;
    _Atomic bool broken; /* set under mu, also read without it */
    ads_hdr got_hdr;
    uint8_t *got_data;
    size_t got_n;
    uint32_t *note_out; /* AddNote in flight: the reader stores the new handle here, before
                           the first notification for it is looked up */

    /* catalog */
    ads_symbols syms;
    ads_dtypes types;
    gw_map *cache; /* address -> res* (I/O thread) */

    /* runtime state */
    char device[24];
    int version[3];
    uint16_t ads_state;
    bool not_running;
    uint64_t state_timer, poll_timer;

    /* subscriptions */
    sub **subs;
    size_t nsubs, cap_subs, nnotes;
    uint32_t symver_handle;
    int symver; /* -1 until the first notification */
} adsc;

static void close_fd(adsc *c) {
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
}

/* ---- the reader thread */

static void sub_free(sub *s) {
    if (!s) return;
    free(s->address);
    free(s->r.type);
    free(s->last);
    free(s);
}

typedef struct {
    adsc *c;
} note_ctx;

static void on_sample(void *ctx, int64_t ts, uint32_t handle, const uint8_t *data, uint32_t len) {
    adsc *c = ((note_ctx *)ctx)->c;
    /* mu is held */
    if (handle && handle == c->symver_handle) {
        int v = len ? data[0] : -1;
        if (c->symver < 0) c->symver = v;
        else if (v != c->symver && !c->stopping && !c->broken) {
            c->broken = true;
            pthread_cond_broadcast(&c->cv);
            gw_conn_lost(c->x, "the PLC program changed (online change or download): reloading the symbols");
        }
        return;
    }
    for (size_t i = 0; i < c->nsubs; i++) {
        sub *s = c->subs[i];
        if (s->handle != handle) continue;
        uint8_t *cp = malloc(len ? len : 1);
        if (cp) { /* kept so that a change of the PLC state can deliver it again */
            memcpy(cp, data, len);
            free(s->last);
            s->last = cp;
            s->lastn = len;
            s->have_last = true;
        }
        char *why = NULL;
        cJSON *j = ads_decode(&c->types, s->r.type, s->r.adst, data, len, &why);
        gw_value v;
        if (j) {
            gw_value_init(&v, j, c->not_running ? GW_Q_UNCERTAIN : GW_Q_GOOD);
            if (ts > 0) v.source_ts = ts;
        } else {
            gw_value_init(&v, NULL, GW_Q_BAD);
            v.status_detail = why;
            why = NULL;
        }
        free(why);
        gw_conn_deliver(c->x, s->key, s->address, &v);
        return;
    }
}

static void *reader_main(void *arg) {
    adsc *c = arg;
    size_t cap = 1 << 16, n = 0;
    uint8_t *buf = malloc(cap);
    const char *why = "the PLC closed the connection";
    while (buf) {
        size_t fs;
        while ((fs = ads_frame_size(buf, n)) && fs != SIZE_MAX) {
            ads_hdr h;
            const uint8_t *d;
            size_t dn;
            pthread_mutex_lock(&c->mu);
            if (ads_parse_frame(buf, fs, &h, &d, &dn)) {
                if (h.cmd == ADS_CMD_NOTE && !(h.flags & ADS_FLAG_RESPONSE)) {
                    note_ctx nc = {c};
                    if (!c->stopping) ads_parse_notification(d, dn, on_sample, &nc);
                } else if ((h.flags & ADS_FLAG_RESPONSE) && c->want && h.invoke == c->want) {
                    if (h.cmd == ADS_CMD_ADDNOTE && c->note_out && !h.error && dn >= 8 && !ads_u32(d))
                        *c->note_out = ads_u32(d + 4);
                    c->note_out = NULL;
                    free(c->got_data);
                    c->got_data = dn ? malloc(dn) : NULL;
                    if (c->got_data) memcpy(c->got_data, d, dn);
                    c->got_n = c->got_data ? dn : 0;
                    c->got_hdr = h;
                    c->got = true;
                    pthread_cond_broadcast(&c->cv);
                }
            }
            pthread_mutex_unlock(&c->mu);
            memmove(buf, buf + fs, n - fs);
            n -= fs;
        }
        if (fs == SIZE_MAX) {
            why = "the PLC sent something that is not AMS/TCP";
            break;
        }
        if (n == cap) {
            size_t need = ads_frame_size(buf, n) == 0 && n >= 6 ? 6 + (size_t)ads_u32(buf + 2) : cap * 2;
            uint8_t *g = realloc(buf, need > cap ? need : cap * 2);
            if (!g) {
                why = "out of memory";
                break;
            }
            buf = g;
            cap = need > cap ? need : cap * 2;
        }
        ssize_t r = recv(c->fd, buf + n, cap - n, 0);
        if (r > 0) {
            n += (size_t)r;
            continue;
        }
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) why = strerror(errno);
        break;
    }
    free(buf);
    pthread_mutex_lock(&c->mu);
    bool report = !c->stopping && !c->broken;
    c->broken = true;
    pthread_cond_broadcast(&c->cv);
    pthread_mutex_unlock(&c->mu);
    if (report) gw_conn_lost(c->x, "%s", why);
    return NULL;
}

/* ---- requests (I/O thread) */

static bool lost(adsc *c, gw_err *err, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static bool lost(adsc *c, gw_err *err, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char *m = NULL;
    if (vasprintf(&m, fmt, ap) < 0) m = NULL;
    va_end(ap);
    pthread_mutex_lock(&c->mu);
    bool report = !c->broken && !c->stopping;
    c->broken = true;
    pthread_mutex_unlock(&c->mu);
    if (report) gw_conn_lost(c->x, "%s", m ? m : "connection lost");
    gw_fail(err, GW_E_IO, 503, "%s", m ? m : "connection lost");
    free(m);
    if (c->fd >= 0) shutdown(c->fd, SHUT_RDWR);
    return false;
}

static bool send_all(int fd, const uint8_t *p, size_t n, int timeout_ms) {
    int64_t deadline = gw_mono_ms() + timeout_ms;
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w > 0) {
            p += w;
            n -= (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int left = (int)(deadline - gw_mono_ms());
            if (left <= 0) return false;
            struct pollfd pf = {.fd = fd, .events = POLLOUT};
            if (poll(&pf, 1, left) < 0 && errno != EINTR) return false;
            continue;
        }
        return false;
    }
    return true;
}

/* One ADS command. On success *reply holds the data of the response (the caller
 * reads the result code in it) and true is returned; an AMS error in the header
 * fails with that code. A broken connection or a timeout fails with GW_E_IO. */
static bool request(adsc *c, uint16_t cmd, const void *data, size_t n, ads_buf *reply, int timeout_ms, gw_err *err) {
    pthread_mutex_lock(&c->mu);
    if (c->broken) {
        pthread_mutex_unlock(&c->mu);
        return gw_fail(err, GW_E_IO, 503, "not connected");
    }
    if (++c->invoke == 0) c->invoke = 1;
    uint32_t inv = c->invoke;
    c->want = inv;
    c->got = false;
    pthread_mutex_unlock(&c->mu);
    ads_hdr h = {.target = c->target, .target_port = c->tport, .source = c->source, .source_port = c->sport,
                 .cmd = cmd, .flags = ADS_FLAG_COMMAND, .invoke = inv};
    ads_buf f = {0};
    ads_frame(&f, &h, data, n);
    if (f.err) {
        ads_buf_free(&f);
        return gw_fail(err, "internal", 500, "out of memory");
    }
    bool sent = send_all(c->fd, f.p, f.n, c->timeout_ms);
    ads_buf_free(&f);
    if (!sent) return lost(c, err, "cannot send to %s", c->where);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    int64_t ns = ts.tv_nsec + (int64_t)(timeout_ms % 1000) * 1000000;
    ts.tv_sec += timeout_ms / 1000 + ns / 1000000000;
    ts.tv_nsec = ns % 1000000000;
    pthread_mutex_lock(&c->mu);
    while (!c->got && !c->broken)
        if (pthread_cond_timedwait(&c->cv, &c->mu, &ts) == ETIMEDOUT) break;
    bool got = c->got, broken = c->broken;
    ads_hdr gh = c->got_hdr;
    uint8_t *gd = c->got_data;
    size_t gn = c->got_n;
    c->got_data = NULL;
    c->got_n = 0;
    c->want = 0;
    pthread_mutex_unlock(&c->mu);
    if (!got) {
        free(gd);
        if (broken) return gw_fail(err, GW_E_IO, 503, "the connection to %s broke", c->where);
        return lost(c, err, "%s did not answer in time", c->where);
    }
    if (gh.error) {
        free(gd);
        return gw_fail(err, GW_E_IO, 502, "%s (AMS error 0x%X)", ads_error_text(gh.error), gh.error);
    }
    *reply = (ads_buf){.p = gd, .n = gn, .cap = gn};
    return true;
}

/* The result code at the start of a response (0x0750 when the response is short). */
static uint32_t result_of(const ads_buf *r) { return r->n >= 4 ? ads_u32(r->p) : 0x0750; }

static bool ads_fail(gw_err *err, uint32_t code, const char *what) {
    return gw_fail(err, GW_E_IO, 502, "%s: %s (ADS error 0x%X)", what, ads_error_text(code), code);
}

/* Read: data of the reply into *out (owned). */
static bool cmd_read(adsc *c, uint32_t ig, uint32_t io, uint32_t len, ads_buf *out, uint32_t *code, gw_err *err) {
    uint8_t q[12];
    for (int i = 0; i < 4; i++) q[i] = (uint8_t)(ig >> 8 * i), q[4 + i] = (uint8_t)(io >> 8 * i), q[8 + i] = (uint8_t)(len >> 8 * i);
    ads_buf r = {0};
    if (!request(c, ADS_CMD_READ, q, 12, &r, c->timeout_ms * (len > (1u << 20) ? 10 : 1), err)) return false;
    *code = result_of(&r);
    if (!*code) {
        uint32_t n = r.n >= 8 ? ads_u32(r.p + 4) : 0;
        if (r.n < 8 || n > r.n - 8) {
            ads_buf_free(&r);
            return lost(c, err, "%s sent a malformed read reply", c->where);
        }
        *out = (ads_buf){0};
        ads_put(out, r.p + 8, n);
    }
    ads_buf_free(&r);
    return true;
}

static bool cmd_write(adsc *c, uint32_t ig, uint32_t io, const uint8_t *d, uint32_t len, uint32_t *code, gw_err *err) {
    ads_buf q = {0};
    ads_put_u32(&q, ig);
    ads_put_u32(&q, io);
    ads_put_u32(&q, len);
    ads_put(&q, d, len);
    ads_buf r = {0};
    bool ok = !q.err && request(c, ADS_CMD_WRITE, q.p, q.n, &r, c->timeout_ms, err);
    ads_buf_free(&q);
    if (ok) *code = result_of(&r);
    ads_buf_free(&r);
    return ok;
}

/* ReadWrite: data of the reply into *out. */
static bool cmd_rw(adsc *c, uint32_t ig, uint32_t io, uint32_t rlen, const void *w, size_t wlen, ads_buf *out,
                   uint32_t *code, gw_err *err) {
    ads_buf q = {0};
    ads_put_u32(&q, ig);
    ads_put_u32(&q, io);
    ads_put_u32(&q, rlen);
    ads_put_u32(&q, (uint32_t)wlen);
    ads_put(&q, w, wlen);
    ads_buf r = {0};
    bool ok = !q.err && request(c, ADS_CMD_READWRITE, q.p, q.n, &r, c->timeout_ms, err);
    ads_buf_free(&q);
    if (!ok) return false;
    *code = result_of(&r);
    if (!*code) {
        uint32_t n = r.n >= 8 ? ads_u32(r.p + 4) : 0;
        if (r.n < 8 || n > r.n - 8) {
            ads_buf_free(&r);
            return lost(c, err, "%s sent a malformed reply", c->where);
        }
        *out = (ads_buf){0};
        ads_put(out, r.p + 8, n);
    }
    ads_buf_free(&r);
    return true;
}

/* ---- connecting */

static int tcp_connect(const char *host, int port, int timeout_ms, char **why) {
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *ai = NULL;
    char ps[8];
    snprintf(ps, sizeof ps, "%d", port);
    int rc = getaddrinfo(host, ps, &hints, &ai);
    if (rc) {
        *why = gw_printf("cannot resolve %s: %s", host, gai_strerror(rc));
        return -1;
    }
    int fd = socket(ai->ai_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        freeaddrinfo(ai);
        *why = gw_printf("socket: %s", strerror(errno));
        return -1;
    }
    int fl = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
    freeaddrinfo(ai);
    if (rc < 0 && errno != EINPROGRESS) {
        *why = gw_printf("cannot connect to %s:%d: %s", host, port, strerror(errno));
        close(fd);
        return -1;
    }
    if (rc < 0) {
        struct pollfd pf = {.fd = fd, .events = POLLOUT};
        int pr = poll(&pf, 1, timeout_ms);
        int soerr = 0;
        socklen_t sl = sizeof soerr;
        if (pr <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl) < 0 || soerr) {
            *why = gw_printf("cannot connect to %s:%d: %s", host, port, pr == 0 ? "timeout" : strerror(soerr ? soerr : errno));
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    return fd;
}

/* Our IPv4 address towards host (a UDP socket says which interface it would use). */
static bool local_ip_towards(const char *host, char out[INET_ADDRSTRLEN]) {
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM}, *ai = NULL;
    if (getaddrinfo(host, "48899", &hints, &ai)) return false;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    bool ok = false;
    if (fd >= 0 && connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
        struct sockaddr_in sa;
        socklen_t sl = sizeof sa;
        ok = getsockname(fd, (struct sockaddr *)&sa, &sl) == 0 && inet_ntop(AF_INET, &sa.sin_addr, out, INET_ADDRSTRLEN);
    }
    if (fd >= 0) close(fd);
    freeaddrinfo(ai);
    return ok;
}

/* Register a route on the target over UDP: true when added (or when the target did
 * not answer: the route may exist already, connecting will tell). */
static bool add_route(adsc *c, const cJSON *cfg, const char *host, int udp_port, const char *our_ip, gw_err *err) {
    const cJSON *r = cJSON_GetObjectItem(cfg, "route");
    char hn[64] = "opcua-server";
    gethostname(hn, sizeof hn);
    hn[sizeof hn - 1] = 0;
    const char *name = gw_json_str(r, "name", hn);
    const char *addr = gw_json_str(r, "address", our_ip);
    uint32_t inv = (uint32_t)gw_mono_ms();
    ads_buf q = {0};
    ads_route_req(&q, inv, &c->source, name, addr, gw_json_str(r, "username", ""), gw_json_str(r, "password", ""),
                  gw_json_bool(r, "temporary", false));
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM}, *ai = NULL;
    char ps[8];
    snprintf(ps, sizeof ps, "%d", udp_port);
    bool done = false, ok = true;
    int fd = -1;
    if (!q.err && !getaddrinfo(host, ps, &hints, &ai) && (fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) >= 0 &&
        connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
        for (int attempt = 0; attempt < 3 && !done; attempt++) {
            if (send(fd, q.p, q.n, 0) < 0) break;
            int64_t deadline = gw_mono_ms() + c->timeout_ms;
            while (!done) {
                int left = (int)(deadline - gw_mono_ms());
                if (left <= 0) break;
                struct pollfd pf = {.fd = fd, .events = POLLIN};
                if (poll(&pf, 1, left) <= 0) break;
                uint8_t b[2048];
                ssize_t n = recv(fd, b, sizeof b, 0);
                uint32_t code = 0;
                if (n > 0 && ads_route_reply(b, (size_t)n, inv, &code)) {
                    done = true;
                    if (code) {
                        ok = gw_fail(err, GW_E_PERMANENT, 0,
                                     "the PLC refused the route (error 0x%X): check route.username and route.password",
                                     code);
                    } else {
                        gw_conn_log(c->x, GW_LOG_INFO, "route \"%s\" to %s added on %s", name, addr, host);
                    }
                }
            }
        }
    }
    if (!done) gw_conn_log(c->x, GW_LOG_WARN, "adding the route on %s: no answer on UDP %d (going on)", host, udp_port);
    if (fd >= 0) close(fd);
    if (ai) freeaddrinfo(ai);
    ads_buf_free(&q);
    return ok;
}

static void stop_reader(adsc *c) {
    if (!c->reader_started) return;
    if (c->fd >= 0) shutdown(c->fd, SHUT_RDWR);
    pthread_join(c->reader, NULL);
    c->reader_started = false;
}

static void cache_clear(adsc *c) {
    const char *k;
    void *v;
    for (size_t i = 0; gw_map_next(c->cache, &i, &k, &v);) res_free(v);
    gw_map_free(c->cache);
    c->cache = gw_map_new();
}

static void stop(void *p) {
    adsc *c = p;
    if (!c) return;
    gw_loop *l = gw_conn_ctx_loop(c->x);
    gw_loop_cancel(l, c->state_timer);
    gw_loop_cancel(l, c->poll_timer);
    pthread_mutex_lock(&c->mu);
    c->stopping = true; /* nothing is reported from here on */
    pthread_mutex_unlock(&c->mu);
    /* release the notifications politely when the connection still works */
    if (c->fd >= 0 && !c->broken) {
        for (size_t i = 0; i < c->nsubs; i++) {
            if (!c->subs[i]->handle) continue;
            uint8_t h[4];
            for (int k = 0; k < 4; k++) h[k] = (uint8_t)(c->subs[i]->handle >> 8 * k);
            ads_buf r = {0};
            gw_err e = {0};
            int saved = c->timeout_ms;
            c->timeout_ms = saved < 500 ? saved : 500;
            if (request(c, ADS_CMD_DELNOTE, h, 4, &r, c->timeout_ms, &e)) ads_buf_free(&r);
            c->timeout_ms = saved;
            gw_err_clear(&e);
            if (c->broken) break;
        }
    }
    stop_reader(c);
    close_fd(c);
    for (size_t i = 0; i < c->nsubs; i++) sub_free(c->subs[i]);
    free(c->subs);
    if (c->cache) {
        const char *k;
        void *v;
        for (size_t i = 0; gw_map_next(c->cache, &i, &k, &v);) res_free(v);
        gw_map_free(c->cache);
    }
    ads_symbols_free(&c->syms);
    ads_dtypes_free(&c->types);
    free(c->got_data);
    free(c->where);
    pthread_mutex_destroy(&c->mu);
    pthread_cond_destroy(&c->cv);
    free(c);
}

/* Upload the symbol and datatype tables (browse and structure decoding). A runtime
 * that cannot upload them still reads by name. */
static bool load_catalog(adsc *c, gw_err *err) {
    int64_t t0 = gw_mono_ms();
    ads_buf info = {0};
    uint32_t code = 0;
    if (!cmd_read(c, ADSIG_SYM_UPLOADINFO2, 0, 24, &info, &code, err)) return false;
    if (code || info.n < 16) {
        gw_conn_log(c->x, GW_LOG_WARN, "the PLC lists no symbols (%s): browse is empty, reads by name still work",
                    code ? ads_error_text(code) : "short reply");
        ads_buf_free(&info);
        return true;
    }
    uint32_t nsym = ads_u32(info.p), symsize = ads_u32(info.p + 4), ndt = ads_u32(info.p + 8), dtsize = ads_u32(info.p + 12);
    ads_buf_free(&info);
    ads_buf sy = {0}, dt = {0};
    char *why = NULL;
    if (symsize) {
        if (!cmd_read(c, ADSIG_SYM_UPLOAD, 0, symsize, &sy, &code, err)) return false;
        if (code) gw_conn_log(c->x, GW_LOG_WARN, "symbol upload: %s", ads_error_text(code));
        else if (!ads_parse_symbols(sy.p, sy.n, &c->syms, &why)) gw_conn_log(c->x, GW_LOG_WARN, "symbol table: %s", why);
        free(why);
        why = NULL;
        ads_buf_free(&sy);
    }
    if (dtsize) {
        if (!cmd_read(c, ADSIG_SYM_DT_UPLOAD, 0, dtsize, &dt, &code, err)) return false;
        if (code) gw_conn_log(c->x, GW_LOG_WARN, "datatype upload: %s", ads_error_text(code));
        else if (!ads_parse_dtypes(dt.p, dt.n, &c->types, &why)) gw_conn_log(c->x, GW_LOG_WARN, "datatype table: %s", why);
        free(why);
        ads_buf_free(&dt);
    }
    gw_conn_log(c->x, GW_LOG_INFO, "%zu symbols (%u listed), %zu datatypes (%u listed), loaded in %lld ms", c->syms.n,
                nsym, c->types.n, ndt, (long long)(gw_mono_ms() - t0));
    return true;
}

static bool read_state(adsc *c, gw_err *err) {
    ads_buf r = {0};
    if (!request(c, ADS_CMD_STATE, NULL, 0, &r, c->timeout_ms, err)) return false;
    uint32_t code = result_of(&r);
    if (!code && r.n >= 8) c->ads_state = ads_u16(r.p + 4);
    ads_buf_free(&r);
    if (code) return ads_fail(err, code, "reading the state");
    bool not_running = c->ads_state != ADS_STATE_RUN;
    if (not_running != c->not_running) {
        /* Notifications only come on a change, and a stopped PLC changes
         * nothing: deliver the last values again with the new quality. */
        pthread_mutex_lock(&c->mu);
        c->not_running = not_running;
        for (size_t i = 0; i < c->nsubs; i++) {
            sub *s = c->subs[i];
            cJSON *j = s->have_last ? ads_decode(&c->types, s->r.type, s->r.adst, s->last, s->lastn, NULL) : NULL;
            if (!j) continue;
            gw_value v;
            gw_value_init(&v, j, not_running ? GW_Q_UNCERTAIN : GW_Q_GOOD);
            if (not_running) v.status_detail = strdup("UncertainLastUsableValue");
            gw_conn_deliver(c->x, s->key, s->address, &v);
        }
        pthread_mutex_unlock(&c->mu);
    }
    char reason[64];
    const char *st = c->ads_state == ADS_STATE_STOP ? "STOP" : c->ads_state == ADS_STATE_CONFIG ? "CONFIG" : NULL;
    if (st) snprintf(reason, sizeof reason, "the PLC is in %s", st);
    else snprintf(reason, sizeof reason, "the PLC is not in RUN (ADS state %u)", c->ads_state);
    gw_conn_degraded(c->x, not_running ? reason : NULL);
    return true;
}

static int plc_state(void *p) {
    adsc *c = p;
    gw_err e = {0};
    int ok = read_state(c, &e);
    return gw_err_clear(&e), !ok ? -1 : !c->not_running ? 0 : c->ads_state == ADS_STATE_ERROR ? GW_PLC_FAULT : GW_PLC_PROGRAM;
}

static void state_tick(void *arg) { plc_state(arg); }

static void poll_tick(void *arg);

static uint32_t add_note(adsc *c, uint32_t ig, uint32_t io, uint32_t len, uint32_t *out, uint32_t *code,
                         gw_err *err) {
    ads_buf q = {0};
    pthread_mutex_lock(&c->mu);
    c->note_out = out;
    pthread_mutex_unlock(&c->mu);
    ads_addnote_req(&q, ig, io, len, ADS_TRANS_ONCHANGE, (uint32_t)c->max_delay_ms, (uint32_t)c->cycle_ms);
    ads_buf r = {0};
    bool ok = !q.err && request(c, ADS_CMD_ADDNOTE, q.p, q.n, &r, c->timeout_ms, err);
    ads_buf_free(&q);
    pthread_mutex_lock(&c->mu);
    c->note_out = NULL;
    pthread_mutex_unlock(&c->mu);
    if (!ok) return 0;
    *code = result_of(&r);
    uint32_t h = !*code && r.n >= 8 ? ads_u32(r.p + 4) : 0;
    ads_buf_free(&r);
    return h;
}

static void *start(gw_conn_ctx *x, const cJSON *cfg, gw_err *err) {
    adsc *c = calloc(1, sizeof *c);
    if (!c) return gw_fail(err, "internal", 500, "out of memory"), NULL;
    c->x = x;
    c->fd = -1;
    c->symver = -1;
    pthread_mutex_init(&c->mu, NULL);
    pthread_cond_init(&c->cv, NULL);
    c->cache = gw_map_new();
    const char *host = gw_json_str(cfg, "host", "");
    int port = (int)gw_json_num(cfg, "port", ADS_TCP_PORT);
    c->where = gw_printf("%s:%d", host, port);
    c->timeout_ms = (int)gw_json_num(cfg, "timeout_ms", 2000);
    c->poll_ms = (int)gw_json_num(cfg, "poll_interval_ms", 1000);
    c->cycle_ms = (int)gw_json_num(cfg, "cycle_time_ms", 100);
    c->max_delay_ms = (int)gw_json_num(cfg, "max_delay_ms", 0);
    c->state_ms = (int)gw_json_num(cfg, "state_check_ms", 2000);
    c->max_notes = (size_t)gw_json_num(cfg, "max_notifications", 500);
    c->max_sum = (size_t)gw_json_num(cfg, "max_sum", 500);
    if (c->max_sum < 1) c->max_sum = 1;
    c->tport = (uint16_t)gw_json_num(cfg, "ams_port", 851);
    c->sport = (uint16_t)gw_json_num(cfg, "local_ams_port", 32905);
    const char *tid = gw_json_str(cfg, "ams_net_id", NULL);
    char buf[64];
    if (!tid) {
        snprintf(buf, sizeof buf, "%s.1.1", host);
        tid = buf;
    }
    if (!ads_netid_parse(tid, &c->target)) {
        stop(c);
        return gw_fail(err, GW_E_PERMANENT, 0, "ams_net_id %s is not an AMS NetId", tid), NULL;
    }
    char ip[INET_ADDRSTRLEN] = "";
    local_ip_towards(host, ip);
    const char *sid = gw_json_str(cfg, "local_ams_net_id", NULL);
    char sbuf[64];
    if (!sid) {
        if (!*ip) {
            stop(c);
            return gw_fail(err, GW_E_IO, 0, "no route to %s; set local_ams_net_id", host), NULL;
        }
        snprintf(sbuf, sizeof sbuf, "%s.1.1", ip);
        sid = sbuf;
    }
    if (!ads_netid_parse(sid, &c->source)) {
        stop(c);
        return gw_fail(err, GW_E_PERMANENT, 0, "local_ams_net_id %s is not an AMS NetId", sid), NULL;
    }
    if (cJSON_GetObjectItem(cfg, "route") &&
        !add_route(c, cfg, host, (int)gw_json_num(cJSON_GetObjectItem(cfg, "route"), "port", ADS_UDP_PORT), ip, err)) {
        stop(c);
        return NULL;
    }
    char *why = NULL;
    c->fd = tcp_connect(host, port, c->timeout_ms, &why);
    if (c->fd < 0) {
        gw_fail(err, GW_E_IO, 0, "%s", why);
        free(why);
        stop(c);
        return NULL;
    }
    if (pthread_create(&c->reader, NULL, reader_main, c)) {
        stop(c);
        return gw_fail(err, "internal", 500, "cannot start the reader thread"), NULL;
    }
    c->reader_started = true;

    /* who is there */
    ads_buf r = {0};
    if (!request(c, ADS_CMD_DEVINFO, NULL, 0, &r, c->timeout_ms, err)) {
        stop(c);
        return NULL;
    }
    uint32_t code = result_of(&r);
    if (!code && r.n >= 24) {
        c->version[0] = r.p[4];
        c->version[1] = r.p[5];
        c->version[2] = ads_u16(r.p + 6);
        memcpy(c->device, r.p + 8, 16);
        c->device[16] = 0;
    }
    ads_buf_free(&r);
    if (code) {
        ads_fail(err, code, "reading the device info");
        stop(c);
        return NULL;
    }
    if (!read_state(c, err) || !load_catalog(c, err)) {
        stop(c);
        return NULL;
    }
    /* the symbol version: a change means an online change or a download */
    add_note(c, ADSIG_SYM_VERSION, 0, 1, &c->symver_handle, &code, err);
    if (!c->symver_handle && c->broken) {
        stop(c);
        return NULL;
    }
    gw_err_clear(err);
    char nb[24], sb[24];
    gw_conn_log(x, GW_LOG_INFO, "connected to %s, AMS %s:%u as %s:%u (%s %d.%d.%d, state %u)", c->where,
                ads_netid_format(&c->target, nb), c->tport, ads_netid_format(&c->source, sb), c->sport,
                *c->device ? c->device : "unknown device", c->version[0], c->version[1], c->version[2], c->ads_state);
    if (c->state_ms > 0) c->state_timer = gw_loop_timer(gw_conn_ctx_loop(x), c->state_ms, c->state_ms, state_tick, c, NULL);
    return c;
}

/* ---- resolution */

static res *res_new_raw(const ads_addr *a) {
    res *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->ig = a->ig;
    r->io = a->io;
    r->size = a->size;
    r->type = strdup(a->type);
    return r;
}

static res *res_from_symbol(const ads_symbol *s) {
    res *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->ig = s->ig;
    r->io = s->io;
    r->size = s->size;
    r->adst = s->adst;
    r->type = strdup(s->type);
    r->symbol = strdup(s->name);
    r->comment = strdup(s->comment);
    return r;
}

static void cache_put(adsc *c, const char *address, res *r) {
    res *old = gw_map_del(c->cache, address);
    res_free(old);
    if (gw_map_count(c->cache) >= CACHE_MAX) cache_clear(c);
    gw_map_set(c->cache, address, r);
}

/* Resolve every address of `addrs` not in the cache (or whose negative entry is old):
 * INFOBYNAMEEX, in sum requests. false only when the connection broke. */
static bool resolve_all(adsc *c, const char *const *addrs, size_t n, gw_err *err) {
    const char **names = calloc(n ? n : 1, sizeof *names);
    const char **keys = calloc(n ? n : 1, sizeof *keys);
    if (!names || !keys) {
        free(names);
        free(keys);
        return gw_fail(err, "internal", 500, "out of memory");
    }
    size_t k = 0;
    int64_t now = gw_mono_ms();
    for (size_t i = 0; i < n; i++) {
        res *r = gw_map_get(c->cache, addrs[i]);
        if (r && (!r->missing_at || now - r->missing_at < NEGATIVE_MS)) continue;
        ads_addr a;
        char *why = NULL;
        if (!ads_parse_address(addrs[i], &a, &why)) {
            free(why);
            continue; /* validated before; nothing to do */
        }
        if (a.raw) {
            res *nr = res_new_raw(&a);
            if (nr) cache_put(c, addrs[i], nr);
            ads_addr_free(&a);
            continue;
        }
        /* a whole symbol: the uploaded table already says where it is, no request */
        const ads_symbol *known = ads_symbols_find(&c->syms, a.name);
        if (known) {
            res *nr = res_from_symbol(known);
            if (nr) cache_put(c, addrs[i], nr);
            ads_addr_free(&a);
            continue;
        }
        bool dup = false;
        for (size_t j = 0; j < k && !dup; j++) dup = !strcmp(keys[j], addrs[i]);
        if (!dup) {
            keys[k] = addrs[i];
            names[k] = addrs[i];
            k++;
        }
        ads_addr_free(&a);
    }
    bool ok = true;
    for (size_t at = 0; at < k && ok; at += c->max_sum) {
        size_t m = k - at < c->max_sum ? k - at : c->max_sum;
        uint32_t *errs = calloc(m, sizeof *errs), *lens = calloc(m, sizeof *lens);
        const uint8_t **data = calloc(m, sizeof *data);
        if (!errs || !lens || !data) {
            free(errs);
            free(lens);
            free(data);
            free(names);
            free(keys);
            return gw_fail(err, "internal", 500, "out of memory");
        }
        ads_buf out = {0};
        uint32_t code = ADSERR_SRV_NOT_SUPP;
        bool parsed = false;
        if (!c->no_sum && m > 1) {
            ads_buf q = {0};
            ads_sum_info_req(&q, names + at, m);
            ok = cmd_rw(c, ADSIG_SUMUP_READWRITE, (uint32_t)m, ads_sum_info_reply_len(m), q.p, q.n, &out, &code, err);
            ads_buf_free(&q);
            if (ok && !code) parsed = ads_sum_rw_parse(out.p, out.n, m, errs, data, lens);
            if (ok && code == ADSERR_SRV_NOT_SUPP) c->no_sum = true;
            if (ok && !code && !parsed) ok = lost(c, err, "%s sent a malformed sum reply", c->where);
        }
        if (ok && !parsed) { /* one by one */
            ads_buf_free(&out);
            ads_buf *one = calloc(m, sizeof *one);
            for (size_t j = 0; j < m && ok && one; j++) {
                ok = cmd_rw(c, ADSIG_SYM_INFOBYNAMEEX, 0, 0x1000, names[at + j], strlen(names[at + j]) + 1, &one[j],
                            &errs[j], err);
                data[j] = one[j].p;
                lens[j] = (uint32_t)one[j].n;
            }
            for (size_t j = 0; ok && one && j < m; j++) {
                ads_symbol s;
                size_t used;
                res *r = NULL;
                if (!errs[j] && ads_parse_symbol(data[j], lens[j], &s, &used)) {
                    r = res_from_symbol(&s);
                    ads_symbol_free(&s);
                } else {
                    r = calloc(1, sizeof *r);
                    if (r) {
                        r->missing_at = now ? now : 1;
                        r->missing_why = strdup(errs[j] ? ads_error_text(errs[j]) : "malformed symbol info");
                    }
                }
                if (r) cache_put(c, keys[at + j], r);
            }
            if (one)
                for (size_t j = 0; j < m; j++) ads_buf_free(&one[j]);
            free(one);
        } else if (ok) {
            for (size_t j = 0; j < m; j++) {
                ads_symbol s;
                size_t used;
                res *r = NULL;
                if (!errs[j] && ads_parse_symbol(data[j], lens[j], &s, &used)) {
                    r = res_from_symbol(&s);
                    ads_symbol_free(&s);
                } else {
                    r = calloc(1, sizeof *r);
                    if (r) {
                        r->missing_at = now ? now : 1;
                        r->missing_why = strdup(errs[j] ? ads_error_text(errs[j]) : "malformed symbol info");
                    }
                }
                if (r) cache_put(c, keys[at + j], r);
            }
        }
        ads_buf_free(&out);
        free(errs);
        free(lens);
        free(data);
    }
    free(names);
    free(keys);
    return ok;
}

static res *resolve_one(adsc *c, const char *address, gw_err *err) {
    const char *a[1] = {address};
    if (!resolve_all(c, a, 1, err)) return NULL;
    res *r = gw_map_get(c->cache, address);
    if (!r) gw_fail(err, "internal", 500, "out of memory");
    else if (r->missing_at) {
        gw_invalid_address(err, address, "%s", r->missing_why ? r->missing_why : "symbol not found");
        return NULL;
    }
    return r;
}

/* ---- reading */

static void bad(gw_value *v, const char *why) {
    gw_value_clear(v);
    gw_value_init(v, NULL, GW_Q_BAD);
    v->status_detail = strdup(why);
}

static void decode_into(adsc *c, const res *r, const uint8_t *d, size_t n, gw_value *v) {
    char *why = NULL;
    cJSON *j = ads_decode(&c->types, r->type, r->adst, d, n, &why);
    gw_value_clear(v);
    if (j) {
        gw_value_init(v, j, c->not_running ? GW_Q_UNCERTAIN : GW_Q_GOOD);
    } else {
        gw_value_init(v, NULL, GW_Q_BAD);
        v->status_detail = why;
        why = NULL;
    }
    free(why);
}

/* Read the resolved entries rs[0..n) into out (sum reads, chunked by count and bytes).
 * false only when the connection broke. */
static bool read_resolved(adsc *c, res *const *rs, size_t n, gw_value *out, gw_err *err) {
    size_t at = 0;
    while (at < n) {
        size_t m = 0;
        uint64_t bytes = 0;
        while (at + m < n && m < c->max_sum && (m == 0 || bytes + rs[at + m]->size + 4 <= SUM_REPLY_MAX)) {
            bytes += rs[at + m]->size + 4;
            m++;
        }
        if (m == 1 || c->no_sum) { /* one by one */
            for (size_t j = 0; j < m; j++) {
                ads_buf d = {0};
                uint32_t code = 0;
                if (!cmd_read(c, rs[at + j]->ig, rs[at + j]->io, rs[at + j]->size, &d, &code, err)) return false;
                if (code) bad(&out[at + j], ads_error_text(code));
                else decode_into(c, rs[at + j], d.p, d.n, &out[at + j]);
                ads_buf_free(&d);
            }
            at += m;
            continue;
        }
        ads_item *items = calloc(m, sizeof *items);
        uint32_t *errs = calloc(m, sizeof *errs);
        const uint8_t **data = calloc(m, sizeof *data);
        if (!items || !errs || !data) {
            free(items);
            free(errs);
            free(data);
            return gw_fail(err, "internal", 500, "out of memory");
        }
        for (size_t j = 0; j < m; j++) items[j] = (ads_item){rs[at + j]->ig, rs[at + j]->io, rs[at + j]->size};
        ads_buf q = {0}, r = {0};
        ads_sum_read_req(&q, items, m);
        uint32_t code = 0;
        bool ok = cmd_rw(c, ADSIG_SUMUP_READ, (uint32_t)m, ads_sum_read_reply_len(items, m), q.p, q.n, &r, &code, err);
        ads_buf_free(&q);
        if (ok && code == ADSERR_SRV_NOT_SUPP) {
            c->no_sum = true; /* and read this chunk again one by one */
        } else if (ok && code) {
            for (size_t j = 0; j < m; j++) bad(&out[at + j], ads_error_text(code));
            at += m;
        } else if (ok) {
            if (!ads_sum_read_parse(r.p, r.n, items, m, errs, data)) {
                ok = lost(c, err, "%s sent a malformed sum reply", c->where);
            } else {
                for (size_t j = 0; j < m; j++) {
                    if (errs[j]) bad(&out[at + j], ads_error_text(errs[j]));
                    else decode_into(c, rs[at + j], data[j], items[j].len, &out[at + j]);
                }
                at += m;
            }
        }
        ads_buf_free(&r);
        free(items);
        free(errs);
        free(data);
        if (!ok) return false;
    }
    return true;
}

static bool read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    adsc *c = p;
    for (size_t i = 0; i < n; i++)
        if (!validate_address(NULL, addresses[i], GW_ADDR_SOURCE, err)) return false;
    if (gw_map_count(c->cache) + n > CACHE_MAX) cache_clear(c);
    if (!resolve_all(c, addresses, n, err)) return false;
    res **rs = calloc(n ? n : 1, sizeof *rs);
    size_t *idx = calloc(n ? n : 1, sizeof *idx);
    if (!rs || !idx) {
        free(rs);
        free(idx);
        return gw_fail(err, "internal", 500, "out of memory");
    }
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        res *r = gw_map_get(c->cache, addresses[i]);
        if (!r) bad(&out[i], "out of memory");
        else if (r->missing_at) bad(&out[i], r->missing_why ? r->missing_why : "symbol not found");
        else {
            rs[k] = r;
            idx[k++] = i;
        }
    }
    gw_value *tmp = calloc(k ? k : 1, sizeof *tmp);
    bool ok = tmp && read_resolved(c, rs, k, tmp, err);
    if (!tmp) gw_fail(err, "internal", 500, "out of memory");
    for (size_t j = 0; ok && j < k; j++) {
        gw_value_clear(&out[idx[j]]);
        out[idx[j]] = tmp[j];
        tmp[j] = (gw_value){0};
    }
    if (tmp)
        for (size_t j = 0; j < k; j++) gw_value_clear(&tmp[j]);
    free(tmp);
    free(rs);
    free(idx);
    return ok;
}

static bool write_value(void *p, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    (void)options;
    adsc *c = p;
    if (!validate_address(NULL, address, GW_ADDR_TARGET, err)) return false;
    res *r = resolve_one(c, address, err);
    if (!r) return false;
    uint8_t *b = calloc(r->size ? r->size : 1, 1);
    if (!b) return gw_fail(err, "internal", 500, "out of memory");
    char *why = NULL;
    if (!ads_encode(&c->types, r->type, r->adst, r->size, v->value, b, &why)) {
        free(b);
        gw_fail(err, "type_mismatch", 422, "%s: %s", address, why ? why : "cannot encode");
        free(why);
        return false;
    }
    uint32_t code = 0;
    bool ok = cmd_write(c, r->ig, r->io, b, r->size, &code, err);
    free(b);
    if (ok && code) return ads_fail(err, code, "write");
    return ok;
}

/* ---- subscriptions */

static sub *find_sub(adsc *c, uint64_t key, size_t *at) {
    for (size_t i = 0; i < c->nsubs; i++)
        if (c->subs[i]->key == key) {
            if (at) *at = i;
            return c->subs[i];
        }
    return NULL;
}

static void ensure_poll_timer(adsc *c) {
    bool any = false;
    for (size_t i = 0; i < c->nsubs && !any; i++) any = !c->subs[i]->handle;
    gw_loop *l = gw_conn_ctx_loop(c->x);
    if (any && !c->poll_timer) c->poll_timer = gw_loop_timer(l, 0, c->poll_ms, poll_tick, c, NULL);
    if (!any && c->poll_timer) {
        gw_loop_cancel(l, c->poll_timer);
        c->poll_timer = 0;
    }
}

static bool subscribe(void *p, uint64_t key, const char *address, const cJSON *options, gw_err *err) {
    adsc *c = p;
    if (!validate_address(NULL, address, GW_ADDR_SOURCE, err)) return false;
    res *r = resolve_one(c, address, err);
    if (!r) return false;
    sub *s = calloc(1, sizeof *s);
    if (!s || !(s->address = strdup(address)) || !(s->r.type = strdup(r->type))) {
        sub_free(s);
        return gw_fail(err, "internal", 500, "out of memory");
    }
    s->key = key;
    s->r.ig = r->ig;
    s->r.io = r->io;
    s->r.size = r->size;
    s->r.adst = r->adst;
    bool poll_only = !strcmp(gw_json_str(options, "ads_mode", "notification"), "poll");
    if (!poll_only && c->nnotes < c->max_notes) {
        uint32_t code = 0;
        int saved = c->cycle_ms;
        c->cycle_ms = (int)gw_json_num(options, "cycle_time_ms", saved);
        /* register before asking: the first notification can arrive before the reply */
        pthread_mutex_lock(&c->mu);
        if (c->nsubs == c->cap_subs) {
            size_t nc = c->cap_subs ? c->cap_subs * 2 : 16;
            sub **g = realloc(c->subs, nc * sizeof *g);
            if (g) c->subs = g, c->cap_subs = nc;
        }
        bool room = c->nsubs < c->cap_subs;
        if (room) c->subs[c->nsubs++] = s;
        pthread_mutex_unlock(&c->mu);
        if (!room) {
            c->cycle_ms = saved;
            sub_free(s);
            return gw_fail(err, "internal", 500, "out of memory");
        }
        uint32_t h = add_note(c, s->r.ig, s->r.io, s->r.size, &s->handle, &code, err);
        c->cycle_ms = saved;
        if (h) {
            c->nnotes++;
            return true;
        }
        pthread_mutex_lock(&c->mu);
        size_t at = 0;
        if (find_sub(c, key, &at) == s) c->subs[at] = c->subs[--c->nsubs];
        pthread_mutex_unlock(&c->mu);
        if (c->broken) {
            sub_free(s);
            return false;
        }
        gw_err_clear(err);
        if (code != ADSERR_NO_MORE_NOTES && code != ADSERR_SRV_NOT_SUPP) {
            sub_free(s);
            return ads_fail(err, code, "adding a notification");
        }
        gw_conn_log(c->x, GW_LOG_INFO, "%s: %s, polling it instead", address, ads_error_text(code));
    }
    pthread_mutex_lock(&c->mu);
    if (c->nsubs == c->cap_subs) {
        size_t nc = c->cap_subs ? c->cap_subs * 2 : 16;
        sub **g = realloc(c->subs, nc * sizeof *g);
        if (g) c->subs = g, c->cap_subs = nc;
    }
    bool room = c->nsubs < c->cap_subs;
    if (room) c->subs[c->nsubs++] = s;
    pthread_mutex_unlock(&c->mu);
    if (!room) {
        sub_free(s);
        return gw_fail(err, "internal", 500, "out of memory");
    }
    ensure_poll_timer(c);
    return true;
}

static void unsubscribe(void *p, uint64_t key) {
    adsc *c = p;
    pthread_mutex_lock(&c->mu);
    size_t at = 0;
    sub *s = find_sub(c, key, &at);
    if (s) c->subs[at] = c->subs[--c->nsubs];
    pthread_mutex_unlock(&c->mu);
    if (!s) return;
    if (s->handle) {
        c->nnotes--;
        uint8_t h[4];
        for (int k = 0; k < 4; k++) h[k] = (uint8_t)(s->handle >> 8 * k);
        ads_buf r = {0};
        gw_err e = {0};
        if (request(c, ADS_CMD_DELNOTE, h, 4, &r, c->timeout_ms, &e)) ads_buf_free(&r);
        gw_err_clear(&e);
    }
    sub_free(s);
    ensure_poll_timer(c);
}

/* Polled subscriptions: one sum read, delivered when the bytes change. */
static void poll_tick(void *arg) {
    adsc *c = arg;
    size_t n = 0;
    for (size_t i = 0; i < c->nsubs; i++) n += !c->subs[i]->handle;
    if (!n || c->broken) return;
    sub **ps = calloc(n, sizeof *ps);
    res **rs = calloc(n, sizeof *rs);
    gw_value *vals = calloc(n, sizeof *vals);
    if (!ps || !rs || !vals) goto out;
    size_t k = 0;
    for (size_t i = 0; i < c->nsubs; i++)
        if (!c->subs[i]->handle) {
            ps[k] = c->subs[i];
            rs[k] = &c->subs[i]->r;
            k++;
        }
    /* the raw bytes are compared, so read them with the sum read and decode here */
    for (size_t at = 0; at < k; at += c->max_sum) {
        size_t m = k - at < c->max_sum ? k - at : c->max_sum;
        ads_item *items = calloc(m, sizeof *items);
        uint32_t *errs = calloc(m, sizeof *errs);
        const uint8_t **data = calloc(m, sizeof *data);
        ads_buf q = {0}, r = {0};
        gw_err e = {0};
        uint32_t code = 0;
        bool ok = items && errs && data;
        for (size_t j = 0; ok && j < m; j++) items[j] = (ads_item){rs[at + j]->ig, rs[at + j]->io, rs[at + j]->size};
        if (ok && (c->no_sum || m == 1)) {
            for (size_t j = 0; ok && j < m; j++) {
                ads_buf d = {0};
                ok = cmd_read(c, items[j].ig, items[j].io, items[j].len, &d, &errs[j], &e);
                if (ok && !errs[j] && d.n == items[j].len) {
                    sub *s = ps[at + j];
                    if (!s->have_last || s->lastn != d.n || memcmp(s->last, d.p, d.n)) {
                        free(s->last);
                        s->last = d.p;
                        s->lastn = (uint32_t)d.n;
                        s->have_last = true;
                        d = (ads_buf){0};
                        decode_into(c, rs[at + j], s->last, s->lastn, &vals[at + j]);
                        gw_conn_deliver(c->x, s->key, s->address, &vals[at + j]);
                    }
                } else if (ok && errs[j]) {
                    gw_conn_deliver_error(c->x, ps[at + j]->key, ps[at + j]->address, "%s", ads_error_text(errs[j]));
                }
                ads_buf_free(&d);
            }
        } else if (ok) {
            ads_sum_read_req(&q, items, m);
            ok = cmd_rw(c, ADSIG_SUMUP_READ, (uint32_t)m, ads_sum_read_reply_len(items, m), q.p, q.n, &r, &code, &e);
            if (ok && !code && ads_sum_read_parse(r.p, r.n, items, m, errs, data)) {
                for (size_t j = 0; j < m; j++) {
                    sub *s = ps[at + j];
                    if (errs[j]) {
                        gw_conn_deliver_error(c->x, s->key, s->address, "%s", ads_error_text(errs[j]));
                        continue;
                    }
                    if (s->have_last && s->lastn == items[j].len && !memcmp(s->last, data[j], items[j].len)) continue;
                    uint8_t *cp = malloc(items[j].len ? items[j].len : 1);
                    if (!cp) continue;
                    memcpy(cp, data[j], items[j].len);
                    free(s->last);
                    s->last = cp;
                    s->lastn = items[j].len;
                    s->have_last = true;
                    decode_into(c, rs[at + j], cp, items[j].len, &vals[at + j]);
                    gw_conn_deliver(c->x, s->key, s->address, &vals[at + j]);
                }
            }
        }
        ads_buf_free(&q);
        ads_buf_free(&r);
        free(items);
        free(errs);
        free(data);
        gw_err_clear(&e);
        if (!ok) break;
    }
out:
    if (vals)
        for (size_t i = 0; i < n; i++) gw_value_clear(&vals[i]);
    free(vals);
    free(ps);
    free(rs);
}

/* ---- browse */

typedef struct {
    const char *filter;
    size_t offset, limit, seen, kept;
} pager;

static bool want(pager *pg, const char *name, const char *display) {
    if (pg->filter && *pg->filter && !(name && strcasestr(name, pg->filter)) &&
        !(display && strcasestr(display, pg->filter)))
        return false;
    bool in = pg->seen >= pg->offset && pg->kept < pg->limit;
    pg->seen++;
    if (in) pg->kept++;
    return in;
}

/* A variable of `type`: its node class and whether it has children. */
static void var_item(adsc *c, cJSON *items, const char *addr, const char *name, const char *type, uint32_t adst,
                     uint32_t size, const char *comment) {
    ads_typeinfo ti = ads_type_info(&c->types, type, adst, size);
    ads_dim dims[6];
    uint16_t nd = 0;
    char *elem = NULL;
    const ads_dtype *d = ads_dtypes_find(&c->types, type);
    bool arr = ads_parse_array_type(type, dims, &nd, 6, &elem) || (d && d->ndims);
    free(elem);
    bool st = !arr && d && d->nsub;
    const char *cls = arr ? "Array" : st ? "Struct" : "Variable";
    bool leaf = !arr && !st;
    cJSON *it = gw_browse_item(addr, name, NULL, cls, leaf ? ti.datatype : NULL, !leaf);
    if (type && *type) cJSON_AddStringToObject(it, "type", type);
    if (comment && *comment) cJSON_AddStringToObject(it, "description", comment);
    cJSON_AddItemToArray(items, it);
}

/* Lengths of the first part of a symbol name ("MAIN" of "MAIN.x", "x" of ".x"). */
static size_t first_part(const char *name, const char **start) {
    const char *s = name;
    if (*s == '.') s++;
    *start = s;
    size_t n = strcspn(s, ".[");
    return n;
}

/* Children of a namespace prefix (namespace "MAIN" lists "MAIN.x", "MAIN.y", ...).
 * True when there was such a namespace. */
static bool list_namespace(adsc *c, const char *prefix, cJSON *items, pager *pg) {
    size_t pl = strlen(prefix);
    char *pdot = gw_printf("%s.", prefix);
    size_t i = ads_symbols_lower(&c->syms, pdot, pl + 1);
    bool any = false;
    char last[512] = "";
    for (; i < c->syms.n; i++) {
        const ads_symbol *s = &c->syms.s[i];
        if (strncasecmp(s->name, pdot, pl + 1)) break;
        any = true;
        const char *rest = s->name + pl + 1;
        size_t n = strcspn(rest, ".[");
        if (n >= sizeof last) continue;
        if (*last && strlen(last) == n && !strncasecmp(last, rest, n)) continue; /* same child again */
        memcpy(last, rest, n);
        last[n] = 0;
        bool is_symbol = rest[n] == 0;
        if (!want(pg, last, NULL)) continue;
        char *addr = gw_printf("%s.%s", prefix, last);
        if (is_symbol) var_item(c, items, s->name, last, s->type, s->adst, s->size, s->comment);
        else cJSON_AddItemToArray(items, gw_browse_item(addr, last, NULL, "Folder", NULL, true));
        free(addr);
    }
    free(pdot);
    return any;
}

static void list_root(adsc *c, cJSON *items, pager *pg) {
    char last[512] = "";
    for (size_t i = 0; i < c->syms.n; i++) {
        const ads_symbol *s = &c->syms.s[i];
        const char *st;
        size_t n = first_part(s->name, &st);
        if (!n || n >= sizeof last) continue;
        if (*last && strlen(last) == n && !strncasecmp(last, st, n)) continue;
        memcpy(last, st, n);
        last[n] = 0;
        if (!want(pg, last, NULL)) continue;
        if (st[n] == 0) var_item(c, items, s->name, last, s->type, s->adst, s->size, s->comment);
        else cJSON_AddItemToArray(items, gw_browse_item(last, last, NULL, "Folder", NULL, true));
    }
}

/* Walk a path through the symbol table and the datatypes: the type and the
 * address of what it names. */
typedef struct {
    char *type; /* malloc'd */
    uint32_t adst, size;
} walked;

static bool walk(adsc *c, const char *node, walked *w, char **why) {
    ads_path p;
    if (!ads_path_parse(node, &p, why)) return false;
    /* the longest leading run of member parts (no index) that is a symbol */
    const ads_symbol *sym = NULL;
    size_t used = 0;
    gw_sb sb = {0};
    for (size_t i = 0; i < p.n; i++) {
        if (i) gw_sb_addc(&sb, '.');
        gw_sb_add(&sb, p.p[i].name);
        const ads_symbol *s = ads_symbols_find(&c->syms, sb.buf);
        if (!s && i == 0) {
            char *dotted = gw_printf(".%s", sb.buf); /* TwinCAT 2 globals */
            s = ads_symbols_find(&c->syms, dotted);
            free(dotted);
        }
        if (s) sym = s, used = i + 1;
        if (p.p[i].nidx) break;
    }
    gw_sb_free(&sb);
    if (!sym) {
        ads_path_free(&p);
        *why = gw_printf("no symbol %s", node);
        return false;
    }
    char *type = strdup(sym->type);
    uint32_t adst = sym->adst, size = sym->size;
    for (size_t i = used - 1; i < p.n && type; i++) {
        if (i >= used) { /* a member */
            const ads_dtype *d = ads_dtypes_find(&c->types, type);
            const ads_dtype *m = NULL;
            for (size_t k = 0; d && k < d->nsub && !m; k++)
                if (!strcasecmp(d->sub[k].name, p.p[i].name)) m = &d->sub[k];
            if (!m) {
                *why = gw_printf("%s has no member %s", type, p.p[i].name);
                free(type);
                type = NULL;
                break;
            }
            free(type);
            type = strdup(m->type);
            adst = m->adst;
            size = m->size;
        }
        if (p.p[i].nidx && type) { /* an element */
            ads_dim dims[6];
            uint16_t nd = 0;
            char *elem = NULL;
            const ads_dtype *d = ads_dtypes_find(&c->types, type);
            if (!ads_parse_array_type(type, dims, &nd, 6, &elem) && d && d->ndims) {
                nd = d->ndims;
                memcpy(dims, d->dims, nd * sizeof *dims);
                elem = strdup(d->type);
            }
            if (!nd || nd != p.p[i].nidx || !elem) {
                *why = gw_printf("%s is not an array of %d dimension(s)", p.p[i].name, p.p[i].nidx);
                free(elem);
                free(type);
                type = NULL;
                break;
            }
            free(type);
            type = elem;
            adst = 0;
            size = 0;
        }
    }
    ads_path_free(&p);
    if (!type) return false;
    w->type = type;
    w->adst = adst;
    w->size = size;
    return true;
}

static void list_elements(adsc *c, cJSON *items, const char *base, const char *elem, const ads_dim *dims, uint16_t nd,
                          pager *pg) {
    uint64_t total = 1;
    for (uint16_t k = 0; k < nd; k++) total *= dims[k].count;
    uint32_t idx[6] = {0};
    for (uint64_t e = 0; e < total && e < BROWSE_MAX; e++) {
        char label[96];
        size_t at = 0;
        label[at++] = '[';
        for (uint16_t k = 0; k < nd; k++)
            at += (size_t)snprintf(label + at, sizeof label - at, k ? ",%lld" : "%lld", (long long)dims[k].lower + idx[k]);
        snprintf(label + at, sizeof label - at, "]");
        for (int k = nd - 1; k >= 0; k--) { /* the last index runs fastest, as IEC lays arrays out */
            if (++idx[k] < dims[k].count) break;
            idx[k] = 0;
        }
        if (!want(pg, label, NULL)) continue;
        char *addr = gw_printf("%s%s", base, label);
        var_item(c, items, addr, label, elem, 0, 0, NULL);
        free(addr);
    }
}

static cJSON *browse_page(void *p, const char *node, const char *filter, size_t offset, size_t limit, size_t *total,
                          gw_err *err) {
    adsc *c = p;
    pager pg = {.filter = filter, .offset = offset, .limit = limit};
    cJSON *items = cJSON_CreateArray();
    if (!node || !*node) {
        list_root(c, items, &pg);
        *total = pg.seen;
        return items;
    }
    if (list_namespace(c, node, items, &pg)) {
        *total = pg.seen;
        return items;
    }
    walked w;
    char *why = NULL;
    if (!walk(c, node, &w, &why)) {
        cJSON_Delete(items);
        gw_invalid_address(err, node, "%s", why ? why : "unknown symbol");
        free(why);
        return NULL;
    }
    ads_dim dims[6];
    uint16_t nd = 0;
    char *elem = NULL;
    const ads_dtype *d = ads_dtypes_find(&c->types, w.type);
    if (ads_parse_array_type(w.type, dims, &nd, 6, &elem) || (d && d->ndims && (elem = strdup(d->type)))) {
        if (!nd && d) {
            nd = d->ndims;
            memcpy(dims, d->dims, nd * sizeof *dims);
        }
        list_elements(c, items, node, elem, dims, nd, &pg);
    } else if (d && d->nsub) {
        for (size_t k = 0; k < d->nsub; k++) {
            if (!want(&pg, d->sub[k].name, NULL)) continue;
            char *addr = gw_printf("%s.%s", node, d->sub[k].name);
            var_item(c, items, addr, d->sub[k].name, d->sub[k].type, d->sub[k].adst, d->sub[k].size, d->sub[k].comment);
            free(addr);
        }
    }
    free(elem);
    free(w.type);
    *total = pg.seen;
    return items;
}

static cJSON *browse(void *p, const char *node, gw_err *err) {
    size_t total = 0;
    return browse_page(p, node, NULL, 0, SIZE_MAX, &total, err);
}

/* ---- describe */

static cJSON *describe(void *p, const char *address, gw_err *err) {
    adsc *c = p;
    if (!validate_address(NULL, address, GW_ADDR_SOURCE, err)) return NULL;
    res *r = resolve_one(c, address, err);
    if (!r) return NULL;
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "address", address);
    if (r->symbol) cJSON_AddStringToObject(o, "symbol", r->symbol);
    cJSON_AddStringToObject(o, "type", r->type);
    ads_typeinfo ti = ads_type_info(&c->types, r->type, r->adst, r->size);
    cJSON_AddStringToObject(o, "datatype", ti.datatype);
    cJSON_AddNumberToObject(o, "size", r->size);
    cJSON_AddNumberToObject(o, "index_group", r->ig);
    cJSON_AddNumberToObject(o, "index_offset", r->io);
    cJSON_AddBoolToObject(o, "writable", ti.writable);
    if (r->comment && *r->comment) cJSON_AddStringToObject(o, "description", r->comment);
    cJSON *plc = cJSON_AddObjectToObject(o, "plc");
    char nb[24], vb[32];
    if (*c->device) cJSON_AddStringToObject(plc, "device", c->device);
    snprintf(vb, sizeof vb, "%d.%d.%d", c->version[0], c->version[1], c->version[2]);
    cJSON_AddStringToObject(plc, "version", vb);
    cJSON_AddStringToObject(plc, "ams_net_id", ads_netid_format(&c->target, nb));
    cJSON_AddNumberToObject(plc, "ams_port", c->tport);
    cJSON_AddStringToObject(plc, "local_ams_net_id", ads_netid_format(&c->source, nb));
    cJSON_AddStringToObject(plc, "state", c->ads_state == ADS_STATE_RUN    ? "run"
                                          : c->ads_state == ADS_STATE_STOP ? "stop"
                                          : c->ads_state == ADS_STATE_CONFIG ? "config"
                                                                             : "other");
    cJSON_AddNumberToObject(plc, "symbols", (double)c->syms.n);
    cJSON_AddNumberToObject(plc, "notifications", (double)c->nnotes);
    return o;
}

const gw_conn_kind gw_kind_ads = {
    .kind = "ads", .device = true, .plc_state = plc_state,
    .offline_queue_key = "max_queue",
    .offline_queue_default = 0,
    .check_config = check_config,
    .validate_address = validate_address,
    .start = start,
    .stop = stop,
    .read = read_values,
    .write = write_value,
    .subscribe = subscribe,
    .unsubscribe = unsubscribe,
    .browse = browse,
    .browse_page = browse_page,
    .describe = describe,
};
