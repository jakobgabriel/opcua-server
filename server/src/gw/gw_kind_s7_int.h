/* Internal to the "s7" connector kind (gw_kind_s7*.c): the instance and the helpers its
 * parts share. */
#ifndef GW_KIND_S7_INT_H
#define GW_KIND_S7_INT_H

#include "gw_conn.h"
#include "gw_s7.h"
#include "gw_s7comm.h"

typedef struct {
    gw_conn_ctx *x;
    s7cli *cli;
    char *where;
    int pdu; /* negotiated PDU size */
    int max_gap;
    int cpu_check_ms;
    int64_t cpu_checked;
    bool cpu_stop;
    s7_udts *udts; /* NULL: none declared */
    bool allow_control; /* allow_plc_control: the services that change the PLC */
} s7c;

bool s7k_conn_error(int code);
const char *s7k_item_why(int code, char *buf, int len);
bool s7k_lost(s7c *c, int code, gw_err *err);
bool s7k_tc(s7_area a);
cJSON *s7k_browse(void *p, const char *node, gw_err *err);
cJSON *s7k_describe(void *p, const char *address, gw_err *err);
bool s7k_valid_method(const char *name, gw_err *err);
bool s7k_call_writes(const char *method); /* it changes the PLC */
cJSON *s7k_call(void *p, const char *method, const char *object, const cJSON *args, const cJSON *options,
                gw_err *err);
void s7k_reconfigure(void *p, const cJSON *config);
int s7k_resource(const cJSON *config, const char *name, const char *method, const char *item, const cJSON *json,
                 const char *text, cJSON **new_config, cJSON **out, gw_err *err);

#endif
