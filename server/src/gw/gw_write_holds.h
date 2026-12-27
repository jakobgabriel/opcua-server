/* Four-eyes writes: a write to an address whose limit says four_eyes waits here until a second
 * token confirms it. In memory only, bounded, and never for longer than the policy says. The write
 * guard (gw_write_guard.c) decides what has to wait; a confirmed write passes it once more.
 * Gateway thread. */
#ifndef GW_WRITE_HOLDS_H
#define GW_WRITE_HOLDS_H

#include "gw_conns.h"

/* Keep a copy of the write. Returns what the API shows of it ({hold_id, expires_at, ...}), NULL
 * with err when too many are waiting. */
cJSON *gw_wholds_add(gw_gateway *gw, const char *conn_id, const gw_op *op, double within_s, gw_err *err);
cJSON *gw_wholds_list(gw_gateway *gw); /* oldest first */
size_t gw_wholds_count(gw_gateway *gw);

/* Write it, on behalf of who asked for it. `token` has to be another one, whose scopes include the
 * connector; otherwise it goes on waiting. false: err is set and done is not called. */
bool gw_wholds_confirm(gw_gateway *gw, const char *hold_id, const char *token, gw_op_done done, void *ctx, gw_err *err);
/* Drop it; whoever asked for it may do that too. reason: or NULL. */
bool gw_wholds_reject(gw_gateway *gw, const char *hold_id, const char *token, const char *reason, gw_err *err);

void gw_wholds_free(gw_gateway *gw);

#endif
