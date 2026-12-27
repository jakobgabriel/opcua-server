/* The "bacnet" connector kind's own state and its UDP link (gw_kind_bacnet_io.c); private to
 * gw_kind_bacnet*.c. */
#ifndef GW_KIND_BACNET_H
#define GW_KIND_BACNET_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/socket.h>

#include "gw_bacnet.h"
#include "gw_conn.h"

typedef struct {
    gw_conn_ctx *x;
    cJSON *config;
    char *host, *where;
    int port, local_port;
    int fd;
    bn_route r;
    uint8_t invoke;
    uint32_t device; /* the device object's instance */
    int timeout_ms;
    int max_cfg, max_per_request; /* properties per ReadPropertyMultiple: configured, current */
    bool rpm_unsupported;
    bool refused;         /* the last bnc_read_one: the device does not have or give the property */
    bool status_flags; /* read status-flags with present values */
    int write_priority;
    int timeouts, reconnect_after;
    int status_interval_ms;
    int64_t status_at;
    bool status_unsupported;
    int64_t system_status; /* -1 unknown */
    bool starting, lost;
    char *degraded_for;
    cJSON *objects; /* browse: [{address, name}] of the device's objects, read once per connection */
    uint8_t rx[BN_MAX_FRAME + 64];
} bnc;

/* The UDP socket towards the device. */
bool bnc_open(bnc *f, gw_err *err);
/* One confirmed request and its answer (*ap points into f->rx) without accounting: 0, ETIMEDOUT,
 * or an errno with *why (malloc'd, may be NULL). */
int bnc_exchange(bnc *f, uint8_t service, const uint8_t *params, size_t plen, bn_apdu *ap, char **why);
/* A confirmed request: 0 with *ap, ETIMEDOUT (accounted: degrades, and after reconnect_after
 * timeouts in a row ends the connection), or ECONNABORTED (gw_conn_lost was called). */
int bnc_request(bnc *f, uint8_t service, const uint8_t *params, size_t plen, bn_apdu *ap);
/* Who-Is to the device's address; the instance of the first I-Am, or -1 after the timeout. */
int64_t bnc_who_is(bnc *f);
/* Degraded for the first reason that holds (timeouts, then the device's system status). */
void bnc_update_state(bnc *f);
/* A device status that makes values uncertain, or NULL. */
const char *bnc_status_doubt(const bnc *f);

/* ReadProperty of one address: the value, or NULL with *why (malloc'd) and *e (0 when the
 * device answered with an error, ETIMEDOUT, ECONNABORTED). */
cJSON *bnc_read_one(bnc *f, const bn_addr *a, int *e, char **why);

/* the kind's read (gw_kind_bacnet.c) */
bool bnc_read_values(void *p, const char *const *addresses, size_t n, gw_value *out, gw_err *err);

/* browse (gw_kind_bacnet_browse.c) */
cJSON *bnc_browse_page(void *p, const char *node, const char *filter, size_t offset, size_t limit, size_t *total,
                       gw_err *err);
cJSON *bnc_browse(void *p, const char *node, gw_err *err);

#endif
