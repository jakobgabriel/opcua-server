/* Edge fleet messages from the broker: config envelopes (signed or not), the config
 * documents inside them, secret references, and the edges' status messages. */
#include "fuzz_common.h"
#include "gw_edge.h"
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
    return 0;
}
