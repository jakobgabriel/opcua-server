#ifndef SRV_SECURITY_H
#define SRV_SECURITY_H

#include <open62541/server.h>
#include "srv_config.h"

/* Certificates (files or security.auto_cert), client certificate verification
 * (security.client_certificates), security policies, endpoints filtered by
 * security.modes, access control and user token policies (auth.x509).
 *
 * `local_client_cert` (may be NULL) is the gateway's in-process client
 * certificate: always accepted, also with a trust list. Updates
 * cfg->security.cert_file/key_file when a certificate is generated. */
int srv_security_apply(UA_Server *server, UA_ServerConfig *uacfg, SrvConfig *cfg,
                       const UA_ByteString *local_client_cert);

/* True when the configuration has a policy other than None. */
bool srv_security_has_secure_policy(const SrvConfig *cfg);
/* True when "None" is one of security.policies. */
bool srv_security_has_none_policy(const SrvConfig *cfg);
/* The message security modes endpoints may use (SrvModes bitmask). */
enum { SRV_MODE_NONE = 1, SRV_MODE_SIGN = 2, SRV_MODE_SIGNANDENCRYPT = 4 };
unsigned srv_security_modes(const SrvConfig *cfg);

#endif
