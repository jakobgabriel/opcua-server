/* Text that users and peers control: addresses, NodeIds, topic filters, patterns, --set paths. */
#include "fuzz_common.h"
#include "gw_cfgsrc.h"
#include "gw_err.h"
#include "gw_modbus.h"
#include "gw_schema.h"
#include "gw_uaconv.h"
#include "gw_util.h"
#include "gw_value.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    char *a, *b;
    fz_split(data, size, &a, &b);

    mb_defaults d = {1, 1, "cdab"};
    mb_addr addr;
    char *why = NULL;
    (void)mb_parse_address(a, &d, &addr, &why);
    free(why);
    bool bs, ws;
    (void)mb_parse_order(a, &bs, &ws);

    UA_NodeId id;
    if (gw_ua_nodeid_parse(a, &id)) {
        char *s = gw_ua_nodeid_str(&id);
        free(s);
        UA_NodeId_clear(&id);
    }
    (void)gw_topic_match(a, b);
    /* patterns come from the built-in schemas, not from outside: only the subject is fuzzed */
    (void)gw_regex_search("^[A-Za-z0-9_.-]+(/[A-Za-z0-9_.-]+)*$", a);
    gw_datatype dt;
    (void)gw_datatype_parse(a, &dt);
    gw_quality q;
    (void)gw_quality_parse(a, &q);

    cJSON *doc = cJSON_CreateObject();
    cJSON *v = gw_cfg_parse_value(b);
    gw_err err = {0};
    (void)gw_cfg_set(doc, a, ".", v, &err); /* consumes v */
    gw_err_clear(&err);
    (void)gw_cfg_interpolate(doc, &err);
    gw_err_clear(&err);
    cJSON_Delete(doc);

    free(a);
    free(b);
    return 0;
}
