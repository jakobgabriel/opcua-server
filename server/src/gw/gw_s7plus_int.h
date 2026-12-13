/* Internal to the S7CommPlus codec (gw_s7plus*.c): byte helpers its parts share. Not for
 * other modules: use gw_s7plus.h. */
#ifndef GW_S7PLUS_INT_H
#define GW_S7PLUS_INT_H

#include "gw_s7plus.h"

uint32_t s7pi_le32(const uint8_t *p);
uint16_t s7pi_le16(const uint8_t *p);
void s7pi_be_bytes(uint8_t *b, uint64_t v, int n);

#endif
