/* Internal to the s7plus-to-opcua bridge (gw_bridge_s7plus_in*.c): its instance and the steps
 * its parts share. */
#ifndef GW_BRIDGE_S7PLUS_IN_INT_H
#define GW_BRIDGE_S7PLUS_IN_INT_H

#include "gw_bridge.h"

typedef struct {
    gw_bridge *b;
    uint64_t timer;
    bool inflight;
    uint64_t polls, poll_errors;
    /* expansion */
    cJSON *leaves;     /* {point name: [{member, address, datatype}]}, in use */
    cJSON *work;       /* the same, being browsed */
    uint64_t exp_gen;  /* the browse run; older completions are dropped */
    int exp_pending;
    bool exp_failed;
} pbi;

#define MAX_EXPAND 10000

const cJSON *bs7p_points(const cJSON *spec);
void bs7p_reconcile_items(gw_bridge *b);
void bs7p_expand_points(gw_bridge *b);

#endif
