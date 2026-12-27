/* Keyence KV Host Link ("upper link"): addressing and the ASCII commands and replies, used by
 * the "keyence" connector kind, the keyence-to-opcua bridge and the unit tests. No I/O here.
 *
 * Address: "<device><number>[.<bit>][:<type>[:<order>]]"
 *   device  relays:    R MR LR CR (channel and two digits 00..15: MR1015), B VB (hex),
 *                      X Y (channel and one hex digit: X1F), M L (decimal)
 *           words:     DM EM FM ZF TM CM VM D E F (decimal), W (hex)
 *           32 bits:   TC CC (timer, counter current values), TS CS (presets), Z (index), AT (trimmers)
 *           contacts:  T C (bool, read-only)
 *           X Y M L D E F are the PLC's own second names (XYM) of R MR LR DM EM FM.
 *   bit     .0 .. .F (hex), a bit of a word; read-only (Host Link cannot write a single one)
 *   type    bool (relays, contacts, bits) | int16 uint16 int32 uint32 int64 uint64 float32 float64
 *           | bcd16 bcd32 | string<n> (n bytes). Words of a relay device (MR100:uint16 =
 *           MR100..MR115) start at a multiple of 16 relays. Default: uint16 for words, uint32 for
 *           the 32-bit devices, which are int32 or uint32 only.
 *   order   abcd | cdab | badc | dcba, how the bytes abcd (a most significant) lie in the words;
 *           defaults to the connector's byte_order ("cdab": the low word first). A string has its
 *           first character in the high byte of a word, with badc and dcba in the low byte. */
#ifndef GW_KEYENCE_H
#define GW_KEYENCE_H

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gw_err.h"

typedef enum { KV_BOOL, KV_I16, KV_U16, KV_I32, KV_U32, KV_I64, KV_U64, KV_F32, KV_F64, KV_BCD16, KV_BCD32, KV_STRING } kv_type;

/* What one point of a read is: a 16-bit word (".U"; of a relay device 16 relays), a 32-bit
 * value (".D"), or the contact, current value and preset of a timer or counter (".D"). */
typedef enum { KV_WORD, KV_DWORD, KV_TIMER } kv_unit;

typedef enum { KV_DEC, KV_HEX, KV_CHANNEL, KV_CHANNEL_HEX } kv_numbering;

typedef struct {
    const char *name;
    kv_numbering numbering;
    bool bit; /* a relay device */
    kv_unit unit;
    int max_points; /* per read */
    bool readonly;
} kv_device;

typedef struct {
    const kv_device *dev;
    uint32_t number; /* of a relay device with channels: channel * 16 + relay */
    int bit;         /* a bit of a word: 0..15, or -1 */
    kv_type type;
    int strlen; /* KV_STRING: bytes */
    bool byte_swap, word_swap;
} kv_addr;

/* Parse; on failure returns false and sets *why (malloc'd). order: the default word order. */
bool kv_parse_address(const char *address, const char *order, kv_addr *out, char **why);
const char *kv_why_readonly(const kv_addr *a); /* NULL: writable */

/* A read of a: from point kv_start, kv_count points. A relay device counts in words of 16. */
uint32_t kv_start(const kv_addr *a);
int kv_count(const kv_addr *a);
int kv_values(const kv_addr *a); /* values in the reply per point: 1, or 3 for a timer or counter */

#define KV_MAX_POINTS 1000 /* the most a PLC gives in one read */
#define KV_MAX_VALUES 1000 /* values in one reply */
#define KV_MAX_LINE 8192   /* the longest reply accepted */
#define KV_MAX_COMMAND 1024

/* "RDS DM100.U 10\r": count points of a's device from point start. Returns the length. */
size_t kv_read_command(char *buf, size_t cap, const kv_addr *a, uint32_t start, int count);
/* The values of a read of a's device that began at point run_start -> the value of a. NULL with
 * *why (malloc'd) for an invalid BCD digit. */
cJSON *kv_decode(const kv_addr *a, const uint32_t *run, uint32_t run_start, char **why);
/* The command that writes value to a: its length, 0 with invalid_request/422 when it cannot be written. */
size_t kv_write_command(char *buf, size_t cap, const kv_addr *a, const cJSON *value, gw_err *err);

/* ------------------------------------------------------------------ replies (without CR LF) */

/* 0..9 for an error reply "E<digit>", else -1. */
int kv_error(const char *line, size_t n);
const char *kv_error_text(int code); /* never NULL */
/* Exactly want unsigned decimal numbers, none above max, separated by blanks (or commas). */
bool kv_numbers(const char *line, size_t n, uint32_t max, uint32_t *out, size_t want);
const char *kv_model(uint32_t code); /* of the reply to ?K; NULL: not known */

#endif
