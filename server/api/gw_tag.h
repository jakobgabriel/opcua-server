/* One tag: a named, typed data point. A bridge into OPC UA owns the tags it made (gw_bridge_ensure_tag). */
#ifndef GW_TAG_H
#define GW_TAG_H

#include <cJSON.h>
#include <stdbool.h>
#include <stdint.h>

#include "gw_value.h"

typedef struct gw_tag {
    char *name;
    char *datatype;      /* as given, e.g. "int32[]" */
    gw_datatype dt;
    bool writable;       /* access == "readwrite" */
    char *unit;
    char *description;
    cJSON *display_path; /* array of strings or NULL */
    bool has_eu;
    double eu_low, eu_high;
    char *origin;        /* "api", "config", "bridge:<id>", "route:<id>" */
    gw_value cur;
    int64_t created;
} gw_tag;

#endif
