/* Modbus addresses and word orders from a config, and written values encoded for the registers. */
#include "fuzz_common.h"
#include "gw_modbus.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *address, *json;
    fz_split(data, size, &address, &json);
    mb_defaults d = {1, 0, "cdab"};
    mb_addr a;
    char *why = NULL;
    bool ok = mb_parse_address(address, &d, &a, &why);
    free(why);
    bool bs, ws;
    (void)mb_parse_order(address, &bs, &ws);
    cJSON *value = ok ? cJSON_Parse(json) : NULL;
    if (value) {
        uint16_t regs[125] = {0};
        gw_err err = {0};
        if (mb_count(&a) <= 125 && mb_encode(&a, value, regs, &err)) cJSON_Delete(mb_decode(&a, regs));
        gw_err_clear(&err);
        cJSON_Delete(value);
    }
    free(address);
    free(json);
    return 0;
}
