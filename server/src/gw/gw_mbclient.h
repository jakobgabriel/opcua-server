/* The project's own Modbus master (client): Modbus TCP (MBAP) and Modbus RTU on a serial
 * line, written from the Modbus Application Protocol and Serial Line specifications.
 * Used by the "modbus" connector kind only.
 *
 * Functions: read coils (1), read discrete inputs (2), read holding registers (3), read
 * input registers (4), write single coil (5), write single register (6), write multiple
 * coils (15), write multiple registers (16), report server id (17), mask write register (22),
 * read/write multiple registers (23), read device identification (43/14), and any other
 * function as a raw request (on RTU those whose reply length the specification defines: 7, 8,
 * 11, 12, 20, 21, 24). That covers every client function of libmodbus.
 *
 * mbcl_run() sends a batch of requests. On TCP up to max_in_flight of them are in flight at
 * once and replies are matched by transaction id, so a late reply to a request that timed
 * out is recognised and dropped instead of being taken for the next one. On RTU requests go
 * one at a time with the 3.5-character silence between frames, and every frame is checked by
 * CRC, unit and function before use.
 *
 * Nothing from the network is trusted: every length is checked against the request and the
 * bytes received before it is used (the parsers below are fuzzed: fuzz_modbus).
 *
 * Results: 0 is success; a positive value is a failure of that request only (a Modbus
 * exception, a timeout, a CRC error, a malformed or mismatched reply); a negative value
 * (-errno) means the connection is lost. */
#ifndef GW_MBCLIENT_H
#define GW_MBCLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MBCL_MAX_PDU 253        /* function code + data */
#define MBCL_MAX_IN_FLIGHT 16   /* TCP requests in flight at most */
#define MBCL_MAX_READ_REGS 125  /* functions 3, 4 */
#define MBCL_MAX_READ_BITS 2000 /* functions 1, 2 */
#define MBCL_MAX_WRITE_REGS 123 /* function 16 */
#define MBCL_MAX_WRITE_BITS 1968 /* function 15 */
#define MBCL_MAX_RW_WRITE 121    /* function 23: registers written */

/* per-request results */
#define MBCL_E_EXCEPTION(code) (0x100 | (code)) /* the device answered with exception code 1..255 */
#define MBCL_E_TIMEOUT 0x200   /* no (complete) reply in time */
#define MBCL_E_CRC 0x201       /* RTU: the CRC does not match */
#define MBCL_E_BADDATA 0x202   /* a reply that does not answer the request */
#define MBCL_E_REQUEST 0x203   /* a request this client will not send (count out of range) */
#define MBCL_IS_EXCEPTION(rc) ((rc) > 0x100 && (rc) < 0x200)

enum { MBCL_FC_READ_COILS = 1, MBCL_FC_READ_DI = 2, MBCL_FC_READ_HR = 3, MBCL_FC_READ_IR = 4,
       MBCL_FC_WRITE_COIL = 5, MBCL_FC_WRITE_REG = 6, MBCL_FC_WRITE_COILS = 15, MBCL_FC_WRITE_REGS = 16,
       MBCL_FC_REPORT_ID = 17, MBCL_FC_MASK_WRITE = 22, MBCL_FC_READ_WRITE = 23, MBCL_FC_MEI = 43 };

/* Frames as they go over the wire (TCP: MBAP header and PDU; RTU: unit, PDU, CRC). */
typedef void (*mbcl_trace_fn)(void *ctx, bool sent, const uint8_t *frame, size_t n);

typedef struct mbcli mbcli;

typedef struct {
    bool rtu;
    /* TCP */
    const char *host;
    int port;
    int max_in_flight; /* 1..16; 1 for devices that take one request at a time */
    bool auto_in_flight; /* start at 1 and go up to max_in_flight while the device answers well */
    int auto_ceiling;    /* auto: a ceiling learned before (from mbcl_in_flight), 0 none */
    /* RTU */
    const char *device;
    int baud;
    char parity; /* 'N', 'E', 'O' */
    int data_bits, stop_bits;
    bool rs485;          /* the kernel switches the RS-485 driver (TIOCSRS485) */
    int rts;             /* or this client: 0 no, 1 RTS high while sending, -1 RTS low while sending */
    int rts_delay_us;    /* rts: before and after sending */
    int broadcast_delay_ms; /* after a write to unit 0, which nobody answers */
    /* both */
    int timeout_ms;      /* for the first byte of a reply */
    int byte_timeout_ms; /* between bytes of a reply; <= 0: 500 */
    int request_delay_ms; /* before each request (then one at a time) */
    mbcl_trace_fn trace;  /* optional */
    void *trace_ctx;
} mbcl_opts;

