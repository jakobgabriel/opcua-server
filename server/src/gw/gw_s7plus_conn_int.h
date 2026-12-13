/* Internal to the S7CommPlus transport and session (gw_s7plus_conn*.c): the connection and the
 * steps its parts share. Not for other modules: use gw_s7plus_conn.h. */
#ifndef GW_S7PLUS_CONN_INT_H
#define GW_S7PLUS_CONN_INT_H

#include <openssl/ssl.h>

#include "gw_s7plus_conn.h"

#define CLIENT_NAME "opcua-gateway" /* how the session introduces itself to the PLC */
#define S7_CIPHERS                                                                                                     \
    "ECDHE-RSA-AES128-GCM-SHA256:ECDHE-RSA-AES256-GCM-SHA384:AES128-GCM-SHA256:AES256-GCM-SHA384:AES128-SHA256:"       \
    "AES256-SHA256"

struct s7p_conn {
    int fd;
    int timeout_ms;
    gw_conn_ctx *x;
    char *where;
    SSL_CTX *ctx;
    SSL *ssl;
    BIO *rbio, *wbio; /* owned by ssl */
    s7p_buf in;       /* received plaintext not yet taken as a reply */
    s7p_buf pdu;      /* the last reply */
    int version;      /* frame version of the session */
    int reply_version; /* of the last reply */
    uint32_t session;
    uint16_t seq;
    bool with_iid;
    uint32_t iid_read, iid_write;
    char device[128];
};

void s7pc_logf_(s7p_conn *c, gw_log_level l, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
bool s7pc_tcp_connect(s7p_conn *c, const char *host, int port, int64_t deadline, gw_err *err);
bool s7pc_cotp_connect(s7p_conn *c, int64_t deadline, gw_err *err);
bool s7pc_exchange(s7p_conn *c, int version, uint16_t fn, uint32_t session, const s7p_buf *payload, bool iid,
                   s7p_buf *reply, uint16_t *rfn, int timeout_ms, gw_err *err);
bool s7pc_tls_start(s7p_conn *c, int64_t deadline, gw_err *err);

#endif
