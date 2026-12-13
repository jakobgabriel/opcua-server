/* Sparkplug B payloads arrive from any MQTT client on the broker. */
#include "fuzz_common.h"
#include "gw_sp_codec.h"

static int lookup(void *ctx, const char *name, bool has_alias, uint64_t alias) {
    (void)ctx;
    (void)has_alias;
    if (name && !strcmp(name, "temp")) return 10; /* Double */
    return alias == 7 ? 12 /* String */ : -1;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    gw_sp_payload p;
    memset(&p, 0, sizeof p);
    if (gw_sp_decode(data, size, lookup, NULL, &p)) {
        for (size_t i = 0; i < p.n; i++) {
            gw_value v;
            gw_sp_metric_record(&p.m[i], "Quality", &v);
            gw_value_clear(&v);
        }
    }
    gw_sp_payload_clear(&p);
    (void)gw_sp_peek_seq(data, size);
    return 0;
}
