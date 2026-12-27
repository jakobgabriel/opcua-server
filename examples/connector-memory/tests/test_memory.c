/* Unit test of the memory connector. */
#include "gw_test.h"
#include "gw_test_kind.h"

extern const gw_conn_kind gw_kind_memory;

static void test_memory(void) {
    const gw_conn_kind *k = &gw_kind_memory;
    gw_err err = {0};
    CHECK(gw_connector_kind_doc("memory") != NULL);
    CHECK(k->validate_address(NULL, "a", GW_ADDR_SOURCE, &err));
    CHECK(!k->validate_address(NULL, "", GW_ADDR_SOURCE, &err));
    gw_err_clear(&err);
    cJSON *cfg = cJSON_Parse("{\"initial\":{\"a\":1}}");
    void *d = k->start(NULL, cfg, &err);
    cJSON_Delete(cfg);
    CHECK(d != NULL);
    if (!d) return;
    gw_value v;
    gw_value_init(&v, cJSON_CreateString("x"), GW_Q_GOOD);
    CHECK(k->write(d, "b", &v, NULL, &err));
    gw_value_clear(&v);
    gw_value out[3];
    for (int i = 0; i < 3; i++) gw_value_init(&out[i], NULL, GW_Q_BAD);
    CHECK(k->read(d, (const char *const[]){"a", "b", "c"}, 3, out, &err));
    CHECK(out[0].quality == GW_Q_GOOD && out[0].value->valuedouble == 1);
    CHECK(out[1].quality == GW_Q_GOOD);
    CHECK_STR(out[1].value->valuestring, "x");
    CHECK(out[2].quality == GW_Q_BAD);
    for (int i = 0; i < 3; i++) gw_value_clear(&out[i]);
    k->stop(d);
}

int main(void) {
    RUN(test_memory);
    TEST_MAIN_END();
}
