/* The offline queue of a connector: writes made while it reconnects, sent when it is back. A ring:
 * when it is full the oldest write goes. Gateway thread. */
#ifndef GW_OUTBOX_H
#define GW_OUTBOX_H

#include "gw_conns.h"

typedef struct gw_outbox gw_outbox;

gw_outbox *gw_outbox_new(void);
void gw_outbox_free(gw_outbox *o);
size_t gw_outbox_len(const gw_outbox *o);
/* Keep a copy of the write (its options are taken), at most `limit` (> 0) of them. true: one was dropped for it. */
bool gw_outbox_push(gw_outbox *o, gw_op *op, size_t limit);
bool gw_outbox_pop(gw_outbox *o, gw_op *op); /* the oldest into op (new, empty); false: none */

#endif
