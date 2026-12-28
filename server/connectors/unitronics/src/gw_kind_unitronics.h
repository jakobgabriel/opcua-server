/* The "unitronics" connector kind's own state and its connection (gw_kind_unitronics_io.c); private
 * to gw_kind_unitronics.c and gw_kind_unitronics_io.c. */
#ifndef GW_KIND_UNITRONICS_H
#define GW_KIND_UNITRONICS_H

#include <stdbool.h>
#include <stdint.h>

#include "gw_conn.h"
#include "gw_unitronics.h"

typedef struct {
    gw_conn_ctx *x;
    char *where, *host;
    int port;
    uint8_t unit;
    int fd;
    uint16_t id; /* of the last message */
    int timeout_ms, max_registers, max_gap;
    int timeouts, reconnect_after;
    bool lost;           /* the connection was given up; nothing more is sent */
    bool degraded;       /* as reported */
    int64_t reopened_at; /* monotonic ms of the last transparent reconnect */
    uint32_t values[UN_MAX_BITS];
    uint8_t tx[UN_MAX_REQUEST];
    size_t rxn, taken; /* bytes in rx, and of these the message handed out last */
    uint8_t rx[UN_HEAD + UN_MAX_PAYLOAD];
} unc;

bool unc_open(unc *f, gw_err *err);
uint16_t unc_next(unc *f); /* the id for the next message */
/* Send f->tx and wait for the reply with its id, without accounting: 0 (*ok says whether it is a
 * proper one), ETIMEDOUT, or an errno. */
int unc_exchange(unc *f, size_t n, bool *ok, un_reply *r);
/* The same for a running connector: 0, ENOMSG: the PLC leaves this message without an answer but
 * answers others, ETIMEDOUT (accounted: degrades, and after reconnect_after in a row ends the
 * connection), or ECONNABORTED when the connection ended (gw_conn_lost was called). repeat: the
 * message may go out again on a new connection. */
int unc_request(unc *f, size_t n, bool repeat, bool *ok, un_reply *r);

#endif
