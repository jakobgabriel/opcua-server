/* Siemens S7CommPlus (S7-1200/1500 symbolic access): the protocol codec, used by
 * the "s7plus" connector kind (gw_kind_s7plus.c, gw_s7plus_conn.c), the unit
 * tests and the fuzzer. No I/O here: everything works on byte buffers.
 *
 * Wire basics. Integers in headers are big endian. Many fields are VLQs: 7 bits
 * per byte, most significant group first, 0x80 = more follows. Signed VLQs use
 * bit 0x40 of the first byte as the sign. 64-bit VLQs carry a 9th byte with all
 * 8 bits when the 8th group still has the continuation bit.
 *
 * A PValue (typed value) is [flags][datatype][value]; flags 0x10/0x20 make it an
 * array (count, then elements), 0x40 a sparse array. Values are turned into the
 * raw big-endian bytes the PLC keeps in memory (the TIA Portal layouts), which
 * the s7 codec (gw_s7.h) converts to JSON.
 *
 * Every parser takes untrusted input: lengths are checked against what is there,
 * counts are capped before anything is allocated for them, recursion is bounded. */
#ifndef GW_S7PLUS_H
#define GW_S7PLUS_H

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gw_err.h"

/* ------------------------------------------------------------------ bytes */

typedef struct {
    uint8_t *p;
    size_t n, cap;
    bool err; /* sticky: an allocation failed or a limit was hit */
} s7p_buf;

void s7p_put(s7p_buf *b, const void *data, size_t n);
void s7p_u8(s7p_buf *b, uint8_t v);
void s7p_u16(s7p_buf *b, uint16_t v);
void s7p_u32(s7p_buf *b, uint32_t v);
void s7p_vlq32(s7p_buf *b, uint32_t v);
void s7p_svlq32(s7p_buf *b, int32_t v);
void s7p_vlq64(s7p_buf *b, uint64_t v);
void s7p_svlq64(s7p_buf *b, int64_t v);
void s7p_buf_free(s7p_buf *b);

/* VLQ codecs on plain memory: encoders return the length written (out holds 9 bytes);
 * decoders return the bytes consumed or 0 when the input is cut short, too long or
 * out of range. */
int s7p_vlq32_enc(uint32_t v, uint8_t *out);
int s7p_svlq32_enc(int32_t v, uint8_t *out);
int s7p_vlq64_enc(uint64_t v, uint8_t *out);
int s7p_svlq64_enc(int64_t v, uint8_t *out);
size_t s7p_vlq32_dec(const uint8_t *p, size_t n, uint32_t *v);
size_t s7p_svlq32_dec(const uint8_t *p, size_t n, int32_t *v);
size_t s7p_vlq64_dec(const uint8_t *p, size_t n, uint64_t *v);
size_t s7p_svlq64_dec(const uint8_t *p, size_t n, int64_t *v);

/* A cursor over received bytes; any read past the end sets err and returns 0. */
typedef struct {
    const uint8_t *p;
    size_t n, off;
    bool err;
} s7p_rd;

static inline s7p_rd s7p_rd_init(const uint8_t *p, size_t n) { return (s7p_rd){.p = p, .n = n}; }
static inline size_t s7p_left(const s7p_rd *r) { return r->err ? 0 : r->n - r->off; }
uint8_t s7p_get_u8(s7p_rd *r);
uint16_t s7p_get_u16(s7p_rd *r);
uint32_t s7p_get_u32(s7p_rd *r);
uint32_t s7p_get_vlq32(s7p_rd *r);
int32_t s7p_get_svlq32(s7p_rd *r);
uint64_t s7p_get_vlq64(s7p_rd *r);
int64_t s7p_get_svlq64(s7p_rd *r);
const uint8_t *s7p_get_bytes(s7p_rd *r, size_t n); /* NULL (and err) when fewer are left */

/* ------------------------------------------------------------- constants */

enum { S7P_V1 = 1, S7P_V2 = 2, S7P_V3 = 3, S7P_SYSTEM_EVENT = 0xFE };

