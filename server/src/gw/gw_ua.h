/* Projection of the tag registry into namespace urn:opcua-server:hub of the
 * in-process server, gateway-implemented methods, events and history. */
#ifndef GW_UA_H
#define GW_UA_H

#include "gw.h"

gw_ua *gw_ua_new(gw_gateway *gw);           /* before server startup */
void gw_ua_start(gw_ua *ua);                /* gateway thread, after startup: root folder, flush timer */
void gw_ua_stop(gw_ua *ua);
void gw_ua_free(gw_ua *ua);
void gw_ua_flush(gw_ua *ua);                /* write pending values now */

/* ---- history (requires historizing.enabled) */
bool gw_ua_history_read(gw_ua *ua, const gw_tag *tag, int64_t start, int64_t end, int limit, cJSON **out, gw_err *err);
bool gw_ua_history_insert(gw_ua *ua, const gw_tag *tag, const gw_value *recs, size_t n, gw_err *err);

/* ---- gateway methods (async OPC UA methods implemented on the gateway thread) */
typedef struct gw_call gw_call;
typedef void (*gw_method_fn)(void *ctx, gw_call *call, const cJSON *inputs /* array, by input arg */);

typedef struct {
    const char *folder;     /* tag folder path, "" = Objects/Hub */
    const char *name;
    const char *description;
    const char *owner;      /* e.g. "bridge:x"; used to remove a bridge's methods */
    const cJSON *inputs;    /* [[name, datatype], ...] using tag datatypes; may be NULL */
    const cJSON *outputs;
    gw_method_fn fn;
    void *ctx;
} gw_method_def;

bool gw_ua_add_method(gw_ua *ua, const gw_method_def *def, gw_err *err);
void gw_ua_remove_method(gw_ua *ua, const char *folder, const char *name);
void gw_ua_remove_methods_of(gw_ua *ua, const char *owner);
/* Implement an existing method node (e.g. one loaded from a NodeSet2 file) on
 * the gateway thread: calls go to fn until gw_ua_unbind_method(key), which
 * leaves the node in place. Outputs are coerced to out_types. */
bool gw_ua_bind_method(gw_ua *ua, const UA_NodeId *node, const char *key, int noutputs, const gw_datatype *out_types,
                       gw_method_fn fn, void *ctx, gw_err *err);
void gw_ua_unbind_method(gw_ua *ua, const char *key);
/* Complete a call: status Good with outputs (array matching the outputs), or a bad status. */
void gw_call_done(gw_ua *ua, gw_call *call, UA_StatusCode status, const cJSON *outputs);
const char *gw_call_session_user(const gw_call *call);

UA_NodeId gw_ua_folder_id(gw_ua *ua, const char *path); /* s=folder:<path> */

/* Read-only properties (HasProperty) of the folder at path, NodeIds s=folder:<path>#<name>.
 * props: {name: value} where value is a string, a boolean, a number (Int64), null, or
 * {"type": "String"|"Boolean"|"Int64"|"Double"|"DateTime", "value": ...} (DateTime: ms since the
 * epoch; null: no value). They are shown while the folder exists (it comes and goes with its tags)
 * and come back with it; changed values are written, others left alone. props NULL removes them. */
void gw_ua_set_folder_props(gw_ua *ua, const char *path, const cJSON *props);
UA_NodeId gw_ua_tag_id(gw_ua *ua, const char *name);    /* s=<name> */

/* gw_ua_writes.c: the onWrite callback of the tag variables (server thread; nodeContext: the gw_ua) */
void gw_ua_on_client_write(UA_Server *server, const UA_NodeId *sessionId, void *sessionContext,
                           const UA_NodeId *nodeId, void *nodeContext, const UA_NumericRange *range,
                           const UA_DataValue *data);
/* Until NULL, the writes this thread makes with UA_Server_write count as writes of the client with this
 * session, e.g. while the server runs a script for it. The caller has checked its rights. */
void gw_ua_act_as(const UA_NodeId *sessionId);
gw_gateway *gw_ua_gateway(const gw_ua *ua);

#endif
