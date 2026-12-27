/* Beckhoff ADS codec, used by the "ads" connector kind, the ads-to-opcua bridge and
 * the unit tests. No I/O here.
 *
 * Wire format (all little endian). AMS/TCP (port 48898): 2 bytes reserved (0) and a
 * 4-byte length, then the AMS header (32 bytes: target NetId and port, source NetId
 * and port, command, state flags, data length, error code, invoke id) and the ADS
 * data. Route registration goes over UDP 48899.
 *
 * Addresses are TwinCAT symbol names ("MAIN.counter", "GVL.motor.speed",
 * "GVL.levels[3]", "GVL.grid[1,2]") or raw "ig=<n>,io=<n>:<type>" with numbers in
 * decimal or 0x-hex. Symbol names are case-insensitive, as in TwinCAT.
 *
 * Values follow the IEC 61131-3 type the PLC reports: integers and reals are numbers,
 * BOOL is a bool, STRING (Windows-1252 in the PLC) and WSTRING (UTF-16) are UTF-8
 * strings, TIME and TOD are milliseconds, LTIME and LTOD milliseconds with fractions,
 * DATE, DT, LDATE and LDT RFC 3339 strings, enums their number. Structures are JSON
 * objects and arrays JSON arrays (nested for more dimensions), decoded with the
 * datatype table. */
#ifndef GW_ADS_H
#define GW_ADS_H

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ADS_TCP_PORT 48898
#define ADS_UDP_PORT 48899
#define ADS_TCP_HDR 6
#define ADS_AMS_HDR 32
#define ADS_HDR (ADS_TCP_HDR + ADS_AMS_HDR)
#define ADS_MAX_FRAME (64u << 20) /* refuse anything larger from a peer */
#define ADS_MAX_DEPTH 16          /* nesting of types and of decoded values */

enum {
    ADS_CMD_DEVINFO = 1,
    ADS_CMD_READ = 2,
    ADS_CMD_WRITE = 3,
    ADS_CMD_STATE = 4,
    ADS_CMD_CONTROL = 5,
    ADS_CMD_ADDNOTE = 6,
    ADS_CMD_DELNOTE = 7,
    ADS_CMD_NOTE = 8,
    ADS_CMD_READWRITE = 9,
};
#define ADS_FLAG_RESPONSE 0x0001
#define ADS_FLAG_COMMAND 0x0004 /* an ADS command over TCP */

/* index groups */
#define ADSIG_SYM_HNDBYNAME 0xF003
#define ADSIG_SYM_VALBYHND 0xF005
#define ADSIG_SYM_RELEASEHND 0xF006
#define ADSIG_SYM_INFOBYNAMEEX 0xF009
#define ADSIG_SYM_VERSION 0xF008
#define ADSIG_SYM_UPLOAD 0xF00B
#define ADSIG_SYM_DT_UPLOAD 0xF00E
#define ADSIG_SYM_UPLOADINFO2 0xF00F
#define ADSIG_SUMUP_READ 0xF080
#define ADSIG_SUMUP_WRITE 0xF081
#define ADSIG_SUMUP_READWRITE 0xF082

/* ADS states (ReadState) */
#define ADS_STATE_RUN 5
#define ADS_STATE_STOP 6
#define ADS_STATE_ERROR 11
#define ADS_STATE_CONFIG 15

/* transmission modes */
#define ADS_TRANS_CYCLIC 3
#define ADS_TRANS_ONCHANGE 4

/* error codes the connector treats specially */
#define ADSERR_TARGET_PORT 0x0006
#define ADSERR_TARGET_MACHINE 0x0007
#define ADSERR_SRV_NOT_SUPP 0x0701
#define ADSERR_INVALID_GROUP 0x0702
#define ADSERR_INVALID_OFFSET 0x0703
#define ADSERR_INVALID_ACCESS 0x0704
#define ADSERR_INVALID_SIZE 0x0705
#define ADSERR_SYMBOL_NOT_FOUND 0x0710
#define ADSERR_SYMBOL_VERSION 0x0711
#define ADSERR_NO_MORE_NOTES 0x0716
/* The code of a read says that the PLC does not have or give this address. */
static inline bool ads_no_such_address(uint32_t code) {
    return (code >= ADSERR_INVALID_GROUP && code <= ADSERR_INVALID_SIZE) || code == 0x070C || code == ADSERR_SYMBOL_NOT_FOUND ||
           code == 0x0721 || code == 0x0723;
}

/* ADS data types (ADST_*) as the symbol table reports them */
enum {
    ADST_VOID = 0, ADST_INT16 = 2, ADST_INT32 = 3, ADST_REAL32 = 4, ADST_REAL64 = 5,
    ADST_INT8 = 16, ADST_UINT8 = 17, ADST_UINT16 = 18, ADST_UINT32 = 19, ADST_INT64 = 20,
    ADST_UINT64 = 21, ADST_STRING = 30, ADST_WSTRING = 31, ADST_REAL80 = 32, ADST_BIT = 33,
    ADST_BIGTYPE = 65,
};

