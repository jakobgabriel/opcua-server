#define _GNU_SOURCE
#include "gw_audit_events.h"

#include <open62541/server.h>
#include <stdlib.h>
#include <string.h>

#include "gw_core.h"
#include "gw_uaconv.h"

#define PER_SECOND 50 /* an event is built from some 20 nodes */
#define MAX_VALUE 1024 /* bytes of JSON */

static void set(UA_Server *s, UA_NodeId ev, const char *prop, const void *v, int type) {
    UA_StatusCode rc = UA_Server_writeObjectProperty_scalar(s, ev, UA_QUALIFIEDNAME(0, (char *)prop), v, &UA_TYPES[type]);
    if (rc != UA_STATUSCODE_GOOD) GW_DEBUG("audit event: %s: %s", prop, UA_StatusCode_name(rc));
}

static void set_str(UA_Server *s, UA_NodeId ev, const char *prop, const char *v) {
    UA_String u = UA_STRING((char *)(v ? v : ""));
    set(s, ev, prop, &u, UA_TYPES_STRING);
}

/* Numbers and booleans as such, everything else as JSON text; what is long is left out. */
static void set_value(UA_Server *s, UA_NodeId ev, const char *prop, const cJSON *v) {
    if (!v || cJSON_IsNull(v)) return;
    UA_Variant x;
    UA_Variant_init(&x);
    UA_Boolean b = cJSON_IsTrue(v);
    UA_Double d = v->valuedouble;
    char *text = cJSON_IsString(v) ? strdup(v->valuestring) : gw_json_print(v);
    UA_String u = UA_STRING(text);
    if (cJSON_IsBool(v)) UA_Variant_setScalar(&x, &b, &UA_TYPES[UA_TYPES_BOOLEAN]);
    else if (cJSON_IsNumber(v)) UA_Variant_setScalar(&x, &d, &UA_TYPES[UA_TYPES_DOUBLE]);
    else if (u.length <= MAX_VALUE) UA_Variant_setScalar(&x, &u, &UA_TYPES[UA_TYPES_STRING]);
    if (x.type) UA_Server_writeObjectProperty(s, ev, UA_QUALIFIEDNAME(0, (char *)prop), x);
    free(text);
}

static bool room(gw_gateway *gw) {
    int64_t now = gw_mono_ms();
    if (now - gw->audit_events.window >= 1000) {
        if (gw->audit_events.n > PER_SECOND)
            GW_WARN("audit: %d more records were not sent as OPC UA events", gw->audit_events.n - PER_SECOND);
        gw->audit_events.window = now;
        gw->audit_events.n = 0;
    }
    return ++gw->audit_events.n <= PER_SECOND;
}

void gw_audit_event(gw_gateway *gw, const gw_audit_rec *r) {
    if (!gw->server || !room(gw)) return;
    UA_Server *s = gw->server;
    bool write = !strcmp(r->op, "write"), good = gw_audit_good(r->result);
    UA_NodeId ev;
    UA_StatusCode rc = UA_Server_createEvent(
        s, UA_NODEID_NUMERIC(0, write ? UA_NS0ID_AUDITWRITEUPDATEEVENTTYPE : UA_NS0ID_AUDITEVENTTYPE), &ev);
    if (rc != UA_STATUSCODE_GOOD) {
        GW_WARN("audit: no OPC UA event: %s", UA_StatusCode_name(rc));
        return;
    }
    UA_DateTime now = UA_DateTime_now();
    UA_UInt16 severity = good ? 100 : 500;
    UA_Boolean status = good;
    set(s, ev, "Time", &now, UA_TYPES_DATETIME);
    set(s, ev, "Severity", &severity, UA_TYPES_UINT16);
    set(s, ev, "ActionTimeStamp", &now, UA_TYPES_DATETIME);
    set(s, ev, "Status", &status, UA_TYPES_BOOLEAN);
    set(s, ev, "ServerId", &UA_Server_getConfig(s)->applicationDescription.applicationUri, UA_TYPES_STRING);
    set_str(s, ev, "ClientUserId", r->by);
    set_str(s, ev, "ClientAuditEntryId", r->hold_id);

    char *source = r->address ? gw_printf("%s:%s", r->connector ? r->connector : "", r->address) : strdup(r->op);
    set_str(s, ev, "SourceName", source);
    char *message = gw_printf("%s %s: %s%s%s%s%s%s%s", r->op, source, r->result, r->via ? " via " : "", r->via ? r->via : "",
                              r->confirmed_by ? ", confirmed by " : "", r->confirmed_by ? r->confirmed_by : "",
                              r->message ? ": " : "", r->message ? r->message : "");
    UA_LocalizedText m = UA_LOCALIZEDTEXT("", message);
    set(s, ev, "Message", &m, UA_TYPES_LOCALIZEDTEXT);
    if (write) {
        UA_UInt32 attribute = UA_ATTRIBUTEID_VALUE;
        set(s, ev, "AttributeId", &attribute, UA_TYPES_UINT32);
        set_value(s, ev, "NewValue", r->value);
        set_value(s, ev, "OldValue", r->previous);
    }
    free(source);
    free(message);
    rc = UA_Server_triggerEvent(s, ev, UA_NODEID_NUMERIC(0, UA_NS0ID_SERVER), NULL, true);
    if (rc != UA_STATUSCODE_GOOD) {
        GW_WARN("audit: no OPC UA event: %s", UA_StatusCode_name(rc));
        UA_Server_deleteNode(s, ev, true);
    }
}
