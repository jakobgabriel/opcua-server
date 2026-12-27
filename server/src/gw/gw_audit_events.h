/* The write audit as OPC UA events of the Server object (hub.audit.opcua_events):
 * AuditWriteUpdateEventType for writes, AuditEventType for the rest. */
#ifndef GW_AUDIT_EVENTS_H
#define GW_AUDIT_EVENTS_H

#include "gw.h"
#include "gw_audit.h"

/* Gateway thread. At most 50 per second; what is left out is logged as a number. */
void gw_audit_event(gw_gateway *gw, const gw_audit_rec *r);

#endif
