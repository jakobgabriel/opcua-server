/* The writable tags that stand for an address of a device (points of bridges into OPC UA), so that
 * the OPC UA server can refuse a client's write to one at once while writes are frozen. */
#ifndef GW_DEVICE_TAGS_H
#define GW_DEVICE_TAGS_H

#include <open62541/types.h>

#include "gw.h"

typedef struct gw_device_tags gw_device_tags;

gw_device_tags *gw_device_tags_new(gw_gateway *gw); /* before there are tags; listens to them */
void gw_device_tags_free(gw_device_tags *d);
/* Whether a write to the node is refused now. Any thread; `gw` is the gateway. */
bool gw_device_tags_refused(void *gw, const UA_NodeId *node);

#endif
