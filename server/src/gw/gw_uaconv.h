/* Conversions between JSON values and OPC UA variants. */
#ifndef GW_UACONV_H
#define GW_UACONV_H

#include <cJSON.h>
#include <open62541/types.h>
#include <stdbool.h>

#include "gw_value.h"

int64_t gw_ua_ms(UA_DateTime t);       /* 0 for 0 */
UA_DateTime gw_ua_datetime(int64_t ms);

gw_quality gw_ua_quality(UA_StatusCode code);
/* Quality -> StatusCode, keeping the code named by status_detail when it agrees. */
UA_StatusCode gw_ua_status_for(const gw_value *v);
const char *gw_ua_status_name(UA_StatusCode code); /* NULL for Good */
bool gw_ua_status_parse(const char *name, UA_StatusCode *code);

const UA_DataType *gw_ua_type_for(gw_scalar s);

/* An OPC UA value as plain JSON (datetimes RFC 3339, bytes base64, structures as objects). */
cJSON *gw_ua_jsonable(const UA_Variant *v);
cJSON *gw_ua_jsonable_data(const void *p, const UA_DataType *type);

/* JSON -> variant of the given type (scalar or, for a JSON array, an array). */
bool gw_ua_variant_from_json(const cJSON *v, const UA_DataType *type, UA_Variant *out, char **errmsg);

/* A tag value (already coerced to dt) as a variant, and back. */
bool gw_ua_tag_variant(const cJSON *value, gw_datatype dt, UA_Variant *out);
cJSON *gw_ua_tag_value(const UA_Variant *v, gw_datatype dt);

/* NodeId <-> string ("ns=2;s=x", "i=85"). */
char *gw_ua_nodeid_str(const UA_NodeId *id);
bool gw_ua_nodeid_parse(const char *s, UA_NodeId *out);

#endif
