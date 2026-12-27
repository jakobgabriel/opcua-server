/* The "saia" connector kind's own state and its connection (gw_kind_saia_io.c); private to
 * gw_kind_saia.c and gw_kind_saia_io.c. */
#ifndef GW_KIND_SAIA_H
#define GW_KIND_SAIA_H

#include <stdbool.h>
#include <stdint.h>

#include "gw_conn.h"
#include "gw_saia.h"

typedef struct {
    gw_conn_ctx *x;
    char *where, *host;
    int port;
    uint8_t station;
    int fd;
    uint16_t seq;
    int timeout_ms, retries, max_registers, max_gap;
    int timeouts, reconnect_after;
    int status_interval_ms;
    int64_t status_at;  /* monotonic ms of the last status read */
    bool starting;      /* in start(): failures are returned, not reported as a lost connection */
    bool lost;          /* the connection was given up; nothing more is sent */
    int status;         /* the CPU's status letter, 0 unknown */
    char *degraded_for; /* the reason reported, or NULL */
    uint32_t values[SB_MAX_ITEMS];
    uint8_t tx[SB_MAX_REQUEST], rx[SB_MAX_REPLY];
} sbc;

bool sbc_open(sbc *f, gw_err *err);
uint16_t sbc_next(sbc *f); /* the sequence number for the next request */
/* Send f->tx (n bytes, sequence number f->seq) and wait for its reply, sending it again up to
 * `again` times: 0 with *res (SB_DATA or SB_ACK) and *r, ETIMEDOUT (accounted: degrades, and after
 * reconnect_after in a row ends the connection), or ECONNABORTED when the connection ended
 * (gw_conn_lost was called, or in start() *why is set, malloc'd). */
int sbc_exchange(sbc *f, size_t n, int again, sb_result *res, sb_reply *r, char **why);
/* Report degraded for the first reason that holds (timeouts, a stopped CPU), or running. */
void sbc_update_state(sbc *f);
bool sbc_stopped(const sbc *f);

#endif