/* One request. Reads fill regs[0..count) (bits one per value, 0 or 1); writes send them
 * (functions 5 and 6: regs[0]; 22: regs[0] AND mask, regs[1] OR mask, count 1; 23: reads
 * count registers at addr into regs and writes wcount from wregs at waddr). Functions 17, 43
 * and any other take data (after the function code) and put the reply after the function
 * code into out. */
typedef struct {
    uint8_t unit;
    uint8_t fc;
    uint16_t addr;
    uint16_t count;
    uint16_t *regs;
    uint16_t waddr, wcount; /* 23 */
    const uint16_t *wregs;
    const uint8_t *data; /* raw: the request data */
    size_t data_len;
    uint8_t *out; /* raw: the reply data, out_cap at most; a longer reply is MBCL_E_BADDATA */
    size_t out_cap, out_len;
    int result; /* set by mbcl_run */
} mbcl_req;

/* Connect (TCP) or open and configure the serial port (RTU). NULL with the reason in why. */
mbcli *mbcl_connect(const mbcl_opts *o, char *why, size_t n);
/* A client on a connected socket or an open tty (tests, fuzzing); takes the fd. */
mbcli *mbcl_on_fd(int fd, const mbcl_opts *o);
void mbcl_close(mbcli *c);
/* Whether the serial port can be set to this baud rate. */
bool mbcl_baud_supported(int baud);

/* Run n requests; each gets its result. Returns 0, or the negative error that lost the
 * connection (requests not answered by then get it as their result). */
int mbcl_run(mbcli *c, mbcl_req *r, size_t n);

/* Auto in flight: the current level and the ceiling learned so far (keep it across reconnects). */
void mbcl_in_flight(const mbcli *c, int *level, int *ceiling);

/* Read device identification (43/14): the objects of the category (1 basic, 2 regular, 3
 * extended), following "more follows" across requests. */
typedef struct {
    uint8_t id;
    uint8_t len;
    char value[256];
} mbcl_object;
typedef struct {
    uint8_t conformity;
    size_t n;
    mbcl_object obj[256];
} mbcl_device_id;
/* The result of the last request (0, a per-request failure), or a negative connection error. */
int mbcl_read_device_id(mbcli *c, uint8_t unit, int category, mbcl_device_id *out);

/* Text for a result. */
const char *mbcl_strerror(int rc, char *buf, size_t n);

/* ---- pure codec, exposed for the unit tests and the fuzzer */

/* The request PDU (function code + data) into pdu[MBCL_MAX_PDU]; its length, or 0 when the
 * request is out of range. */
size_t mbcl_pdu_build(const mbcl_req *r, uint8_t *pdu);
/* Check a response PDU against its request and, for reads, fill r->regs. 0, an exception
 * result or MBCL_E_BADDATA. */
int mbcl_pdu_parse(const mbcl_req *r, const uint8_t *pdu, size_t n);
/* Modbus CRC-16 (polynomial 0xA001, initial 0xFFFF), as sent: low byte first. */
uint16_t mbcl_crc16(const uint8_t *p, size_t n);
/* RTU: the length of the response frame that starts with b[0..have): 0 while more bytes are
 * needed to know it, -1 when it cannot be a response to function fc. */
int mbcl_rtu_frame_len(uint8_t fc, const uint8_t *b, size_t have);
/* RTU: whether the reply length of function fc is known, so it can be sent on RTU. */
bool mbcl_rtu_len_known(uint8_t fc);
/* One 43/14 reply (after the function code): adds its objects to out; *more and *next say
 * where to go on. 0 or MBCL_E_BADDATA. */
int mbcl_parse_device_id(const uint8_t *data, size_t n, mbcl_device_id *out, bool *more, uint8_t *next);
/* TCP: check an MBAP header (7 bytes); the PDU length that follows, or -1. */
int mbcl_mbap_parse(const uint8_t *h, uint16_t *tid, uint8_t *unit);

#endif