/* --------------------------------------------------------------- AMS */

typedef struct {
    uint8_t b[6];
} ads_netid;
bool ads_netid_parse(const char *s, ads_netid *out); /* "a.b.c.d.e.f" */
const char *ads_netid_format(const ads_netid *n, char buf[24]);

typedef struct {
    ads_netid target, source;
    uint16_t target_port, source_port;
    uint16_t cmd, flags;
    uint32_t len, error, invoke;
} ads_hdr;

typedef struct {
    uint8_t *p;
    size_t n, cap;
    bool err; /* out of memory: the buffer is unusable */
} ads_buf;
void ads_buf_free(ads_buf *b);
void ads_put_u8(ads_buf *b, uint8_t v);
void ads_put_u16(ads_buf *b, uint16_t v);
void ads_put_u32(ads_buf *b, uint32_t v);
void ads_put(ads_buf *b, const void *p, size_t n);
uint16_t ads_u16(const uint8_t *p);
uint32_t ads_u32(const uint8_t *p);
uint64_t ads_u64(const uint8_t *p);

/* A whole AMS/TCP frame: header (h->len is set from data) and data. */
void ads_frame(ads_buf *out, const ads_hdr *h, const void *data, size_t n);
/* Bytes of the frame starting at p: 0 when more bytes are needed, SIZE_MAX when the
 * stream is not AMS/TCP or the frame is too large. */
size_t ads_frame_size(const uint8_t *p, size_t n);
/* Parse one complete frame (as ads_frame_size measured); *data points into p. */
bool ads_parse_frame(const uint8_t *p, size_t n, ads_hdr *h, const uint8_t **data, size_t *dn);

/* What an ADS error code means, for messages ("symbol not found"). */
const char *ads_error_text(uint32_t code);

/* --------------------------------------------------------------- sum commands */

typedef struct {
    uint32_t ig, io, len;
} ads_item;

/* SUMUP_READ request data (ReadWrite with index offset n): the items. The reply holds
 * n result codes, then each item's data in order. */
void ads_sum_read_req(ads_buf *out, const ads_item *items, size_t n);
uint32_t ads_sum_read_reply_len(const ads_item *items, size_t n);
/* Split a reply: errs[i] and data[i] (NULL when errs[i]). false when malformed. */
bool ads_sum_read_parse(const uint8_t *p, size_t n, const ads_item *items, size_t k, uint32_t *errs,
                        const uint8_t **data);
/* SUMUP_WRITE: items, then their data concatenated. The reply holds n result codes. */
void ads_sum_write_req(ads_buf *out, const ads_item *items, const uint8_t *const *data, size_t n);
bool ads_sum_codes_parse(const uint8_t *p, size_t n, size_t k, uint32_t *errs);
/* SUMUP_READWRITE of INFOBYNAMEEX for k names. The reply holds per name a result code
 * and a length, then the data of each. */
void ads_sum_info_req(ads_buf *out, const char *const *names, size_t k);
uint32_t ads_sum_info_reply_len(size_t k);
bool ads_sum_rw_parse(const uint8_t *p, size_t n, size_t k, uint32_t *errs, const uint8_t **data, uint32_t *lens);

/* --------------------------------------------------------------- symbols and types */

typedef struct {
    uint32_t ig, io, size, adst, flags;
    char *name, *type, *comment;
} ads_symbol;
void ads_symbol_free(ads_symbol *s);
/* One symbol entry (an upload entry or an INFOBYNAMEEX reply). */
bool ads_parse_symbol(const uint8_t *p, size_t n, ads_symbol *out, size_t *used);

typedef struct {
    ads_symbol *s; /* sorted by name, case-insensitive */
    size_t n;
} ads_symbols;
bool ads_parse_symbols(const uint8_t *p, size_t n, ads_symbols *out, char **why);
void ads_symbols_free(ads_symbols *t);
const ads_symbol *ads_symbols_find(const ads_symbols *t, const char *name);
/* The first symbol whose name is >= name (case-insensitive), as an index. */
size_t ads_symbols_lower(const ads_symbols *t, const char *name, size_t len);

typedef struct {
    int32_t lower;
    uint32_t count;
} ads_dim;

typedef struct ads_dtype {
    char *name, *type, *comment;
    uint32_t size, offs, adst, flags;
    uint16_t ndims;
    ads_dim *dims;
    struct ads_dtype *sub; /* members of a structure, in order */
    size_t nsub;
} ads_dtype;

typedef struct {
    ads_dtype *t; /* sorted by name, case-insensitive */
    size_t n;
} ads_dtypes;
bool ads_parse_dtypes(const uint8_t *p, size_t n, ads_dtypes *out, char **why);
void ads_dtypes_free(ads_dtypes *t);
const ads_dtype *ads_dtypes_find(const ads_dtypes *t, const char *name);

