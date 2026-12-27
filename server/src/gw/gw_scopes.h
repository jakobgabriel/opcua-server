/* What an API token with "scopes" may write: connectors and tags by pattern. */
#ifndef GW_SCOPES_H
#define GW_SCOPES_H

#include "gw_conns.h"

/* Checks the scopes of a token entry (they may come from a tokens file, past the schema); NULL or
 * the reason why they are not valid. */
const char *gw_scopes_invalid(const cJSON *scopes);
/* Whether the token may write the tag. */
bool gw_scope_tag_ok(gw_gateway *gw, const char *token, const char *tag, gw_err *err);
/* Whether whoever made the write or call may make it on this connector: directly, or with a value
 * that reached it through a route or bridge (op->via). */
bool gw_scope_op_ok(gw_gateway *gw, const char *conn_id, const gw_op *op, gw_err *err);
/* The same for a second person who confirms or rejects somebody else's write. */
bool gw_scope_second_ok(gw_gateway *gw, const char *conn_id, const gw_op *op, const char *token, gw_err *err);

#endif
