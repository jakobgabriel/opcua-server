#define _GNU_SOURCE
#include "gw_cmd_auth.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_sign.h"
#include "gw_util.h"

#define NONCE_HEX 32
#define TIME_DIGITS 13
#define SIG_B64 88
#define TEXT_LEN (3 + TIME_DIGITS + 1 + NONCE_HEX + 1 + SIG_B64)
#define MAX_NONCES 100000 /* per generation */

/* Payload.metrics { name: "$cmd_sig" datatype: String string_value: <TEXT_LEN bytes> } up to the text */
static const uint8_t PREFIX[] = {0x12, 0x99, 0x01, 0x0a, 8, '$', 'c', 'm', 'd', '_', 's', 'i', 'g', 0x20, 12, 0x7a, 0x8a, 0x01};
_Static_assert(TEXT_LEN == 138 && sizeof PREFIX + TEXT_LEN == GW_CMD_SIG_LEN, "the lengths in PREFIX");

struct gw_cmd_auth {
    pthread_mutex_t mu;
    /* central */
    char *priv;
    gw_map *edges;
    /* edge */
    char *id, *pub;
    int64_t max_age, since;
    bool accept_unsigned;
    gw_map *seen, *seen_before; /* nonces, in two generations of at least 2 * max_age each */
    int64_t seen_from;
    uint64_t refused;
    char *last_topic, *last_why;
    bool has_offset;
    int64_t offset;
};

gw_cmd_auth *gw_cmd_auth_new(void) {
    gw_cmd_auth *a = calloc(1, sizeof *a);
    pthread_mutex_init(&a->mu, NULL);
    a->edges = gw_map_new();
    a->seen = gw_map_new();
    a->seen_before = gw_map_new();
    return a;
}

static void set_secret(char **s, const char *v) {
    if (*s) explicit_bzero(*s, strlen(*s));
    free(*s);
    *s = gw_strdup(v);
}

void gw_cmd_auth_free(gw_cmd_auth *a) {
    if (!a) return;
    set_secret(&a->priv, NULL);
    gw_map_free(a->edges);
    gw_map_free(a->seen);
    gw_map_free(a->seen_before);
    free(a->id);
    free(a->pub);
    free(a->last_topic);
    free(a->last_why);
    pthread_mutex_destroy(&a->mu);
    free(a);
}

/* What is signed: a purpose, so that the signature is good for nothing else, then all that counts. */
static uint8_t *signed_bytes(const char *topic, const char *stamp, const uint8_t *body, size_t len, size_t *n) {
    char *head = gw_printf("opcua-server command v1\n%s\n%s\n", topic, stamp);
    size_t hl = strlen(head);
    uint8_t *m = malloc(hl + len);
    memcpy(m, head, hl);
    if (len) memcpy(m + hl, body, len);
    free(head);
    *n = hl + len;
    return m;
}

/* ------------------------------------------------------------ central */

void gw_cmd_auth_key(gw_cmd_auth *a, const char *priv) {
    pthread_mutex_lock(&a->mu);
    set_secret(&a->priv, priv);
    pthread_mutex_unlock(&a->mu);
}

void gw_cmd_auth_edge(gw_cmd_auth *a, const char *id, bool registered) {
    pthread_mutex_lock(&a->mu);
    if (registered) gw_map_set(a->edges, id, a);
    else gw_map_del(a->edges, id);
    pthread_mutex_unlock(&a->mu);
}

bool gw_cmd_auth_sign(gw_cmd_auth *a, const char *node, const char *topic, uint8_t **payload, size_t *len, int64_t now) {
    pthread_mutex_lock(&a->mu);
    char *priv = a->priv && gw_map_has(a->edges, node) ? strdup(a->priv) : NULL;
    pthread_mutex_unlock(&a->mu);
    if (!priv) return true;
    char nonce[NONCE_HEX + 1], stamp[TIME_DIGITS + NONCE_HEX + 16];
    gw_random_hex(nonce, NONCE_HEX / 2);
    snprintf(stamp, sizeof stamp, "%0*" PRId64 ":%s", TIME_DIGITS, now, nonce);
    size_t n;
    uint8_t *m = signed_bytes(topic, stamp, *payload, *len, &n);
    char *sig = gw_sign(priv, m, n);
    free(m);
    set_secret(&priv, NULL);
    char *text = sig ? gw_printf("v1:%s:%s", stamp, sig + strlen(GW_SIGN_PREFIX)) : NULL;
    bool ok = text && strlen(text) == TEXT_LEN;
    if (ok) {
        *payload = realloc(*payload, *len + GW_CMD_SIG_LEN);
        memcpy(*payload + *len, PREFIX, sizeof PREFIX);
        memcpy(*payload + *len + sizeof PREFIX, text, TEXT_LEN);
        *len += GW_CMD_SIG_LEN;
    }
    free(text);
    free(sig);
    return ok;
}

/* ------------------------------------------------------------ edge */

