/* Sparkplug B payload messages (Payload, Metric, PropertySet, DataSet, Template) as C structs,
 * and their protobuf encoding. Written from the field numbers of the Sparkplug B 3.0
 * specification; internal to the Sparkplug codec (gw_sp_codec.c, gw_sp_value.c).
 *
 * Decoding: lengths are checked against the input, nesting is limited to GW_SPM_MAX_DEPTH, and
 * as in Google's protobuf, unknown fields and known fields with the wrong wire type are skipped.
 * What is not used by the gateway (MetaData, Template parameters, Payload.body, extensions) is skipped.
 * Everything a decode or an encode allocates lives in one arena, freed at once. */
#ifndef GW_SP_MSG_H
#define GW_SP_MSG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GW_SPM_MAX_DEPTH 32

typedef struct gw_spm_block gw_spm_block;
typedef struct {
    gw_spm_block *head;
} gw_spm_arena;

void *gw_spm_alloc(gw_spm_arena *a, size_t n); /* zeroed; NULL when memory runs out */
char *gw_spm_strn(gw_spm_arena *a, const void *s, size_t n);
char *gw_spm_str(gw_spm_arena *a, const char *s); /* "" for NULL */
void gw_spm_arena_free(gw_spm_arena *a);

typedef struct gw_spm_pset gw_spm_pset;
typedef struct gw_spm_psetlist gw_spm_psetlist;
typedef struct gw_spm_dataset gw_spm_dataset;
typedef struct gw_spm_template gw_spm_template;

/* The value oneof of Metric, PropertyValue and DataSetValue. */
enum {
    GW_SPV_NONE, GW_SPV_INT, GW_SPV_LONG, GW_SPV_FLOAT, GW_SPV_DOUBLE, GW_SPV_BOOL, GW_SPV_STRING,
    GW_SPV_BYTES, GW_SPV_DATASET, GW_SPV_TEMPLATE, GW_SPV_PSET, GW_SPV_PSETLIST
};

typedef struct {
    int kind;
    union {
        uint32_t i;
        uint64_t l;
        float f;
        double d;
        bool b;
        char *s;
        struct {
            uint8_t *data;
            size_t len;
        } bytes;
        gw_spm_dataset *ds;
        gw_spm_template *tp;
        gw_spm_pset *ps;
        gw_spm_psetlist *psl;
    };
} gw_spm_value;

typedef struct {
    char *name; /* NULL when absent */
    bool has_alias, has_timestamp, has_datatype;
    uint64_t alias, timestamp;
    uint32_t datatype;
    bool is_historical, is_transient, is_null;
    gw_spm_pset *properties; /* NULL when absent */
    gw_spm_value v;
} gw_spm_metric;

typedef struct {
    bool has_type;
    uint32_t type;
    bool is_null;
    gw_spm_value v;
} gw_spm_pvalue;

struct gw_spm_pset {
    char **keys;
    size_t n_keys;
    gw_spm_pvalue *values;
    size_t n_values;
};

struct gw_spm_psetlist {
    gw_spm_pset *sets;
    size_t n;
};

typedef struct {
    gw_spm_value *elements;
    size_t n;
} gw_spm_row;

struct gw_spm_dataset {
    bool has_num_of_columns;
    uint64_t num_of_columns;
    char **columns;
    size_t n_columns;
    uint32_t *types;
    size_t n_types;
    gw_spm_row *rows;
    size_t n_rows;
};

struct gw_spm_template {
    gw_spm_metric *metrics;
    size_t n_metrics;
};

typedef struct {
    bool has_timestamp, has_seq;
    uint64_t timestamp, seq;
    gw_spm_metric *metrics;
    size_t n_metrics;
    char *uuid; /* NULL when absent */
} gw_spm_payload;

/* false when the bytes are not a well-formed Payload (or memory runs out). */
bool gw_spm_unpack(gw_spm_arena *a, const void *data, size_t len, gw_spm_payload *out);
/* Just the seq field, without decoding the metrics; -1 when absent or malformed. */
int gw_spm_peek_seq(const void *data, size_t len);
/* malloc'd bytes, NULL when memory runs out. */
uint8_t *gw_spm_pack(const gw_spm_payload *p, size_t *len);

#endif
