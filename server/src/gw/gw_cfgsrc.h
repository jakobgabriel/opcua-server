/* The effective configuration: files, an override directory, OPCUA__ environment
 * overrides and --set overrides, merged in that order, then ${VAR} interpolation.
 *
 * Merge rules: objects merge recursively and null deletes a key. Arrays whose
 * elements are all objects sharing an identity key (id, else name, else user)
 * merge by identity: matching elements merge, new ones are appended, and
 * {"<key>": "x", "$delete": true} removes x. Other arrays, and an empty override
 * array, replace. {"$replace": [...]} replaces any array. */
#ifndef GW_CFGSRC_H
#define GW_CFGSRC_H

#include <cJSON.h>
#include <stdbool.h>

#include "gw_err.h"
#include "gw_util.h"

typedef struct {
    gw_strv files;       /* in merge order */
    bool files_required; /* false: a missing (single, default) file means {} */
    const char *dir;     /* NULL: none */
    gw_strv sets;        /* "path=value", '.' separated */
    char **env;          /* environ-style, NULL-terminated; NULL: none */
} gw_cfgsrc;

/* The effective document, or NULL with *err set. */
cJSON *gw_cfgsrc_build(const gw_cfgsrc *src, gw_err *err);

/* Building blocks (exposed for tests). */
cJSON *gw_cfg_merge(cJSON *base /* consumed, may be NULL */, const cJSON *over);
cJSON *gw_cfg_parse_value(const char *text); /* JSON when it parses, else a string */
/* Set `value` (consumed) at `path` split by `sep` ("." or "__"). null deletes. */
bool gw_cfg_set(cJSON *doc, const char *path, const char *sep, cJSON *value, gw_err *err);
bool gw_cfg_interpolate(cJSON *doc, gw_err *err);
cJSON *gw_cfg_masked(const cJSON *doc); /* deep copy with secrets replaced by "***" */

#endif
