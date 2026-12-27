/* The bridge runtime shared by every bridge type (spec bridges/common).
 *
 * A bridge holds a selector (a rescan, or event-driven discovery), a name
 * mapper and one pipeline per item. Types implement the protocol parts through
 * gw_bridge_type. Everything runs on the gateway thread; connector operations
 * complete asynchronously, so their completions look the bridge up again by uid
 * (it may have been stopped or deleted meanwhile) and items by key.
 *
 * Discovery hands the runtime a JSON object {key: spec}; the spec of an item is
 * whatever the type needs to create it (a selected OPC UA node, a Sparkplug
 * metric definition, the first MQTT message). */
#ifndef GW_BRIDGE_H
#define GW_BRIDGE_H

#include <cJSON.h>

#include "gw.h"
#include "gw_conn.h"
#include "gw_util.h"
#include "gw_value.h"

typedef enum { GW_BS_STARTING, GW_BS_RUNNING, GW_BS_DEGRADED, GW_BS_STOPPED, GW_BS_FAILED } gw_bridge_state;

typedef struct gw_bitem {
    char *key;      /* source name: browse path, topic, group/node[/device]/metric */
    char *target;   /* target name: topic, tag name or metric name */
    cJSON *meta;    /* object, shown as $meta */
    cJSON *spec;    /* the discovery spec it was created or last updated from */
    int64_t missing_since; /* monotonic ms; 0: active */
    uint64_t forwarded;
    bool has_last;
    gw_value last;  /* last value forwarded from the source */
    void *data;     /* type data (freed by type->item_free) */
    /* pipeline */
    bool has_sent;
    int64_t sent_t;
    cJSON *sent_value;
    uint64_t held_timer;
} gw_bitem;

/* Name mapper (design D4): stable target names with deterministic collision suffixes. */
typedef enum { GW_SAN_TAG, GW_SAN_MQTT, GW_SAN_SPARKPLUG } gw_sanitize;
char *gw_sanitize_segment(gw_sanitize s, const char *seg);
/* Expand {placeholders}; *missing set to an unknown placeholder name (then NULL is returned).
 * values: object of strings (null or "" drops that segment). Returns '/'-split non-empty segments. */
gw_strv gw_bridge_expand(const char *tmpl, const cJSON *values, char **missing);
/* Unknown placeholders of tmpl that are not in allowed (NULL-terminated), as "{a}, {b}", or NULL. */
char *gw_bridge_check_template(const char *tmpl, const char *const *allowed);

typedef struct gw_bridge gw_bridge;

typedef struct {
    const char *name;     /* assigned target name (sanitised, '/'-joined, suffixed) */
    cJSON *display;       /* original segments (array) */
} gw_mapped;
void gw_mapped_free(gw_mapped *m);

/* How a polled point is read. */
typedef struct {
    const char *address;
    bool transform; /* value = raw * scale + offset */
    double scale, offset;
} gw_poll_point;

