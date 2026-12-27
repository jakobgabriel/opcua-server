/* Internal to the "modbus" connector kind (gw_kind_modbus*.c). */
#ifndef GW_KIND_MODBUS_INT_H
#define GW_KIND_MODBUS_INT_H

#include "gw_conn.h"
#include "gw_mbclient.h"
#include "gw_kind_modbus_holes.h"
#include "gw_modbus.h"

typedef struct {
    gw_conn_ctx *x;
    mbcli *cli;
    mb_defaults d;
    bool rtu;
    int max_regs, max_bits, max_gap;
    mbh_holes holes;     /* what the device does not have: not to be spanned by a read */
    bool single_write;
    bool mask_write;     /* register bits: function 22 (false: read, change, write) */
    bool allow_raw;      /* the raw_request method */
    bool auto_in_flight;
    int ceiling;         /* auto: the ceiling saved in the connector's store */
    int timeouts, reconnect_after; /* consecutive timeouts; reconnect after that many (0: never) */
    bool degraded;
} mbc;

/* Run requests and account for their timeouts. 0, or the lost connection's error (already
 * reported to the runtime). */
int mbk_run(mbc *m, mbcl_req *r, size_t n);
/* A lost connection as a gw_err; false. */
bool mbk_conn_failed(mbc *m, int rc, gw_err *err);
/* Write one bit of a holding register. */
bool mbk_write_bit(mbc *m, const mb_addr *a, bool v, gw_err *err);

bool mbk_valid_method(const char *name, gw_err *err);
bool mbk_call_writes(const char *method); /* it changes the device */
cJSON *mbk_call(void *p, const char *method, const char *object, const cJSON *args, const cJSON *options, gw_err *err);

#endif
