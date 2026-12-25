#define _GNU_SOURCE
#include "gw_http.h"

#include <libwebsockets.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

#define MAX_BODY (gw_limits.http_max_body_bytes)
#define MAX_WS_MESSAGE (gw_limits.ws_max_message_bytes)
#define CHUNK 16384

typedef struct outmsg {
    char *buf; /* LWS_PRE bytes of headroom, then data */
    size_t len;
    bool lossy; /* may be evicted when the queue is full (tag updates) */
    struct outmsg *next;
} outmsg;

typedef enum { C_HTTP, C_SSE, C_WS } conn_kind;

typedef struct conn {
    gw_http *h;
    struct lws *wsi;
    int refs;
    bool closed;
    conn_kind kind;
    /* request being received (HTTP thread) */
    gw_req *req;
    /* response (written by the gateway thread under h->mu) */
    bool resp_ready, headers_sent, done, close_after;
    int status;
    char *ctype;
    char *rbody;
    size_t rlen, roff;
    cJSON *rheaders;
    /* stream / websocket queue (h->mu) */
    outmsg *qh, *qt;
    size_t qn, qmax;
    int heartbeat_s;
    bool want_close;
    int close_code;
    char close_reason[64];
    void (*on_close)(void *);
    void *close_ctx;
    const gw_ws_handler *ws;
    void *ws_ctx;
    gw_sb frag;
    bool pending;
    struct conn *next_pending;
} conn;

struct gw_req {
    conn *c;
    gw_gateway *gw;
    char method[8];
    char *path;
    cJSON *query, *headers; /* objects: key -> first value; lowercase name -> value */
    gw_sb body;
    cJSON *json;
    int role; const char *token;
};

struct gw_http {
    gw_gateway *gw;
    struct lws_context *ctx;
    pthread_t thread;
    _Atomic bool stop;
    pthread_mutex_t mu;
    conn *pending;
    gw_http_handler handler;
    gw_ws_router ws_router;
};

static void wake(conn *c) {
    /* h->mu held */
    if (c->closed || c->pending) return;
    c->pending = true;
    c->next_pending = c->h->pending;
    c->h->pending = c;
    lws_cancel_service(c->h->ctx);
}

static void conn_unref(conn *c) {
    gw_http *h = c->h;
    pthread_mutex_lock(&h->mu);
    bool free_it = --c->refs == 0;
    if (free_it && c->pending) {
        /* woken (a response or message queued) and closed before the service thread got to it */
        for (conn **pp = &h->pending; *pp; pp = &(*pp)->next_pending)
            if (*pp == c) {
                *pp = c->next_pending;
                break;
            }
        c->pending = false;
    }
    pthread_mutex_unlock(&h->mu);
    if (!free_it) return;
    while (c->qh) {
        outmsg *n = c->qh->next;
        free(c->qh->buf);
        free(c->qh);
        c->qh = n;
    }
    free(c->ctype);
    free(c->rbody);
    cJSON_Delete(c->rheaders);
    gw_sb_free(&c->frag);
    free(c);
}

static void req_free(gw_req *r) {
    if (!r) return;
    free(r->path);
    cJSON_Delete(r->query);
    cJSON_Delete(r->headers);
    gw_sb_free(&r->body);
    cJSON_Delete(r->json);
    free(r);
}

/* ------------------------------------------------------- request accessors */

const char *gw_req_method(const gw_req *r) { return r->method; }
const char *gw_req_path(const gw_req *r) { return r->path; }
const char *gw_req_query(const gw_req *r, const char *key) { return gw_json_str(r->query, key, NULL); }
const char *gw_req_header(const gw_req *r, const char *lname) { return gw_json_str(r->headers, lname, NULL); }
const cJSON *gw_req_headers(const gw_req *r) { return r->headers; }
void gw_req_set_auth(gw_req *r, int role, const char *token) { r->role = role, r->token = token; }
int gw_req_role(const gw_req *r) { return r->role; }
const char *gw_req_token(const gw_req *r) { return r->token ? r->token : "anonymous"; }

const char *gw_req_body(const gw_req *r, size_t *len) {
    if (len) *len = r->body.len;
    return r->body.buf ? r->body.buf : "";
}

cJSON *gw_req_json(gw_req *r, gw_err *err) {
    if (r->json) return r->json;
    if (!r->body.len) {
        gw_fail(err, "invalid_request", 422, "request body is required");
        return NULL;
    }
    r->json = cJSON_ParseWithLength(r->body.buf, r->body.len);
    if (!r->json) gw_fail(err, "invalid_request", 400, "body must be JSON");
    return r->json;
}

