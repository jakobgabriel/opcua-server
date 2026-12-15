/* The "melsec" connector kind's own state and its connection (gw_kind_melsec_io.c); private to
 * gw_kind_melsec.c and gw_kind_melsec_io.c. */
#ifndef GW_KIND_MELSEC_H
#define GW_KIND_MELSEC_H

#include <stdbool.h>
#include <stdint.h>

#include "gw_conn.h"
#include "gw_melsec.h"

typedef struct {
    gw_conn_ctx *x;
    cJSON *config;
    char *where;
    const char *order;
    mc_series series;
    mc_route r;
    int fd;
    bool udp;
    bool stale; /* 3E over TCP: a request timed out, so its answer may still come; reconnect first */
    uint16_t serial;
    uint16_t timer; /* the monitoring timer sent to the PLC, 250 ms units */
    int timeout_ms, max_words, max_points, max_gap;
    int timeouts, reconnect_after;
    int status_interval_ms;
    int64_t status_at; /* monotonic ms of the last status read */
    bool status_unsupported;
    bool starting; /* in start(): failures are returned, not reported as a lost connection */
    bool lost;     /* the connection was given up; nothing more is sent */
    int mode;      /* SD203: 0 RUN, 1 STEP-RUN, 2 STOP, 3 PAUSE, -1 unknown */
    char *host;
    int port;
    int64_t reopened_at; /* monotonic ms of the last transparent reconnect */
    char *degraded_for;  /* the reason reported, or NULL */
    uint8_t rx[MC_HDR_4E + 2 + MC_MAX_DATA];
} mcc;

/* The socket (and nothing more: MC has no session handshake). */
bool mcc_open(mcc *f, gw_err *err);
/* Send a request and wait for its response (*rsp points into f->rx) without accounting:
 * 0, ETIMEDOUT, or an errno with *why (malloc'd, may be NULL). */
int mcc_exchange(mcc *f, uint16_t cmd, uint16_t sub, const uint8_t *data, size_t dlen, mc_response *rsp, char **why);
/* A request: 0 with *rsp, ETIMEDOUT (accounted: degrades, and after reconnect_after timeouts in a
 * row ends the connection), or ECONNABORTED when the connection ended (gw_conn_lost was called). */
int mcc_request(mcc *f, uint16_t cmd, uint16_t sub, const uint8_t *data, size_t dlen, mc_response *rsp);
/* Report degraded for the first reason that holds (timeouts, then STOP or PAUSE), or running. */
void mcc_update_state(mcc *f);

#endif