/* ---- IEC types */

typedef enum {
    ADS_T_NONE,
    ADS_T_BOOL, ADS_T_BYTE, ADS_T_SINT, ADS_T_USINT, ADS_T_WORD, ADS_T_INT, ADS_T_UINT,
    ADS_T_DWORD, ADS_T_DINT, ADS_T_UDINT, ADS_T_LWORD, ADS_T_LINT, ADS_T_ULINT,
    ADS_T_REAL, ADS_T_LREAL, ADS_T_STRING, ADS_T_WSTRING,
    ADS_T_TIME, ADS_T_LTIME, ADS_T_TOD, ADS_T_LTOD, ADS_T_DATE, ADS_T_DT, ADS_T_LDATE, ADS_T_LDT,
} ads_base;

/* An elementary type by name: "INT", "STRING(80)", "WSTRING", "TIME_OF_DAY" ... ;
 * *len is the declared number of characters of a string (80 when not given). */
ads_base ads_base_parse(const char *type, uint32_t *len);
const char *ads_base_name(ads_base t);
uint32_t ads_base_size(ads_base t, uint32_t len);
/* An elementary type from an ADST code, for raw addresses and types without a name. */
ads_base ads_base_of_adst(uint32_t adst, uint32_t size);

/* "ARRAY [1..3,0..1] OF INT" -> dims and the element type name (malloc'd). */
bool ads_parse_array_type(const char *type, ads_dim *dims, uint16_t *ndims, uint16_t max, char **elem);

/* How a value of `type` (as the PLC names it; `adst` and `size` as reported) is read:
 * the tag datatype ("int16", "string", "json", ...), whether scale/offset apply, and
 * whether a write can encode it. */
typedef struct {
    const char *datatype;
    bool numeric, integral, writable;
    ads_base base; /* ADS_T_NONE for structures, arrays and unknown types */
} ads_typeinfo;
ads_typeinfo ads_type_info(const ads_dtypes *dt, const char *type, uint32_t adst, uint32_t size);

/* Decode `n` bytes as `type`. NULL with *why (malloc'd) when the bytes do not fit. */
cJSON *ads_decode(const ads_dtypes *dt, const char *type, uint32_t adst, const uint8_t *p, size_t n, char **why);
/* Encode a value into exactly `size` bytes (out). Elementary types, enums and aliases
 * of them only. false with *why when it does not fit. */
bool ads_encode(const ads_dtypes *dt, const char *type, uint32_t adst, uint32_t size, const cJSON *v, uint8_t *out,
                char **why);

/* ---- addresses */

typedef struct {
    bool raw;               /* ig=,io= form */
    uint32_t ig, io;        /* raw */
    char *type;             /* raw: the IEC type name (malloc'd) */
    uint32_t size;          /* raw: from the type */
    char *name;             /* symbol: the name as given, trimmed (malloc'd) */
} ads_addr;
bool ads_parse_address(const char *address, ads_addr *out, char **why);
void ads_addr_free(ads_addr *a);

/* A symbol path split into parts: "GVL.grid[1,2].x" -> GVL | grid [1,2] | x. */
typedef struct {
    char *name;
    int32_t idx[6];
    int nidx; /* 0: a member, else an index into the previous part's array */
} ads_part;
typedef struct {
    ads_part *p;
    size_t n;
} ads_path;
bool ads_path_parse(const char *s, ads_path *out, char **why);
void ads_path_free(ads_path *p);

/* --------------------------------------------------------------- notifications */

/* The data of a DeviceNotification command: stamps of samples. cb is called for
 * each sample with the stamp's time (epoch ms). false when malformed. */
typedef void (*ads_sample_cb)(void *ctx, int64_t ts_ms, uint32_t handle, const uint8_t *data, uint32_t len);
bool ads_parse_notification(const uint8_t *p, size_t n, ads_sample_cb cb, void *ctx);
/* AddDeviceNotification request data; times in ms (sent in 100 ns units). */
void ads_addnote_req(ads_buf *out, uint32_t ig, uint32_t io, uint32_t len, uint32_t mode, uint32_t max_delay_ms,
                     uint32_t cycle_ms);
int64_t ads_filetime_ms(uint64_t ft);

/* --------------------------------------------------------------- route registration */

/* The UDP "add route" request TwinCAT's dialog sends: our NetId and address under a
 * route name, with the target's administrator credentials. */
void ads_route_req(ads_buf *out, uint32_t invoke, const ads_netid *ours, const char *route_name, const char *host,
                   const char *username, const char *password, bool temporary);
/* The reply: true when it is the answer to `invoke`; *code 0 when the route was added. */
bool ads_route_reply(const uint8_t *p, size_t n, uint32_t invoke, uint32_t *code);

#endif
