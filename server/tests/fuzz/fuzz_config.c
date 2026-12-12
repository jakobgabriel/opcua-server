/* Configuration documents (files, conf.d, the API) against the JSON Schema, merged and masked. */
#include "fuzz_common.h"
#include "gw_cfgsrc.h"
#include "gw_config.h"
#include "gw_err.h"
#include "gw_schema.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *a, *b;
    fz_split(data, size, &a, &b);
    cJSON *doc = cJSON_Parse(a), *over = cJSON_Parse(b);
    if (doc) {
        cJSON_Delete(gw_config_validate(doc));
        cJSON_Delete(gw_schema_validate(gw_bridge_schema(), gw_bridge_schema(), doc, ""));
        cJSON_Delete(gw_cfg_masked(doc));
        gw_err err = {0};
        (void)gw_cfg_interpolate(doc, &err);
        gw_err_clear(&err);
        if (over) doc = gw_cfg_merge(doc, over);
        gw_config cfg;
        memset(&cfg, 0, sizeof cfg);
        if (doc) {
            (void)gw_config_parse(doc, "fuzz.json", &cfg, &err);
            gw_config_clear(&cfg);
        }
        gw_err_clear(&err);
        cJSON_Delete(doc);
    }
    cJSON_Delete(over);
    free(a);
    free(b);
    return 0;
}
