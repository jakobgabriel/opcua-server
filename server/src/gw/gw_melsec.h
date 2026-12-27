/* Mitsubishi MELSEC communication protocol (MC protocol, binary 3E and 4E frames):
 * addressing and frame codec, used by the "melsec" connector kind, the melsec-to-opcua
 * bridge and the unit tests. No I/O here.
 *
 * Address: "<device><number>[.<bit>][:<type>[:<order>]]"
 *   device  bit devices:  X Y (hex; octal on FX5) M L F V S SM B SB DX DY
 *                         TS TC SS SC CS CC (timer/counter contacts and coils: read-only, bool)
 *           word devices: D SD W SW R ZR Z TN SN CN (timer/counter current values)
 *   number  decimal, or hexadecimal for X Y B SB DX DY W SW ZR
 *   bit     .0 .. .F (hex), a bit of a word device; read-only (MC has no bit write into words)
 *   type    bool (bit devices, word bits) | int16 uint16 int32 uint32 int64 uint64 float32 float64
 *           | bcd16 bcd32 | string<n> (n bytes, in character order). Words of a bit device
 *           (M96:uint16 = M96..M111) start at a multiple of 16. A word device defaults to int16.
 *   order   abcd | cdab | badc | dcba, how the bytes abcd (a most significant) lie in the words,
 *           each word read as a number; defaults to the connector's byte_order ("cdab": MELSEC
 *           keeps the low word first). The little-endian bytes of each word on the wire are
 *           handled here and are not part of the order. Strings ignore the order. */
#ifndef GW_MELSEC_H
#define GW_MELSEC_H

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gw_err.h"

/* The CPU series decides the request format: Q/L (3-byte device numbers, 1-byte device codes),
 * iQ-R (4-byte numbers, 2-byte codes) or FX5 (as Q/L, but X and Y numbered in octal). */
typedef enum { MC_QL, MC_IQR, MC_FX5 } mc_series;

typedef enum {
    MC_BOOL,
    MC_I16,
    MC_U16,
    MC_I32,
    MC_U32,
    MC_I64,
    MC_U64,
    MC_F32,
    MC_F64,
    MC_BCD16,
    MC_BCD32,
    MC_STRING
} mc_type;

typedef struct {
    const char *name;
    uint8_t code;   /* device code */
    bool bit;       /* a bit device */
    int base;       /* 10 or 16 (X and Y on FX5: 8) */
    bool bit_units; /* read in bit units only (timer and counter contacts and coils); read-only */
} mc_device;

typedef struct {
    const mc_device *dev;
    uint32_t number; /* the device number */
    int bit;         /* a bit of a word device: 0..15, or -1 */
    mc_type type;
    int strlen; /* MC_STRING: bytes */
    bool byte_swap, word_swap;
} mc_addr;

bool mc_parse_series(const char *s, mc_series *out);
/* Parse; on failure returns false and sets *why (malloc'd). order: the default word order. */
bool mc_parse_address(const char *address, mc_series series, const char *order, mc_addr *out, char **why);
bool mc_parse_order(const char *s, bool *byte_swap, bool *word_swap);
bool mc_writable(const mc_addr *a); /* false for contacts and coils and for bits of words */
const char *mc_why_readonly(const mc_addr *a);

/* How a read of a is made: in bit units (one point each) or in word units. In word units a
 * bit device counts in words of 16 points: start is the number / 16 (bools read the word they
 * are in). mc_count: points (bit units) or words. */
bool mc_bit_read(const mc_addr *a);
uint32_t mc_read_start(const mc_addr *a);
int mc_count(const mc_addr *a);
/* The device number a read starting at start (mc_read_start units) asks for. */
uint32_t mc_read_number(const mc_addr *a, uint32_t start);

/* The value of a from the data of a read that started at run_start (same units as
 * mc_read_start) and holds at least the bytes a needs. NULL with *why (malloc'd) for an
 * invalid BCD digit. */
cJSON *mc_decode(const mc_addr *a, const uint8_t *run, uint32_t run_start, char **why);

/* JSON -> a batch write of a: false with invalid_request/422 on a bad value or a device that
 * cannot be written. */
typedef struct {
    bool bits; /* bit units: one point, data[0] 0x10 (on) or 0x00 */
    uint8_t code;
    uint32_t number;
    uint16_t count; /* points or words */
    uint8_t data[512];
    size_t len;
} mc_write;
bool mc_encode(const mc_addr *a, const cJSON *value, mc_write *w, gw_err *err);

/* ------------------------------------------------------------------ frames */

#define MC_MAX_WORDS 960   /* the largest batch read in word units */
#define MC_MAX_POINTS 7168 /* the largest batch read in bit units */
#define MC_MAX_DATA 4096   /* the largest response data accepted (after the end code) */
#define MC_HDR_3E 9        /* subheader, route, data length */
#define MC_HDR_4E 13       /* subheader, serial, 0000, route, data length */

#define MC_BATCH_READ 0x0401
#define MC_BATCH_WRITE 0x1401
#define MC_CPU_MODEL 0x0101

typedef struct {
    bool frame4e;
    uint8_t network, pc;
    uint16_t module_io;
    uint8_t module_station;
} mc_route;

/* A request frame into buf; returns its length, 0 if it does not fit. timer: the monitoring
 * timer in units of 250 ms. */
size_t mc_request(uint8_t *buf, size_t cap, const mc_route *r, uint16_t serial, uint16_t timer, uint16_t cmd,
                  uint16_t sub, const uint8_t *data, size_t dlen);
/* The subcommand of a batch read or write. */
uint16_t mc_subcommand(mc_series s, bool bits);
/* The device part of a batch read or write: number, code, count; returns its length (6 or 8). */
size_t mc_device_spec(uint8_t *p, mc_series s, uint8_t code, uint32_t number, uint16_t count);
/* The request data of a batch write (device part and data); returns its length, 0 if it does not fit. */
size_t mc_write_data(uint8_t *p, size_t cap, mc_series s, const mc_write *w);

/* The fixed header of a response (MC_HDR_3E or MC_HDR_4E bytes). Returns NULL and sets the
 * serial (4E) and the length of what follows (end code and data); or an error message (static)
 * for a subheader that is not a response or a length outside 2..2 + MC_MAX_DATA. */
const char *mc_response_header(const uint8_t *h, bool frame4e, uint16_t *serial, size_t *len);

typedef struct {
    uint16_t serial;
    uint16_t end; /* 0 is success */
    uint16_t err_cmd, err_sub; /* on an error, the command the PLC refused (when it says) */
    const uint8_t *data;
    size_t len;
} mc_response;

/* A whole response frame; false when it is not one (wrong subheader, length mismatch). */
bool mc_parse_response(const uint8_t *buf, size_t n, bool frame4e, mc_response *out);
const char *mc_end_text(uint16_t end);
/* The end code of a read says that the PLC does not have or give this address. */
static inline bool mc_no_such_address(uint16_t end) {
    return end == 0xC056 || end == 0xC05A || end == 0xC05B || end == 0xC05C || end == 0x4030 || end == 0x4031;
} /* never NULL */

/* Read CPU Model Name: the model, trimmed and printable. false when too short. */
bool mc_cpu_model(const mc_response *r, char model[17]);
/* SD203, the CPU's operating status: 0 RUN, 1 STEP-RUN, 2 STOP, 3 PAUSE. */
#define MC_SD203 203
const char *mc_mode_name(int mode);

#endif
