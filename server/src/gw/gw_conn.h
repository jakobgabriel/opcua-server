/* Connectors: the kind interface, the runtime every kind shares (lifecycle state
 * machine, reconnection with backoff, re-subscribing, offline write queue,
 * statistics, secret masking, persistent per-connector store) and the
 * operations routes, bridges and the API use.
 *
 * Threads. Every connector instance has its own I/O thread (a gw_loop). A kind's
 * instance functions (start, stop, read, write, ...) run on that thread and may
 * block there; they never touch gateway state. They report back through the
 * gw_conn_ctx functions below, which post to the gateway thread. The runtime
 * (state, subscriptions, counters) lives on the gateway thread. */
#ifndef GW_CONN_H
#define GW_CONN_H

#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

#include "gw.h"
#include "gw_loop.h"
#include "gw_util.h"
#include "gw_value.h"

/* ------------------------------------------------------------ capabilities */

enum {
    GW_CAP_READ = 1 << 0,
    GW_CAP_WRITE = 1 << 1,
    GW_CAP_SUBSCRIBE = 1 << 2,
    GW_CAP_PUBLISH = 1 << 3,
    GW_CAP_BROWSE = 1 << 4,
    GW_CAP_INBOUND = 1 << 5,
    GW_CAP_CALL = 1 << 6,
    GW_CAP_EVENTS = 1 << 7,
    GW_CAP_HISTORY = 1 << 8,
};
unsigned gw_cap_parse(const char *s);    /* 0 when unknown */
cJSON *gw_caps_json(unsigned caps);      /* sorted array of names */
char *gw_caps_names(unsigned caps);      /* "subscribe/inbound" */

/* What an address is used for: read from, written to, or called (the method of a call). */
typedef enum { GW_ADDR_SOURCE, GW_ADDR_TARGET, GW_ADDR_METHOD } gw_addr_role;

/* Error codes a kind uses in gw_err. GW_E_IO (anything that may work on retry)
 * is turned into connector_error 502 "<op> failed: <message>"; GW_E_PERMANENT
 * from start moves the connector to failed (no retry). Every other code
 * (invalid_address, invalid_request, ...) reaches the client unchanged. */
#define GW_E_IO "io"
#define GW_E_PERMANENT "permanent"

/* What a kind reports about its PLC (plc_state), and refuse_when. */
enum { GW_PLC_UNKNOWN = 1, GW_PLC_PROGRAM = 2, GW_PLC_FAULT = 4 }; /* 0: running, no fault */

struct gw_wpol;                          /* gw_write_policy.h */
typedef struct gw_op_guard gw_op_guard;  /* gw_write_guard.h */

/* --------------------------------------------------- what a kind sees (io) */

typedef struct gw_conn_ctx gw_conn_ctx;

const char *gw_conn_ctx_id(const gw_conn_ctx *x);
gw_loop *gw_conn_ctx_loop(const gw_conn_ctx *x); /* the instance's I/O loop (timers) */
gw_gateway *gw_conn_ctx_gw(const gw_conn_ctx *x);
/* The established connection was lost: the runtime moves the connector to
 * reconnecting, stops the instance and starts it again with backoff. Any thread. */
