/* Internal to the S7 address and value codec (gw_s7*.c): the UDT layout structures and the
 * helpers its parts share. Not for other modules: use gw_s7.h. */
#ifndef GW_S7_INT_H
#define GW_S7_INT_H

#include "gw_s7.h"

#define S7_NAME_MAX 128

#define S7_MAX_DIMS 6
#define S7_MAX_DEPTH 32

typedef struct {
    char *name;
    s7_type type; /* S7_UDT: sub */
    int len;
    char *ref;           /* UDT name until resolved */
    s7_struct *sub;
    int ndims;           /* 0: not an array */
    int lo[S7_MAX_DIMS], n[S7_MAX_DIMS];
    long total;          /* elements (1 when not an array) */
    long offset;         /* bits from the start of the struct */
    bool placed;         /* explicit offset */
} s7_member;

struct s7_struct {
    char *name;  /* NULL: an inline STRUCT */
    char *where; /* "file:line" or "types/<name>", for messages */
    s7_member *m;
    int n, cap;
    int size;       /* bytes, even */
    int fixed_size; /* explicit "size"; 0: computed */
    int state;      /* 0 new, 1 being laid out, 2 done */
};

struct s7_udts {
    gw_map *by_name; /* lower-case name -> s7_struct */
    s7_struct **all;
    size_t n, cap;
};

int s7i_scalar_size(s7_type t, int len, const s7_struct *udt);
long s7i_stride_bits(s7_type t, int len, const s7_struct *udt);
bool s7i_fail(char **why, char *msg);
bool s7i_digits(const char **p, long hi, long *out);
int s7i_elementary(const char *name);
bool s7i_parse_typestr(const char *s, s7_type *type, int *len, int *count, char ref[S7_NAME_MAX + 1], char **why);
cJSON *s7i_decode_composite(const s7_addr *a, const uint8_t *b);
s7_struct *s7i_new_struct(s7_udts *u, const char *name, char *where);
bool s7i_name_struct(s7_udts *u, s7_struct *s, char **why);
s7_member *s7i_add_member(s7_struct *s, const char *name, char **why);

#endif