/* ---------------------------------------------------------------- respond */

void gw_http_add_header(gw_req *r, const char *name, const char *value) {
    conn *c = r->c;
    if (!c->rheaders) c->rheaders = cJSON_CreateObject();
    cJSON_AddStringToObject(c->rheaders, name, value);
}

void gw_http_respond(gw_req *r, int status, const char *content_type, char *body, size_t len) {
    conn *c = r->c;
    gw_http *h = c->h;
    pthread_mutex_lock(&h->mu);
    c->status = status;
    c->ctype = content_type ? strdup(content_type) : NULL;
    c->rbody = body;
    c->rlen = body ? len : 0;
    c->resp_ready = true;
    wake(c);
    pthread_mutex_unlock(&h->mu);
    req_free(r);
    conn_unref(c);
}

void gw_http_respond_json(gw_req *r, int status, cJSON *doc) {
    if (!doc) {
        gw_http_respond(r, status, NULL, NULL, 0);
        return;
    }
    char *s = cJSON_PrintUnformatted(doc);
    cJSON_Delete(doc);
    gw_http_respond(r, status, "application/json", s, strlen(s));
}

void gw_http_respond_err(gw_req *r, gw_err *err) {
    cJSON *p = gw_err_problem(err);
    int status = err->status ? err->status : 500;
    gw_err_clear(err);
    char *s = cJSON_PrintUnformatted(p);
    cJSON_Delete(p);
    gw_http_respond(r, status, "application/problem+json", s, strlen(s));
}

/* ------------------------------------------------------------ queues */

typedef enum { Q_REJECT, Q_DROP_OLDEST, Q_LOSSY } qmode;

/* -1 closed, 0 rejected (full), 1 queued, 2 queued after evicting one message */
static int enqueue(conn *c, const char *data, size_t len, qmode mode) {
    gw_http *h = c->h;
    outmsg *m = malloc(sizeof *m);
    m->buf = malloc(LWS_PRE + len + 1);
    memcpy(m->buf + LWS_PRE, data, len);
    m->len = len;
    m->lossy = mode == Q_LOSSY;
    m->next = NULL;
    int rc = 1;
    outmsg *evicted = NULL;
    pthread_mutex_lock(&h->mu);
    if (c->closed || c->want_close) {
        rc = -1;
    } else if (c->qmax && c->qn >= c->qmax) {
        /* slow consumer: drop its oldest event (SSE) or oldest lossy message (WebSocket) */
        outmsg *prev = NULL, *o = c->qh;
        if (mode == Q_LOSSY)
            while (o && !o->lossy) prev = o, o = o->next;
        if (mode == Q_REJECT || !o) {
            rc = 0;
        } else {
            if (prev) prev->next = o->next;
            else c->qh = o->next;
            if (c->qt == o) c->qt = prev;
            c->qn--;
            evicted = o;
            rc = 2;
        }
    }
    if (rc > 0) {
        if (c->qt) c->qt->next = m;
        else c->qh = m;
        c->qt = m;
        c->qn++;
        m = NULL;
        wake(c);
    }
    pthread_mutex_unlock(&h->mu);
    if (evicted) {
        free(evicted->buf);
        free(evicted);
    }
    if (m) {
        free(m->buf);
        free(m);
    }
    return rc;
}

static outmsg *dequeue(conn *c) {
    pthread_mutex_lock(&c->h->mu);
    outmsg *m = c->qh;
    if (m) {
        c->qh = m->next;
        if (!c->qh) c->qt = NULL;
        c->qn--;
    }
    pthread_mutex_unlock(&c->h->mu);
    return m;
}

/* ---------------------------------------------------------------- SSE */

gw_stream *gw_http_stream(gw_req *r, int heartbeat_s, size_t max_queue, void (*on_close)(void *), void *ctx) {
    conn *c = r->c;
    pthread_mutex_lock(&c->h->mu);
    c->kind = C_SSE;
    c->heartbeat_s = heartbeat_s > 0 ? heartbeat_s : 15;
    c->qmax = max_queue ? max_queue : 1000;
    c->on_close = on_close;
    c->close_ctx = ctx;
    c->status = 200;
    c->ctype = strdup("text/event-stream");
    c->resp_ready = true;
    c->refs++; /* the stream handle */
    wake(c);
    pthread_mutex_unlock(&c->h->mu);
    req_free(r);
    conn_unref(c); /* the request's reference */
    gw_stream_send((gw_stream *)c, NULL, ": connected");
    return (gw_stream *)c;
}

