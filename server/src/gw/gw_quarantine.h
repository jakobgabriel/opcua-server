/* Address quarantine: an address the device refuses must not cost requests in every poll.
 *
 * One wrong address makes a PLC refuse the whole batched read it is part of, and the kind
 * then reads that batch address by address. So an address a poll was refused is left out of
 * the polls for quarantine_s seconds, twice as long each time it is refused again, up to an
 * hour. Its value stays bad with the device's reason. A kind only sets gw_value.refused on
 * what it reads (the device answered that it does not have or give this address; not a
 * timeout, not a busy device); everything else happens here, around the kind's read.
 *
 * A quarantine ends when the address answers, when it is written, when the connector starts
 * or reconnects, and when the kind sees that the PLC's program changed or that the PLC is
 * running again (gw_conn_addresses_changed). A read that is not a poll (REST, WebSocket) always
 * asks the device. */
#ifndef GW_QUARANTINE_H
#define GW_QUARANTINE_H

#include "gw_conns.h"

typedef struct gw_quar gw_quar;

gw_quar *gw_quar_new(void);
void gw_quar_free(gw_quar *q);
/* The connector starts with this config (quarantine_s): nothing is quarantined. */
void gw_quar_start(gw_quar *q, const cJSON *config);
void gw_quar_clear(gw_quar *q); /* any thread */
void gw_quar_written(gw_quar *q, const char *address);
/* Adds quarantined and, when there are some, quarantined_addresses (the first 20). Any thread. */
void gw_quar_status(gw_quar *q, cJSON *status);
/* The kind's read of op->addresses into op->values, without the quarantined ones when it is a
 * poll. I/O thread; false with op->err set. */
bool gw_quar_read(gw_quar *q, gw_conn_ctx *x, const gw_conn_kind *k, void *d, gw_op *op);

#endif
