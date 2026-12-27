/* The guard in front of every write to a device (gw_conn_kind.device): the write freeze, the
 * connector's write policy, its rate and PLC state, and the audit. The connector runtime calls it
 * for each write and each call, whatever path it came from; kinds and bridges do not repeat it. */
#ifndef GW_WRITE_GUARD_H
#define GW_WRITE_GUARD_H

#include "gw_audit.h"
#include "gw_bridge.h"
#include "gw_conn.h"
#include "gw_write_policy.h"

/* ---- gateway-wide: the audit and the freeze (gw->writes) */
bool gw_writes_init(gw_gateway *gw, gw_err *err); /* after the state was loaded */
void gw_writes_free(gw_gateway *gw);
bool gw_writes_frozen(gw_gateway *gw); /* any thread */
cJSON *gw_writes_status(gw_gateway *gw);
/* by: "api:<token>". Saved at once when the gateway persists its state. */
void gw_writes_set_frozen(gw_gateway *gw, bool frozen, const char *by, const char *reason);
void gw_writes_snapshot(gw_gateway *gw, cJSON *extra);
/* An edge refused commands from the broker: one audit record for them. */
void gw_writes_refused_command(gw_gateway *gw, const char *conn_id, const char *topic, const char *why);
void gw_writes_record(gw_gateway *gw, const gw_audit_rec *r);
cJSON *gw_writes_audit(gw_gateway *gw, const gw_audit_query *q);
/* Log which device connectors accept every write (once, after loading). */
void gw_writes_warn_open(gw_gateway *gw);

/* A write through the "local" connector comes back as a client write of the gateway's own user:
 * who wrote it is kept meanwhile, so that the audit names them rather than the gateway. */
void gw_writes_local_put(gw_gateway *gw, const char *address, const gw_op *op);
char *gw_writes_local_take(gw_gateway *gw, const char *tag); /* malloc'd "<kind>:<name>" or NULL */

/* ---- per connector (gateway thread) */
typedef struct gw_wguard gw_wguard;
gw_wguard *gw_wguard_new(const gw_conn_kind *kind, const cJSON *config);
void gw_wguard_free(gw_wguard *g);
void gw_wguard_configure(gw_wguard *g, const cJSON *config);
const gw_wpol *gw_wguard_policy(const gw_wguard *g);

/* Check a write or call before it goes to the connection. again: it was checked before it went into
 * the offline queue, so its rate is not counted a second time. false: op->err is set. Reads always
 * pass; for kinds that are not devices only the scopes of an API token count. A four-eyes write is
 * not admitted without an error when it was put on hold. */
bool gw_wguard_admit(gw_gateway *gw, gw_wguard *g, const char *conn_id, gw_op *op, bool again);
/* An admitted write that a newer one must not replace while it waits: a second person confirmed this
 * value, or max_step counts from the value before it. */
bool gw_wguard_must_run(const gw_op *op);
/* Record how it ended. */
void gw_wguard_done(gw_gateway *gw, gw_op *op);

/* ---- I/O thread: the write with what the policy asks around it (PLC state,
 * present value, step, read-back) */
void gw_wguard_io_write(const gw_conn_kind *k, void *d, gw_op *op);
bool gw_wguard_io_call_ok(gw_op *op);

void gw_op_guard_free(gw_op_guard *g);

/* ---- four-eyes writes (gw_write_holds.h) */
/* Before gw_conn_run: whoever made the write can be told to wait for a second person. Without it
 * a write that needs one is refused. */
void gw_op_may_hold(gw_op *op);
/* In done: the write waits and was not made: what to answer, else NULL. The caller's. */
cJSON *gw_op_take_hold(gw_op *op);
/* Before gw_conn_run: `by` ("api:<token>") has confirmed it. */
void gw_op_confirmed(gw_op *op, const char *by, const char *hold_id);

/* ---- for bridges into OPC UA: whether a point is writable: it says so and the policy allows it.
 * warn: note in the bridge's warnings that the policy forbids it. */
bool gw_bridge_point_writable(gw_bridge *b, const cJSON *point, bool warn);
/* The policy of a connector changed: bridges whose writable points it affects are built again. */
void gw_bridges_policy_changed(gw_gateway *gw, const char *conn_id, const gw_wpol *was, const gw_wpol *now);

#endif
