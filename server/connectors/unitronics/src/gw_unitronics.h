/* Unitronics PCOM: addressing, values and messages, used by the "unitronics" connector kind, the
 * unitronics-to-opcua bridge and the unit tests. No I/O here.
 *
 * Address: "<operand><number>[.preset][:<type>]", numbers decimal
 *   operand  MB SB I O (bool; I read-only), MI SI (16 bits), ML SL DW SDW (32 bits), MF SF (float,
 *            SF read-only), T C (current value of a timer or counter; .preset: its preset; read-only)
 *   type     int16 uint16 (MI SI C) | int32 uint32 (ML SL DW SDW T) | bool | float32. Default int16
 *            for MI and SI, int32 for ML and SL, unsigned for DW, SDW, T and C. */
#ifndef GW_UNITRONICS_H
#define GW_UNITRONICS_H

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gw_err.h"

typedef enum { UN_BOOL, UN_I16, UN_U16, UN_I32, UN_U32, UN_F32 } un_type;

typedef struct {
    const char *name;
    un_type type;            /* the default; also gives the width */
    const char *read, *write; /* ASCII commands; read NULL: binary only, write NULL: read-only */
    uint8_t code;            /* operand type of the binary command, 0 none */
    uint8_t preset;          /* T, C: that of the preset */
} un_operand;

typedef struct {
    const un_operand *op;
    uint16_t number;
    bool preset;
    un_type type;
} un_addr;

/* Parse; on failure returns false and sets *why (malloc'd). */
bool un_parse_address(const char *address, un_addr *out, char **why);
const char *un_why_readonly(const un_addr *a);         /* NULL: writable */
bool un_same_area(const un_addr *a, const un_addr *b); /* one read can hold both */
int un_units(const un_addr *a);                        /* 16-bit units per element, 0 for bits */

/* The bits of an element <-> its value; a float is its IEEE bits, a bit 0 or 1. */
cJSON *un_decode(const un_addr *a, uint32_t raw);
bool un_encode(const un_addr *a, const cJSON *value, uint32_t *raw, gw_err *err); /* 422 */

/* ---- messages (gw_unitronics_frame.c) */

enum { UN_HEAD = 6, UN_MAX_REQUEST = 64, UN_MAX_PAYLOAD = 1024 };
enum { UN_MAX_BITS = 255, UN_MAX_UNITS = 120 }; /* in one read: a message has at most 500 bytes */

/* All return the message's length, with its 6-byte TCP header. */
size_t un_id_request(uint8_t buf[UN_MAX_REQUEST], uint16_t id, uint8_t unit);
size_t un_read_request(uint8_t buf[UN_MAX_REQUEST], uint16_t id, uint8_t unit, const un_addr *a, uint16_t start, int count);
size_t un_write_request(uint8_t buf[UN_MAX_REQUEST], uint16_t id, uint8_t unit, const un_addr *a, uint32_t raw);

/* The payload's length from a header, -1: no PCOM/TCP header. */
int un_payload_len(const uint8_t head[UN_HEAD]);
uint16_t un_message_id(const uint8_t head[UN_HEAD]);

typedef struct {
    const uint8_t *data;
    size_t len;
} un_reply;
/* A whole reply to the request req, header included; false: it is none (checksum, unit, command, mode). */
bool un_parse_reply(const uint8_t *b, size_t n, const uint8_t *req, un_reply *r);
/* Exactly want elements in the data of a reply to a read. */
bool un_elements(const un_addr *a, const un_reply *r, uint32_t *out, int want);

#endif
