/* The "memory" connector kind: values written to an address are read back from it. The smallest
 * useful connector, as a template for one of your own (docs/connectors.md, "Writing a connector"). */
#include <stdlib.h>
#include <string.h>

#include "gw_conn.h"

typedef struct {
    gw_conn_ctx *x;
    cJSON *store;
} mem;

/* Gateway thread, a pure function of the config: is this an address? */
static bool mem_validate(const cJSON *config, const char *address, gw_addr_role role, gw_err *err) {
    (void)config, (void)role;
    return *address ? true : gw_invalid_address(err, address, "empty");
}

/* I/O thread: connect. NULL with GW_E_IO is tried again with backoff, with GW_E_PERMANENT it is not. */
static void *mem_start(gw_conn_ctx *x, const cJSON *config, gw_err *err) {
    mem *m = calloc(1, sizeof *m);
    if (!m) {
        gw_fail(err, GW_E_IO, 0, "out of memory");
        return NULL;
    }
    m->x = x;
    m->store = cJSON_Duplicate(cJSON_GetObjectItem(config, "initial"), true);
    if (!m->store) m->store = cJSON_CreateObject();
    return m;
}

static void mem_stop(void *d) {
    mem *m = d;
    cJSON_Delete(m->store);
    free(m);
}

static bool mem_write(void *d, const char *address, const gw_value *v, const cJSON *options, gw_err *err) {
    (void)options, (void)err;
    mem *m = d;
    cJSON_DeleteItemFromObjectCaseSensitive(m->store, address);
    cJSON_AddItemToObject(m->store, address, v->value ? cJSON_Duplicate(v->value, true) : cJSON_CreateNull());
    return true;
}

static bool mem_read(void *d, const char *const *addresses, size_t n, gw_value *out, gw_err *err) {
    (void)err;
    mem *m = d;
    for (size_t i = 0; i < n; i++) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(m->store, addresses[i]);
        gw_value_set(&out[i], v ? cJSON_Duplicate(v, true) : NULL);
        out[i].quality = v ? GW_Q_GOOD : GW_Q_BAD;
        gw_value_stamp(&out[i]);
    }
    return true;
}

const gw_conn_kind gw_kind_memory = {
    .kind = "memory",
    .validate_address = mem_validate,
    .start = mem_start,
    .stop = mem_stop,
    .read = mem_read,
    .write = mem_write,
};
