/* A JSON Schema (2020-12 subset) validator with JSON-pointer errors, and the
 * x-secret helpers. Supported keywords: type, enum, const, pattern, minLength,
 * maxLength, minimum, maximum, exclusiveMinimum, exclusiveMaximum, multipleOf,
 * minItems, maxItems, uniqueItems, items, prefixItems, minProperties,
 * maxProperties, required, properties, patternProperties, additionalProperties,
 * propertyNames, $ref (local "#/..."), allOf, anyOf, oneOf, not, if/then/else,
 * dependentRequired. Annotations (default, description, examples, format, ...)
 * are ignored. */
#ifndef GW_SCHEMA_H
#define GW_SCHEMA_H

#include <cJSON.h>
#include <stdbool.h>

#define GW_SECRET_MASK "***"

/* Validate `inst` against `schema`; `root` resolves $ref (pass schema itself when it
 * is the document root). Returns an array of {"pointer","message"}; empty when valid. */
cJSON *gw_schema_validate(const cJSON *root, const cJSON *schema, const cJSON *inst, const char *prefix);

/* x-secret handling, mirroring the previous implementation. All return new documents. */
cJSON *gw_schema_mask_secrets(const cJSON *config, const cJSON *schema);
cJSON *gw_schema_merge_secrets(const cJSON *newc, const cJSON *old, const cJSON *schema);
cJSON *gw_schema_secret_values(const cJSON *config, const cJSON *schema); /* array of strings */

/* Fill "default" values of `properties` into obj (recursively for objects). */
void gw_schema_apply_defaults(const cJSON *root, const cJSON *schema, cJSON *obj);
bool gw_regex_search(const char *pattern, const char *s); /* ECMA-style pattern, unanchored search */

#endif
