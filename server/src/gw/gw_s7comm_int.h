/* Internal to the S7comm client (gw_s7comm*.c): the connection and the framing its parts
 * share. Not for other modules: use gw_s7comm.h. */
#ifndef GW_S7COMM_INT_H
#define GW_S7COMM_INT_H

#include "gw_s7comm.h"

#define MAX_JOBS 8      /* parallel jobs we ask for and use at most */
#define MAX_FRAGMENTS 64 /* continuation requests of one user-data function */
#define HDR_JOB 10       /* S7 header of a job or user-data request */
#define HDR_ACK 12       /* S7 header of an acknowledgement (with error class and code) */

struct s7cli {
    int fd;
    int pdu, jobs, timeout_ms;
    uint16_t ref;
    uint8_t *rx;  /* reassembled S7 PDU */
    size_t rx_cap;
};

uint16_t s7ci_be16(const uint8_t *p);
void s7ci_put16(uint8_t *p, unsigned v);
uint16_t s7ci_next_ref(s7cli *c);
int s7ci_recv_pdu(s7cli *c, size_t *len);
int s7ci_send_pdu(s7cli *c, const uint8_t *s7, size_t len);
int s7ci_reply_ref(const uint8_t *s7, size_t len);
int s7ci_transact(s7cli *c, const uint8_t *req, size_t len, size_t *rlen);

#endif
