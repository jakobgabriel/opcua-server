/* Saia PCD Ether-S-Bus: addressing, values and telegrams, used by the "saia" connector kind, the
 * saia-to-opcua bridge and the unit tests. No I/O here.
 *
 * Address: "<medium><number>[:<type>]" or "DB<block>.<element>[:<type>]"
 *   medium  R registers, T timers, C counters (32 bits each), F flags, O outputs, I inputs (bool);
 *           I and DB are read-only
 *   type    bool (F O I) | int32 uint32 float32 ffp (R DB) | int32 uint32 (T C). ffp is the PCD's
 *           classic floating point (Motorola fast floating point), float32 the IEEE one. Default
 *           int32 for R and DB, uint32 for T and C. */
#ifndef GW_SAIA_H
#define GW_SAIA_H

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gw_err.h"

typedef enum { SB_BOOL, SB_I32, SB_U32, SB_F32, SB_FFP } sb_type;

typedef struct {
    const char *name;
    uint8_t read, write; /* commands; write 0: read-only */
    bool bit, block;
} sb_medium;

typedef struct {
    const sb_medium *m;
    uint16_t db;     /* DB: the block */
    uint16_t number; /* DB: the element */
    sb_type type;
} sb_addr;

/* Parse; on failure returns false and sets *why (malloc'd). */
bool sb_parse_address(const char *address, sb_addr *out, char **why);
const char *sb_why_readonly(const sb_addr *a);          /* NULL: writable */
bool sb_same_area(const sb_addr *a, const sb_addr *b);  /* one read can hold both */
int sb_max_items(const sb_addr *a);                     /* in one read: 32, or 128 bits */
#define SB_MAX_ITEMS 128

/* The 32 bits of an element <-> its value; a bit is 0 or 1. */
cJSON *sb_decode(const sb_addr *a, uint32_t raw);
bool sb_encode(const sb_addr *a, const cJSON *value, uint32_t *raw, gw_err *err); /* 422 */

/* ---- telegrams (gw_saia_frame.c) */

enum { SB_CMD_STATUS = 0x1B, SB_CMD_STATION = 0x1D, SB_CMD_FIRMWARE = 0x20 };
#define SB_ANY_STATION 255 /* whoever gets it: only the PLC at the IP address */
#define SB_MAX_REQUEST 32
#define SB_MAX_REPLY 1472

/* All return the telegram's length. */
size_t sb_request(uint8_t buf[SB_MAX_REQUEST], uint16_t seq, uint8_t station, uint8_t cmd);
size_t sb_read_request(uint8_t buf[SB_MAX_REQUEST], uint16_t seq, uint8_t station, const sb_addr *a, uint16_t start, int count);
size_t sb_write_request(uint8_t buf[SB_MAX_REQUEST], uint16_t seq, uint8_t station, const sb_addr *a, uint32_t raw);

/* SB_DATA: values. SB_ACK: code 0 is done, others are errors. SB_INVALID: no S-Bus telegram (length,
 * checksum, kind). SB_OTHER: a reply to another request. */
typedef enum { SB_DATA, SB_ACK, SB_INVALID, SB_OTHER } sb_result;
typedef struct {
    const uint8_t *data;
    size_t len;
    int code; /* SB_ACK */
} sb_reply;
sb_result sb_parse_reply(const uint8_t *b, size_t n, uint16_t seq, sb_reply *r);
const char *sb_error_text(int code); /* never NULL */
/* Exactly want elements of a's medium. */
bool sb_elements(const sb_addr *a, const uint8_t *data, size_t n, uint32_t *out, int want);

#endif