void gw_cmd_auth_expect(gw_cmd_auth *a, const gw_cmd_expect *e) {
    pthread_mutex_lock(&a->mu);
    free(a->id);
    free(a->pub);
    a->id = strdup(e->id);
    a->pub = strdup(e->pub);
    a->max_age = e->max_age_ms;
    a->since = e->since;
    a->accept_unsigned = e->accept_unsigned;
    pthread_mutex_unlock(&a->mu);
}

size_t gw_cmd_auth_body(const uint8_t *payload, size_t len) {
    if (len < GW_CMD_SIG_LEN || memcmp(payload + len - GW_CMD_SIG_LEN, PREFIX, sizeof PREFIX)) return len;
    return len - GW_CMD_SIG_LEN;
}

/* The text's parts: stamp "<time>:<nonce>", nonce and signature; false when it has another form. */
static bool split_text(const char *t, char *stamp, int64_t *ts, const char **nonce, char *sig) {
    if (memcmp(t, "v1:", 3)) return false;
    memcpy(stamp, t + 3, TIME_DIGITS + 1 + NONCE_HEX);
    stamp[TIME_DIGITS + 1 + NONCE_HEX] = 0;
    *ts = 0;
    for (int i = 0; i < TIME_DIGITS; i++) {
        if (stamp[i] < '0' || stamp[i] > '9') return false;
        *ts = *ts * 10 + (stamp[i] - '0');
    }
    if (stamp[TIME_DIGITS] != ':' || t[3 + TIME_DIGITS + 1 + NONCE_HEX] != ':') return false;
    *nonce = stamp + TIME_DIGITS + 1;
    if (strspn(*nonce, "0123456789abcdef") != NONCE_HEX) return false;
    memcpy(sig, GW_SIGN_PREFIX, strlen(GW_SIGN_PREFIX));
    memcpy(sig + strlen(GW_SIGN_PREFIX), t + TEXT_LEN - SIG_B64, SIG_B64);
    sig[strlen(GW_SIGN_PREFIX) + SIG_B64] = 0;
    return true;
}

/* NULL: fine, else why not (malloc'd). The cheap checks first: anybody can send. */
static char *check(gw_cmd_auth *a, const char *topic, const uint8_t *p, size_t len, int64_t now) {
    size_t body = gw_cmd_auth_body(p, len);
    if (body == len) return a->accept_unsigned ? NULL : strdup("the command is not signed");
    char stamp[TIME_DIGITS + 1 + NONCE_HEX + 1], sig[sizeof GW_SIGN_PREFIX + SIG_B64];
    const char *nonce;
    int64_t ts;
    if (!split_text((const char *)p + body + sizeof PREFIX, stamp, &ts, &nonce, sig))
        return strdup("the command's signature is malformed");
    if (ts - now > a->max_age || now - ts > a->max_age)
        return gw_printf("the command was signed %" PRId64 " s %s by this edge's clock (allowed: %" PRId64 " s)",
                         (ts > now ? ts - now : now - ts) / 1000, ts > now ? "in the future" : "ago", a->max_age / 1000);
    if (ts < a->since) return strdup("the command was signed before this edge started");
    if (gw_map_has(a->seen, nonce) || gw_map_has(a->seen_before, nonce)) return strdup("the command was already received (replay)");
    size_t n;
    uint8_t *m = signed_bytes(topic, stamp, p, body, &n);
    bool ok = gw_sign_verify(a->pub, m, n, sig);
    free(m);
    if (!ok) return strdup("the command's signature does not verify with the central server's public key");
    /* only signed commands get here, so nobody else can fill the memory */
    if (now - a->seen_from >= 2 * a->max_age || now < a->seen_from) {
        gw_map_free(a->seen_before);
        a->seen_before = a->seen;
        a->seen = gw_map_new();
        a->seen_from = now;
    }
    if (gw_map_count(a->seen) >= MAX_NONCES) return strdup("too many commands");
    gw_map_set(a->seen, nonce, a);
    a->has_offset = true;
    a->offset = ts - now;
    return NULL;
}

bool gw_cmd_auth_ok(gw_cmd_auth *a, const char *node, const char *topic, const uint8_t *payload, size_t len, int64_t now) {
    pthread_mutex_lock(&a->mu);
    char *why = a->id && !strcmp(a->id, node) ? check(a, topic, payload, len, now) : NULL;
    bool ok = !why;
    if (why) {
        a->refused++;
        free(a->last_topic);
        free(a->last_why);
        a->last_topic = strdup(topic);
        a->last_why = why;
    }
    pthread_mutex_unlock(&a->mu);
    return ok;
}

void gw_cmd_auth_stats(gw_cmd_auth *a, gw_cmd_stats *out) {
    pthread_mutex_lock(&a->mu);
    *out = (gw_cmd_stats){.refused = a->refused, .accept_unsigned = a->accept_unsigned, .topic = gw_strdup(a->last_topic), .why = gw_strdup(a->last_why),
                          .has_offset = a->has_offset, .offset_ms = a->offset};
    pthread_mutex_unlock(&a->mu);
}