enum {
    S7P_FN_ERROR = 0x04B1,
    S7P_FN_EXPLORE = 0x04BB,
    S7P_FN_CREATE_OBJECT = 0x04CA,
    S7P_FN_DELETE_OBJECT = 0x04D4,
    S7P_FN_SET_VARIABLE = 0x04F2,
    S7P_FN_SET_MULTI = 0x0542,
    S7P_FN_GET_MULTI = 0x054C,
    S7P_FN_GET_VAR_SUBSTREAMED = 0x0586,
    S7P_FN_INIT_SSL = 0x05B3,
};

/* PValue datatypes */
enum {
    S7P_DT_NULL = 0, S7P_DT_BOOL = 1, S7P_DT_USINT = 2, S7P_DT_UINT = 3, S7P_DT_UDINT = 4, S7P_DT_ULINT = 5,
    S7P_DT_SINT = 6, S7P_DT_INT = 7, S7P_DT_DINT = 8, S7P_DT_LINT = 9, S7P_DT_BYTE = 0x0A, S7P_DT_WORD = 0x0B,
    S7P_DT_DWORD = 0x0C, S7P_DT_LWORD = 0x0D, S7P_DT_REAL = 0x0E, S7P_DT_LREAL = 0x0F, S7P_DT_TIMESTAMP = 0x10,
    S7P_DT_TIMESPAN = 0x11, S7P_DT_RID = 0x12, S7P_DT_AID = 0x13, S7P_DT_BLOB = 0x14, S7P_DT_WSTRING = 0x15,
    S7P_DT_VARIANT = 0x16, S7P_DT_STRUCT = 0x17, S7P_DT_S7STRING = 0x19,
};

/* Softdatatypes: the PLC (TIA Portal) types of the symbols */
enum {
    S7P_SDT_BOOL = 1, S7P_SDT_BYTE = 2, S7P_SDT_CHAR = 3, S7P_SDT_WORD = 4, S7P_SDT_INT = 5, S7P_SDT_DWORD = 6,
    S7P_SDT_DINT = 7, S7P_SDT_REAL = 8, S7P_SDT_DATE = 9, S7P_SDT_TOD = 10, S7P_SDT_TIME = 11, S7P_SDT_S5TIME = 12,
    S7P_SDT_DT = 14, S7P_SDT_ARRAY = 16, S7P_SDT_STRUCT = 17, S7P_SDT_STRING = 19, S7P_SDT_BBOOL = 40,
    S7P_SDT_LREAL = 48, S7P_SDT_ULINT = 49, S7P_SDT_LINT = 50, S7P_SDT_LWORD = 51, S7P_SDT_USINT = 52,
    S7P_SDT_UINT = 53, S7P_SDT_UDINT = 54, S7P_SDT_SINT = 55, S7P_SDT_WCHAR = 61, S7P_SDT_WSTRING = 62,
    S7P_SDT_LTIME = 64, S7P_SDT_LTOD = 65, S7P_SDT_LDT = 66, S7P_SDT_DTL = 67,
};

#define S7P_DB_AREA 0x8A0E0000u     /* access area of DB n: 0x8A0E0000 | n */
#define S7P_PROGRAM_RID 3u          /* the PLC program: lists the data blocks */
#define S7P_TYPE_INFO_RID 537u      /* the OMS type-info container */
#define S7P_DB_CLASS 2574u
#define S7P_MAX_ITEMS 50            /* items per GetMulti/SetMulti request */
#define S7P_MAX_REQUEST 900         /* bytes of payload per request */
#define S7P_MAX_REPLY (16u << 20)   /* a reassembled reply */
#define S7P_MAX_FRAGMENTS 4096
#define S7P_MAX_DEPTH 32            /* nesting of PValues and objects */

/* ------------------------------------------------------------ PValues */