bool gw_stream_send(gw_stream *s, const char *event, const char *data) {
    conn *c = (conn *)s;
    char *msg = event ? gw_printf("event: %s\ndata: %s\n\n", event, data) : gw_printf("%s\n\n", data);
    bool ok = enqueue(c, msg, strlen(msg), Q_DROP_OLDEST) == 1;
    free(msg);
    return ok;
}

void gw_stream_close(gw_stream *s) {
    conn *c = (conn *)s;
    pthread_mutex_lock(&c->h->mu);
    c->on_close = NULL;
    c->want_close = true;
    wake(c);
    pthread_mutex_unlock(&c->h->mu);
    conn_unref(c);
}

/* ---------------------------------------------------------------- WebSocket */

bool gw_ws_send(gw_wsconn *wc, const char *text, size_t len) { return enqueue((conn *)wc, text, len, Q_REJECT) > 0; }

int gw_ws_send_lossy(gw_wsconn *wc, const char *text, size_t len) { return enqueue((conn *)wc, text, len, Q_LOSSY); }

void gw_ws_set_max_queue(gw_wsconn *wc, size_t n) {
    conn *c = (conn *)wc;
    pthread_mutex_lock(&c->h->mu);
    c->qmax = n;
    pthread_mutex_unlock(&c->h->mu);
}

size_t gw_ws_queued(gw_wsconn *wc) {
    conn *c = (conn *)wc;
    pthread_mutex_lock(&c->h->mu);
    size_t n = c->qn;
    pthread_mutex_unlock(&c->h->mu);
    return n;
}

void gw_ws_close(gw_wsconn *wc, int code, const char *reason) {
    conn *c = (conn *)wc;
    pthread_mutex_lock(&c->h->mu);
    c->want_close = true;
    c->close_code = code ? code : 1000;
    snprintf(c->close_reason, sizeof c->close_reason, "%s", reason ? reason : "");
    wake(c);
    pthread_mutex_unlock(&c->h->mu);
}

/* ------------------------------------------------------- gateway dispatch */

static void dispatch(void *arg) {
    gw_req *r = arg;
    r->c->h->handler(r->gw, r);
}

typedef struct {
    gw_req *req;
    const gw_ws_handler *handler;
    void *ctx;
    int status;
} accept_call;

static void do_accept(void *arg) {
    accept_call *a = arg;
    gw_gateway *gw = a->req->gw;
    a->handler = a->req->c->h->ws_router(gw, a->req->path);
    if (!a->handler) {
        a->status = 404;
        return;
    }
    a->status = a->handler->accept ? a->handler->accept(gw, a->req, &a->ctx) : 0;
}

typedef struct {
    conn *c;
    char *text;
    size_t len;
    int what; /* 0 open, 1 message, 2 closed, 3 sse closed */
} ws_event;

static void ws_event_run(void *arg) {
    ws_event *e = arg;
    conn *c = e->c;
    gw_gateway *gw = c->h->gw;
    switch (e->what) {
    case 0:
        if (c->ws->open) c->ws->open(gw, (gw_wsconn *)c, c->ws_ctx);
        break;
    case 1:
        if (c->ws->message) c->ws->message(gw, (gw_wsconn *)c, c->ws_ctx, e->text, e->len);
        break;
    case 2:
        if (c->ws->closed) c->ws->closed(gw, (gw_wsconn *)c, c->ws_ctx);
        conn_unref(c);
        break;
    case 3: {
        pthread_mutex_lock(&c->h->mu);
        void (*fn)(void *) = c->on_close;
        void *ctx = c->close_ctx;
        c->on_close = NULL;
        pthread_mutex_unlock(&c->h->mu);
        if (fn) fn(ctx);
        conn_unref(c);
        break;
    }
    }
    free(e->text);
    free(e);
}

static void post_ws(conn *c, int what, const char *text, size_t len) {
    ws_event *e = calloc(1, sizeof *e);
    e->c = c;
    e->what = what;
    if (text) {
        e->text = malloc(len + 1);
        memcpy(e->text, text, len);
        e->text[len] = 0;
        e->len = len;
    }
    gw_loop_post(c->h->gw->loop, ws_event_run, e);
}

