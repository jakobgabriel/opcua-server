/* The OPC UA source shared by opcua-to-mqtt, opcua-to-websocket and
 * opcua-to-sparkplug (design D2): discovery with the opcua kind's select
 * operation, a monitored item per selected variable, bridged method calls and
 * an event queue. A type's state (b->st) starts with a gw_uasrc. */
#ifndef GW_BRIDGE_UA_H
#define GW_BRIDGE_UA_H

#include "gw_bridges.h"

typedef struct {
    /* the methods found by the last scan changed (or were scanned again) */
    void (*methods_changed)(gw_bridge *b);
    /* a notifier is about to be subscribed (e.g. define its Sparkplug metric); may be NULL */
    void (*events_added)(gw_bridge *b, const char *name);
    /* send one event; finish with gw_uasrc_event_sent */
    void (*send_event)(gw_bridge *b, const char *name, const gw_value *rec);
} gw_uasrc_hooks;

typedef struct {
    char *name;
    gw_value rec;
} gw_uaevent;

typedef struct {
    gw_bridge *b;
    const gw_uasrc_hooks *h;
    unsigned gen;      /* setup generation: callbacks of an older one are ignored */
    bool select_methods; /* also select Method nodes (opcua-to-sparkplug: always) */
    gw_map *methods;   /* key -> cJSON selected node (owned) */
    gw_map *sigs;      /* key -> cJSON signature (owned) */
    gw_map *inflight;  /* key -> int* */
    uint64_t model_sub;
    uint64_t *ev_subs;
    char **ev_names;
    size_t nev;
    gw_uaevent *q;     /* ring buffer */
    size_t qhead, qlen, qcap;
    bool sending;
    uint64_t retry_timer;
} gw_uasrc;

/* Item data (it->data) of OPC UA source bridges. */
typedef struct {
    cJSON *node;       /* the selected node */
    uint64_t sub;      /* value subscription */
    uint64_t set_sub;  /* opcua-to-mqtt/websocket: <topic>/set */
    char *meta_sent;   /* last $meta payload */
    void *sub_ctx;
    void *set_ctx;     /* opcua-to-mqtt/websocket: the /set subscription context */
    char *device;      /* opcua-to-sparkplug: device ("" = node level), metric name, */
    char *metric;
    cJSON *def;        /* edge metric definition {name, datatype, properties, writable} */
    cJSON *rec;        /* and its last value (record JSON) or NULL */
} gw_uaitem;

void gw_uasrc_init(gw_uasrc *s, gw_bridge *b, const gw_uasrc_hooks *h);
void gw_uasrc_fini(gw_uasrc *s);
bool gw_uasrc_validate(gw_gateway *gw, const cJSON *spec, gw_err *err); /* roots */
void gw_uasrc_setup(gw_bridge *b);
void gw_uasrc_teardown(gw_bridge *b);
void gw_uasrc_scan(gw_bridge *b);
void gw_uasrc_item_free(void *data);
gw_uaitem *gw_uasrc_new_item(gw_bitem *it, const cJSON *node);

void gw_uasrc_watch(gw_bridge *b, gw_bitem *it);
void gw_uasrc_unwatch(gw_bridge *b, gw_bitem *it);
cJSON *gw_uasrc_meta(const cJSON *node); /* {node_id, datatype, access, unit?, description?, eu_range?, value_rank?} */

/* methods (bridges/methods) */
const cJSON *gw_uasrc_method_options(gw_bridge *b);
bool gw_uasrc_method_allowed(gw_bridge *b, const char *key);
/* result (owned by the callee, valid during cb): {status, outputs, output_list[, error]} */
typedef void (*gw_uasrc_result_cb)(gw_bridge *b, void *ctx, const cJSON *result);
void gw_uasrc_call(gw_bridge *b, const char *key, const cJSON *args, gw_uasrc_result_cb cb, void *ctx,
                   void (*ctx_free)(void *));
/* signature {method, inputs, outputs, description} or NULL with error */
typedef void (*gw_uasrc_sig_cb)(gw_bridge *b, void *ctx, const cJSON *sig, const char *error);
void gw_uasrc_signature(gw_bridge *b, const char *key, gw_uasrc_sig_cb cb, void *ctx, void (*ctx_free)(void *));
/* write a value to the item's node; status "Good" or a StatusCode name */
typedef void (*gw_uasrc_status_cb)(gw_bridge *b, void *ctx, const char *status);
void gw_uasrc_write(gw_bridge *b, const char *key, const cJSON *value, gw_uasrc_status_cb cb, void *ctx,
                    void (*ctx_free)(void *));
/* The StatusCode name for a failed connector operation. */
const char *gw_uasrc_status_of(const gw_err *err);

/* events */
void gw_uasrc_event_sent(gw_bridge *b, bool ok);

#endif
