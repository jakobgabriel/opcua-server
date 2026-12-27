/* The "panasonic" connector kind's own state and its connection (gw_kind_panasonic_io.c); private
 * to gw_kind_panasonic.c and gw_kind_panasonic_io.c. */
#ifndef GW_KIND_PANASONIC_H
#define GW_KIND_PANASONIC_H

#include <stdbool.h>
#include <stdint.h>

#include "gw_conn.h"
#include "gw_panasonic.h"

typedef struct {
    gw_conn_ctx *x;
    cJSON *config;
    char *where, *host;
    int port;
    const char *order;
    int station; /* 0: EE */
    bool ext;    /* expansion frames ('<') */
    int fd;
    bool udp;
    bool stale; /* an answer may still come that is not for the next request: use a new socket */
    int timeout_ms, max_words, max_gap;
    int timeouts, reconnect_after;
    int status_interval_ms;
    int64_t status_at; /* monotonic ms of the last status read */
    bool starting;     /* in start(): failures are returned, not reported as a lost connection */
    bool lost;         /* the connection was given up; nothing more is sent */
    int mode;          /* 0 PROG, 1 RUN, -1 unknown */
    uint32_t error;    /* the PLC's self-diagnostic error, 0 none */
    int64_t reopened_at; /* monotonic ms of the last transparent reconnect */
    char *degraded_for;  /* the reason reported, or NULL */
    uint16_t values[MW_EXT_WORDS];
    size_t rxn;
    char rx[MW_MAX_LINE + 2];
    char cmd[MW_EXT_COMMAND + 1];
} mwc;

bool mwc_open(mwc *f, gw_err *err);
/* Send a command and wait for its reply, without accounting: 0 (*res says what the reply is),
 * ETIMEDOUT, or an errno with *why (malloc'd, may be NULL). */
int mwc_exchange(mwc *f, const char *cmd, mw_result *res, mw_reply *r, char **why);
/* A command: 0 with *res and *r, ETIMEDOUT (accounted: degrades, and after reconnect_after timeouts
 * in a row ends the connection), or ECONNABORTED when the connection ended (gw_conn_lost was called). */
int mwc_request(mwc *f, const char *cmd, mw_result *res, mw_reply *r);
/* Report degraded for the first reason that holds (timeouts, PROG, an error), or running. */
void mwc_update_state(mwc *f);

#endif
