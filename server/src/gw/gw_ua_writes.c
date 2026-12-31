/* Client writes to tag variables: from the server thread to the gateway thread, with the session's user. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "gw_ua.h"
#include "gw_uaconv.h"
#include "gw_util.h"
#include "gw_write_guard.h"

typedef struct {
    gw_gateway *gw;
    char *name;
    cJSON *value;
    gw_quality quality;
    int64_t source_ts;
    char *user; /* NULL: anonymous */
} client_write;

static void apply_client_write(void *arg) {
    client_write *w = arg;
    gw_tag *tag = gw_tags_find(w->gw->tags, w->name);
    if (tag) {
        cJSON *v = w->value;
        if (tag->dt.scalar == GW_DT_JSON) { /* json tags hold JSON text on the server */
            cJSON *parsed = cJSON_IsString(v) ? cJSON_Parse(v->valuestring) : NULL;
            if (parsed) {
                cJSON_Delete(v);
                v = parsed;
            }
        }
        gw_value rec;
        gw_value_init(&rec, v, w->quality);
        rec.source_ts = w->source_ts;
        rec.origin = strdup(GW_ORIGIN_OPCUA_CLIENT);
        /* the gateway's own session: a write that came through the "local" connector */
        if (w->user && gw_str_eq(w->user, w->gw->local_user)) rec.by = gw_writes_local_take(w->gw, w->name);
        if (!rec.by) gw_value_set_by(&rec, "opcua", w->user ? w->user : "anonymous");
        gw_err err = {0};
        if (!gw_tags_write(w->gw->tags, w->name, &rec, &err))
            GW_WARN("OPC UA client wrote incompatible value to %s: %s", w->name, err.message);
        gw_err_clear(&err);
        gw_value_clear(&rec);
    } else {
        cJSON_Delete(w->value);
    }
    free(w->name);
    free(w->user);
    free(w);
}

static bool is_admin_session(const UA_NodeId *sessionId) {
    /* open62541's internal admin session: GUID ns0 with data1 = 1 */
    return !sessionId || (sessionId->namespaceIndex == 0 && sessionId->identifierType == UA_NODEIDTYPE_GUID &&
                          sessionId->identifier.guid.data1 == 1 && sessionId->identifier.guid.data2 == 0);
}

static char *user_of(UA_Server *server, const UA_NodeId *sessionId) {
    UA_String s = UA_STRING_NULL; /* borrowed */
    if (UA_Server_getSessionAttribute_scalar(server, sessionId, UA_QUALIFIEDNAME(0, "clientUserId"),
                                             &UA_TYPES[UA_TYPES_STRING], &s) != UA_STATUSCODE_GOOD || !s.length)
        return NULL;
    return gw_bytes_str((const char *)s.data, s.length);
}

static _Thread_local const UA_NodeId *acting;

void gw_ua_act_as(const UA_NodeId *sessionId) { acting = sessionId; }

void gw_ua_on_client_write(UA_Server *server, const UA_NodeId *sessionId, void *sessionContext,
                            const UA_NodeId *nodeId, void *nodeContext, const UA_NumericRange *range,
                            const UA_DataValue *data) {
    gw_gateway *gw = nodeContext ? gw_ua_gateway(nodeContext) : NULL;
    if (acting && is_admin_session(sessionId)) sessionId = acting;
    if (is_admin_session(sessionId) || !gw || nodeId->identifierType != UA_NODEIDTYPE_STRING) return;
    if (!data->hasValue || !data->value.type) return;
    client_write *w = calloc(1, sizeof *w);
    w->gw = gw;
    w->user = user_of(server, sessionId);
    w->name = gw_bytes_str((const char *)nodeId->identifier.string.data, nodeId->identifier.string.length);
    w->value = gw_ua_jsonable(&data->value);
    w->quality = gw_ua_quality(data->hasStatus ? data->status : UA_STATUSCODE_GOOD);
    w->source_ts = data->hasSourceTimestamp ? gw_ua_ms(data->sourceTimestamp)
                   : data->hasServerTimestamp ? gw_ua_ms(data->serverTimestamp)
                                               : 0;
    gw_loop_post(gw->loop, apply_client_write, w);
}
