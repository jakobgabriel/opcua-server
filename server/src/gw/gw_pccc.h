/* PCCC over EtherNet/IP: the codec of the "pccc" connector kind (gw_kind_pccc.c) and the
 * pccc-to-opcua bridge. Allen-Bradley SLC 500 and MicroLogix controllers read and write their
 * data files with PCCC commands (the DF1 command set), carried in the CIP service Execute PCCC
 * (0x4B) of the PCCC object (class 0x67) over EtherNet/IP: unconnected in SendRRData, or
 * connected after a Forward Open in SendUnitData.
 *
 * Addresses are data file addresses as RSLogix 500 shows them:
 *     N7:0  N7:0/3  B3:1/12  B3/28  F8:2  L9:0  ST10:1  A11:0  S:1  S:1/5  O:0/2  I:1
 *     T4:0.ACC  T4:0.PRE  T4:0/DN  C5:0.ACC  C5:0/CU  R6:0.LEN  R6:0.POS  R6:0/DN
 * Every number on the wire is little-endian. */
#ifndef GW_PCCC_H
#define GW_PCCC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <cJSON.h>
#include "gw_err.h"

#define PC_PORT 44818
#define PC_ENCAP_HDR 24
#define PC_MAX_ENCAP 4096 /* the largest encapsulation body taken from the network */
#define PC_MAX_BYTES 236  /* the most data bytes of one typed read or write */
#define PC_MAX_FILE 999
#define PC_MAX_ELEMENT 999
#define PC_STRING_SIZE 84 /* ST: a length word and 82 characters */

/* EtherNet/IP encapsulation commands */
enum {
    PC_ENC_REGISTER = 0x65,
    PC_ENC_UNREGISTER = 0x66,
    PC_ENC_RR_DATA = 0x6F,
    PC_ENC_UNIT_DATA = 0x70,
};

/* PCCC file types */
enum {
    PC_FT_OUTPUT = 0x82,
    PC_FT_INPUT = 0x83,
    PC_FT_STATUS = 0x84,
    PC_FT_BIT = 0x85,
    PC_FT_TIMER = 0x86,
    PC_FT_COUNTER = 0x87,
    PC_FT_CONTROL = 0x88,
    PC_FT_INTEGER = 0x89,
    PC_FT_FLOAT = 0x8A,
    PC_FT_STRING = 0x8D,
    PC_FT_ASCII = 0x8E,
    PC_FT_LONG = 0x91,
};

/* PCCC command codes and functions */
enum {
    PC_CMD = 0x0F,
    PC_CMD_REPLY = 0x4F,
    PC_FNC_READ = 0xA2,        /* protected typed logical read with 3 address fields */
    PC_FNC_WRITE = 0xAA,       /* protected typed logical write with 3 address fields */
    PC_FNC_WRITE_MASK = 0xAB,  /* protected typed logical masked write with 3 address fields */
};

typedef enum { PC_INT16, PC_INT32, PC_FLOAT, PC_BOOL, PC_STRING, PC_ASCII } pc_vtype;

typedef struct {
    char letter[3];   /* the file letter(s): N, B, ST, ... */
    uint8_t ftype;    /* PC_FT_... */
    uint16_t file;    /* file number */
    uint16_t element; /* element number */
    int sub;          /* the word of the element (T, C, R: 1 PRE/LEN, 2 ACC/POS; I, O: .<n>), -1 none */
    int bit;          /* bit of the word, -1 none */
    uint8_t esize;    /* bytes of one element */
    pc_vtype vtype;   /* what a read gives */
} pc_addr;

/* Parse an address. Fails with *why (malloc'd). */
bool pc_parse_address(const char *address, pc_addr *out, char **why);
/* The address as RSLogix 500 writes it, for messages. */
void pc_format_address(const pc_addr *a, char *buf, size_t n);
/* The OPC UA datatype a value of the address has ("int16", "int32", "float", "bool", "string"). */
const char *pc_datatype(const pc_addr *a);
/* Can the address be written? When not, why. */
bool pc_writable(const pc_addr *a);
const char *pc_why_readonly(const pc_addr *a);

/* The value of a at offset (a->element - first) * a->esize in data (n bytes of whole elements
 * from element first). NULL with *why (malloc'd) when the data does not hold it. */
cJSON *pc_decode(const pc_addr *a, const uint8_t *data, size_t n, uint16_t first, char **why);

/* A write: the function, the address fields and the data. */
typedef struct {
    uint8_t fnc;      /* PC_FNC_WRITE or PC_FNC_WRITE_MASK */
    uint8_t size;     /* byte size of the data (a masked write: of the data, not the mask) */
    uint8_t data[2 + PC_STRING_SIZE];
    size_t len;       /* bytes of data, the mask included */
} pc_write;
/* Encode v for a; fails with 422 (invalid_request) for a value that does not fit. */
bool pc_encode(const pc_addr *a, const cJSON *v, pc_write *w, gw_err *err);