/* Decode the PValue at r into raw big-endian bytes appended to out (NULL: skip it).
 * Fixed-width values keep their width; VLQ-coded ones are packed to theirs (UDINT to
 * 4 bytes, LINT to 8, ...); arrays are their elements in a row, strings and blobs
 * their bytes, a struct its members' bytes. *flags and *dtype (may be NULL) get the
 * header. False on a malformed value, or when out would exceed max bytes. */
bool s7p_pvalue_raw(s7p_rd *r, s7p_buf *out, size_t max, uint8_t *flags, uint8_t *dtype);

/* A scalar PValue of `dtype` from raw big-endian bytes (VLQ types re-encoded): the
 * form SetMulti sends. False when n does not fit the type. */
bool s7p_pvalue_typed(s7p_buf *out, uint8_t dtype, const uint8_t *raw, size_t n);
/* An array PValue [10][dtype][count] of fixed-size elements. */
bool s7p_pvalue_array(s7p_buf *out, uint8_t dtype, const uint8_t *raw, size_t n);

/* --------------------------------------------------------------- frames */

/* A complete request PDU: frame header, the 14-byte request header, the payload (with the
 * integrity id spliced in before its last `tail` bytes when iid >= 0) and the trailer. */
void s7p_request(s7p_buf *out, int version, uint16_t function, uint16_t seq, uint32_t session, uint8_t flags,
                 const uint8_t *payload, size_t n, int64_t iid, size_t tail);
/* Transport flags the reference sends with each function. */
uint8_t s7p_request_flags(uint16_t function);
/* Whether a function counts on the read integrity id (else the write one). */
bool s7p_is_read_function(uint16_t function);

typedef enum { S7P_NEED_MORE, S7P_PDU, S7P_EVENT, S7P_BAD } s7p_unframe_rc;

/* Take the next complete PDU off the front of a received plaintext stream: fragments
 * [72 ver len data] until the trailer [72 ver 00 00]. S7P_PDU: *used bytes form it, its
 * data (all fragments) is in out, *version is set. S7P_EVENT: *used bytes are a
 * SystemEvent whose data is in out. S7P_NEED_MORE: wait for more. S7P_BAD: *why. */
s7p_unframe_rc s7p_unframe(const uint8_t *s, size_t n, size_t *used, int *version, s7p_buf *out, const char **why);

/* SystemEvent data: 0 a confirmation or message, 1 fatal (*rv set), -1 malformed. */
int s7p_system_event(const uint8_t *p, size_t n, int64_t *rv);

typedef struct {
    uint8_t opcode; /* 0x32 response, 0x33 notification */
    uint16_t function, seq;
} s7p_resp;
/* The 10-byte response header; false when shorter. */
bool s7p_resp_header(const uint8_t *p, size_t n, s7p_resp *h);

/* ---------------------------------------------------- requests (payloads) */

typedef struct {
    uint32_t area;      /* 0x8A0E0000|db, or a native area */
    const uint32_t *lids;
    size_t nlids;
    uint32_t crc;
} s7p_item;

/* An object qualifier as V1 (fixed key) or V2 (VLQ key) sessions send it. */
void s7p_object_qualifier(s7p_buf *b, bool v1, uint32_t key);
void s7p_build_init_ssl(s7p_buf *payload);
/* CreateObject of a NullServerSession; `name` identifies the client to the PLC. */
void s7p_build_create_object(s7p_buf *payload, const char *name);
/* The session setup: echo the ServerSessionVersion (without its device string). */
void s7p_build_setup(s7p_buf *payload, uint32_t session, const uint8_t *ssv, size_t n, bool v1);
void s7p_build_get_multi(s7p_buf *payload, const s7p_item *items, size_t n, bool v1);
/* values[i]: the encoded PValue of item i */
void s7p_build_set_multi(s7p_buf *payload, const s7p_item *items, const s7p_buf *values, size_t n, bool v1);
size_t s7p_item_size(const s7p_item *it); /* bytes of its address */
void s7p_build_explore(s7p_buf *payload, uint32_t id, const uint32_t *attrs, size_t nattrs);
void s7p_build_gvs(s7p_buf *payload, uint32_t session, uint32_t address);
void s7p_build_set_variable(s7p_buf *payload, uint32_t session, uint32_t address, const uint8_t *value, size_t n);
/* Bytes after the integrity id position: 5 for Explore, 4 for the others. */
size_t s7p_integrity_tail(uint16_t function);