/* ------------------------------------------------------------ lws helpers */

static const struct {
    enum lws_token_indexes tok;
    const char *m;
} METHODS[] = {
    {WSI_TOKEN_GET_URI, "GET"},       {WSI_TOKEN_POST_URI, "POST"},     {WSI_TOKEN_PUT_URI, "PUT"},
    {WSI_TOKEN_PATCH_URI, "PATCH"},   {WSI_TOKEN_DELETE_URI, "DELETE"}, {WSI_TOKEN_OPTIONS_URI, "OPTIONS"},
    {WSI_TOKEN_HEAD_URI, "HEAD"},
};

static char *hdr(struct lws *wsi, enum lws_token_indexes t) {
    int n = lws_hdr_total_length(wsi, t);
    if (n <= 0) return NULL;
    char *b = malloc((size_t)n + 1);
    if (lws_hdr_copy(wsi, b, n + 1, t) < 0) {
        free(b);
        return NULL;
    }
    return b;
}

static void lower(char *s) {
    for (; *s; s++)
        if (*s >= 'A' && *s <= 'Z') *s = (char)(*s - 'A' + 'a');
}

static void custom_hdr_cb(const char *name, int nlen, void *opaque) {
    void **o = opaque;
    struct lws *wsi = o[0];
    cJSON *headers = o[1];
    char nm[128];
    if (nlen <= 0 || nlen >= (int)sizeof nm) return;
    memcpy(nm, name, (size_t)nlen);
    nm[nlen] = 0;
    int vlen = lws_hdr_custom_length(wsi, nm, nlen);
    if (vlen < 0) return;
    char *v = malloc((size_t)vlen + 1);
    if (lws_hdr_custom_copy(wsi, v, vlen + 1, nm, nlen) >= 0) {
        if (nlen && nm[nlen - 1] == ':') nm[nlen - 1] = 0;
        lower(nm);
        if (!cJSON_GetObjectItem(headers, nm)) cJSON_AddStringToObject(headers, nm, v);
    }
    free(v);
}

static gw_req *build_req(gw_http *h, conn *c, struct lws *wsi, const char *uri) {
    gw_req *r = calloc(1, sizeof *r);
    r->c = c;
    r->gw = h->gw;
    snprintf(r->method, sizeof r->method, "GET");
    for (size_t i = 0; i < sizeof METHODS / sizeof *METHODS; i++)
        if (lws_hdr_total_length(wsi, METHODS[i].tok) > 0) {
            snprintf(r->method, sizeof r->method, "%s", METHODS[i].m);
            break;
        }
    r->path = strdup(uri && *uri ? uri : "/");
    r->query = cJSON_CreateObject();
    char frag[2048];
    for (int i = 0; lws_hdr_copy_fragment(wsi, frag, sizeof frag, WSI_TOKEN_HTTP_URI_ARGS, i) > 0; i++) {
        char *eq = strchr(frag, '=');
        if (eq) *eq = 0;
        if (!cJSON_GetObjectItem(r->query, frag)) cJSON_AddStringToObject(r->query, frag, eq ? eq + 1 : "");
    }
    r->headers = cJSON_CreateObject();
    for (int t = 0; t < WSI_TOKEN_COUNT; t++) {
        bool is_method = false;
        for (size_t i = 0; i < sizeof METHODS / sizeof *METHODS; i++) is_method = is_method || (int)METHODS[i].tok == t;
        if (is_method || t == WSI_TOKEN_HTTP_URI_ARGS) continue;
        const unsigned char *name = lws_token_to_string((enum lws_token_indexes)t);
        if (!name || !*name || name[0] == ':') continue;
        char *v = hdr(wsi, (enum lws_token_indexes)t);
        if (!v) continue;
        char nm[64];
        snprintf(nm, sizeof nm, "%s", (const char *)name);
        size_t nl = strlen(nm);
        if (nl && nm[nl - 1] == ':') nm[nl - 1] = 0;
        lower(nm);
        if (!cJSON_GetObjectItem(r->headers, nm)) cJSON_AddStringToObject(r->headers, nm, v);
        free(v);
    }
    void *opaque[2] = {wsi, r->headers};
    lws_hdr_custom_name_foreach(wsi, custom_hdr_cb, opaque);
    return r;
}

