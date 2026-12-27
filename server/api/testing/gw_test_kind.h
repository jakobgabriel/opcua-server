/* What the unit tests of a connector module may use of the server library besides the headers in api/:
 * the kind's document and schema as the server serves and checks them. */
#ifndef GW_TEST_KIND_H
#define GW_TEST_KIND_H

#include "gw_conn.h"

const cJSON *gw_connector_kind_doc(const char *kind); /* kind.json */
cJSON *gw_conn_full_schema(const char *kind);         /* its config schema with the settings every kind has */
/* [{pointer, message}], empty when instance matches; the caller's */
cJSON *gw_schema_validate(const cJSON *root, const cJSON *schema, const cJSON *instance, const char *pointer);

#endif
