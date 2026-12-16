/* The "pccc" connector kind's own state and its connection (gw_kind_pccc_io.c); private to
 * gw_kind_pccc.c and gw_kind_pccc_io.c. */
#ifndef GW_KIND_PCCC_H
#define GW_KIND_PCCC_H

#include <stdbool.h>
#include <stdint.h>

#include "gw_conn.h"
#include "gw_pccc.h"

typedef struct {
    gw_conn_ctx *x;
    cJSON *config;
    char *where;
    char *host;
    int port;
    int fd;
    uint32_t session;
    uint64_t context;
    bool connected; /* messages over a CIP connection (Forward Open), else unconnected */
    bool open;      /* the CIP connection is open */
    pc_conn conn;
    uint16_t seq, tns;
    uint32_t requestor; /* the serial number in the requestor ID */
    int timeout_ms, max_bytes, max_gap, rpi_ms;
    int timeouts, reconnect_after;
    int status_interval_ms;
    int64_t status_at;
    bool status_unsupported;
    int s1; /* status word S:1, -1 unknown */
    bool starting, lost;
    int64_t reopened_at;
    char *degraded_for;
    uint8_t rx[PC_ENCAP_HDR + PC_MAX_ENCAP];
} pcc;

/* Socket, RegisterSession and, when connected, Forward Open. */
bool pcc_open(pcc *f, gw_err *err);
/* Forward Close and UnRegisterSession (best effort), then the socket. */
void pcc_close(pcc *f);
/* A CIP message without accounting, unconnected unless connected and conn: 0 with *rsp and *rlen
 * pointing into f->rx, ETIMEDOUT, or an errno with *why (malloc'd, may be NULL). */
int pcc_exchange(pcc *f, bool conn, const uint8_t *msg, size_t len, const uint8_t **rsp, size_t *rlen, char **why);
/* A PCCC command: 0 with *out (its STS or CIP status may be an error), ETIMEDOUT (accounted:
 * degrades, and after reconnect_after timeouts in a row ends the connection), or ECONNABORTED
 * when the connection ended (gw_conn_lost was called). */
int pcc_pccc(pcc *f, uint8_t fnc, const uint8_t *data, size_t len, pc_reply *out);
/* Report degraded for the first reason that holds (timeouts, fault, not in run), or running. */
void pcc_update_state(pcc *f);
/* Why values read now are uncertain, or NULL. */
const char *pcc_doubt(pcc *f, char *buf, size_t n);

#endif
