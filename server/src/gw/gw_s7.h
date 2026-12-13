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
 * as UTC. Strings are Latin-1 (string) or UTF-16 (wstring) in the PLC, UTF-8 here.
 *
 * Arrays and UDTs (read only, as one JSON value):
 *   ...:<type>[<n>]        n elements back to back (DB1.DBB0:real[10], DB1.DBX0.0:bool[16],
 *                          DB1.DBB0:string[16][4]); a JSON array
 *   ...:<UDT>[<n>]         a UDT, or n of them, by a layout from an s7_udts set; a JSON
 *                          object (array of objects). The name may be quoted: :"UDT_Motor"
 * Layouts follow the S7 rules for blocks without optimized access: bools pack into
 * bits, anything larger than a byte and every array, struct and UDT starts at an even
 * byte, and arrays, structs and UDTs take an even number of bytes. */
#ifndef GW_S7_H
#define GW_S7_H

#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

#include "gw_err.h"
#include "gw_util.h"

typedef enum { S7_DB, S7_I, S7_Q, S7_M, S7_T, S7_C } s7_area;

typedef enum {
    S7_BOOL, S7_BYTE, S7_SINT, S7_USINT, S7_CHAR,
    S7_WORD, S7_INT, S7_UINT, S7_DATE, S7_S5TIME,
    S7_DWORD, S7_DINT, S7_UDINT, S7_REAL, S7_TIME, S7_TOD,
    S7_LWORD, S7_LINT, S7_ULINT, S7_LREAL, S7_DT,
    S7_DTL, S7_STRING, S7_WSTRING,
    S7_COUNTER,
    S7_UDT /* a struct by layout (s7_addr.udt) */
} s7_type;

typedef struct s7_struct s7_struct; /* a UDT or struct layout */
typedef struct s7_udts s7_udts;     /* a set of named UDT layouts */

typedef struct {
    s7_area area;
    int db;      /* S7_DB: the data block number (1..65535) */
    int start;   /* byte offset; timer/counter number for T/C */
    int bit;     /* 0..7 for S7_BOOL */
    s7_type type;
    int len;     /* S7_STRING/S7_WSTRING: the declared maximum number of characters */
    int count;   /* > 0: an array of count elements of the type */
    const s7_struct *udt; /* S7_UDT: the layout (owned by its s7_udts) */
} s7_addr;

#define S7_MAX_STRING 254
#define S7_MAX_WSTRING 16382

/* Parse; on failure returns false and sets *why (malloc'd). */
bool s7_parse_address(const char *address, s7_addr *out, char **why);
/* The same, with UDT names resolved in udts (NULL: none; S7_UDTS_ANY: any name is
 * taken for a UDT without a layout, for callers that only need the datatype). */
#define S7_UDTS_ANY ((const s7_udts *)(uintptr_t)1)
bool s7_parse_address_udt(const char *address, const s7_udts *udts, s7_addr *out, char **why);
/* True for an array or a UDT (read as one JSON value). */
bool s7_is_composite(const s7_addr *a);

/* ---- UDT sets ----
 * From a connector's "udts" config:
 *   {"files": ["/path/UDT_Motor.udt", ...],             TIA Portal / STEP 7 SCL sources
 *    "sources": {"UDT_Motor": "TYPE \"UDT_Motor\" ..."},  the same, as text (each declares its name)
 *    "types": {"UDT_Motor": {"members": [                 explicit layouts
 *        {"name": "speed", "type": "real", "offset": 0},
 *        {"name": "running", "type": "bool", "offset": 4.0}, ... ], "size": 26}}}
 * In "types", offsets are bytes (4.1 is byte 4, bit 1); without any offsets the members
 * are laid out by the S7 rules like a source. Types refer to each other by name across
 * files and "types". NULL with *why (and *where, a JSON pointer into the config) when
 * something does not parse or resolve. */
s7_udts *s7_udts_load(const cJSON *config, char **why, char **where);
s7_udts *s7_udts_new(void);
/* Add the TYPE ... END_TYPE declarations of a source text (file names the messages). */
bool s7_udts_add_source(s7_udts *u, const char *text, const char *file, char **why);
/* Add one explicit layout. */
bool s7_udts_add_json(s7_udts *u, const char *name, const cJSON *def, char **why);
/* Resolve names and compute offsets; required before use. */
bool s7_udts_finish(s7_udts *u, char **why);
void s7_udts_free(s7_udts *u);
size_t s7_udts_count(const s7_udts *u);
const s7_struct *s7_udts_find(const s7_udts *u, const char *name);
bool s7_udts_declares(const s7_udts *u, const char *name); /* declared, before s7_udts_finish too */
gw_strv s7_udts_names(const s7_udts *u);                  /* as declared, sorted ignoring case */
const char *s7_struct_where(const s7_struct *s);           /* "file:line" or "types/<name>" */
const char *s7_struct_name(const s7_struct *s);
int s7_struct_size(const s7_struct *s); /* bytes, even */
/* The members of a UDT or array address as [{name, address, type, offset[, bit]}]:
 * nested members flattened as a.b and a[1], array elements as [0], [0].a; at most max
 * entries. For a UDT array, describe passes the first element. */
cJSON *s7_struct_members(const s7_addr *a, int max);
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
