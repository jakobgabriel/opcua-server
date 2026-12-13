/* Sparkplug topics come from the broker. */
#include "fuzz_common.h"
#include "gw_sp_codec.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *s = fz_str(data, size);
    gw_sp_topic t;
    memset(&t, 0, sizeof t);
    if (gw_sp_parse_topic(s, &t)) gw_sp_topic_clear(&t);
    (void)gw_sp_check_id(s);
    (void)gw_sp_type_code(s);
    free(s);
    return 0;
}
