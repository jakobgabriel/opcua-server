/* The MQTT client's transport: a non-blocking TCP connection, with TLS through OpenSSL for
 * mqtts:// (CA file or the system's certificates, client certificate and key, host name
 * verification unless insecure_skip_verify). Used by gw_mqtt.c. Writes never raise SIGPIPE. */
#ifndef GW_MQTT_IO_H
#define GW_MQTT_IO_H

#include <cJSON.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#include "gw_err.h"

typedef struct gw_mqtt_io gw_mqtt_io;

/* Connects (and does the TLS handshake when secure) within timeout_ms. tls is the "tls" object
 * of the connector config. Failures: GW_E_PERMANENT for TLS setup and certificate errors,
 * GW_E_IO otherwise. */
gw_mqtt_io *gw_mqtt_io_open(const char *host, int port, bool secure, const cJSON *tls, int timeout_ms, gw_err *err);
void gw_mqtt_io_close(gw_mqtt_io *io);
int gw_mqtt_io_fd(const gw_mqtt_io *io);

/* > 0 bytes moved, 0 when it would block, -1 when the connection is closed or failed (*why). */
ssize_t gw_mqtt_io_read(gw_mqtt_io *io, void *buf, size_t n, const char **why);
ssize_t gw_mqtt_io_write(gw_mqtt_io *io, const void *buf, size_t n, const char **why);
/* TLS holds decrypted bytes that poll() cannot see. */
bool gw_mqtt_io_pending(const gw_mqtt_io *io);
/* The last read or write waits for the socket to become writable (TLS), not readable. */
bool gw_mqtt_io_wants_write(const gw_mqtt_io *io);

#endif
