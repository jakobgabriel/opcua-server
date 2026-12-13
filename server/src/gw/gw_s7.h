/* Siemens S7 addressing and value codec, used by the "s7" connector kind, the
 * s7-to-opcua bridge and the unit tests. No I/O here.
 *
 * Address (case-insensitive, Siemens notation; German E/A/Z work as I/Q/C):
 *   DB<n>.DBX<byte>.<bit>          a bit in a data block
 *   DB<n>.DB{B|W|D}<byte>          a byte, word or double word in a data block
 *   {I|Q|M}{X|B|W|D}<byte>[.<bit>] inputs, outputs, bit memory (IX0.1, MW10, QD4)
 *   {I|Q|M}<byte>.<bit>            the short bit form (I0.1, M10.7)
 *   T<n> | C<n>                    timer (S5TIME, in ms) and counter (BCD)
 * followed by an optional ":<type>":
 *   bool byte sint usint char word int uint dword dint udint real lword lint ulint lreal
 *   date time tod s5time dt dtl string[<n>] wstring[<n>]
 * Without a type, X is bool, B byte, W word, D dword. With one, W needs a 2-byte type,
 * D a 4-byte type, X bool; B is the start byte of any type (lreal, string[20], dtl, ...).
 *
 * Values are big endian. Times: time/s5time are milliseconds (numbers), tod is
 * milliseconds since midnight, date/dt/dtl are RFC 3339 strings, the PLC clock taken
 * as UTC. Strings are Latin-1 (string) or UTF-16 (wstring) in the PLC, UTF-8 here. */
#ifndef GW_S7_H
#define GW_S7_H

#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

#include "gw_err.h"

typedef enum { S7_DB, S7_I, S7_Q, S7_M, S7_T, S7_C } s7_area;

typedef enum {
    S7_BOOL, S7_BYTE, S7_SINT, S7_USINT, S7_CHAR,
    S7_WORD, S7_INT, S7_UINT, S7_DATE, S7_S5TIME,
    S7_DWORD, S7_DINT, S7_UDINT, S7_REAL, S7_TIME, S7_TOD,
    S7_LWORD, S7_LINT, S7_ULINT, S7_LREAL, S7_DT,
    S7_DTL, S7_STRING, S7_WSTRING,
    S7_COUNTER
} s7_type;

typedef struct {
    s7_area area;
    int db;      /* S7_DB: the data block number (1..65535) */
    int start;   /* byte offset; timer/counter number for T/C */
    int bit;     /* 0..7 for S7_BOOL */
    s7_type type;
    int len;     /* S7_STRING/S7_WSTRING: the declared maximum number of characters */
} s7_addr;

#define S7_MAX_STRING 254
#define S7_MAX_WSTRING 16382

/* Parse; on failure returns false and sets *why (malloc'd). */
bool s7_parse_address(const char *address, s7_addr *out, char **why);
/* Bytes the value occupies in the PLC (1 for a bool; 2 per timer/counter). */
int s7_size(const s7_addr *a);
const char *s7_area_name(s7_area a); /* "DB", "I", "Q", "M", "T", "C" */
const char *s7_type_name(s7_type t);
/* The tag datatype a value of this address fits (gw datatype names). */
const char *s7_datatype(const s7_addr *a);
bool s7_is_numeric(const s7_addr *a);  /* scale/offset apply */
bool s7_is_integral(const s7_addr *a); /* write-back rounds */
/* Why the address cannot be written, or NULL. */
const char *s7_not_writable(const s7_addr *a);

/* s7_size(a) bytes -> JSON value (NULL on a value the type cannot hold, e.g. bad BCD). */
cJSON *s7_decode(const s7_addr *a, const uint8_t *buf);
/* JSON value -> s7_size(a) bytes; false with invalid_request/422 on a value that does not fit.
 * A bool is encoded as buf[0] = 0|1 (written with a bit access). */
bool s7_encode(const s7_addr *a, const cJSON *value, uint8_t *buf, gw_err *err);

#endif
