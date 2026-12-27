/* Edge fleet messages from the broker: config envelopes (signed or not), the config
 * documents inside them, secret references, and the edges' status messages. */
#include "fuzz_common.h"
#include "gw_cmd_auth.h"
#include "gw_edge.h"
#include "gw_modules.h"
#include "gw_fleet.h"
#include "gw_sign.h"
#include "gw_util.h"

/* a fixed key pair (the seed is only for fuzzing) */
#define PRIV "ed25519:AAECAwQFBgcICQoLDA0ODxAREhMUFRYXGBkaGxwdHh8="

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static char *pub;
    if (!pub) pub = gw_sign_public(PRIV);
    char *why = NULL;
    /* the input as a message from the broker */
    cJSON *doc = gw_edge_open_envelope((const char *)data, size, pub, "e1", &why);
    cJSON_Delete(doc);
    free(why);
    why = NULL;
    cJSON *st = gw_fleet_parse_status((const char *)data, size);
    cJSON_Delete(st);
    /* the input as a correctly signed config document */
    char *text = fz_str(data, size);
    char *sig = gw_sign(PRIV, text, strlen(text));
    cJSON *env = cJSON_CreateObject();
    cJSON_AddStringToObject(env, "config", text);
    cJSON_AddStringToObject(env, "signature", sig ? sig : "");
    char *msg = gw_json_print(env);
    doc = gw_edge_open_envelope(msg, strlen(msg), pub, "e1", &why);
    if (doc) {
        cJSON *secrets = cJSON_Parse("{\"a\":\"x\",\"pw\":\"${secret:a}\"}");
        gw_strv missing = {0};
        gw_edge_resolve_secrets(doc, secrets, &missing);
        gw_strv_free(&missing);
        cJSON_Delete(secrets);
        cJSON_Delete(doc);
    }
    free(why);
    free(msg);
    cJSON_Delete(env);
    free(sig);
    (void)gw_edge_valid_id(text);
    (void)gw_edge_bridge_type(text);
    free(text);
    /* the input as a write command: as it came, as an attacker's signature text, and signed */
    static gw_cmd_auth *a;
    if (!a) {
        a = gw_cmd_auth_new();
        gw_cmd_expect x = {.id = "e1", .pub = pub, .max_age_ms = 30000};
        gw_cmd_auth_expect(a, &x);
        gw_cmd_auth_key(a, PRIV);
        gw_cmd_auth_edge(a, "e1", true);
    }
    static int64_t now = 1800000000000LL;
    now += 1000;
    if (gw_cmd_auth_ok(a, "e1", "t", data, size, now)) abort();
    uint8_t *p = malloc(size ? size : 1);
    if (size) memcpy(p, data, size);
    size_t n = size;
    if (!gw_cmd_auth_sign(a, "e1", "t", &p, &n, now) || gw_cmd_auth_body(p, n) != size) abort();
    size_t k = size < 138 ? size : 138;
    uint8_t *q = malloc(n);
    memcpy(q, p, n);
    if (k) memcpy(q + n - 138, data, k);
    if (k && memcmp(p, q, n) && gw_cmd_auth_ok(a, "e1", "t", q, n, now)) abort();
    if (!gw_cmd_auth_ok(a, "e1", "t", p, n, now) || gw_cmd_auth_ok(a, "e1", "t", p, n, now)) abort();
    free(q);
    free(p);
    return 0;
}
