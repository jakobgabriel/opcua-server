#include "gw_bus.h"

#include <stdlib.h>

struct gw_bus_sub {
    gw_bus_filter filter;
    gw_bus_deliver deliver;
    void *ctx;
    bool dead;
    gw_bus_sub *next;
};

struct gw_bus {
    gw_bus_sub *subs;
    int publishing;
};

gw_bus *gw_bus_new(void) { return calloc(1, sizeof(gw_bus)); }

static void sweep(gw_bus *b) {
    for (gw_bus_sub **pp = &b->subs; *pp;) {
        if ((*pp)->dead) {
            gw_bus_sub *d = *pp;
            *pp = d->next;
            free(d);
        } else {
            pp = &(*pp)->next;
        }
    }
}

void gw_bus_free(gw_bus *b) {
    if (!b) return;
    for (gw_bus_sub *s = b->subs; s; s = s->next) s->dead = true;
    sweep(b);
    free(b);
}

gw_bus_sub *gw_bus_subscribe(gw_bus *b, gw_bus_filter filter, gw_bus_deliver deliver, void *ctx) {
    gw_bus_sub *s = calloc(1, sizeof *s);
    s->filter = filter;
    s->deliver = deliver;
    s->ctx = ctx;
    s->next = b->subs;
    b->subs = s;
    return s;
}

void gw_bus_unsubscribe(gw_bus *b, gw_bus_sub *s) {
    if (!s) return;
    s->dead = true;
    if (!b->publishing) sweep(b);
}

void gw_bus_publish(gw_bus *b, const char *type, cJSON *data) {
    b->publishing++;
    for (gw_bus_sub *s = b->subs; s; s = s->next)
        if (!s->dead && (!s->filter || s->filter(s->ctx, type, data))) s->deliver(s->ctx, type, data);
    b->publishing--;
    if (!b->publishing) sweep(b);
    cJSON_Delete(data);
}