void gw_conn_lost(gw_conn_ctx *x, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* Flag a partial failure (degraded) or clear it (NULL). Any thread. */
void gw_conn_degraded(gw_conn_ctx *x, const char *reason);
/* What the device has may be different now: its program changed, or it runs again after a stop. The
 * addresses it refused (gw_value.refused) are asked again in the next poll. Any thread. */
void gw_conn_addresses_changed(gw_conn_ctx *x);
/* A value for subscription `key` from `address` (the concrete address, not the
 * pattern). Takes ownership of v's contents. Any thread. */
void gw_conn_deliver(gw_conn_ctx *x, uint64_t key, const char *address, gw_value *v);
/* A message arrived for `key` but could not be decoded: counted and reported. */
void gw_conn_deliver_error(gw_conn_ctx *x, uint64_t key, const char *address, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
/* Persistent store: a JSON object surviving restarts. Read/modify on the I/O
 * thread, then call gw_conn_store_changed to have the gateway save a copy. */
cJSON *gw_conn_store(gw_conn_ctx *x);
void gw_conn_store_changed(gw_conn_ctx *x);
/* Log with the connector id prefixed and secrets scrubbed. */
void gw_conn_log(gw_conn_ctx *x, gw_log_level l, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

/* -------------------------------------------------------- the kind interface */

typedef struct gw_conn_kind {
    const char *kind; /* also selects the embedded schema document */
    /* Config key holding the size of the offline write queue (NULL: writes made
     * while reconnecting fail with 503). */
    const char *offline_queue_key;
    int offline_queue_default;
    /* The other end is a PLC or another device: writes and calls go through the write guard
     * (gw_write_guard.h) and the config takes a write_policy. */
    bool device;
    /* Ask the PLC for its state now (I/O thread): 0 (running, no fault) or GW_PLC_* bits, -1: no answer.
     * NULL: it has none to report. Used right before a write when write_policy.refuse_when is set. */
    int (*plc_state)(void *d);
    bool (*call_writes)(const char *method);  /* whether a method changes the device; NULL: all do */

    /* ---- pure functions of the (validated) config; gateway thread */
    unsigned (*caps)(const cJSON *config); /* NULL: the kind's declared capabilities */
    bool empty_address_ok;                 /* "<id>:" is a valid address (websocket raw channel) */
    cJSON *(*check_config)(const cJSON *config); /* extra [{pointer, message}] or NULL */
    bool (*validate_address)(const cJSON *config, const char *address, gw_addr_role role, gw_err *err);
    bool (*matches)(const cJSON *config, const char *pattern, const char *address); /* NULL: equality */
    /* Parts of `address` matched by wildcards in `pattern`, or n == 0. */
    gw_strv (*wildcard_parts)(const cJSON *config, const char *pattern, const char *address);
    bool (*has_wildcards)(const cJSON *config, const char *address);

    /* ---- instance functions; I/O thread. `d` is what start returned. */
    void *(*start)(gw_conn_ctx *x, const cJSON *config, gw_err *err); /* NULL: failed */
    void (*stop)(void *d); /* release everything; no callbacks may follow */
    /* An address the device refuses for good is a bad value with `refused` set (gw_quarantine.h). */
    bool (*read)(void *d, const char *const *addresses, size_t n, gw_value *out /* n, initialised */, gw_err *err);
    bool (*write)(void *d, const char *address, const gw_value *v, const cJSON *options, gw_err *err);
    bool (*subscribe)(void *d, uint64_t key, const char *address, const cJSON *options, gw_err *err);
    void (*unsubscribe)(void *d, uint64_t key);
    cJSON *(*browse)(void *d, const char *node, gw_err *err); /* array of BrowseItem JSON */
    /* Optional, for kinds whose nodes can have very many children: only the items of one
     * page (those whose name contains `filter`, ignoring case; offset, at most limit) and
     * in *total how many match. Without it the runtime pages what browse returns. */
    cJSON *(*browse_page)(void *d, const char *node, const char *filter, size_t offset, size_t limit,
                          size_t *total, gw_err *err);
    /* {outputs: {name: v}, output_list: [...], status} */
    cJSON *(*call)(void *d, const char *method, const char *object, const cJSON *args, const cJSON *options,
                   gw_err *err);
    bool (*history)(void *d, const char *address, int64_t start, int64_t end, int limit, gw_value **out,
                    size_t *n, gw_err *err);
    cJSON *(*describe)(void *d, const char *address, gw_err *err);
    /* bridges: batched recursive browse, request {roots, max_depth, include, exclude, methods} -> {nodes} */
    cJSON *(*select)(void *d, const cJSON *request, gw_err *err);
    /* bridges: kind-specific control of a session (sparkplug: the edge node), never exposed over the API */
    cJSON *(*control)(void *d, const char *action, const cJSON *args, gw_err *err);
    bool (*inbound)(void *d, const char *path, const cJSON *body, const cJSON *headers, gw_err *err);

    /* ---- live configuration (optional) */
    /* Config keys (NULL-terminated) the running instance takes over without a restart: a
     * change of the config that touches only these calls reconfigure on the I/O thread
     * instead of reconnecting. */
    const char *const *live_keys;
    void (*reconfigure)(void *d, const cJSON *config);
    /* Parts of the config served as REST resources under /connectors/{id}/<name>[/<item>]
     * (names NULL-terminated). Gateway thread, a pure function of the config:
     *   GET (item NULL: the collection) sets *out;
     *   PUT and DELETE of an item set *new_config (the edited config) and *out (the body).
     * json is the request body when it is JSON, text the raw body. Returns the HTTP status,
     * or 0 with err. The runtime validates the new config, checks it against the routes and
     * bridges using the connector, stores it and applies it (live, see live_keys). */
    const char *const *resources;
    int (*resource)(const cJSON *config, const char *name, const char *method, const char *item, const cJSON *json,
                    const char *text, cJSON **new_config, cJSON **out, gw_err *err);
} gw_conn_kind;

/* The kinds compiled in (modbus, opcua, mqtt, rest, sparkplug, websocket) plus any
 * registered with gw_conn_register_kind (tests). */
const gw_conn_kind *gw_conn_kind_get(const char *kind);
void gw_conn_register_kind(const gw_conn_kind *k);
/* {id,title,version,capabilities,address_syntax,config_schema} with the common
 * "reconnect" settings added to the schema. */
cJSON *gw_conn_kind_describe(const char *kind);
cJSON *gw_conn_full_schema(const char *kind); /* new document */
/* A config against its kind's full schema, then what the schema cannot express: [{pointer, message}]. */
cJSON *gw_conn_config_errors(const gw_conn_kind *k, const cJSON *schema, const cJSON *config, const char *prefix);
unsigned gw_conn_declared_caps(const char *kind); /* of its document */

/* -------------------------------------------- the runtime (gateway thread) */

typedef enum {
    GW_CS_STOPPED, GW_CS_STARTING, GW_CS_RUNNING, GW_CS_DEGRADED, GW_CS_RECONNECTING, GW_CS_FAILED
} gw_conn_state;
const char *gw_conn_state_name(gw_conn_state s);

typedef struct gw_conn gw_conn;

gw_conn *gw_conn_find(gw_gateway *gw, const char *id);
gw_conn *gw_conn_get(gw_gateway *gw, const char *id, gw_err *err); /* 404 */
gw_conn *gw_conn_by_uid(gw_gateway *gw, uint64_t uid); /* NULL when that instance is gone */
size_t gw_conn_count(gw_gateway *gw);
gw_conn *gw_conn_at(gw_gateway *gw, size_t i); /* sorted by id */

const char *gw_conn_id(const gw_conn *c);
const char *gw_conn_kind_name(const gw_conn *c);
const char *gw_conn_origin(const gw_conn *c);
const cJSON *gw_conn_config(const gw_conn *c);
gw_conn_state gw_conn_get_state(const gw_conn *c);
bool gw_conn_active(const gw_conn *c);
bool gw_conn_enabled(const gw_conn *c);
unsigned gw_conn_caps(const gw_conn *c);
bool gw_conn_has(const gw_conn *c, unsigned cap);
cJSON *gw_conn_to_json(const gw_conn *c);
cJSON *gw_conn_status(const gw_conn *c);
const char *gw_conn_last_error(const gw_conn *c);
bool gw_conn_is_device(const gw_conn *c);
const struct gw_wpol *gw_conn_write_policy(const gw_conn *c); /* NULL: none */

/* Address helpers (pure, no connection needed). */
bool gw_conn_validate_address(gw_conn *c, const char *address, gw_addr_role role, gw_err *err);
bool gw_conn_matches(gw_conn *c, const char *pattern, const char *address);
gw_strv gw_conn_wildcard_parts(gw_conn *c, const char *pattern, const char *address);
bool gw_conn_has_wildcards(gw_conn *c, const char *address);

/* Capability check: 409 capability_not_supported unless one of `caps` is there. */
bool gw_conn_require(gw_conn *c, unsigned caps, gw_err *err);

/* ---- subscriptions. The sink runs on the gateway thread; `v` is NULL and
 * `error` set for a delivery error. Returns a key > 0 (0 on error). */
typedef void (*gw_conn_sink)(gw_gateway *gw, void *ctx, const char *address, gw_value *v, const char *error);
uint64_t gw_conn_subscribe(gw_conn *c, const char *address, const cJSON *options, gw_conn_sink sink, void *ctx,
                           gw_err *err);
void gw_conn_unsubscribe(gw_gateway *gw, uint64_t key); /* key may belong to a deleted connector */

/* ---- asynchronous operations. `done` runs on the gateway thread with the
 * finished op (op->err.code set on failure), unless the connector was deleted
 * meanwhile (then op->err is connector_unavailable). The op is freed after. */
typedef enum {
    GW_OP_READ, GW_OP_WRITE, GW_OP_BROWSE, GW_OP_CALL, GW_OP_HISTORY, GW_OP_DESCRIBE, GW_OP_INBOUND, GW_OP_SELECT, GW_OP_CONTROL
} gw_op_type;

typedef struct gw_op gw_op;
typedef void (*gw_op_done)(gw_gateway *gw, gw_op *op);
struct gw_op {
    gw_op_type type;
    /* inputs */
    gw_strv addresses;          /* read */
    bool poll;                  /* read: a poll, repeated soon: quarantined addresses are not asked (gw_quarantine.h) */
    char *address;              /* write, history, describe, browse node (NULL = root), call method, inbound path, control action */
    char *object;               /* call */
    gw_value value;             /* write; for a call only who made it (by, origin) */
    char *via;                  /* write, call: route:<id>, bridge:<id>, method:<id> that carried it, or NULL */
    cJSON *options;             /* write, call */
    cJSON *args;                /* call; select: the request; control */
    cJSON *body, *headers;      /* inbound */
    int64_t start, end;         /* history (0 = open); browse: start is the offset of the page */
    int limit;                  /* history; browse: the page size */
    char *filter;               /* browse: case-insensitive substring of name or display name */
    /* outputs */
    gw_err err;
    gw_value *values;           /* read, history */
    size_t nvalues;
    cJSON *result;              /* browse (one page), call, describe */
    size_t total;               /* browse: items that match, before paging */
    bool queued;                /* write: held in the offline queue */
    bool superseded;            /* write: not made, a newer one to the address came first (gw_wqueue.h) */
    /* completion */
    gw_op_done done;
    void *ctx;
    /* runtime */
    gw_op_guard *guard;         /* write, call on a device */
    uint64_t conn_uid, gen;
    gw_gateway *gw;
};
gw_op *gw_op_new(gw_op_type type, gw_op_done done, void *ctx);
void gw_op_free(gw_op *op);
gw_op *gw_op_write(const char *address, const gw_value *v /* copied */, const char *via, const char *via_id,
                   gw_op_done done, void *ctx);
/* Run op on connector c; `done` is always called (possibly before this returns). */
void gw_conn_run(gw_conn *c, gw_op *op);

/* ---- management (used by the API and by load). */
gw_conn *gw_conns_create(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err);
gw_conn *gw_conns_replace(gw_gateway *gw, const char *id, const cJSON *spec, gw_err *err);
gw_conn *gw_conns_patch(gw_gateway *gw, const char *id, const cJSON *patch, gw_err *err);
gw_conn *gw_conns_set_enabled(gw_gateway *gw, const char *id, bool enabled, gw_err *err);
bool gw_conns_delete(gw_gateway *gw, const char *id, bool cascade, gw_err *err);
/* For runtime features that own objects (edge mode): validate a spec without creating it;
 * create or update (unchanged: no-op; another kind: recreated); remove with its routes and bridges. */
bool gw_conns_check(gw_gateway *gw, const cJSON *spec, gw_err *err);
gw_conn *gw_conns_put(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err);
void gw_conns_remove(gw_gateway *gw, const char *id);

/* Routes and bridges using a connector (implemented by those modules). */
cJSON *gw_routes_using_connector(gw_gateway *gw, const char *id);  /* array of ids */
/* Validate again the routes and bridges using the connector (after a config change);
 * false with err naming the first that no longer validates. */
bool gw_routes_check_connector(gw_gateway *gw, const char *id, gw_err *err);
bool gw_bridges_check_connector(gw_gateway *gw, const char *id, gw_err *err);
/* A config resource of a connector (gw_conn_kind.resource); 0 with err on failure. */
int gw_conns_resource(gw_gateway *gw, const char *id, const char *name, const char *method, const char *item,
                      const cJSON *json, const char *text, cJSON **out, gw_err *err);
cJSON *gw_bridges_using_connector(gw_gateway *gw, const char *id); /* array of ids */
bool gw_routes_delete(gw_gateway *gw, const char *id, bool force, gw_err *err);
bool gw_bridges_delete(gw_gateway *gw, const char *id, bool force, gw_err *err);
/* As gw_conns_check/put for bridges. check: the schema and the type's template only (connectors may not exist yet). */
bool gw_bridges_check(gw_gateway *gw, const cJSON *spec, gw_err *err);
bool gw_bridges_put(gw_gateway *gw, const cJSON *spec, const char *origin, gw_err *err);
/* Rebuild the bridges of a type whose target.name_template contains template_part
 * (NULL: all) from their specs: their items are placed again. */
/* For bridges of type whose name_template contains template_part: the placeholder's value changed
 * for key; the type places those items again (or the bridge is rebuilt when it cannot). */
void gw_bridges_relocate(gw_gateway *gw, const char *type, const char *template_part, const char *key);
/* Call fn for every bridge of type (enabled or not), with its target and its name template. */
typedef void (*gw_bridge_visit_fn)(void *ctx, const char *id, const cJSON *target, const char *name_template);
void gw_bridges_visit(gw_gateway *gw, const char *type, gw_bridge_visit_fn fn, void *ctx);

#define GW_BUILTIN_LOCAL_ID "local"

/* ---- helpers for kinds */
/* {address, name, display_name (defaults to name), node_class, datatype, has_children} */
cJSON *gw_browse_item(const char *address, const char *name, const char *display_name, const char *node_class,
                      const char *datatype, bool has_children);
/* {outputs: {name: v}, output_list, status}; names may be NULL (out0, out1, ...). Takes outputs. */
cJSON *gw_call_result(cJSON *outputs, const gw_strv *names, const char *status);
/* connector_unavailable 503 */
bool gw_conn_unavailable(gw_err *err, const char *id, const char *what);
/* invalid_address 422 "invalid address '<a>': <reason>" */
bool gw_invalid_address(gw_err *err, const char *address, const char *fmt, ...) __attribute__((format(printf, 3, 4)));

#endif
