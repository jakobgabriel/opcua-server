/* Which OPC UA sessions may write variables and call methods (auth.writes, auth.writes_need_encryption
 * and write_tags of a user). The rights of a session are worked out once, when it is activated. */
#ifndef SRV_WRITE_RIGHTS_H
#define SRV_WRITE_RIGHTS_H

#include <open62541/server.h>
#include <stdbool.h>

#include "srv_config.h"

/* auth must outlive the server: names and patterns are borrowed. */
void srv_write_rights_init(const SrvAuth *auth);
void srv_write_rights_clear(void);

/* A session was activated (again) as this user over this endpoint, or closed. */
void srv_write_rights_activated(const UA_NodeId *session, const UA_ExtensionObject *user_token,
                                const UA_EndpointDescription *endpoint);
void srv_write_rights_closed(const UA_NodeId *session);

/* Whether the session may write (or call) this node; hub_ns: the node is a tag or method of the gateway. */
bool srv_write_rights_allow(const UA_NodeId *session, const UA_NodeId *node, bool hub_ns);
/* A check for all sessions but the hub's, e.g. while writes to devices are frozen: true refuses the
 * write. Called on the server thread; NULL takes it away. */
void srv_write_rights_refuse_by(bool (*refused)(void *ctx, const UA_NodeId *node), void *ctx);
bool srv_write_rights_refused(const UA_NodeId *node);

#endif
