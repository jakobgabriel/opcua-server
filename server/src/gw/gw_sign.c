#include "gw_sign.h"

#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

/* bytes of "ed25519:<base64>" when they are exactly want long, else NULL */
static uint8_t *decode(const char *s, size_t want) {
    if (!gw_starts_with(s, GW_SIGN_PREFIX)) return NULL;
    size_t n = 0;
    uint8_t *b = gw_base64_decode(s + strlen(GW_SIGN_PREFIX), &n, false);
    if (b && n == want) return b;
    free(b);
    return NULL;
}

static char *encode(const uint8_t *b, size_t n) {
    char *e = gw_base64_encode(b, n, false);
    char *s = gw_printf(GW_SIGN_PREFIX "%s", e);
    free(e);
    return s;
}

bool gw_sign_is_key(const char *s) {
    uint8_t *b = decode(s, 32);
    free(b);
    return b != NULL;
}

char *gw_sign_keygen(void) {
    uint8_t seed[32];
    if (RAND_bytes(seed, sizeof seed) != 1) return NULL;
    char *s = encode(seed, sizeof seed);
    OPENSSL_cleanse(seed, sizeof seed);
    return s;
}

static EVP_PKEY *private_key(const char *priv) {
    uint8_t *seed = decode(priv, 32);
    if (!seed) return NULL;
    EVP_PKEY *k = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL, seed, 32);
    OPENSSL_cleanse(seed, 32);
    free(seed);
    return k;
}

char *gw_sign_public(const char *priv) {
    EVP_PKEY *k = private_key(priv);
    if (!k) return NULL;
    uint8_t pub[32];
    size_t n = sizeof pub;
    char *s = EVP_PKEY_get_raw_public_key(k, pub, &n) == 1 && n == 32 ? encode(pub, n) : NULL;
    EVP_PKEY_free(k);
    return s;
}

char *gw_sign(const char *priv, const void *data, size_t len) {
    EVP_PKEY *k = private_key(priv);
    if (!k) return NULL;
    char *s = NULL;
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    uint8_t sig[64];
    size_t n = sizeof sig;
    if (ctx && EVP_DigestSignInit(ctx, NULL, NULL, NULL, k) == 1 &&
        EVP_DigestSign(ctx, sig, &n, data, len) == 1 && n == 64)
        s = encode(sig, n);
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(k);
    return s;
}

bool gw_sign_verify(const char *pub, const void *data, size_t len, const char *sig) {
    uint8_t *p = decode(pub, 32), *sg = decode(sig, 64);
    bool ok = false;
    EVP_PKEY *k = p ? EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, p, 32) : NULL;
    EVP_MD_CTX *ctx = k && sg ? EVP_MD_CTX_new() : NULL;
    if (ctx && EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, k) == 1)
        ok = EVP_DigestVerify(ctx, sg, 64, data, len) == 1;
    EVP_MD_CTX_free(ctx);
    EVP_PKEY_free(k);
    free(p);
    free(sg);
    return ok;
}
