/* EtherNet/IP and CIP codec (Logix tag services), used by the "cip" connector kind, the
 * cip-to-opcua bridge and the unit tests. No I/O here.
 *
 * Address: "<tag>[.<member>...][[i[,j[,k]]]][.<bit>][{<count>}][:<type>]"
 *   tag     a controller tag, or "Program:<program>.<tag>"
 *   member  a structure member; any name may carry indexes: Line.Motor[2].Amps, Grid[1,2]
 *   bit     a number as the last member: bit 0..63 of an integer (Status.3)
 *   count   elements read from the last index on: Speeds[0]{10} (1..CIP_MAX_ELEMENTS)
 *   type    BOOL SINT INT DINT LINT USINT UINT UDINT ULINT REAL LREAL STRING (any case):
 *           the type to write before the controller has reported one
 *
 * All integers on the wire are little-endian. Every length read from the network is checked
 * against the buffer it came in. */
#ifndef GW_CIP_H
#define GW_CIP_H

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gw_err.h"

#define CIP_ENCAP_HDR 24
#define CIP_MAX_PACKET 4000      /* the largest CIP request or reply the connector builds or accepts */
#define CIP_MAX_FRAME (CIP_MAX_PACKET + 64) /* an encapsulation data length beyond this ends the connection */
#define CIP_MAX_EPATH 252        /* bytes of a tag path (the path size byte counts words) */
#define CIP_MAX_ELEMENTS 10000   /* elements of one read */
#define CIP_MAX_VALUE (CIP_MAX_ELEMENTS * 8) /* bytes of one value (fragmented reads) */
#define CIP_MAX_DEPTH 8          /* nesting of structures */

/* encapsulation commands */
#define CIP_REGISTER_SESSION 0x0065
#define CIP_UNREGISTER_SESSION 0x0066
#define CIP_SEND_RR_DATA 0x006F

/* services */
#define CIP_GET_ATTRIBUTES_ALL 0x01
#define CIP_GET_ATTRIBUTE_LIST 0x03
#define CIP_MULTIPLE_SERVICE 0x0A
#define CIP_GET_ATTRIBUTE_SINGLE 0x0E
#define CIP_READ_TAG 0x4C
#define CIP_WRITE_TAG 0x4D
#define CIP_READ_MODIFY_WRITE 0x4E
#define CIP_READ_TAG_FRAGMENTED 0x52
#define CIP_UNCONNECTED_SEND 0x52 /* to the Connection Manager */
#define CIP_GET_INSTANCE_ATTRIBUTE_LIST 0x55
#define CIP_READ_TEMPLATE 0x4C /* Read on the Template object */

/* general status */
#define CIP_OK 0x00
#define CIP_PARTIAL 0x06
#define CIP_EMBEDDED_ERROR 0x1E

/* atomic types */
#define CIP_BOOL 0xC1
#define CIP_SINT 0xC2
#define CIP_INT 0xC3
#define CIP_DINT 0xC4
#define CIP_LINT 0xC5
#define CIP_USINT 0xC6
#define CIP_UINT 0xC7
#define CIP_UDINT 0xC8
#define CIP_ULINT 0xC9
#define CIP_REAL 0xCA
#define CIP_LREAL 0xCB
#define CIP_DWORD 0xD3
#define CIP_STRUCT 0x02A0          /* reply type of a structure, followed by its handle */
#define CIP_STRING_HANDLE 0x0FCE   /* the built-in STRING */
#define CIP_TYPE_STRING 0x1000     /* address type suffix STRING (not a wire code) */

/* ------------------------------------------------------------------ addresses */

typedef struct {
    uint8_t epath[CIP_MAX_EPATH]; /* the request path: symbol and element segments */
    size_t eplen;
    int bit;        /* 0..63, or -1 */
    int count;      /* elements, 1 unless {n} */
    bool has_count; /* {n} given: the value is an array */
    uint16_t type;  /* the type suffix (CIP_BOOL.., CIP_TYPE_STRING), or 0 */
    bool program;   /* program-scoped */
} cip_addr;

