/* The writes and calls of a device connector that wait for its connection, in the order they were
 * made. With writes.coalesce a newer write drops the one that waits for the same address, so what
 * reaches the device is a part of what was sent, in the same order. Dropping never reaches back past
 * a write whose order matters (a Boolean, 0 or 1, an address in writes.ordered) or a call: what was
 * set before a trigger is there when it fires. Pushed on the gateway thread, taken on the I/O thread. */
#ifndef GW_WQUEUE_H
#define GW_WQUEUE_H

#include <cJSON.h>
#include <stdbool.h>

#include "gw_conns.h"

typedef struct gw_wqueue gw_wqueue;

gw_wqueue *gw_wqueue_new(const cJSON *config);
void gw_wqueue_free(gw_wqueue *q); /* and the operations that still wait */
void gw_wqueue_configure(gw_wqueue *q, const cJSON *config);

/* keep: a newer write must not drop this one. Returns the write it dropped (the caller's) or NULL. */
gw_op *gw_wqueue_push(gw_wqueue *q, gw_op *op, bool keep);
gw_op *gw_wqueue_take(gw_wqueue *q); /* the oldest, or NULL */
bool gw_wqueue_first(gw_wqueue *q);  /* priority "writes": before the next read */

cJSON *gw_wqueue_schema(void); /* of `writes` in the config of a device connector */

#endif
