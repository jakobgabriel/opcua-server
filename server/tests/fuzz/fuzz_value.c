/* Values written through the API, routes and bridges: JSON from outside, coerced to every type. */
#include "fuzz_common.h"
#include "gw_err.h"
#include "gw_modbus.h"
#include "gw_util.h"
#include "gw_value.h"

static const char *const TYPES[] = {"bool", "int8", "int16", "int32", "int64", "uint8", "uint16", "uint32",
                                    "uint64", "float", "double", "string", "datetime", "bytes", "guid", "json",
                                    "double[]", "int32[]", "string[]", "bool[]"};

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *doc_text, *pointer;
    fz_split(data, size, &doc_text, &pointer);
    cJSON *doc = cJSON_Parse(doc_text);
    if (doc) {
        for (size_t i = 0; i < sizeof TYPES / sizeof *TYPES; i++) {
            gw_datatype dt;
            if (!gw_datatype_parse(TYPES[i], &dt)) continue;
            gw_err err = {0};
            cJSON *c = gw_coerce(doc, dt, &err);
            cJSON_Delete(c);
            gw_err_clear(&err);
        }
        (void)gw_json_pointer(doc, pointer);
        gw_value v;
        memset(&v, 0, sizeof v);
        if (gw_value_from_record(doc, &v)) gw_value_clear(&v);
        gw_err err = {0};
        cJSON *copy = cJSON_Duplicate(doc, true);
        memset(&v, 0, sizeof v);
        if (gw_value_from_json(copy, &v, &err)) gw_value_clear(&v); /* consumes copy */
        gw_err_clear(&err);
        /* Modbus: encode the value at a parsed address, decode it again */
        mb_defaults d = {1, 0, "abcd"};
        mb_addr a;
        char *why = NULL;
        if (mb_parse_address(pointer, &d, &a, &why)) {
            uint16_t regs[8] = {0};
            gw_err e2 = {0};
            if (mb_count(&a) <= 8 && mb_encode(&a, doc, regs, &e2)) cJSON_Delete(mb_decode(&a, regs));
            gw_err_clear(&e2);
        }
        free(why);
        cJSON_Delete(doc);
    }
    free(doc_text);
    free(pointer);
    return 0;
}
