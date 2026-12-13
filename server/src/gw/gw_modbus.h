/* Modbus addressing and register codec, used by the "modbus" connector kind and
 * the unit tests. No I/O here.
 *
 * Address: "[<unit>/]<table>/<offset>[:<type>[:<order>]]"
 *   unit   0..255, defaults to the connector's unit_id
 *   table  coil | di (discrete input) | ir (input register) | hr (holding register)
 *   offset 0..65535 after subtracting the connector's address_base (0 or 1); in ir and hr
 *          "<offset>.<bit>" (bit 0..15, 0 the least significant) is one bit of a register
 *   type   bool (coil, di, a register bit) | int16 uint16 int32 uint32 int64 uint64 float32 float64 | string<n> (n bytes)
 *   order  abcd (big endian) | cdab (word swap) | badc (byte swap) | dcba (little endian);
 *          defaults to the connector's byte_order */
#ifndef GW_MODBUS_H
#define GW_MODBUS_H

#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

#include "gw_err.h"

typedef enum { MB_COIL, MB_DI, MB_IR, MB_HR } mb_table;
typedef enum { MB_BOOL, MB_I16, MB_U16, MB_I32, MB_U32, MB_I64, MB_U64, MB_F32, MB_F64, MB_STRING } mb_type;

typedef struct {
    int unit;
    mb_table table;
    int offset;     /* protocol offset (0-based) */
    mb_type type;
    int strlen;     /* MB_STRING: bytes */
    bool byte_swap; /* within each 16-bit word */
    bool word_swap; /* reverse the word order */
    bool has_bit;   /* a bit of a register (ir, hr): type bool */
    int bit;        /* 0..15 */
} mb_addr;

/* Defaults an address falls back to. */
typedef struct {
    int unit;          /* 1 */
    int base;          /* 0 or 1 */
    const char *order; /* "abcd" */
} mb_defaults;

/* Parse; on failure returns false and sets *why (malloc'd). */
bool mb_parse_address(const char *address, const mb_defaults *d, mb_addr *out, char **why);
bool mb_parse_order(const char *s, bool *byte_swap, bool *word_swap);
const char *mb_table_name(mb_table t);
bool mb_is_bit_table(mb_table t);
int mb_count(const mb_addr *a); /* coils/inputs or registers the value occupies */

/* Registers -> JSON value (a.count registers). */
cJSON *mb_decode(const mb_addr *a, const uint16_t *regs);
/* JSON value -> registers (a.count registers); false with invalid_request/422 on a bad value. */
bool mb_encode(const mb_addr *a, const cJSON *value, uint16_t *regs, gw_err *err);

#endif
