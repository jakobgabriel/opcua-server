/* Omron FINS addressing and frame codec, used by the "fins" connector kind, the
 * fins-to-opcua bridge and the unit tests. No I/O here.
 *
 * Address: "<area><word>[.<bit>][:<type>[:<order>]]"
 *   area   CIO | W (WR) | H (HR) | A (AR) | D (DM) | E<bank>_ (EM, bank 0..18 in hex)
 *          T | C (timer / counter present value) | TF | CF (completion flag)
 *   word   0..65535 (T, C, TF, CF: 0..4095)
 *   bit    .0 .. .15, for CIO W H A D E only; reads the word, writes with the bit code
 *   type   bool (bits, TF, CF) | int16 uint16 int32 uint32 int64 uint64 float32 float64
 *          | bcd16 bcd32 | string<n> (n bytes, high byte of each word first)
 *   order  abcd | cdab | badc | dcba; defaults to the connector's byte_order ("cdab":
 *          Omron keeps the low word first) */
#ifndef GW_FINS_H
#define GW_FINS_H

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gw_err.h"

typedef enum { FINS_CIO, FINS_WR, FINS_HR, FINS_AR, FINS_DM, FINS_EM, FINS_TIM, FINS_CNT, FINS_TF, FINS_CF } fins_area;
typedef enum {
    FINS_BOOL,
    FINS_I16,
    FINS_U16,
    FINS_I32,
    FINS_U32,
    FINS_I64,
    FINS_U64,
    FINS_F32,
    FINS_F64,
    FINS_BCD16,
    FINS_BCD32,
    FINS_STRING
} fins_type;

typedef struct {
    fins_area area;
    int bank;  /* FINS_EM: 0..0x18 */
    int word;  /* the number written in the address (T/C/TF/CF: timer or counter number) */
    int bit;   /* 0..15, or -1 */
    fins_type type;
    int strlen; /* FINS_STRING: bytes */
    bool byte_swap, word_swap;
} fins_addr;

/* Parse; on failure returns false and sets *why (malloc'd). order: the default word order. */
bool fins_parse_address(const char *address, const char *order, fins_addr *out, char **why);
bool fins_parse_order(const char *s, bool *byte_swap, bool *word_swap);
const char *fins_area_name(fins_area a); /* "D", "CIO", "E" ... */
bool fins_writable(const fins_addr *a);  /* false for T C TF CF */

/* The memory area code and the protocol address a read of a uses (flags: one byte per item,
 * words: two bytes per word). */
uint8_t fins_read_code(const fins_addr *a);
uint16_t fins_read_word(const fins_addr *a);
int fins_unit_size(uint8_t code); /* bytes per item of a read area: 1 for bit codes, 2 for word codes */
int fins_count(const fins_addr *a); /* items (words or flags) a occupies */

/* Bytes of a read (fins_count items) -> JSON. NULL with *why (malloc'd) for an invalid BCD digit. */
cJSON *fins_decode(const fins_addr *a, const uint8_t *data, char **why);
/* JSON -> the Memory Area Write for a: area code, bit, count and data (at most 2 * 255 bytes);
 * false with invalid_request/422 on a bad value or an area that cannot be written. */
typedef struct {
    uint8_t code;
    uint16_t word;
    uint8_t bit;
    uint16_t count;
    uint8_t data[512];
    size_t len;
} fins_write;
bool fins_encode(const fins_addr *a, const cJSON *value, fins_write *w, gw_err *err);

/* ------------------------------------------------------------------ frames */

#define FINS_HDR 10          /* ICF RSV GCT DNA DA1 DA2 SNA SA1 SA2 SID */
#define FINS_MAX_FRAME 2048  /* the largest FINS frame accepted */
#define FINS_MAX_WORDS 999   /* the largest Memory Area Read */

#define FINS_MEM_READ 0x0101
#define FINS_MEM_WRITE 0x0102
#define FINS_CPU_DATA 0x0501
#define FINS_CPU_STATUS 0x0601

typedef struct {
    uint8_t dna, da1, da2, sna, sa1, sa2;
} fins_route;

/* A command frame into buf; returns its length, 0 if it does not fit. */
size_t fins_command(uint8_t *buf, size_t cap, const fins_route *r, uint8_t sid, uint16_t cmd, const uint8_t *params,
                    size_t plen);
/* The 6 parameter bytes of a Memory Area Read. */
void fins_read_params(uint8_t p[6], uint8_t code, uint16_t word, uint8_t bit, uint16_t count);
/* Memory Area Write parameters followed by the data; returns the length (cap >= 6 + w->len). */
size_t fins_write_params(uint8_t *p, size_t cap, const fins_write *w);

typedef struct {
    uint8_t icf, sid;
    uint8_t sna, sa1, sa2;
    uint16_t cmd;
    uint16_t end; /* masked: relay and CPU error flags removed; 0 is success */
    const uint8_t *data;
    size_t len;
} fins_response;

/* A response frame (ICF bit 6 set, at least header + command + end code); false otherwise. */
bool fins_parse_response(const uint8_t *buf, size_t n, fins_response *out);
const char *fins_end_text(uint16_t end);
/* The end code of a read says that the PLC does not have or give this address. */
static inline bool fins_no_such_address(uint16_t end) {
    return end == 0x1101 || end == 0x1103 || end == 0x1104 || end == 0x2002;
} /* never NULL */

/* Controller Data Read: the model and version, trimmed and printable. false when too short. */
bool fins_cpu_data(const fins_response *r, char model[21], char version[21]);
/* Controller Status Read: the mode (0 PROGRAM, 2 MONITOR, 4 RUN). -1 when too short. */
int fins_cpu_mode(const fins_response *r);
/* Controller Status Read: the fatal error flags (0: none). -1 when too short. */
int fins_cpu_fatal(const fins_response *r);
const char *fins_mode_name(int mode);

/* ------------------------------------------------------------------ FINS/TCP */

#define FINS_TCP_HDR 16 /* "FINS", length, command, error code */
#define FINS_TCP_NODE_REQ 0
#define FINS_TCP_NODE_RESP 1
#define FINS_TCP_FRAME 2
#define FINS_TCP_ERROR 3

/* A FINS/TCP frame around body; returns its length, 0 if it does not fit. */
size_t fins_tcp_frame(uint8_t *buf, size_t cap, uint32_t command, uint32_t error, const uint8_t *body, size_t blen);
/* Checks a 16-byte FINS/TCP header. Returns NULL and sets the command, the error code and the
 * length of the body that follows; or an error message (static) for a header that is not
 * FINS or a length outside 0..FINS_MAX_FRAME. */
const char *fins_tcp_header(const uint8_t h[FINS_TCP_HDR], uint32_t *command, uint32_t *error, size_t *body_len);
const char *fins_tcp_error_text(uint32_t code); /* never NULL */

#endif
