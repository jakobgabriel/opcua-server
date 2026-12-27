/* Addresses of the sparkplug kind: <group>/<edge node>[/<device>]:<metric>. In patterns + may stand
 * for a group, node or device id, and the metric may be # (all) or end in /# (a metric folder). */
#ifndef GW_SP_ADDR_H
#define GW_SP_ADDR_H

#include <stdbool.h>

typedef struct {
    char *group, *node, *device, *metric; /* device NULL: node level */
} gw_sp_addr;

bool gw_sp_addr_parse(const char *address, gw_sp_addr *a, const char **why);
void gw_sp_addr_clear(gw_sp_addr *a);
char *gw_sp_addr_str(const char *group, const char *node, const char *device, const char *metric);
bool gw_sp_addr_wild(const gw_sp_addr *a);
bool gw_sp_addr_match(const gw_sp_addr *p, const char *group, const char *node, const char *device, const char *metric);
/* Whether id v is meant by p (+: every one; NULL only by NULL). */
bool gw_sp_id_match(const char *p, const char *v);

#endif
