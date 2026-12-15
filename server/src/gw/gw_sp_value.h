/* Sparkplug B metric values and properties to and from tag values (cJSON); internal to the
 * Sparkplug codec (gw_sp_codec.c, gw_sp_array.c). Encoding rules (Sparkplug B 3.0, as Eclipse Tahu writes
 * them): signed integers travel in unsigned fields (both wrappings are accepted), arrays are
 * packed little-endian, BooleanArray carries a 4-byte count and MSB-first bits, StringArray
 * NUL-terminated strings. */
#ifndef GW_SP_VALUE_H
#define GW_SP_VALUE_H

#include <cJSON.h>
#include <stdbool.h>

#include "gw_sp_msg.h"

/* The value of a metric of Sparkplug datatype t (JSON null when absent or undecodable). */
cJSON *gw_spv_decode(const gw_spm_metric *m, int t);
/* Sets m's datatype and value; false with *why (malloc'd) when v does not fit t. */
bool gw_spv_encode(gw_spm_arena *a, gw_spm_metric *m, int t, const cJSON *v, char **why);
/* Metric properties as a JSON object (never NULL), and back. */
cJSON *gw_spv_props_json(const gw_spm_pset *ps);
gw_spm_pset *gw_spv_props_encode(gw_spm_arena *a, const cJSON *props);

/* Array datatypes (gw_sp_array.c). */
bool gw_spv_is_array(int t);
cJSON *gw_spv_array_decode(int t, const uint8_t *raw, size_t len);
uint8_t *gw_spv_array_encode(gw_spm_arena *a, int t, const cJSON *values, size_t *len, char **why);

/* Shared helpers: a JSON value as a number or a truth value, a millisecond timestamp as JSON. */
bool gw_spv_num_of(const cJSON *v, double *out);
bool gw_spv_truthy(const cJSON *v);
bool gw_spv_int_fits(double d); /* d (an integer) fits a 64-bit field, signed or unsigned */
cJSON *gw_spv_ts_json(int64_t ms);

#endif
