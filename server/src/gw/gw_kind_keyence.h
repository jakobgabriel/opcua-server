/* The "keyence" connector kind's own state and its connection (gw_kind_keyence_io.c); private to
 * gw_kind_keyence.c and gw_kind_keyence_io.c. */
#ifndef GW_KIND_KEYENCE_H
#define GW_KIND_KEYENCE_H

#include <stdbool.h>
#include <stdint.h>

#include "gw_conn.h"
#include "gw_keyence.h"

typedef struct {
    gw_conn_ctx *x;
    cJSON *config;
    char *where, *host;
    int port;
    const char *order;
    int fd;
    bool udp;
    bool stale; /* an answer may still come that is not for the next request: use a new socket */
    int timeout_ms, max_words, max_gap;
    int timeouts, reconnect_after;
    int status_interval_ms;
    int64_t status_at; /* monotonic ms of the last status read */
    bool starting;     /* in start(): failures are returned, not reported as a lost connection */
    bool lost;         /* the connection was given up; nothing more is sent */
    int mode;          /* ?M: 0 PROGRAM, 1 RUN, -1 unknown */
    uint32_t error;    /* ?E: the PLC's error number, 0 none */
    int64_t reopened_at; /* monotonic ms of the last transparent reconnect */
    char *degraded_for;  /* the reason reported, or NULL */
    uint32_t values[KV_MAX_VALUES];
    size_t rxn;
    char rx[KV_MAX_LINE];
} kvc;

typedef struct {
    const char *line; /* in f->rx, without CR LF; never empty */
    size_t len;
    int error; /* of an "E<n>" reply, else -1 */
} kv_reply;

bool kvc_open(kvc *f, gw_err *err);
/* Send a command (with its CR) and wait for the reply line, without accounting: 0, ETIMEDOUT, or
 * an errno with *why (malloc'd, may be NULL). */
int kvc_exchange(kvc *f, const char *cmd, size_t n, kv_reply *r, char **why);
/* A command: 0 with *r, ETIMEDOUT (accounted: degrades, and after reconnect_after timeouts in a
 * row ends the connection), or ECONNABORTED when the connection ended (gw_conn_lost was called). */
int kvc_request(kvc *f, const char *cmd, size_t n, kv_reply *r);
/* Report degraded for the first reason that holds (timeouts, PROGRAM, an error), or running. */
void kvc_update_state(kvc *f);

#endif
