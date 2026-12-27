/* BACnet/IP (ASHRAE 135, Annex J): addresses, tagged values and frames of the "bacnet" connector
 * kind and the bacnet-to-opcua bridge (own implementation).
 *
 * An address names one property of one object of the device the connector talks to:
 *
 *   <object>:<instance>[.<property>][[<index>]]
 *
 *   analog-input:3                 present-value of AI 3
 *   ai:3   AV:12   bo:1            the short forms ai ao av bi bo bv msi mso msv
 *   device:1234.object-name        any property, by name or number
 *   multi-state-value:2.state-text[1]
 *   130:1.512                      proprietary object types and properties by number
 *
 * Present values of binary objects are booleans, of multi-state objects unsigned integers, of
 * analog objects floats. Other values decode by their application tag: null, boolean, unsigned,
 * signed, real, double, octet string (hex), character string (UTF-8; ISO 8859-1 and UCS-2 are
 * converted), bit string (array of booleans), enumerated, date, time and object identifier
 * ("analog-input:3"). A property holding several values (an array or a list) is a JSON array.
 *
 * Every length in a frame comes from the network and is checked against the bytes received. */
#ifndef GW_BACNET_H
#define GW_BACNET_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

#define BN_PORT 47808
#define BN_MAX_APDU 1476 /* what we accept: BACnet/IP's largest APDU, no segmentation */
#define BN_MAX_FRAME (4 + 6 + 24 + BN_MAX_APDU)
#define BN_NO_INDEX (-1)

/* object types and properties used by the kind */
enum {
    BN_OBJ_AI = 0, BN_OBJ_AO = 1, BN_OBJ_AV = 2, BN_OBJ_BI = 3, BN_OBJ_BO = 4, BN_OBJ_BV = 5,
    BN_OBJ_DEVICE = 8, BN_OBJ_MSI = 13, BN_OBJ_MSO = 14, BN_OBJ_MSV = 19,
};
enum {
    BN_PROP_MODEL_NAME = 70, BN_PROP_OBJECT_LIST = 76, BN_PROP_OBJECT_NAME = 77, BN_PROP_PRESENT_VALUE = 85,
    BN_PROP_STATUS_FLAGS = 111, BN_PROP_SYSTEM_STATUS = 112, BN_PROP_VENDOR_NAME = 121,
};
/* confirmed and unconfirmed services */
enum { BN_SVC_READ_PROPERTY = 12, BN_SVC_RPM = 14, BN_SVC_WRITE_PROPERTY = 15 };
enum { BN_SVC_I_AM = 0, BN_SVC_WHO_IS = 8 };
/* PDU types (high nibble of the first APDU byte) */
enum { BN_PDU_CONFIRMED = 0, BN_PDU_UNCONFIRMED = 1, BN_PDU_SIMPLE_ACK = 2, BN_PDU_COMPLEX_ACK = 3,
       BN_PDU_ERROR = 5, BN_PDU_REJECT = 6, BN_PDU_ABORT = 7 };
/* abort and reject reasons the kind acts on */
enum { BN_ABORT_BUFFER_OVERFLOW = 1, BN_ABORT_SEGMENTATION = 4, BN_ABORT_APDU_TOO_LONG = 11 };
enum { BN_REJECT_UNRECOGNIZED_SERVICE = 9 };

typedef struct {
    uint16_t type;     /* object type, 0..1023 */
    uint32_t instance; /* 0..4194303 */
    uint32_t property;
    int32_t index; /* array index, or BN_NO_INDEX */
} bn_addr;

/* ---- addresses (gw_bacnet.c) */
/* false with *why (malloc'd) when the address is not valid */
bool bn_parse_address(const char *s, bn_addr *a, char **why);
const char *bn_type_name(uint16_t type);   /* NULL for types without a name */
const char *bn_prop_name(uint32_t prop);   /* NULL for properties without a name */
char *bn_object_text(uint16_t type, uint32_t instance); /* "analog-input:3" or "130:1", malloc'd */
bool bn_is_binary(uint16_t type);
bool bn_is_multistate(uint16_t type);
bool bn_is_analog(uint16_t type);

/* How a write encodes its value: from the object type for present-value, from the property
 * otherwise (object-name and description are strings, out-of-service a boolean, limits reals). */
typedef enum { BN_W_NONE, BN_W_REAL, BN_W_BOOL_ENUM, BN_W_UNSIGNED, BN_W_SIGNED, BN_W_BOOL, BN_W_STRING } bn_wtype;
bn_wtype bn_write_type(const bn_addr *a);
const char *bn_why_readonly(const bn_addr *a);

/* ---- tags and values (gw_bacnet_value.c) */
typedef struct {
    uint8_t num;  /* tag number */
    bool ctx;     /* context-specific, else application */
    bool open, close;
    uint8_t lvt;  /* the raw length/value/type bits (an application boolean's value) */
    uint32_t len; /* content bytes (0 for open, close and application booleans) */
    size_t hdr;   /* header bytes */
} bn_tag;

