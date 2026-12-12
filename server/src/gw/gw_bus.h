/* In-process publish/subscribe of gateway events (tag values, connector, route
 * and bridge state) for /api/v1/stream and /api/v1/ws. Publish on the gateway
 * thread; subscribers filter there and receive serialized events. */
#ifndef GW_BUS_H
#define GW_BUS_H

#include <cJSON.h>
#include <stdbool.h>

typedef struct gw_bus gw_bus;

/* Return true to deliver. Runs on the gateway thread. */
typedef bool (*gw_bus_filter)(void *ctx, const char *type, const cJSON *data);
/* Deliver one event; runs on the gateway thread; must not block. */
typedef void (*gw_bus_deliver)(void *ctx, const char *type, const cJSON *data);

typedef struct gw_bus_sub gw_bus_sub;

gw_bus *gw_bus_new(void);
void gw_bus_free(gw_bus *b);
gw_bus_sub *gw_bus_subscribe(gw_bus *b, gw_bus_filter filter, gw_bus_deliver deliver, void *ctx);
void gw_bus_unsubscribe(gw_bus *b, gw_bus_sub *s);
void gw_bus_publish(gw_bus *b, const char *type, cJSON *data /* owned */);

#endif
