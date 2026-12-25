/* HTTP/WebSocket server (libwebsockets) on its own thread. Requests are handed
 * to the gateway thread, which answers them (possibly later) with gw_http_respond*.
 * SSE streams and WebSocket connections queue outgoing messages (bounded) and
 * wake the HTTP thread. */
#ifndef GW_HTTP_H
#define GW_HTTP_H

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>

#include "gw.h"

typedef struct gw_req gw_req;
typedef struct gw_stream gw_stream; /* SSE */
typedef struct gw_wsconn gw_wsconn; /* server-side WebSocket */

/* Called on the gateway thread for every complete HTTP request. */
typedef void (*gw_http_handler)(gw_gateway *gw, gw_req *req);

/* WebSocket endpoints. accept runs on the gateway thread during the upgrade (the
 * HTTP thread waits): return 0 to accept, or an HTTP status (401, 404, ...) to
 * refuse; *ctx_out becomes the connection's ctx. */
typedef struct {
    int (*accept)(gw_gateway *gw, gw_req *req, void **ctx_out);
    void (*open)(gw_gateway *gw, gw_wsconn *c, void *ctx);
    void (*message)(gw_gateway *gw, gw_wsconn *c, void *ctx, const char *text, size_t len);
    void (*closed)(gw_gateway *gw, gw_wsconn *c, void *ctx); /* release ctx here; c is invalid after */
} gw_ws_handler;
/* Choose the WebSocket handler for a path (gateway thread). NULL refuses with 404. */
typedef const gw_ws_handler *(*gw_ws_router)(gw_gateway *gw, const char *path);

gw_http *gw_http_start(gw_gateway *gw, const char *host, int port, gw_http_handler handler, gw_ws_router ws,
                       gw_err *err);
void gw_http_stop(gw_http *h);

/* ---- requests (gateway thread) */
const char *gw_req_method(const gw_req *r);   /* "GET", "POST", ... */
const char *gw_req_path(const gw_req *r);     /* decoded path, without query */
const char *gw_req_query(const gw_req *r, const char *key); /* first value or NULL */
const char *gw_req_header(const gw_req *r, const char *lname); /* lowercase name */
const cJSON *gw_req_headers(const gw_req *r); /* object, lowercase names */
const char *gw_req_body(const gw_req *r, size_t *len);
cJSON *gw_req_json(gw_req *r, gw_err *err); /* parsed body (owned by the request) */
void gw_req_set_auth(gw_req *r, int role, const char *token); /* token: its name, borrowed from the config */
int gw_req_role(const gw_req *r);
const char *gw_req_token(const gw_req *r);           /* "anonymous" without a token */

void gw_http_respond(gw_req *r, int status, const char *content_type, char *body /* owned */, size_t len);
void gw_http_respond_json(gw_req *r, int status, cJSON *doc /* owned, NULL = no body */);
void gw_http_respond_err(gw_req *r, gw_err *err); /* problem+json; clears err */
void gw_http_add_header(gw_req *r, const char *name, const char *value); /* before responding */

/* ---- SSE: turn the request into an event stream (200 text/event-stream). */
gw_stream *gw_http_stream(gw_req *r, int heartbeat_s, size_t max_queue, void (*on_close)(void *ctx), void *ctx);
bool gw_stream_send(gw_stream *s, const char *event, const char *data); /* any thread; false: closed or dropped */
void gw_stream_close(gw_stream *s);  /* release the handle (gateway thread); on_close is not called afterwards */

/* ---- WebSocket connections (any thread) */
/* Queue a text message; false when the queue is full (message dropped) or closed. */
bool gw_ws_send(gw_wsconn *c, const char *text, size_t len);
/* Queue a message that may be evicted later: when the queue is full the oldest
 * lossy message is dropped. -1 closed, 0 full of non-lossy messages (dropped),
 * 1 queued, 2 queued after evicting one. */
int gw_ws_send_lossy(gw_wsconn *c, const char *text, size_t len);
void gw_ws_set_max_queue(gw_wsconn *c, size_t n); /* default 1000 */
size_t gw_ws_queued(gw_wsconn *c);
void gw_ws_close(gw_wsconn *c, int code, const char *reason);

#endif