/* --------------------------------------------------------- responses */

/* A 64-bit ReturnValue: failed when bit 63 is set; code is the low 16 bits (signed)
 * for source 0, else the low 32 bits. */
typedef struct {
    uint64_t raw;
    bool failed;
    int generic, source;
    int32_t code;
} s7p_rv;
s7p_rv s7p_return_value(uint64_t raw);
const char *s7p_rv_text(s7p_rv rv, char *buf, size_t n); /* "OBJECT_NOT_FOUND (-12)" or the hex */

typedef struct {
    uint64_t return_value;
    uint32_t session;
    uint8_t *ssv;   /* the ServerSessionVersion typed value (malloc'd) or NULL */
    size_t nssv;
    bool fingerprint, challenge; /* the PLC wants the legacy session-key authentication */
} s7p_created;
/* CreateObject reply payload (after the response header). */
bool s7p_parse_create_object(const uint8_t *p, size_t n, s7p_created *out, const char **why);
void s7p_created_free(s7p_created *c);
/* The device string ("1;6ES7 512-1CK01-0AB0;V2.9") from a ServerSessionVersion, into
 * out (NUL-terminated); false when absent. */
bool s7p_paom(const uint8_t *ssv, size_t n, char *out, size_t cap);
typedef enum { S7P_LEGIT_NONE, S7P_LEGIT_LEGACY, S7P_LEGIT_NEW } s7p_legit_mode;
/* Which legitimation a device takes; NONE when its firmware has none, -1 unreadable. */
int s7p_legit_mode_of(const char *paom);

typedef struct {
    bool ok;          /* a value came */
    uint64_t error;   /* else the item's error (0: not answered) */
    s7p_buf raw;
} s7p_result;
/* GetMulti reply for n items: 0 every item answered (some may have errors), -1 the
 * request failed as a whole (*rv), -2 malformed (*why). */
int s7p_parse_get_multi(const uint8_t *p, size_t n, s7p_result *res, size_t nitems, uint64_t *rv, const char **why);
/* SetMulti reply: errors[i] = 0 or the item's error. Same return codes. */
int s7p_parse_set_multi(const uint8_t *p, size_t n, uint64_t *errors, size_t nitems, uint64_t *rv, const char **why);
/* GetVarSubStreamed reply: the protection level (scalar UDInt); false if absent. */
bool s7p_parse_protection_level(const uint8_t *p, size_t n, uint32_t *level);
/* GetVarSubStreamed reply: the bytes of a BLOB or USINT array (the challenge). */
bool s7p_parse_gvs_bytes(const uint8_t *p, size_t n, s7p_buf *out);

/* ------------------------------------------------------- the program */

typedef struct {
    uint32_t rid; /* 0x8A0E0000 | number */
    char *name;
} s7p_db;
/* The data blocks of a program explore reply (malloc'd array, at most 65535). */
bool s7p_parse_program(const uint8_t *p, size_t n, s7p_db **dbs, size_t *ndbs, const char **why);
void s7p_dbs_free(s7p_db *dbs, size_t n);

/* One member of a type (a struct, UDT or DB interface). */
typedef struct {
    char *name;
    uint32_t lid, crc;
    uint8_t sdt;        /* softdatatype */
    uint16_t slen;      /* STRING/WSTRING declared length */
    uint8_t bit;        /* optimized bit offset (for describe) */
    uint32_t offset;    /* optimized byte offset (for describe) */
    bool has_rel;       /* a struct: members in type `relation` */
    uint32_t relation;
    int ndims;          /* 0 scalar, 1..6 array */
    bool mdim;
    int32_t lower[6];   /* mdim: [0] is the last declared dimension (varies fastest) */
    uint32_t count[6];
    uint32_t total;     /* elements */
} s7p_member;

