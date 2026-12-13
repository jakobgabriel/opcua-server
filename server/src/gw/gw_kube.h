/* A small Kubernetes API client for runtime features (the edge registry's deployments).
 * Requests run one after another on the client's own thread with libcurl; results are
 * handed to the gateway thread. The gateway thread never waits for the cluster.
 * Responses are untrusted: bodies are capped and only parsed as JSON. */
#ifndef GW_KUBE_H
#define GW_KUBE_H

#include <cJSON.h>
#include <stdbool.h>

#include "gw.h"

#define GW_KUBE_MAX_BODY (16 * 1024 * 1024)

typedef struct gw_kube gw_kube;

/* status: the HTTP status, or 0 on a transport error (error set). body: the parsed
 * response (owned by the callee, may be NULL). Runs on the gateway thread; never after
 * gw_kube_stop. */
typedef void (*gw_kube_done)(gw_gateway *gw, void *ctx, long status, cJSON *body, const char *error);

/* cfg: hub.fleet.kubernetes (api_url, token_file, ca_file, timeout_ms). Defaults are the
 * in-cluster service account. */
gw_kube *gw_kube_start(gw_gateway *gw, const cJSON *cfg, gw_err *err);
/* Gateway thread. path starts with "/api" or "/apis"; body may be NULL. free_ctx (may be
 * NULL) frees ctx when fn will never run: the client stopped before the answer arrived. */
void gw_kube_request(gw_kube *k, const char *method, const char *path, const char *content_type, const char *body,
                     gw_kube_done fn, void *ctx, void (*free_ctx)(void *));
const char *gw_kube_namespace(const gw_kube *k);
const char *gw_kube_url(const gw_kube *k);
void gw_kube_stop(gw_kube *k); /* gateway thread: drops queued requests, joins the thread */
void gw_kube_free(gw_kube *k);

/* The namespace of the service account, or NULL. */
char *gw_kube_sa_namespace(void);

#endif
