/* Internal to the S7CommPlus codec (gw_s7plus*.c): byte helpers its parts share. Not for
 * other modules: use gw_s7plus.h. */
#ifndef GW_S7PLUS_INT_H
#define GW_S7PLUS_INT_H

#include "gw_s7plus.h"

uint32_t s7pi_le32(const uint8_t *p);
uint16_t s7pi_le16(const uint8_t *p);
void s7pi_be_bytes(uint8_t *b, uint64_t v, int n);

/* ---- values as every S7 CPU lays them out (gw_s7plus_plain.c) */
typedef enum {
    S7P_V_BOOL, S7P_V_BYTE, S7P_V_SINT, S7P_V_USINT, S7P_V_CHAR, S7P_V_WORD,
    S7P_V_INT, S7P_V_UINT, S7P_V_DATE, S7P_V_S5TIME, S7P_V_DWORD, S7P_V_DINT,
    S7P_V_UDINT, S7P_V_REAL, S7P_V_TIME, S7P_V_TOD, S7P_V_LWORD, S7P_V_LINT,
    S7P_V_ULINT, S7P_V_LREAL, S7P_V_DT, S7P_V_DTL, S7P_V_STRING, S7P_V_WSTRING
} s7p_plain_type;

typedef struct {
    s7p_plain_type type;
    int len;          /* STRING, WSTRING: the declared number of characters */
    const char *name; /* for messages: "cannot write <name>: ..." */
} s7p_plain;

#define S7P_MAX_STRING 254
#define S7P_MAX_WSTRING 16382

int s7p_plain_size(const s7p_plain *a);
/* s7p_plain_size(a) bytes -> JSON (NULL: a value the type cannot hold, e.g. bad BCD), and back. */
cJSON *s7p_plain_decode(const s7p_plain *a, const uint8_t *b);
bool s7p_plain_encode(const s7p_plain *a, const cJSON *value, uint8_t *b, gw_err *err);

#endif