/* The tag at p (n bytes left): false when the header or its content do not fit. */
bool bn_tag_read(const uint8_t *p, size_t n, bn_tag *t);
/* The bytes up to the closing tag that matches the opening tag at p[-...]: p is just after the
 * opening tag; false when it is missing or the nesting is broken. *inner is the content length,
 * *total also counts the closing tag. */
bool bn_constructed(const uint8_t *p, size_t n, uint8_t num, size_t *inner, size_t *total);
/* The value(s) between an opening and closing tag: one value as is, several as an array; NULL
 * with *why (malloc'd) when they cannot be decoded. */
cJSON *bn_decode_values(const uint8_t *p, size_t n, const bn_addr *a, char **why);
bool bn_read_unsigned(const uint8_t *p, uint32_t len, uint64_t *v);

typedef struct {
    uint8_t *b;
    size_t cap, len;
    bool overflow;
} bn_buf;
void bn_put(bn_buf *w, const uint8_t *p, size_t n);
void bn_put_ctx_unsigned(bn_buf *w, uint8_t tag, uint64_t v);
void bn_put_ctx_object(bn_buf *w, uint8_t tag, uint16_t type, uint32_t instance);
void bn_put_open(bn_buf *w, uint8_t tag);
void bn_put_close(bn_buf *w, uint8_t tag);
/* The application-tagged value to write (JSON null relinquishes: a NULL tag); false with *why. */
bool bn_encode_value(bn_buf *w, const bn_addr *a, const cJSON *v, char **why);

/* ---- frames and services (gw_bacnet_frame.c) */
typedef struct {
    bool routed;      /* the device sits behind a BACnet router on network dnet */
    uint16_t dnet;
    uint8_t dlen;     /* 0: broadcast on dnet */
    uint8_t dadr[8];
} bn_route;

/* A BVLC Original-Unicast-NPDU (or -Broadcast-NPDU) carrying apdu: its length, 0 if cap is short. */
size_t bn_frame(uint8_t *out, size_t cap, const bn_route *r, bool expect_reply, bool broadcast, const uint8_t *apdu,
                size_t alen);
/* The APDU of a received datagram (Original-Unicast/Broadcast or Forwarded-NPDU); false for
 * anything else (BVLC results, network layer messages, malformed frames). */
bool bn_parse_frame(const uint8_t *b, size_t n, const uint8_t **apdu, size_t *alen);

typedef struct {
    int type; /* BN_PDU_* */
    uint8_t invoke, service;
    bool segmented; /* a segmented ComplexACK: not supported */
    const uint8_t *data;
    size_t len;
    uint32_t err_class, err_code; /* Error */
    uint8_t reason;               /* Reject, Abort */
} bn_apdu;
bool bn_parse_apdu(const uint8_t *p, size_t n, bn_apdu *out);

/* The four-byte confirmed request header: no segmentation accepted, max APDU 1476. */
void bn_confirmed_header(bn_buf *w, uint8_t invoke, uint8_t service);
void bn_req_read_property(bn_buf *w, const bn_addr *a);
/* ReadPropertyMultiple for the n properties; consecutive ones of the same object share an entry */
void bn_req_rpm(bn_buf *w, const bn_addr *const *list, size_t n);
bool bn_req_write_property(bn_buf *w, const bn_addr *a, const cJSON *v, int priority, char **why);
void bn_req_who_is(bn_buf *w, int64_t instance /* <0: every device */);

/* The value of a ReadProperty ACK, checked against the address asked for. */
cJSON *bn_read_property_ack(const bn_apdu *ap, const bn_addr *a, char **why);

typedef struct {
    bn_addr a;
    bool error;
    uint32_t err_class, err_code;
    const uint8_t *val;
    size_t vlen;
} bn_result;
/* Every result of a ReadPropertyMultiple ACK, in order, at most max; false with *why. */
bool bn_rpm_ack(const bn_apdu *ap, bn_result *out, size_t max, size_t *count, char **why);

/* An I-Am: false when the APDU is not one. */
bool bn_parse_i_am(const uint8_t *p, size_t n, uint32_t *device, uint32_t *max_apdu, uint16_t *vendor);

const char *bn_error_text(uint32_t err_class, uint32_t err_code, char *buf, size_t n);
/* The error code of a read says that the device does not have or give this property. */
static inline bool bn_no_such_property(uint32_t code) {
    return code == 27 || code == 31 || code == 32 || code == 42 || code == 50;
}
const char *bn_reject_text(uint8_t reason);
const char *bn_abort_text(uint8_t reason);
const char *bn_system_status_name(uint32_t status);

#endif
