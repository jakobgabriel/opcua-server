/* A write policy (JSON from the configuration and the API) with an address and a value to write:
 * "<policy>\0<address>\0<value>". Whatever the input: no crash, and a refused address stays refused. */
#include <cJSON.h>
#include <string.h>

#include "fuzz_common.h"
#include "gw_err.h"
#include "gw_schema.h"
#include "gw_write_policy.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *policy, *rest, *address, *value;
    fz_split(data, size, &policy, &rest);
    size_t used = strlen(policy) + 1;
    if (used < size) fz_split(data + used, size - used, &address, &value);
    else address = fz_str(NULL, 0), value = fz_str(NULL, 0);
    cJSON *j = cJSON_Parse(policy), *v = cJSON_Parse(value);
    cJSON *s = gw_wpol_schema(true), *e = j ? gw_schema_validate(s, s, j, "") : NULL;
    cJSON_Delete(e);
    cJSON_Delete(j ? gw_wpol_check(j) : NULL);
    gw_wpol *p = gw_wpol_new(j); /* also what the schema refuses */
    const char *why = NULL;
    bool ok = gw_wpol_may_write(p, address, &why);
    if (!ok && !why) abort();
    if (ok != gw_wpol_may_write(p, address, NULL)) abort();
    const cJSON *deny = cJSON_GetObjectItemCaseSensitive(j, "deny"), *it;
    if (ok && cJSON_IsObject(j)) cJSON_ArrayForEach(it, deny)
        if (cJSON_IsString(it) && gw_wpol_match(it->valuestring, address)) abort();
    gw_wpol_may_call(p, address, &why);
    gw_err err = {0};
    if (!gw_wpol_value_ok(p, address, v, &err) && !err.code) abort();
    gw_err_clear(&err);
    /* what waits for a second person by its address does so whatever the value */
    if (gw_wpol_four_eyes(p, address, NULL) && !gw_wpol_four_eyes(p, address, v)) abort();
    gw_wpol_io io = gw_wpol_io_for(p, address);
    if (v && !gw_wpol_step_ok(io.max_step, address, v, v, &err) && !err.code) abort();
    gw_err_clear(&err);
    if (v) gw_wpol_same(v, v);
    gw_wpol_free(p);
    /* as at an edge: whatever the central policy is, its own one counts */
    cJSON *local = cJSON_Parse("{\"mode\":\"allowlist\",\"allow\":[\"a*\"],\"limits\":{\"*\":{\"max\":5}}}"), *both = gw_wpol_both(j, local);
    p = gw_wpol_new(both);
    if (p && gw_wpol_may_write(p, address, NULL) && *address != 'a' && *address != 'A') abort();
    if (p && cJSON_IsNumber(v) && !(v->valuedouble <= 5) && gw_wpol_value_ok(p, address, v, &err)) abort();
    gw_err_clear(&err);
    gw_wpol_free(p);
    cJSON_Delete(local);
    cJSON_Delete(both);
    cJSON_Delete(s);
    cJSON_Delete(j);
    cJSON_Delete(v);
    free(policy), free(rest), free(address), free(value);
    return 0;
}
