#ifndef SRV_CERT_H
#define SRV_CERT_H

#include <open62541/types.h>
#include <stdbool.h>

struct cJSON;

/* A self-signed X.509 v3 application certificate (RSA, SHA-256) for OPC UA:
 * key usage digitalSignature/nonRepudiation/keyEncipherment/dataEncipherment/
 * keyCertSign, extended key usage serverAuth+clientAuth, and the given
 * subjectAltName entries ("URI:...", "DNS:...", "IP:a.b.c.d").
 * Returns 0 and DER cert/key, or -1 with a message in errbuf. */
int srv_cert_generate(const char *subject, const char *const *san, size_t nsan, int key_bits, int days,
                      UA_ByteString *cert_der, UA_ByteString *key_der, char *errbuf, size_t errlen);

/* security.auto_cert: the certificate and key files in auto_cert.dir, generated
 * when missing. On success *cert_path / *key_path are set (malloc'd). */
int srv_cert_ensure(const struct cJSON *raw, const char *app_uri, const char *app_name, char **cert_path,
                    char **key_path);

#endif
