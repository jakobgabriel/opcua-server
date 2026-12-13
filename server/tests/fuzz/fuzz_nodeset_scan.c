/* NodeSet2 documents are uploaded through the API (POST /api/v1/nodesets). */
#include "fuzz_common.h"
#include "gw_err.h"
#include "gw_nodesets.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *s = fz_str(data, size);
    gw_err err = {0};
    cJSON *r = gw_nodeset_scan(s, size, &err);
    cJSON_Delete(r);
    gw_err_clear(&err);
    free(s);
    return 0;
}