static conn *new_conn(gw_http *h, struct lws *wsi) {
    conn *c = calloc(1, sizeof *c);
    c->h = h;
    c->wsi = wsi;
    c->refs = 1; /* the lws connection */
    return c;
}

static void conn_closed(conn *c) {
    gw_http *h = c->h;
    pthread_mutex_lock(&h->mu);
    c->closed = true;
    c->wsi = NULL;
    bool notify_sse = c->kind == C_SSE && c->on_close;
    bool notify_ws = c->kind == C_WS && c->ws;
    if (notify_sse || notify_ws) c->refs++; /* held by the event */
    pthread_mutex_unlock(&h->mu);
    if (notify_ws) post_ws(c, 2, NULL, 0);
    else if (notify_sse) post_ws(c, 3, NULL, 0);
    if (c->req) {
        req_free(c->req);
        c->req = NULL;
    }
    conn_unref(c);
}

static int write_http(struct lws *wsi, conn *c) {
    gw_http *h = c->h;
    pthread_mutex_lock(&h->mu);
    bool ready = c->resp_ready;
    pthread_mutex_unlock(&h->mu);
    if (!ready) return 0;
    if (!c->headers_sent) {
        unsigned char buf[LWS_PRE + 4096], *start = buf + LWS_PRE, *p = start, *end = buf + sizeof buf;
        bool streaming = c->kind == C_SSE;
        if (lws_add_http_common_headers(wsi, (unsigned int)c->status, c->ctype,
                                        streaming ? LWS_ILLEGAL_HTTP_CONTENT_LEN : (lws_filepos_t)c->rlen, &p, end))
            return 1;
        if (streaming) {
            if (lws_add_http_header_by_name(wsi, (const unsigned char *)"cache-control:", (const unsigned char *)"no-cache", 8, &p, end) ||
                lws_add_http_header_by_name(wsi, (const unsigned char *)"x-accel-buffering:", (const unsigned char *)"no", 2, &p, end))
                return 1;
        }
        if (c->close_after && lws_add_http_header_by_name(wsi, (const unsigned char *)"connection:", (const unsigned char *)"close", 5, &p, end)) return 1;
        const cJSON *hd;
        cJSON_ArrayForEach(hd, c->rheaders) {
            char nm[128];
            snprintf(nm, sizeof nm, "%s:", hd->string);
            if (lws_add_http_header_by_name(wsi, (const unsigned char *)nm, (const unsigned char *)hd->valuestring,
                                            (int)strlen(hd->valuestring), &p, end))
                return 1;
        }
        if (lws_finalize_write_http_header(wsi, start, &p, end)) return 1;
        c->headers_sent = true;
        if (streaming) {
            lws_set_timer_usecs(wsi, (lws_usec_t)c->heartbeat_s * LWS_USEC_PER_SEC);
        } else if (c->rlen) {
            lws_callback_on_writable(wsi);
            return 0;
        }
    }
    if (c->kind == C_SSE) {
        outmsg *m = dequeue(c);
        if (m) {
            int n = lws_write(wsi, (unsigned char *)m->buf + LWS_PRE, m->len, LWS_WRITE_HTTP);
            free(m->buf);
            free(m);
            if (n < 0) return -1;
            lws_callback_on_writable(wsi);
            return 0;
        }
        pthread_mutex_lock(&h->mu);
        bool close = c->want_close;
        pthread_mutex_unlock(&h->mu);
        if (close) lws_write(wsi, (unsigned char *)"", 0, LWS_WRITE_HTTP_FINAL);
        return close ? -1 : 0;
    }
    /* plain response body */
    if (c->roff < c->rlen) {
        size_t n = c->rlen - c->roff;
        if (n > CHUNK) n = CHUNK;
        unsigned char *buf = malloc(LWS_PRE + n);
        memcpy(buf + LWS_PRE, c->rbody + c->roff, n);
        bool last = c->roff + n == c->rlen;
        int w = lws_write(wsi, buf + LWS_PRE, n, last ? LWS_WRITE_HTTP_FINAL : LWS_WRITE_HTTP);
        free(buf);
        if (w < 0) return -1;
        c->roff += n;
        if (!last) {
            lws_callback_on_writable(wsi);
            return 0;
        }
    }
    c->done = true;
    if (lws_http_transaction_completed(wsi) || c->close_after) return -1;
    /* keep-alive: the conn object belongs to this transaction only */
    lws_set_wsi_user(wsi, NULL);
    conn_closed(c);
    return 0;
}

