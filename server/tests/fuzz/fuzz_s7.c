/* S7 addresses from configuration and the API, PLC memory decoded by type, and
 * values encoded for the PLC. Input: "<address>\0<JSON value>"; the bytes of the
 * whole input also serve as PLC memory. */
#include "fuzz_common.h"
#include "gw_err.h"
#include "gw_s7.h"

static uint8_t mem[2 * S7_MAX_WSTRING + 8];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *address, *json;
    fz_split(data, size, &address, &json);
    s7_addr a;
    char *why = NULL;
    if (s7_parse_address(address, &a, &why)) {
        int n = s7_size(&a);
        if (n < 1 || (size_t)n > sizeof mem) abort();
        memset(mem, 0, (size_t)n);
        memcpy(mem, data, size < (size_t)n ? size : (size_t)n);
        cJSON_Delete(s7_decode(&a, mem));
        (void)s7_datatype(&a);
        (void)s7_not_writable(&a);
        cJSON *v = cJSON_Parse(json);
        if (v) {
            gw_err err = {0};
            if (s7_encode(&a, v, mem, &err)) {
                cJSON *back = s7_decode(&a, mem);
                if (!back) abort(); /* what we encode must decode */
                cJSON_Delete(back);
            }
            gw_err_clear(&err);
            cJSON_Delete(v);
        }
    } else if (!why) {
        abort(); /* a refusal always says why */
    }
    free(why);
    free(address);
    free(json);
    return 0;
}
