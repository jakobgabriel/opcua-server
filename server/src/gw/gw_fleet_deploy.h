/* Kubernetes objects of a deployed edge and their state, without I/O: the registry
 * (gw_fleet.c) applies what these functions render and reads what the API returns.
 * gw_fleet_kube_states parses untrusted API responses (fuzzed). */
#ifndef GW_FLEET_DEPLOY_H
#define GW_FLEET_DEPLOY_H

#include <cJSON.h>
#include <stdbool.h>

#include "gw_util.h"

#define GW_KUBE_LABEL_NAME "app.kubernetes.io/name"
#define GW_KUBE_LABEL_MANAGED "app.kubernetes.io/managed-by"
#define GW_KUBE_LABEL_FLEET "opcua-server.io/fleet"
#define GW_KUBE_LABEL_EDGE "opcua-server.io/edge"
#define GW_KUBE_ANN_EDGE_ID "opcua-server.io/edge-id"
#define GW_KUBE_ANN_HASH "opcua-server.io/config-hash"
#define GW_KUBE_MANAGER "opcua-server-fleet"
#define GW_KUBE_APP "opcua-edge"

/* opcua-edge-<id> as a DNS-1123 label (at most 63): lowercased, other characters as '-';
 * a hash suffix when that changed the id or it is too long, so names stay unique. */
char *gw_fleet_kube_name(const char *edge_id);
/* The fleet's label value: 12 hex digits of SHA-256 of the registry's public key. */
char *gw_fleet_kube_fleet_id(const char *public_key);
/* labelSelector (URL-encoded) for every object of the fleet. */
char *gw_fleet_kube_selector(const char *fleet_id);

typedef struct {
    const char *edge_id;
    const cJSON *entry;      /* the registry entry (deploy, connector, points, ...) */
    const cJSON *kcfg;       /* hub.fleet.kubernetes */
    const char *ns;          /* namespace */
    const char *public_key;  /* the registry's */
    const char *host_id;     /* Sparkplug primary host, may be NULL */
    const char *broker_url;  /* for the edges */
    const char *fleet_id;
} gw_fleet_kube_in;

/* The edge's objects in apply order (PersistentVolumeClaim, ConfigMap, Deployment), or NULL
 * with *why. *hash: a digest of all of them (16 hex), to see whether they changed. */
cJSON *gw_fleet_kube_manifests(const gw_fleet_kube_in *in, char **hash, char **why);
/* The bootstrap file (config.json of the ConfigMap) as text. */
char *gw_fleet_kube_bootstrap(const gw_fleet_kube_in *in);
/* Names of ${secret:<name>} references anywhere in doc, in order of appearance, once each. */
void gw_fleet_secret_names(const cJSON *doc, gw_strv *out);

/* From a DeploymentList and a PodList: {edge id: {state, reason, message, ready, restarts, pod}}
 * with state progressing, running or failed. Objects without the edge-id annotation are skipped. */
cJSON *gw_fleet_kube_states(const cJSON *deployments, const cJSON *pods);
/* The message of a Kubernetes Status object (an error response), or NULL. */
const char *gw_fleet_kube_message(const cJSON *status);

#endif
