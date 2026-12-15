/* The protobuf wire format, as much of it as Sparkplug B payloads use: varints, fixed32,
 * fixed64 and length-delimited fields. Our own code, written from the protobuf encoding
 * documentation; used only by the Sparkplug codec (gw_sp_msg.c).
 *
 * Reading never trusts a length: every field is checked against the bytes that are left,
 * varints longer than 10 bytes (bits past 64 are dropped, as protobuf does), keys longer than
 * 5 bytes or 32 bits, field number 0 and the group wire types (3, 4) are refused. */
#ifndef GW_SP_PB_H
#define GW_SP_PB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { GW_PB_VARINT = 0, GW_PB_FIXED64 = 1, GW_PB_LEN = 2, GW_PB_FIXED32 = 5 };

typedef struct {
    const uint8_t *p, *end;
} gw_pb_rd;

typedef struct {
    uint32_t field;
    int wt;              /* wire type */
    uint64_t v;          /* varint, fixed32 or fixed64 value */
    const uint8_t *data; /* length-delimited: the bytes */
    size_t len;
} gw_pb_field;

static inline gw_pb_rd gw_pb_reader(const void *data, size_t len) {
    const uint8_t *p = data;
    return (gw_pb_rd){p, p ? p + len : p};
}

/* The next field: 1, 0 at the end, -1 when the bytes are not well formed. */
int gw_pb_next(gw_pb_rd *r, gw_pb_field *f);
/* One varint of a packed run; false when malformed. */
bool gw_pb_varint(gw_pb_rd *r, uint64_t *v);
/* How many fields numbered field the message has; with packed, a length-delimited field counts
 * as the varints in it. -1 when the message is not well formed. */
long gw_pb_count(const void *data, size_t len, uint32_t field, bool packed);

/* A growing output buffer; oom is set (and later writes ignored) when memory runs out. */
typedef struct {
    uint8_t *b;
    size_t n, cap;
    bool oom;
} gw_pb_wr;

void gw_pb_put_varint(gw_pb_wr *w, uint32_t field, uint64_t v);
void gw_pb_put_fixed32(gw_pb_wr *w, uint32_t field, uint32_t v);
void gw_pb_put_fixed64(gw_pb_wr *w, uint32_t field, uint64_t v);
void gw_pb_put_bytes(gw_pb_wr *w, uint32_t field, const void *data, size_t len);
void gw_pb_put_str(gw_pb_wr *w, uint32_t field, const char *s);
/* A nested message: begin writes the tag and returns a mark, end puts in the length. */
size_t gw_pb_begin(gw_pb_wr *w, uint32_t field);
void gw_pb_end(gw_pb_wr *w, size_t mark);
void gw_pb_wr_free(gw_pb_wr *w);

#endif
