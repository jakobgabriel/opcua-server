/* Polling for bridges whose source has no subscriptions (gw_bridge_type.poll_point): the points in
 * rate groups (source.rates, each point's rate), each read on its own timer, and the reading back
 * of points after a write. The bridge type only says how to read a point. Gateway thread. */
#ifndef GW_BRIDGE_POLL_H
#define GW_BRIDGE_POLL_H

#include "gw_bridges.h"

typedef struct gw_poll gw_poll;

/* That every point's rate is one of source.rates. */
bool gw_poll_check(const cJSON *source, gw_err *err);

gw_poll *gw_poll_new(gw_bridge *b);
void gw_poll_free(gw_poll *p);
void gw_poll_start(gw_poll *p); /* when the bridge has its items */
void gw_poll_stop(gw_poll *p);
void gw_poll_connected(gw_poll *p, bool ok); /* the connector came back or went away */
void gw_poll_read_back(gw_poll *p, const gw_bitem *it); /* it was written: read it now, and poll the points without a rate */
cJSON *gw_poll_status(gw_poll *p); /* one object per group */

#endif
