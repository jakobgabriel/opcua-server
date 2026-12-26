/* The embedded config schema and the gateway's view of the config file (`hub`). */
#ifndef GW_CONFIG_H
#define GW_CONFIG_H

#include <cJSON.h>
#include <stdbool.h>

#include "gw_err.h"
#include "gw_util.h"

typedef enum { GW_ROLE_NONE = 0, GW_ROLE_VIEWER = 1, GW_ROLE_OPERATOR = 2, GW_ROLE_ADMIN = 3 } gw_role;
const char *gw_role_name(gw_role r);
gw_role gw_role_parse(const char *s);

typedef struct {
    char *name;
    gw_role role;
    char sha256[65];
    cJSON *scopes; /* NULL: may write everything its role allows */
} gw_token;

typedef struct {
    bool enabled;
    char *host;
    int port;
    bool docs_ui;
    int write_batch_ms;
    int method_timeout_ms;
    gw_limits_t limits; /* hub.limits */
    bool allow_anonymous;
    gw_token *tokens;
    int ntokens;
    bool persist;
    char *state_file;
    cJSON *connectors, *tags, *routes, *bridges; /* arrays, owned */
    bool historizing;
    char *source_path;
} gw_config;

/* The schema documents compiled into the binary (never NULL). */
const cJSON *gw_main_schema(void);
const cJSON *gw_bridge_schema(void);     /* {"$defs":..., "$ref":"#/$defs/bridge"} */
const cJSON *gw_connector_kind_doc(const char *kind); /* {id,title,version,capabilities,address_syntax,config_schema} */
const cJSON *gw_connector_kind_docs(void);            /* array, sorted by id */
const char *gw_openapi_json(void);

/* Validate a whole config document; returns an error array (empty when valid). */
cJSON *gw_config_validate(const cJSON *doc);
/* Validate and read the `hub` section. Takes nothing from doc. */
bool gw_config_parse(const cJSON *doc, const char *source_path, gw_config *out, gw_err *err);
bool gw_config_load_file(const char *path, cJSON **doc_out, gw_err *err);
void gw_config_clear(gw_config *c);

#endif