/* ------------------------------------------------------------ PCCC messages */

/* The function-specific data of a typed read or write: byte size, file number, file type,
 * element, sub-element (numbers above 254 as FF and two bytes). Returns its length. */
size_t pc_address_fields(uint8_t *buf, size_t cap, uint8_t size, uint8_t ftype, uint16_t file, uint16_t element,
                         uint8_t sub);
/* A complete Execute PCCC request (the CIP service, the path to the PCCC object, the requestor
 * ID and the PCCC command): 0 when it does not fit. */
size_t pc_execute(uint8_t *buf, size_t cap, uint16_t vendor, uint32_t serial, uint16_t tns, uint8_t fnc,
                  const uint8_t *data, size_t len);

typedef struct {
    uint8_t cip_status; /* the CIP general status of Execute PCCC */
    uint16_t cip_ext;   /* its first extended status word, 0 when none */
    uint8_t sts;        /* PCCC STS */
    uint8_t ext_sts;    /* EXT STS when STS is 0xF0 */
    uint16_t tns;
    const uint8_t *data;
    size_t len;
} pc_reply;
/* Parse the CIP reply to Execute PCCC. NULL on success, else why it is malformed. */
const char *pc_parse_execute_reply(const uint8_t *msg, size_t n, pc_reply *out);
/* "addressing problem or memory protect rungs (STS 50)", ... into buf. */
const char *pc_sts_text(uint8_t sts, uint8_t ext, char *buf, size_t n);
/* The status of a read says that the processor does not have or give this address. */
static inline bool pc_no_such_address(uint8_t sts, uint8_t ext) {
    return sts == 0x10 || sts == 0x50 || (sts == 0xF0 && (ext == 0x06 || ext == 0x07 || ext == 0x0B || ext == 0x10 || ext == 0x11 || ext == 0x13));
}
const char *pc_cip_status_text(uint8_t status, uint16_t ext, char *buf, size_t n);

/* ------------------------------------------------- EtherNet/IP encapsulation */

typedef struct {
    uint16_t command, length;
    uint32_t session, status;
    uint64_t context;
} pc_encap;
size_t pc_encap_build(uint8_t *buf, size_t cap, uint16_t command, uint32_t session, uint64_t context,
                      const uint8_t *data, size_t len);
/* NULL, or why the header cannot be taken (a length above PC_MAX_ENCAP). */
const char *pc_encap_parse(const uint8_t h[PC_ENCAP_HDR], pc_encap *out);
const char *pc_encap_status_text(uint32_t status);

/* SendRRData: an unconnected message. */
size_t pc_rr_build(uint8_t *buf, size_t cap, const uint8_t *msg, size_t len);
const char *pc_rr_parse(const uint8_t *data, size_t n, const uint8_t **msg, size_t *len);
/* SendUnitData: a connected message with its sequence count. */
size_t pc_unit_build(uint8_t *buf, size_t cap, uint32_t conn_id, uint16_t seq, const uint8_t *msg, size_t len);
const char *pc_unit_parse(const uint8_t *data, size_t n, uint32_t *conn_id, uint16_t *seq, const uint8_t **msg,
                          size_t *len);

/* Forward Open (class 3, to the Message Router) and Forward Close. */
typedef struct {
    uint32_t ot_id, to_id; /* network connection IDs: originator to target (from the reply), target to originator */
    uint16_t serial, vendor;
    uint32_t orig_serial;
} pc_conn;
size_t pc_forward_open(uint8_t *buf, size_t cap, const pc_conn *c, uint32_t rpi_us, uint16_t size);
size_t pc_forward_close(uint8_t *buf, size_t cap, const pc_conn *c);
/* Parse the reply to Forward Open: NULL with c->ot_id set, or why it failed (into buf). */
const char *pc_forward_open_reply(const uint8_t *msg, size_t n, pc_conn *c, char *buf, size_t bn);

/* Get Attributes All of the Identity object, and its reply: the product name and revision. */
size_t pc_identity_request(uint8_t *buf, size_t cap);
bool pc_identity_parse(const uint8_t *msg, size_t n, char *name, size_t cap, int *major, int *minor);

/* The processor mode from status word S:1: "run", "program", ... and whether it is running. */
const char *pc_mode_name(uint16_t s1, char *buf, size_t n);
bool pc_mode_running(uint16_t s1);
bool pc_major_fault(uint16_t s1);

#endif
