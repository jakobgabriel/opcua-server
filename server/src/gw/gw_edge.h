/* Edge mode (spec edge-runtime): one PLC per container, configured by the
 * central registry over the broker.
 *
 * hub.edge (the bootstrap) names the edge, its broker, the central part's
 * public key and the secrets. The edge config arrives signed and retained on
 * uns/$edge/<id>/config, is checked (edge id, a newer version, the Ed25519
 * signature, the schema, the connector config, no secret values), written to
 * hub.edge.config_file and applied as four objects of origin "edge":
 *
 *   connector plc      the PLC (kind and config from the edge config; ${secret:x} resolved)
 *   bridge    points   <kind>-to-opcua: the points as local tags below <device_id>/
 *   connector uns      sparkplug, role edge, group from the config, node = edge id
 *   bridge    publish  opcua-to-sparkplug: the tags as one Sparkplug device
 *
 * The edge reports {state, applied, errors, ...} retained on
 * uns/$edge/<id>/status, which is also its last will (state "offline"). */
#ifndef GW_EDGE_H
#define GW_EDGE_H

#include <cJSON.h>
#include <stdbool.h>

#include "gw.h"

#define GW_EDGE_TOPIC_PREFIX "uns/$edge/"
#define GW_EDGE_MAX_MESSAGE (16 * 1024 * 1024)

/* Gateway thread. Starts edge mode when hub.edge is set; false on an invalid bootstrap. */
bool gw_edge_start(gw_gateway *gw, gw_err *err);
void gw_edge_shutdown(gw_gateway *gw); /* gateway thread, before the connectors stop */
void gw_edge_free(gw_gateway *gw);     /* after the gateway loop has stopped */
cJSON *gw_edge_status(gw_gateway *gw); /* NULL when not in edge mode */

/* The checks an edge runs before it applies a config, without the edge's secrets
 * and broker (the central registry runs them before it publishes). Array of messages. */
cJSON *gw_edge_check_config(gw_gateway *gw, const cJSON *doc);

/* ---- shared with the registry and the fuzzer (no gateway state): gw_edge_msg.c */

/* Parse and check a config message: {"config": "<JSON text>", "signature": "ed25519:..."}.
 * Returns the config document when the signature verifies with pub and the
 * document is an object naming edge_id with an integer version; else NULL with why. */
cJSON *gw_edge_open_envelope(const char *payload, size_t len, const char *pub, const char *edge_id, char **why);
/* The message for a config document (signed with priv); NULL when priv is not a key. */
char *gw_edge_seal(const cJSON *config, const char *priv);
/* Resolve ${secret:name} in every string of doc (in place). Unknown names are listed in missing. */
void gw_edge_resolve_secrets(cJSON *doc, const cJSON *secrets, gw_strv *missing);
/* Whether s is exactly one reference, as a secret field must be. */
bool gw_edge_is_reference(const char *s);
/* The topics of an edge. */
char *gw_edge_topic(const char *edge_id, const char *leaf); /* uns/$edge/<id>/<leaf> */
/* Whether s may be an edge id (also a Sparkplug id and a topic level). */
bool gw_edge_valid_id(const char *s);
/* The source bridge type for a connector kind, or NULL. */
const char *gw_edge_bridge_type(const char *kind);

#endif
