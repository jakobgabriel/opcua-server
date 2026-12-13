/* S7CommPlus transport and session for the "s7plus" connector kind: TCP, ISO-on-TCP
 * (TPKT/COTP), TLS inside COTP data frames, the session handshake, integrity ids
 * and password legitimation. Blocking, with a deadline on every wait; runs on the
 * connector's I/O thread. */
#ifndef GW_S7PLUS_CONN_H
#define GW_S7PLUS_CONN_H

#include <stdbool.h>
#include <stdint.h>

#include "gw_conn.h"
#include "gw_s7plus.h"

typedef enum { S7P_TLS_AUTO, S7P_TLS_ON, S7P_TLS_OFF } s7p_tls_mode;

typedef struct {
    const char *host;
    int port;
    int timeout_ms;
    s7p_tls_mode tls;
    const char *password; /* NULL or "": no legitimation */
    gw_conn_ctx *x;       /* for log lines; may be NULL */
} s7p_conn_opts;

typedef struct s7p_conn s7p_conn;

/* Connect and open a session. NULL with err: GW_E_IO (may work on retry) or
 * GW_E_PERMANENT (configuration or PLC settings that cannot work). */
s7p_conn *s7p_connect(const s7p_conn_opts *o, gw_err *err);
void s7p_close(s7p_conn *c);

/* One request: the reply payload (after its 10-byte header) into reply, its function
 * into *fn (the request's or S7P_FN_ERROR); timeout_ms 0 is the connection's. False,
 * with err (GW_E_IO), when the connection broke or timed out: it is unusable then. */
bool s7p_call(s7p_conn *c, uint16_t function, const s7p_buf *payload, s7p_buf *reply, uint16_t *fn, int timeout_ms,
              gw_err *err);

bool s7p_conn_tls(const s7p_conn *c);
int s7p_conn_version(const s7p_conn *c);
const char *s7p_conn_device(const s7p_conn *c); /* the PLC's device string, "" if unknown */

#endif
