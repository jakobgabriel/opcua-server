#define _GNU_SOURCE
#include "gw_device_tags.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bridges.h"
#include "gw_core.h"
#include "gw_write_guard.h"

struct gw_device_tags {
    gw_gateway *gw;
    pthread_mutex_t mu; /* names: changed on the gateway thread, read on the server's */
    gw_map *names;
};

static void on_created(void *ctx, gw_tag *tag) {
    gw_device_tags *d = ctx;
    const gw_bridge *b = tag->writable ? gw_bridge_of_tag(d->gw, tag) : NULL;
    const gw_conn *c = b ? gw_conn_find(d->gw, gw_bridge_src_conn(b)) : NULL;
    if (!c || !gw_conn_is_device(c)) return;
    pthread_mutex_lock(&d->mu);
    gw_map_set(d->names, tag->name, d);
    pthread_mutex_unlock(&d->mu);
}

static void on_deleted(void *ctx, gw_tag *tag) {
    gw_device_tags *d = ctx;
    if (!tag->writable) return;
    pthread_mutex_lock(&d->mu);
    gw_map_del(d->names, tag->name);
    pthread_mutex_unlock(&d->mu);
}

gw_device_tags *gw_device_tags_new(gw_gateway *gw) {
    gw_device_tags *d = calloc(1, sizeof *d);
    d->gw = gw;
    pthread_mutex_init(&d->mu, NULL);
    d->names = gw_map_new();
    gw_tag_listener l = {.ctx = d, .created = on_created, .deleted = on_deleted};
    gw_tags_add_listener(gw->tags, &l);
    return d;
}

void gw_device_tags_free(gw_device_tags *d) {
    if (!d) return;
    gw_map_free(d->names);
    pthread_mutex_destroy(&d->mu);
    free(d);
}

bool gw_device_tags_refused(void *ctx, const UA_NodeId *node) {
    gw_gateway *gw = ctx;
    if (!gw_writes_frozen(gw) || node->namespaceIndex != gw->ns || node->identifierType != UA_NODEIDTYPE_STRING) return false;
    char *name = gw_bytes_str((const char *)node->identifier.string.data, node->identifier.string.length);
    pthread_mutex_lock(&gw->device_tags->mu);
    bool yes = name && gw_map_get(gw->device_tags->names, name);
    pthread_mutex_unlock(&gw->device_tags->mu);
    free(name);
    return yes;
}