typedef struct gw_bridge_type {
    const char *type;
    const char *source_kinds[3], *target_kinds[3]; /* NULL-terminated; target empty: none required */
    const char *source_roles[3], *target_roles[3];  /* sparkplug roles; empty: any */
    bool owns_tags;        /* bridges into OPC UA: items are bridge-owned tags */
    gw_sanitize sanitize;
    bool scans;            /* rescanning (opcua sources); else event-driven */
    bool no_item_spec;     /* items keep no copy of their spec (it->spec NULL; saves memory per item) */
    const char *const *placeholders; /* for target.name_template */
    const char *default_template;

    /* gateway thread; validate: type-specific checks after the schema and kinds */
    bool (*validate)(gw_gateway *gw, const cJSON *spec, gw_err *err);
    void (*init)(gw_bridge *b);       /* allocate b->st */
    void (*fini)(gw_bridge *b);       /* free b->st (after teardown) */
    void (*setup)(gw_bridge *b);      /* subscriptions; may start asynchronous work */
    void (*teardown)(gw_bridge *b);
    void (*scan)(gw_bridge *b);       /* rescanning bridges: end with gw_bridge_scan_done */
    bool (*add_item)(gw_bridge *b, gw_bitem *item, const cJSON *spec, gw_err *err); /* set target, meta, data */
    void (*update_item)(gw_bridge *b, gw_bitem *item, const cJSON *spec);
    void (*remove_item)(gw_bridge *b, gw_bitem *item);
    void (*mark_missing)(gw_bridge *b, gw_bitem *item);
    void (*restored_item)(gw_bridge *b, gw_bitem *item, const cJSON *spec);
    void (*item_free)(void *data);
    void (*connectors_changed)(gw_bridge *b, bool ok);
    /* deliver one value; asynchronous types call gw_bridge_forward_done later and return false */
    bool (*forward)(gw_bridge *b, gw_bitem *item, const gw_value *rec, uint64_t token, gw_err *err);
    /* write-back into the source; call gw_bridge_write_done(b, token, ok, message) */
    void (*deliver_write)(gw_bridge *b, gw_bitem *item, const gw_value *rec, uint64_t token);
    const char *(*degraded_reason)(gw_bridge *b);
    bool (*write_allowed)(gw_bridge *b, const char *key); /* NULL: write_back.allow */
    void (*after_rescan)(gw_bridge *b);
    /* a template placeholder's value changed for `key` (sparkplug-to-opcua: the edge node id
     * behind {uns}): place its items again without touching the others. NULL: rebuild the bridge. */
    void (*relocate)(gw_bridge *b, const char *key);
    /* the source is polled (gw_bridge_poll.h), with one read per rate group. NULL: it is not. */
    gw_poll_point (*poll_point)(const gw_bitem *item);
    void (*before_poll)(gw_bridge *b); /* the items may change here */
} gw_bridge_type;

struct gw_bridge {
    gw_gateway *gw;
    uint64_t uid;
    char *id;
    const gw_bridge_type *type;
    cJSON *spec;
    const cJSON *source, *target, *options; /* parts of spec (never NULL: empty objects) */
    char *origin;     /* "api" | "config" */
    char *origin_tag; /* "bridge:<id>" */
    bool enabled;
    void *st;         /* type state */
    /* status */
    gw_bridge_state state;
    int64_t since;
    char *reason;
    gw_map *items;    /* key -> gw_bitem* */
    uint64_t items_gen; /* changes with them */
    struct gw_poll *poll; /* of a polled bridge (gw_bridge_poll.h) */
    gw_map *skipped;  /* keys skipped by max_items */
    uint64_t forwarded, dropped, writes_forwarded, writes_rejected, events_dropped;
    int64_t last_rescan;
    cJSON *warnings;  /* array, at most 20 */
    /* mapper */
    gw_map *by_source;   /* source -> gw_mapped* */
    gw_map *taken;       /* name -> source (borrowed key of by_source) */
    gw_map *reserved;    /* remembered name -> source */
    cJSON *remembered;   /* store["names"] (borrowed from the bridge store) */
    /* runtime */
    bool scans;       /* type->scans, a type may override it in init */
    bool running, set_up, conn_ok, scanning, rescan_again;
    bool has_missing; /* some item may have missing_since set (types that set it set this too) */
    uint64_t watch_timer, rescan_timer, debounce_timer;
    int inflight;
    uint64_t next_token;
    gw_map *writes;      /* token -> pending write-back */
};

/* ---- for types */
const char *gw_bridge_src_conn(const gw_bridge *b);
const char *gw_bridge_dst_conn(const gw_bridge *b);
double gw_bridge_opt_num(const gw_bridge *b, const char *key, double def);
bool gw_bridge_connector_active(gw_bridge *b, const char *id);
gw_bridge *gw_bridge_of_tag(gw_gateway *gw, const gw_tag *tag); /* that owns it, or NULL */
gw_bridge *gw_bridge_by_uid(gw_gateway *gw, uint64_t uid);
cJSON *gw_bridge_store(gw_bridge *b); /* persistent per-bridge object */
void gw_bridge_store_changed(gw_bridge *b);

