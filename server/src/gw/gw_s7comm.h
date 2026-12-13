/* S7comm client for the "s7" connector kind: ISO-on-TCP (RFC 1006 TPKT, ISO 8073
 * COTP class 0), setup communication, read/write var and the user-data functions
 * the kind needs (system status lists, block lists, block info, session password).
 *
 * Written from the protocol description for this project; it replaces snap7.
 *
 * Reads are planned here: items larger than one reply are split, items are packed
 * into requests as far as the negotiated PDU allows (up to 20 per request), and up
 * to the number of parallel jobs the PLC granted are in flight at once. Replies are
 * matched by PDU reference, so a late reply is dropped, never taken for another.
 *
 * Every reply is checked against the request: header, function, item count,
 * return codes, transport sizes, lengths against what was asked and against the
 * bytes received. A reply that fails a check is S7C_E_PROTO.
 *
 * Results: 0 is success. A negative code means the connection cannot be trusted any
 * more (timeout, I/O, a malformed reply) and must be closed. A positive code is an
 * answer of the PLC (an item or request it refused); the connection stays usable. */
#ifndef GW_S7COMM_H
#define GW_S7COMM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct s7cli s7cli;

/* connection-level errors */
enum {
    S7C_E_TIMEOUT = -1, /* no answer in time */
    S7C_E_IO = -2,      /* the TCP connection broke */
    S7C_E_PROTO = -3,   /* a malformed or unexpected reply */
    S7C_E_CONNECT = -4, /* TCP connect failed */
    S7C_E_REFUSED = -5, /* the PLC refused the ISO connection (rack, slot, TSAP) */
    S7C_E_NOMEM = -6,
};

/* answers of the PLC: S7C_ITEM | the item's return code, S7C_HDR | error class << 8 | code */
#define S7C_ITEM 0x100
#define S7C_HDR 0x10000
enum {
    S7C_R_HW_FAULT = S7C_ITEM | 0x01,
    S7C_R_ACCESS = S7C_ITEM | 0x03, /* object access not allowed (PUT/GET off, optimized DB) */
    S7C_R_RANGE = S7C_ITEM | 0x05,  /* address out of range */
    S7C_R_TYPE = S7C_ITEM | 0x06,   /* data type not supported */
    S7C_R_SIZE = S7C_ITEM | 0x07,   /* data type inconsistent / size mismatch */
    S7C_R_MISSING = S7C_ITEM | 0x0A /* the object does not exist */
};

/* areas and word lengths, as on the wire */
enum { S7C_AREA_I = 0x81, S7C_AREA_Q = 0x82, S7C_AREA_M = 0x83, S7C_AREA_DB = 0x84, S7C_AREA_C = 0x1C, S7C_AREA_T = 0x1D };
enum { S7C_WL_BIT = 0x01, S7C_WL_BYTE = 0x02, S7C_WL_COUNTER = 0x1C, S7C_WL_TIMER = 0x1D };
enum { S7C_CONN_PG = 1, S7C_CONN_OP = 2, S7C_CONN_BASIC = 3 };
enum { S7C_CPU_UNKNOWN = 0, S7C_CPU_STOP = 1, S7C_CPU_RUN = 2 };

#define S7C_MAX_ITEMS 20

typedef struct {
    uint8_t area;    /* S7C_AREA_* */
    uint8_t wordlen; /* S7C_WL_BYTE, S7C_WL_TIMER, S7C_WL_COUNTER (reads); S7C_WL_BIT for one-bit writes */
    uint16_t db;
    int start;     /* byte offset; bit address (byte * 8 + bit) for S7C_WL_BIT; number for timers/counters */
    int amount;    /* units: bytes, timers or counters (2 bytes each); 1 for S7C_WL_BIT */
    uint8_t *data; /* amount units of bytes */
    int result;    /* read: 0 or the code of the first part that failed */
} s7c_item;

/* Connect and negotiate. remote_tsap 0: (type << 8) | rack * 0x20 + slot. NULL on failure, with
 * *code and why set. */
s7cli *s7c_connect(const char *host, int port, uint16_t local_tsap, uint16_t remote_tsap, int pdu_request,
                 int timeout_ms, int *code, char *why, size_t whylen);
uint16_t s7c_tsap(int conn_type, int rack, int slot);
void s7c_close(s7cli *c);
int s7c_pdu(const s7cli *c);  /* negotiated PDU size */
int s7c_jobs(const s7cli *c); /* parallel jobs in use */

/* Read every item (pipelined). Returns 0 or a connection-level code; per-item results in result. */
int s7c_read(s7cli *c, s7c_item *items, size_t n);
/* Write one item; larger than a request allows, it is written in parts. */
int s7c_write(s7cli *c, const s7c_item *item);

/* User data. */
int s7c_szl(s7cli *c, uint16_t id, uint16_t index, uint8_t *out, size_t cap, size_t *len);
int s7c_cpu_state(s7cli *c, int *state);
int s7c_list_dbs(s7cli *c, uint16_t *list, size_t cap, size_t *count);
int s7c_db_size(s7cli *c, int db, int *mc7_size);
int s7c_password(s7cli *c, const char *password);

typedef struct {
    char module_type[33], serial_number[25], as_name[25], module_name[25];
    char order_code[21];
    int fw[3]; /* -1 when unknown */
} s7c_cpu_info;
int s7c_get_cpu_info(s7cli *c, s7c_cpu_info *info); /* SZL 0x001C and 0x0011 */

const char *s7c_strerror(int code, char *buf, size_t len);

/* ---- pure parsers (unit tests and fuzzing). s7 points to the S7 PDU (after COTP). */

typedef struct {
    uint8_t *data; /* where the part goes */
    int bytes;     /* what was asked */
    bool bit;      /* read as a bit (transport size BIT expected) */
    int result;
} s7c_part;
/* Read var reply: 0 or S7C_E_PROTO; per-part results. A header error sets every part's result. */
int s7c_parse_read(const uint8_t *s7, size_t len, uint16_t ref, s7c_part *parts, size_t n);
/* Write var reply for n items: 0, a positive code (first refused item) or S7C_E_PROTO. */
int s7c_parse_write(const uint8_t *s7, size_t len, uint16_t ref, size_t n);
/* User-data reply: 0 (payload, *more), positive (refused) or S7C_E_PROTO. */
int s7c_parse_userdata(const uint8_t *s7, size_t len, uint16_t ref, uint8_t group, uint8_t sub, const uint8_t **payload,
                       size_t *plen, bool *more, uint8_t *seq);
/* Setup communication reply: 0 or S7C_E_PROTO. */
int s7c_parse_setup(const uint8_t *s7, size_t len, uint16_t ref, int *pdu, int *jobs);
/* SZL payloads (header and records, as s7c_szl returns them). */
int s7c_parse_cpu_state(const uint8_t *szl, size_t len);
void s7c_parse_cpu_info(const uint8_t *szl_1c, size_t len1c, const uint8_t *szl_11, size_t len11, s7c_cpu_info *info);
/* A client on a connected socket that has done the ISO connection and the negotiation
 * (unit tests and fuzzing drive the client over a socket pair). Takes the fd. */
s7cli *s7c_on_fd(int fd, int pdu, int jobs, int timeout_ms);
/* Reassembly of COTP data: one TPKT payload (COTP header + data). 0: data at *s7 (len), *eot; else S7C_E_PROTO. */
int s7c_parse_cotp_dt(const uint8_t *tpdu, size_t len, const uint8_t **s7, size_t *s7len, bool *eot);

#endif
