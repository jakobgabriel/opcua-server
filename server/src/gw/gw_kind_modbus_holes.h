/* Register ranges a Modbus device does not have, learned from its exceptions. A read must not
 * span them (max_gap): once a refused address is left out of the polls, its neighbours would be
 * joined across it and the device would refuse them too. */
#ifndef GW_KIND_MODBUS_HOLES_H
#define GW_KIND_MODBUS_HOLES_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
    int space; /* unit and table */
    int start, end; /* [start, end) */
} mbh_hole;

typedef struct {
    mbh_hole *v; /* sorted, apart */
    size_t n, cap;
} mbh_holes;

#define MBH_MAX 4096 /* more than that are forgotten and learned again */

void mbh_add(mbh_holes *h, int space, int start, int end);
/* Whether [start, end) touches a hole. */
bool mbh_hit(const mbh_holes *h, int space, int start, int end);
void mbh_free(mbh_holes *h);

#endif
