/* Ed25519 signatures for the edge fleet (spec edge-runtime, edge-registry): the
 * central registry signs each edge's config, the edge verifies it against the
 * public key from its bootstrap file. Keys are written "ed25519:<base64>"
 * (32 raw bytes: the public key, or the private key's seed). */
#ifndef GW_SIGN_H
#define GW_SIGN_H

#include <stdbool.h>
#include <stddef.h>

#define GW_SIGN_PREFIX "ed25519:"

/* A new private key ("ed25519:<seed>"); NULL when the crypto library fails. */
char *gw_sign_keygen(void);
/* The public key of a private key; NULL when priv is not a key. */
char *gw_sign_public(const char *priv);
/* "ed25519:<signature>" of data; NULL when priv is not a key. */
char *gw_sign(const char *priv, const void *data, size_t len);
/* Whether sig is a valid signature of data by pub. Malformed keys or signatures are false. */
bool gw_sign_verify(const char *pub, const void *data, size_t len, const char *sig);
/* Whether s has the form of a key (prefix and 32 bytes). */
bool gw_sign_is_key(const char *s);

#endif