bool cip_parse_address(const char *address, cip_addr *out, char **why);
uint16_t cip_type_parse(const char *name);       /* "DINT" -> CIP_DINT; 0 when unknown */
const char *cip_type_name(uint16_t type);        /* never NULL ("STRUCT" for others) */
int cip_type_size(uint16_t type);                /* bytes of an atomic type, 0 otherwise */
bool cip_type_integer(uint16_t type);

/* A route path "1,0" / "1,0,2,10.0.0.9,1,3" (port,link pairs; a link may be an IPv4 address)
 * into port segments. false with *why (malloc'd). An empty string gives an empty path. */
bool cip_parse_route(const char *route, uint8_t *out, size_t cap, size_t *len, char **why);

/* ------------------------------------------------------------------ framing */

typedef struct {
    uint16_t command, length;
    uint32_t session, status;
    uint64_t context;
} cip_encap;

/* An encapsulation header and data into buf; returns the length, 0 if it does not fit. */
size_t cip_encap_build(uint8_t *buf, size_t cap, uint16_t command, uint32_t session, uint64_t context,
                       const uint8_t *data, size_t len);
/* Parses a 24-byte header. NULL, or a static error for a length beyond CIP_MAX_FRAME. */
const char *cip_encap_parse(const uint8_t h[CIP_ENCAP_HDR], cip_encap *out);
const char *cip_encap_status_text(uint32_t status); /* never NULL */

/* The SendRRData data (CPF: null address item, unconnected data item) around a CIP message. */
size_t cip_rr_build(uint8_t *buf, size_t cap, uint16_t timeout_s, const uint8_t *msg, size_t len);
/* The CIP message in SendRRData reply data; NULL with msg and len set, or a static error. */
const char *cip_rr_parse(const uint8_t *data, size_t n, const uint8_t **msg, size_t *len);

/* service, path size in words, path, data. Returns the length, 0 if it does not fit or the
 * path has an odd length or more than 255 words. */
size_t cip_request(uint8_t *buf, size_t cap, uint8_t service, const uint8_t *path, size_t plen, const uint8_t *data,
                   size_t dlen);
/* A logical path: class, instance (8/16/32-bit), attribute (< 0: none). Returns its length. */
size_t cip_logical_path(uint8_t out[12], uint16_t cls, uint32_t instance, int attribute);
/* Unconnected Send to the Connection Manager around req, with the route path. */
size_t cip_unconnected_send(uint8_t *buf, size_t cap, const uint8_t *req, size_t len, const uint8_t *route,
                            size_t rlen);

typedef struct {
    uint8_t service; /* without the reply bit */
    uint8_t status;
    uint16_t ext;    /* the first extended status word, or 0 */
    const uint8_t *data;
    size_t len;
} cip_reply;

/* A CIP reply (reply bit set, extended status inside the buffer); false otherwise. */
bool cip_parse_reply(const uint8_t *buf, size_t n, cip_reply *out);
const char *cip_status_text(uint8_t status, uint16_t ext);
/* The status of a read says that the controller does not have or give this tag. */
static inline bool cip_no_such_tag(uint8_t status, uint16_t ext) {
    return status == 0x04 || status == 0x05 || status == 0x0F || status == 0x16 || status == 0x26 ||
           (status == 0xFF && (ext == 0x2104 || ext == 0x2105 || ext == 0x2107));
} /* never NULL */

/* Multiple Service Packet to the Message Router around n requests. Returns 0 if it does not fit. */
size_t cip_msp_build(uint8_t *buf, size_t cap, const uint8_t *const *reqs, const size_t *lens, int n);
/* The n replies of a Multiple Service Packet reply (status OK or EMBEDDED_ERROR); false with
 * *why when the count is not n or an offset lies outside the data. */
