/* S7 addresses from configuration and the API, PLC memory decoded by type, values
 * encoded for the PLC, and UDT layouts (TIA sources, explicit JSON).
 * Input: "<address>\0<rest>"; rest is a JSON value to encode, and also a UDT
 * source (or a JSON object of explicit layouts) the address may name; the bytes of
 * the whole input also serve as PLC memory. */
#include "fuzz_common.h"
#include "gw_err.h"
#include "gw_s7.h"

static uint8_t mem[65536 + 8];

static void check(const s7_addr *a, const uint8_t *data, size_t size, const char *json) {
    int n = s7_size(a);
    if (n < 1 || n > 65536 || a->start + n > 65536) abort();
    memset(mem, 0, (size_t)n);
    memcpy(mem, data, size < (size_t)n ? size : (size_t)n);
    cJSON_Delete(s7_decode(a, mem));
    (void)s7_datatype(a);
    (void)s7_not_writable(a);
    if (a->type == S7_UDT) cJSON_Delete(s7_struct_members(a, 200));
    cJSON *v = cJSON_Parse(json);
    if (v) {
        gw_err err = {0};
        if (s7_encode(a, v, mem, &err)) {
            if (s7_is_composite(a)) abort(); /* arrays and UDTs are read only */
            cJSON *back = s7_decode(a, mem);
            if (!back) abort(); /* what we encode must decode */
            cJSON_Delete(back);
        }
        gw_err_clear(&err);
        cJSON_Delete(v);
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *address, *json;
    fz_split(data, size, &address, &json);
    s7_addr a;
    char *why = NULL;
    if (s7_parse_address(address, &a, &why)) check(&a, data, size, json);
    else if (!why) abort(); /* a refusal always says why */
    free(why);
    why = NULL;

    /* the rest as UDT declarations */
    s7_udts *u = s7_udts_new();
    cJSON *types = cJSON_Parse(json);
    bool ok;
    if (cJSON_IsObject(types)) {
        ok = true;
        const cJSON *t;
        cJSON_ArrayForEach(t, types) if (ok && t->string) ok = s7_udts_add_json(u, t->string, t, &why);
    } else {
        ok = s7_udts_add_source(u, json, "fuzz.udt", &why);
    }
    cJSON_Delete(types);
    if (ok) ok = s7_udts_finish(u, &why);
    if (!ok && !why) abort();
    free(why);
    why = NULL;
    if (ok) {
        if (s7_parse_address_udt(address, u, &a, &why)) check(&a, data, size, json);
        else if (!why) abort();
        free(why);
    }
    s7_udts_free(u);
    free(address);
    free(json);
    return 0;
}
