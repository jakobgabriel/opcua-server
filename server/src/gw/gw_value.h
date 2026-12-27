/* The protocol-neutral value shape every connector, tag and route exchanges. */
#ifndef GW_VALUE_H
#define GW_VALUE_H

#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

#include "gw_err.h"

typedef enum { GW_Q_GOOD = 0, GW_Q_UNCERTAIN, GW_Q_BAD } gw_quality;
const char *gw_quality_name(gw_quality q);
bool gw_quality_parse(const char *s, gw_quality *q);

/* One value with quality and timestamps. `origin` names where the value entered
 * the gateway ("broker1:plant/speed", "api", "opcua-client"); routing uses it to
 * avoid echoing a value back to its source. Timestamps are epoch ms, 0 = unset. */
typedef struct {
    cJSON *value; /* owned; NULL means JSON null */
    gw_quality quality;
    int64_t source_ts;
    int64_t server_ts;
    char *status_detail;
    char *origin;
    bool refused; /* a connector's read: the device answered that it does not have or give this address */
    char *by; /* who wrote it, for the write audit: "api:<token>", "opcua:<user>", ...; NULL: nobody (a read value) */
} gw_value;

void gw_value_init(gw_value *v, cJSON *value, gw_quality q); /* takes ownership of value */
void gw_value_clear(gw_value *v);
void gw_value_copy(gw_value *dst, const gw_value *src);    /* deep copy into an uninitialised dst */
void gw_value_stamp(gw_value *v);                          /* server_ts = now; source_ts defaults to it */
void gw_value_set(gw_value *v, cJSON *value);              /* replace the value, takes ownership */
void gw_value_set_origin(gw_value *v, const char *origin);
void gw_value_set_by(gw_value *v, const char *kind, const char *name); /* "<kind>:<name>" */
cJSON *gw_value_to_json(const gw_value *v);                 /* {value, quality, source_ts, server_ts[, status_detail]} */
void gw_value_add_json(cJSON *obj, const gw_value *v);     /* adds those keys to obj */

/* A received JSON document as a value: an object with a "value" key is an envelope
 * whose "quality" and "timestamp" are used. Takes ownership of doc. */
bool gw_value_from_json(cJSON *doc, gw_value *out, gw_err *err);
/* The inverse of gw_value_to_json (value, quality, source_ts, server_ts, status_detail); false if not an object. */
bool gw_value_from_record(const cJSON *rec, gw_value *out);

/* ---- datatypes */

typedef enum {
    GW_DT_BOOL, GW_DT_INT8, GW_DT_INT16, GW_DT_INT32, GW_DT_INT64,
    GW_DT_UINT8, GW_DT_UINT16, GW_DT_UINT32, GW_DT_UINT64,
    GW_DT_FLOAT, GW_DT_DOUBLE, GW_DT_STRING, GW_DT_DATETIME, GW_DT_GUID, GW_DT_BYTES, GW_DT_JSON,
    GW_DT__COUNT
} gw_scalar;

typedef struct {
    gw_scalar scalar;
    bool array;
} gw_datatype;

bool gw_datatype_parse(const char *s, gw_datatype *dt);
const char *gw_scalar_name(gw_scalar s);
char *gw_datatype_name(gw_datatype dt); /* malloc'd, e.g. "int32[]" */

/* Convert `in` to `dt`. Returns a new cJSON (caller owns) or NULL with a type_mismatch
 * error. JSON null is always allowed (returns a cJSON null). */
cJSON *gw_coerce(const cJSON *in, gw_datatype dt, gw_err *err);
gw_datatype gw_infer_datatype(const cJSON *v);

#endif
