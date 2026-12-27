/* The write audit: one record per attempt to change a device. A bounded ring in memory (served by
 * GET /api/v1/audit/writes), log lines and an optional rotated file, written on a thread of its
 * own. Recording never blocks or fails a write. Gateway thread, except where noted. */
#ifndef GW_AUDIT_H
#define GW_AUDIT_H

#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

#include "gw_err.h"

typedef struct gw_audit gw_audit;

typedef struct {
    const char *op;         /* "write", "call", "freeze", "unfreeze" */
    const char *connector;  /* NULL: none (freeze) */
    const char *address;    /* the address or method; NULL: none */
    const char *by;         /* "<kind>:<name>": api:<token>, opcua:<user>, connector:<id>:<address>, ... */
    const char *via;        /* route:<id> or bridge:<id> that carried it, or NULL */
    const char *result;     /* a literal: written, verified, queued, superseded, held, refused, rejected, expired, failed, mismatch, done */
    const char *code, *message; /* of a refusal or failure, or NULL */
    const cJSON *value, *previous, *read_back; /* or NULL */
    const char *hold_id;    /* of a four-eyes write, or NULL */
    const char *confirmed_by, *rejected_by; /* the second person, as by, or NULL */
} gw_audit_rec;

/* config: hub.audit or NULL. Fails when the file cannot be opened. */
gw_audit *gw_audit_new(const cJSON *config, gw_err *err);
void gw_audit_free(gw_audit *a); /* writes out what is queued for the file */

bool gw_audit_good(const char *result); /* not refused, failed or a mismatch */
void gw_audit_add(gw_audit *a, const gw_audit_rec *r);

typedef struct {
    const char *connector; /* exact, or NULL */
    const char *address;   /* pattern (* and ?), or NULL */
    const char *origin;    /* pattern on "<kind>:<name>", or NULL */
    const char *result;    /* exact, or NULL */
    int64_t from, to;      /* ms since the epoch, 0: open */
    uint64_t before;       /* only records with a lower sequence number; 0: from the newest */
    int limit;
} gw_audit_query;
/* {items: [newest first], next_cursor: "<seq>" or null, kept, file_lost} */
cJSON *gw_audit_find(const gw_audit *a, const gw_audit_query *q);

#endif