typedef struct {
    uint32_t rid;
    uint32_t tcom_size;
    s7p_member *m;
    size_t n;
} s7p_type;

typedef struct {
    s7p_type *t; /* sorted by rid */
    size_t n;
} s7p_types;

/* Explore reply of the type-info container. */
bool s7p_parse_types(const uint8_t *p, size_t n, s7p_types *out, const char **why);
void s7p_types_free(s7p_types *t);
const s7p_type *s7p_type_find(const s7p_types *t, uint32_t rid);

/* ------------------------------------------------------- symbol names */

/* A symbolic address: "Data".temperature, Data.temperature, "Motor_DB".speed[2],
 * DB.s[1,2].x. Names may be quoted ("..." with "" for a quote inside); an unquoted
 * name runs to the next '.', '[' or end. Indices are integers separated by ','. */
typedef struct {
    char *name;       /* NULL for an index */
    int32_t idx[6];
    int nidx;
} s7p_part;
typedef struct {
    s7p_part *p;
    size_t n;
} s7p_path;
bool s7p_path_parse(const char *s, s7p_path *out, char **why);
void s7p_path_free(s7p_path *p);
/* The canonical form: "DB".a.b[1,2] (quotes only around the data block). */
char *s7p_path_format(const s7p_path *p, size_t nparts);

/* What a resolved symbol is. */
typedef enum { S7P_SYM_LEAF, S7P_SYM_STRUCT, S7P_SYM_ARRAY } s7p_sym_kind;
typedef struct {
    s7p_sym_kind kind;
    uint32_t area;
    uint32_t lids[64];
    size_t nlids;
    uint32_t crc;
    const s7p_member *m;  /* the member (NULL for the data block itself) */
    const s7p_type *type; /* STRUCT: its members' type */
    bool element;         /* an array element */
} s7p_sym;
/* Resolve path parts [1..n) under a data block (rid, its type). */
bool s7p_resolve(const s7p_types *types, uint32_t db_rid, const s7p_type *db_type, const s7p_path *path,
                 s7p_sym *out, char **why);
/* Access id of an array element from the indices (label order), or -1 with *why. */
int64_t s7p_element_id(const s7p_member *m, const int32_t *idx, int nidx, const char **why);

/* --------------------------------------------------------------- values */

/* Name and gw datatype of a softdatatype ("Real", "float"); NULL for one without a value. */
const char *s7p_sdt_name(int sdt);
const char *s7p_sdt_datatype(int sdt);
/* Raw bytes -> JSON; NULL with *why when they are not a value of the type. */
cJSON *s7p_decode_value(int sdt, const uint8_t *raw, size_t n, const char **why);
/* JSON -> the PValue SetMulti sends (`slen`: the declared length of a string). */
bool s7p_encode_value(int sdt, int slen, const cJSON *value, s7p_buf *pvalue, gw_err *err);
/* A DTL: its 8 members' raw values (YEAR UINT, MONTH..SECOND USINT, NANOSECOND UDINT) <-> JSON. */
extern const char *const s7p_dtl_members[8];
cJSON *s7p_dtl_decode(const s7p_buf raw[8], const char **why);
bool s7p_dtl_encode(const cJSON *value, s7p_buf pvalues[8], gw_err *err);

/* ------------------------------------------------------------ legitimation */

/* SHA-1(password) XOR challenge, sent to ServerSessionResponse (304). */
bool s7p_legit_legacy(const char *password, const uint8_t *challenge, size_t n, uint8_t out[20]);
/* AES-256-CBC (key SHA-256(oms secret), IV the challenge) of the credentials struct. */
bool s7p_legit_new(const char *password, const uint8_t *challenge, size_t n, const uint8_t oms[32], s7p_buf *out);

#endif