bool cip_msp_parse(const cip_reply *r, cip_reply *out, int n, const char **why);

/* ------------------------------------------------------------------ identity */

typedef struct {
    uint16_t vendor, device_type, product_code;
    uint8_t major, minor;
    uint16_t status;
    uint32_t serial;
    char name[33];
} cip_identity;

bool cip_identity_parse(const uint8_t *d, size_t n, cip_identity *out);
bool cip_major_fault(uint16_t status);
/* Rockwell (vendor 1): 1 when the controller is in PROGRAM mode, 0 in RUN, -1 unknown */
int cip_logix_program(uint16_t vendor, uint16_t status);

/* ------------------------------------------------------------------ tag list */

typedef struct {
    uint32_t instance;
    char name[128];
    uint16_t type;   /* symbol type word */
    uint32_t dims[3];
} cip_symbol;

/* Calls cb for each entry of a Get Instance Attribute List reply (attributes 1, 2, 8). Returns
 * the number of entries, -1 when an entry is cut off or a name is too long (*why). *last: the
 * last instance seen. */
int cip_symbols_parse(const uint8_t *d, size_t n, void (*cb)(void *ctx, const cip_symbol *s), void *ctx,
                      uint32_t *last, const char **why);
bool cip_symbol_struct(uint16_t type);  /* bit 15 */
bool cip_symbol_system(uint16_t type);  /* bit 12 */
int cip_symbol_dims(uint16_t type);     /* 0..3 */
uint16_t cip_symbol_template(uint16_t type); /* bits 0..11 of a structure */
uint16_t cip_symbol_atomic(uint16_t type);   /* bits 0..7 */
/* Whether a tag of the list is a user tag (not system, not module, Map:, Task:, __ ...). */
bool cip_symbol_user(const cip_symbol *s);

/* ------------------------------------------------------------------ templates */

typedef struct {
    char name[64];
    uint16_t type;   /* member type word: atomic, or bit 15 + template instance */
    uint16_t info;   /* BOOL: bit number; others: array length (0 scalar) */
    uint32_t offset; /* byte offset in the structure */
    bool hidden;     /* __..., ZZZZZZZZZZ... */
} cip_member;

typedef struct {
    uint16_t instance, handle;
    uint32_t def_words, size;
    uint16_t nmembers;
    char name[64];
    cip_member *members;
    bool string;       /* LEN + DATA SINT[n]: a string of at most strmax bytes */
    uint32_t strmax, data_off;
} cip_template;

/* Get Attribute List reply of a template (attributes 4, 5, 2, 1). */
bool cip_template_attrs(const uint8_t *d, size_t n, cip_template *t);
/* Read Template data (all of it) into t->members (malloc'd) and t->name; false with *why. */
bool cip_template_parse(const uint8_t *d, size_t n, cip_template *t, const char **why);
void cip_template_free(cip_template *t);
/* The built-in STRING (handle 0x0FCE): LEN DINT, DATA SINT[82]. */
void cip_template_string(cip_template *t);

typedef const cip_template *(*cip_tpl_lookup)(void *ctx, bool by_handle, uint16_t key);

/* Read Tag reply data (type, then data) -> JSON. count elements (an array when as_array).
 * bit >= 0 takes that bit of an integer. Structures are decoded with lookup; NULL with
 * *why (malloc'd) for a reply that does not match. type and handle: the type reported. */
cJSON *cip_decode(const uint8_t *d, size_t n, int count, bool as_array, int bit, cip_tpl_lookup lookup, void *ctx,
                  uint16_t *type, uint16_t *handle, char **why);
/* The Write Tag data (type, [handle], elements, value) for a value of type (handle and tpl for
 * a string structure). false with invalid_request/422 on a value that does not fit. */
bool cip_encode(uint16_t type, uint16_t handle, const cip_template *tpl, int count, bool as_array, const cJSON *v,
                uint8_t *out, size_t cap, size_t *len, gw_err *err);

#endif
