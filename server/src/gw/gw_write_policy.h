/* The write policy of a device connector (config "write_policy"): which addresses may be written,
 * within which limits, how often and in which PLC state. Pure functions of the config; the
 * enforcement (state, rate, audit, freeze) is in gw_write_guard.c. */
#ifndef GW_WRITE_POLICY_H
#define GW_WRITE_POLICY_H

#include <cJSON.h>
#include <stdbool.h>

#include "gw_conns.h"
#include "gw_err.h"

typedef struct gw_wpol gw_wpol;

/* The JSON Schema of "write_policy"; refuse_when only for kinds that report a run state. */
cJSON *gw_wpol_schema(bool run_state);
/* What the schema cannot express: [{pointer, message}] or NULL. */
cJSON *gw_wpol_check(const cJSON *policy);
/* Checks a policy that is not part of a connector config, against schema and gw_wpol_check: NULL or what
 * is wrong with it. */
char *gw_wpol_invalid(const cJSON *policy);
/* Two layers: {central policy, also: local}; a write has to pass both. Either may be NULL. */
cJSON *gw_wpol_both(const cJSON *policy, const cJSON *also);
/* From a validated policy; NULL for no policy (every write is allowed). */
gw_wpol *gw_wpol_new(const cJSON *policy);
void gw_wpol_free(gw_wpol *p);

/* '*' and '?' only, case-insensitive: '[' is a character, since addresses have array indexes. */
bool gw_wpol_match(const char *pattern, const char *address);

/* All of these accept p == NULL (no policy). */
bool gw_wpol_may_write(const gw_wpol *p, const char *address, const char **why);
/* A method that changes the device: with a policy only when allow has "call:<method>". */
bool gw_wpol_may_call(const gw_wpol *p, const char *method, const char **why);
/* min, max and values of every limit that matches; deny and limits of the members of an object. */
bool gw_wpol_value_ok(const gw_wpol *p, const char *address, const cJSON *v, gw_err *err);
/* Whether a second person has to confirm the write: a limit of the address or of a member of the
 * object `v` (NULL: only the address) says four_eyes. */
bool gw_wpol_four_eyes(const gw_wpol *p, const char *address, const cJSON *v);
double gw_wpol_confirm_within(const gw_wpol *p); /* seconds */
double gw_wpol_per_second(const gw_wpol *p);    /* 0: no limit */
double gw_wpol_per_address_ms(const gw_wpol *p); /* 0: no limit */

/* What has to happen around the write on the connection. */
typedef struct {
    bool step, verify, previous;
    unsigned refuse_when; /* GW_PLC_* bits in which the write is refused */
    double max_step;
} gw_wpol_io;
gw_wpol_io gw_wpol_io_for(const gw_wpol *p, const char *address);

/* |v - current| <= max_step for every element. */
bool gw_wpol_step_ok(double max_step, const char *address, const cJSON *current, const cJSON *v, gw_err *err);
/* Whether a value read back is the one written: REAL rounding, 0/1 for booleans and padding of
 * strings do not count as a difference. */
bool gw_wpol_same(const cJSON *written, const cJSON *read);

#endif
