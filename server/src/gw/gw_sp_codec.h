/* Sparkplug B 3.0 encoding: topics, datatypes, metric values, properties,
 * quality and payloads (own protobuf encoding: gw_sp_msg.c, gw_sp_pb.c).
 *
 * Values are tag values (cJSON): integers as numbers, Float/Double as float
 * numbers, DateTime as RFC 3339 strings, Bytes as base64, arrays as JSON
 * arrays, DataSet as {columns, types, rows}, Template as {member: value}. */
#ifndef GW_SP_CODEC_H
#define GW_SP_CODEC_H

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gw_value.h"

#define GW_SP_NAMESPACE "spBv1.0"
#define GW_SP_REBIRTH "Node Control/Rebirth"
#define GW_SP_BDSEQ "bdSeq"

/* Datatype codes are those of the DataType enum of the Sparkplug B 3.0 specification. */
enum {
    GW_SP_UNKNOWN = 0, GW_SP_INT8, GW_SP_INT16, GW_SP_INT32, GW_SP_INT64, GW_SP_UINT8, GW_SP_UINT16, GW_SP_UINT32,
    GW_SP_UINT64, GW_SP_FLOAT, GW_SP_DOUBLE, GW_SP_BOOLEAN, GW_SP_STRING, GW_SP_DATETIME, GW_SP_TEXT, GW_SP_UUID,
    GW_SP_DATASET, GW_SP_BYTES, GW_SP_FILE, GW_SP_TEMPLATE, GW_SP_PROPERTYSET, GW_SP_PROPERTYSETLIST,
    GW_SP_INT8ARRAY, GW_SP_INT16ARRAY, GW_SP_INT32ARRAY, GW_SP_INT64ARRAY, GW_SP_UINT8ARRAY, GW_SP_UINT16ARRAY,
    GW_SP_UINT32ARRAY, GW_SP_UINT64ARRAY, GW_SP_FLOATARRAY, GW_SP_DOUBLEARRAY, GW_SP_BOOLEANARRAY,
    GW_SP_STRINGARRAY, GW_SP_DATETIMEARRAY, GW_SP__COUNT
};

const char *gw_sp_type_name(int code);    /* "Unknown" for codes out of range */
int gw_sp_type_code(const char *name);    /* -1 for unknown names */
const char *gw_sp_tag_datatype(int code); /* tag datatype, NULL when unsupported (File, ...) */
bool gw_sp_unsupported(int code);         /* File, PropertySet, PropertySetList, Unknown */
/* The Sparkplug datatype for a tag datatype; *lossy when JSON falls back to String. */
int gw_sp_type_for_tag(gw_datatype dt, bool *lossy);
const char *gw_sp_check_id(const char *id); /* why id is not a valid group/node/device/host id, or NULL */

/* ---- received payloads */
typedef struct {
    char *name;          /* NULL in DATA by alias */
    bool has_alias;
    uint64_t alias;
    int datatype;        /* -1 when unknown */
    cJSON *value;        /* never NULL (JSON null when absent or undecodable) */
    int64_t ts;          /* metric timestamp, else the payload's; 0 if neither */
    bool is_null, is_historical, is_transient;
    cJSON *properties;   /* object, never NULL */
} gw_sp_metric;

typedef struct {
    int64_t ts;          /* 0 when absent */
    int seq;             /* -1 when absent */
    gw_sp_metric *m;
    size_t n;
    char *uuid;
} gw_sp_payload;

/* The datatype of a metric without one (DATA by alias or name); -1 if unknown. */
typedef int (*gw_sp_type_lookup)(void *ctx, const char *name, bool has_alias, uint64_t alias);
bool gw_sp_decode(const void *data, size_t len, gw_sp_type_lookup lookup, void *ctx, gw_sp_payload *out);
void gw_sp_payload_clear(gw_sp_payload *p);
int gw_sp_peek_seq(const void *data, size_t len); /* -1 if undecodable or absent */

/* Quality from the metric properties (192 good, 500 uncertain, other bad). */
gw_quality gw_sp_quality(const cJSON *props, const char *prop_name);
int gw_sp_quality_code(gw_quality q);
/* The record of a received metric (null -> uncertain), not stamped. */
void gw_sp_metric_record(const gw_sp_metric *m, const char *quality_prop, gw_value *out);

/* ---- payloads to send */
typedef struct {
    const char *name;    /* NULL: by alias only */
    int datatype;
    const cJSON *value;  /* NULL or JSON null: is_null */
    bool has_alias;
    uint64_t alias;
    int64_t ts;          /* 0: none */
    const cJSON *properties; /* object or NULL */
    bool without_type;   /* DATA: leave the datatype out */
    bool historical;
} gw_sp_out;

/* seq < 0: none; ts 0: now. Returns malloc'd bytes or NULL with *why. */
uint8_t *gw_sp_encode(const gw_sp_out *m, size_t n, int seq, int64_t ts, size_t *len, char **why);

/* ---- topics */
typedef struct {
    char type[8];        /* NBIRTH ... DCMD, or STATE */
    char *group, *node, *device, *host_id;
} gw_sp_topic;

bool gw_sp_parse_topic(const char *topic, gw_sp_topic *out);
void gw_sp_topic_clear(gw_sp_topic *t);
char *gw_sp_topic_str(const char *type, const char *group, const char *node, const char *device);
char *gw_sp_state_topic(const char *host_id);
char *gw_sp_state_payload(bool online, int64_t ts);

#endif
