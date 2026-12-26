/* Signed write commands from the central server to its edges (spec plc-write-safety).
 *
 * The central server appends one Sparkplug metric, "$cmd_sig", to a DCMD or NCMD for a registered
 * edge. Its text is "v1:<time, ms>:<nonce>:<Ed25519 signature>" with a fixed length, and it is always
 * the last field, so the edge can cut it off and check the signature over exactly the bytes that were
 * sent (and the topic, the time and the nonce); nothing has to be decoded or put into a canonical
 * form for that.
 *
 * One object per gateway, usable from any thread. */
#ifndef GW_CMD_AUTH_H
#define GW_CMD_AUTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GW_CMD_SIG "$cmd_sig"
#define GW_CMD_SIG_LEN 156 /* bytes at the end of the payload */
#define GW_CMD_MAX_AGE_MS 30000

typedef struct gw_cmd_auth gw_cmd_auth;
gw_cmd_auth *gw_cmd_auth_new(void);
void gw_cmd_auth_free(gw_cmd_auth *a);

/* ---- central: the registry's key and the edges (by id = Sparkplug edge node) */
void gw_cmd_auth_key(gw_cmd_auth *a, const char *priv);
void gw_cmd_auth_edge(gw_cmd_auth *a, const char *id, bool registered);
/* Append the signature when node is a registered edge; *payload is malloc'd and replaced. Commands
 * to other nodes stay as they are. false: it could not be signed. */
bool gw_cmd_auth_sign(gw_cmd_auth *a, const char *node, const char *topic, uint8_t **payload, size_t *len, int64_t now);

/* ---- edge */
typedef struct {
    const char *id;       /* commands to other nodes are not checked */
    const char *pub;      /* the registry's public key */
    int64_t max_age_ms;   /* how far a command's time may be from this clock */
    int64_t since;        /* commands signed before this are refused: their nonces are not known */
    bool accept_unsigned;
} gw_cmd_expect;
void gw_cmd_auth_expect(gw_cmd_auth *a, const gw_cmd_expect *e);
/* The length of the payload without the signature metric (len when it has none). */
size_t gw_cmd_auth_body(const uint8_t *payload, size_t len);
/* Whether a received command may be carried out. Counts refusals. */
bool gw_cmd_auth_ok(gw_cmd_auth *a, const char *node, const char *topic, const uint8_t *payload, size_t len, int64_t now);

typedef struct {
    uint64_t refused;
    bool accept_unsigned;
    char *topic, *why;   /* of the last refusal, or NULL; free them */
    bool has_offset;
    int64_t offset_ms;   /* time of the last accepted command minus this clock */
} gw_cmd_stats;
void gw_cmd_auth_stats(gw_cmd_auth *a, gw_cmd_stats *out);

#endif
