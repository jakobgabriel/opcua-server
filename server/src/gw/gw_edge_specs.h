/* The four objects an edge runs, built from its config document (see gw_edge.h). */
#ifndef GW_EDGE_SPECS_H
#define GW_EDGE_SPECS_H

#include <cJSON.h>
#include <stdbool.h>

#include "gw_err.h"

typedef struct {
    const char *id, *host_id; /* host_id or NULL */
    const cJSON *broker, *secrets; /* secrets NULL: leave the references as they are */
    bool writes_off; /* the PLC connector gets a read-only write policy */
    const cJSON *write_policy; /* NULL, or what a write to the PLC has to pass besides the document's policy */
} gw_edge_local;

typedef struct {
    cJSON *plc, *points, *uns, *publish;
} gw_edge_specs;

/* Entries stay NULL for what cannot be built; errors (an array) says why. */
void gw_edge_specs_build(const gw_edge_local *e, const cJSON *doc, gw_edge_specs *out, cJSON *errors);
void gw_edge_specs_free(gw_edge_specs *s);

void gw_edge_add_error(cJSON *errors, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void gw_edge_add_err(cJSON *errors, const char *what, gw_err *e);

#endif