void gw_bridge_warn(gw_bridge *b, const char *code, const char *item, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
void gw_bridge_health(gw_bridge *b);
/* Build the bridges anew from their specs for which affected() is true. */
void gw_bridges_rebuild(gw_gateway *gw, bool (*affected)(const gw_bridge *b, void *ctx), void *ctx);
void gw_bridge_request_resync(gw_bridge *b);
void gw_bridge_resync_soon(gw_bridge *b, int delay_ms);

/* Discovery. reconcile: add new items, update known ones, start the removal grace of
 * vanished ones; in_scope (may be NULL: all) limits which existing items take part. */
void gw_bridge_reconcile(gw_bridge *b, const cJSON *found, bool (*in_scope)(void *ctx, gw_bitem *it), void *ctx);
/* The same with the keys of the items in scope given (a type that indexes its items by scope). */
void gw_bridge_reconcile_keys(gw_bridge *b, const cJSON *found, const gw_strv *current);
void gw_bridge_scan_done(gw_bridge *b, const cJSON *found /* NULL: keep items, expire only */);
gw_bitem *gw_bridge_admit(gw_bridge *b, const char *key, const cJSON *spec);
gw_bitem *gw_bridge_item(gw_bridge *b, const char *key);
void gw_bridge_remove_item(gw_bridge *b, gw_bitem *item); /* at once: its target, name and the item */
gw_bitem *gw_bridge_item_for_target(gw_bridge *b, const char *target);

/* Data: queue a source value of item (deadband, min_interval, then forward). */
void gw_bridge_feed(gw_bridge *b, gw_bitem *item, const gw_value *rec);
void gw_bridge_forward_done(gw_gateway *gw, uint64_t uid, const char *key, uint64_t token, const gw_value *rec,
                            bool ok, const char *error);
void gw_bridge_write_done(gw_bridge *b, uint64_t token, bool ok, const char *message);
bool gw_bridge_write_allowed(gw_bridge *b, const char *key);

/* Names. The returned mapping is owned by the bridge. */
const gw_mapped *gw_bridge_assign(gw_bridge *b, const char *source, const gw_strv *segments);
const gw_mapped *gw_bridge_mapped(gw_bridge *b, const char *source);
void gw_bridge_release(gw_bridge *b, const char *source);

/* Tags (bridges into OPC UA). ensure: create, or adopt a tag this bridge owns. */
gw_tag *gw_bridge_ensure_tag(gw_bridge *b, const char *name, cJSON *spec /* owned */, gw_err *err);
void gw_bridge_write_tag(gw_bridge *b, const char *name, const gw_value *rec);
void gw_bridge_mark_tag(gw_bridge *b, const char *name, gw_quality q, const char *detail);
void gw_bridge_delete_tag(gw_bridge *b, const char *name);

/* Run a connector operation for a bridge. cb runs on the gateway thread with the
 * finished op, b NULL when the bridge was stopped or deleted meanwhile; then
 * ctx_free(ctx) (if given). A missing connector fails the op (503). */
typedef void (*gw_bridge_op_cb)(gw_bridge *b, void *ctx, gw_op *op);
void gw_bridge_run(gw_bridge *b, const char *conn_id, gw_op *op, gw_bridge_op_cb cb, void *ctx, void (*ctx_free)(void *));
/* forward helper: write value to conn:address; completes gw_bridge_forward_done. */
void gw_bridge_forward_write(gw_bridge *b, gw_bitem *item, const char *conn_id, const char *address,
                             const gw_value *v, cJSON *options /* owned */, uint64_t token);
/* write to conn:address, result ignored except counted failures (warn code given, NULL: silent). */
void gw_bridge_write(gw_bridge *b, const char *conn_id, const char *address, const gw_value *v,
                     cJSON *options /* owned */, const char *warn_code);
/* subscribe for the bridge; returns the key or 0 (warned). */
uint64_t gw_bridge_subscribe(gw_bridge *b, const char *conn_id, const char *address, const cJSON *options,
                             gw_conn_sink sink, void *ctx);

/* Topic transports (mqtt and websocket): a value to a topic, a raw text, a JSON document. */
bool gw_bridge_is_ws(gw_bridge *b, const char *conn_id);

extern const gw_bridge_type gw_bridge_mqtt_in, gw_bridge_ws_in, gw_bridge_sp_in, gw_bridge_ua_mqtt,
    gw_bridge_ua_ws, gw_bridge_ua_sp, gw_bridge_mb_in,
    gw_bridge_s7_in, gw_bridge_s7plus_in, gw_bridge_ads_in, gw_bridge_fins_in, gw_bridge_cip_in,
    gw_bridge_melsec_in, gw_bridge_keyence_in, gw_bridge_panasonic_in, gw_bridge_bacnet_in, gw_bridge_pccc_in;

#endif