static int write_ws(struct lws *wsi, conn *c) {
    outmsg *m = dequeue(c);
    if (m) {
        int n = lws_write(wsi, (unsigned char *)m->buf + LWS_PRE, m->len, LWS_WRITE_TEXT);
        free(m->buf);
        free(m);
        if (n < 0) return -1;
        lws_callback_on_writable(wsi);
        return 0;
    }
    pthread_mutex_lock(&c->h->mu);
    bool close = c->want_close;
    int code = c->close_code;
    char reason[64];
    snprintf(reason, sizeof reason, "%s", c->close_reason);
    pthread_mutex_unlock(&c->h->mu);
    if (close) {
        lws_close_reason(wsi, (enum lws_close_status)code, (unsigned char *)reason, strlen(reason));
        return -1;
    }
    return 0;
}

static int callback(struct lws *wsi, enum lws_callback_reasons reason, void *user, void *in, size_t len) {
    struct lws_context *ctx = lws_get_context(wsi);
    gw_http *h = ctx ? lws_context_user(ctx) : NULL;
    conn *c = lws_wsi_user(wsi);
    switch (reason) {
    case LWS_CALLBACK_EVENT_WAIT_CANCELLED: {
        if (!h) break;
        pthread_mutex_lock(&h->mu);
        conn *p = h->pending;
        h->pending = NULL;
        for (conn *q = p; q; q = q->next_pending) {
            q->pending = false;
            if (!q->closed && q->wsi) lws_callback_on_writable(q->wsi);
        }
        pthread_mutex_unlock(&h->mu);
        break;
    }
    case LWS_CALLBACK_HTTP_CONFIRM_UPGRADE: {
        char *uri = hdr(wsi, WSI_TOKEN_GET_URI);
        c = new_conn(h, wsi);
        gw_req *r = build_req(h, c, wsi, uri);
        free(uri);
        accept_call a = {.req = r};
        gw_loop_call(h->gw->loop, do_accept, &a);
        req_free(r);
        if (a.status) {
            free(c);
            char body[160];
            int n = snprintf(body, sizeof body,
                             "{\"type\":\"about:blank\",\"title\":\"upgrade refused\",\"status\":%d,\"code\":\"%s\"}",
                             a.status, a.status == 401   ? "unauthorized"
                             : a.status == 403 ? "forbidden"
                             : a.status == 503 ? "connector_unavailable"
                                               : "not_found");
            /* an explicit HTTP/1.1 status line: lws would answer 1.0 at this stage */
            const char *phrase = a.status == 401 ? "Unauthorized" : a.status == 403 ? "Forbidden"
                                 : a.status == 503 ? "Service Unavailable" : "Not Found";
            unsigned char buf[LWS_PRE + 768];
            int hn = snprintf((char *)buf + LWS_PRE, sizeof buf - LWS_PRE,
                              "HTTP/1.1 %d %s\r\ncontent-type: application/problem+json\r\ncontent-length: %d\r\n"
                              "connection: close\r\n\r\n%s",
                              a.status, phrase, n, body);
            lws_write(wsi, buf + LWS_PRE, (size_t)hn, LWS_WRITE_HTTP_HEADERS);
            return 1;
        }
        c->kind = C_WS;
        c->ws = a.handler;
        c->ws_ctx = a.ctx;
        c->qmax = 1000;
        lws_set_wsi_user(wsi, c);
        return 0;
    }
    case LWS_CALLBACK_ESTABLISHED:
        if (c) post_ws(c, 0, NULL, 0);
        break;
    case LWS_CALLBACK_RECEIVE:
        if (!c) break;
        gw_sb_addn(&c->frag, in, len);
        if (c->frag.len > MAX_WS_MESSAGE) return -1;
        if (lws_is_final_fragment(wsi) && !lws_remaining_packet_payload(wsi)) {
            post_ws(c, 1, c->frag.buf ? c->frag.buf : "", c->frag.len);
            gw_sb_free(&c->frag);
        }
        break;
    case LWS_CALLBACK_SERVER_WRITEABLE:
        if (c) return write_ws(wsi, c);
        break;
    case LWS_CALLBACK_CLOSED:
        if (c) {
            lws_set_wsi_user(wsi, NULL);
            conn_closed(c);
        }
        break;
    case LWS_CALLBACK_HTTP: {
        c = new_conn(h, wsi);
        lws_set_wsi_user(wsi, c);
        c->req = build_req(h, c, wsi, in);
        const char *m = c->req->method;
        const char *cl = gw_req_header(c->req, "content-length");
        bool chunked = gw_str_eq(gw_req_header(c->req, "transfer-encoding"), "chunked");
        bool may_body = !strcmp(m, "POST") || !strcmp(m, "PUT") || !strcmp(m, "PATCH");
        bool has_body = may_body && ((cl && atol(cl) > 0) || chunked);
        c->close_after = may_body && !cl && !chunked; /* lws takes what follows for a body */
        if (cl && atol(cl) > (long)MAX_BODY) {
            lws_return_http_status(wsi, 413, NULL);
            return -1;
        }
        if (!has_body) {
            gw_req *r = c->req;
            c->req = NULL;
            pthread_mutex_lock(&h->mu);
            c->refs++; /* the request */
            pthread_mutex_unlock(&h->mu);
            gw_loop_post(h->gw->loop, dispatch, r);
        }
        return 0;
    }
    case LWS_CALLBACK_HTTP_BODY:
        if (c && c->req) {
            gw_sb_addn(&c->req->body, in, len);
            if (c->req->body.len > MAX_BODY) return -1;
        }
        break;
    case LWS_CALLBACK_HTTP_BODY_COMPLETION:
        if (c && c->req) {
            gw_req *r = c->req;
            c->req = NULL;
            pthread_mutex_lock(&h->mu);
            c->refs++;
            pthread_mutex_unlock(&h->mu);
            gw_loop_post(h->gw->loop, dispatch, r);
        }
        return 0;
    case LWS_CALLBACK_HTTP_WRITEABLE:
        if (c) return write_http(wsi, c);
        break;
    case LWS_CALLBACK_TIMER:
        if (c && c->kind == C_SSE && !c->closed) {
            enqueue(c, ": keep-alive\n\n", 14, Q_DROP_OLDEST);
            lws_set_timer_usecs(wsi, (lws_usec_t)c->heartbeat_s * LWS_USEC_PER_SEC);
        }
        break;
    case LWS_CALLBACK_CLOSED_HTTP:
        if (c) {
            lws_set_wsi_user(wsi, NULL);
            conn_closed(c);
        }
        break;
    default:
        break;
    }
    (void)user;
    return 0;
}

static const struct lws_protocols PROTOCOLS[] = {
    {"gw", callback, 0, 65536, 0, NULL, 0},
    LWS_PROTOCOL_LIST_TERM,
};

static void *run(void *arg) {
    gw_http *h = arg;
    while (!h->stop) lws_service(h->ctx, 0);
    return NULL;
}

static void lws_log(int level, const char *line) {
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) n--;
    if (level & LLL_ERR) GW_ERROR("http: %.*s", (int)n, line);
    else if (level & LLL_WARN) GW_WARN("http: %.*s", (int)n, line);
}

gw_http *gw_http_start(gw_gateway *gw, const char *host, int port, gw_http_handler handler, gw_ws_router ws,
                       gw_err *err) {
    gw_http *h = calloc(1, sizeof *h);
    h->gw = gw;
    h->handler = handler;
    h->ws_router = ws;
    pthread_mutex_init(&h->mu, NULL);
    lws_set_log_level(LLL_ERR | LLL_WARN, lws_log);
    struct lws_context_creation_info info;
    memset(&info, 0, sizeof info);
    info.port = port;
    info.iface = host && *host && strcmp(host, "0.0.0.0") ? host : NULL;
    info.protocols = PROTOCOLS;
    info.user = h;
    info.options = LWS_SERVER_OPTION_DISABLE_IPV6 * 0 | LWS_SERVER_OPTION_VALIDATE_UTF8;
    info.timeout_secs = 30;
    info.ka_time = 0;
    h->ctx = lws_create_context(&info);
    if (!h->ctx) {
        pthread_mutex_destroy(&h->mu);
        free(h);
        gw_fail(err, "invalid_config", 422, "cannot listen on %s:%d", host ? host : "0.0.0.0", port);
        return NULL;
    }
    pthread_create(&h->thread, NULL, run, h);
    pthread_setname_np(h->thread, "gw-http");
    return h;
}

void gw_http_stop(gw_http *h) {
    if (!h) return;
    h->stop = true;
    lws_cancel_service(h->ctx);
    pthread_join(h->thread, NULL);
    lws_context_destroy(h->ctx);
    pthread_mutex_destroy(&h->mu);
    free(h);
}
