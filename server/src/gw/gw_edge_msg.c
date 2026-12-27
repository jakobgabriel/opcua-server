/* The messages between the registry and its edges, without gateway state: signed config envelopes,
 * secret references, topics and the edge's status. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "gw_edge.h"
#include "gw_fleet.h"
#include "gw_sign.h"
#include "gw_util.h"

#define MAX_MESSAGE GW_EDGE_MAX_MESSAGE
#define MAX_STATUS 65536

bool gw_edge_valid_id(const char *s) {
    if (!s || !*s || strlen(s) > 128) return false;
    for (const char *p = s; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' ||
              *p == '_' || *p == '.'))
            return false;
    return true;
}

char *gw_edge_topic(const char *edge_id, const char *leaf) { return gw_printf(GW_EDGE_TOPIC_PREFIX "%s/%s", edge_id, leaf); }

const char *gw_edge_bridge_type(const char *kind) {
    static const char *const MAP[][2] = {{"ads", "ads-to-opcua"},       {"bacnet", "bacnet-to-opcua"},
                                         {"fins", "fins-to-opcua"},     {"cip", "cip-to-opcua"},
                                         {"keyence", "keyence-to-opcua"}, {"panasonic", "panasonic-to-opcua"}, {"melsec", "melsec-to-opcua"}, {"modbus", "modbus-to-opcua"},
                                         {"pccc", "pccc-to-opcua"},     {"s7", "s7-to-opcua"},
                                         {"s7plus", "s7plus-to-opcua"}};
    for (size_t i = 0; kind && i < sizeof MAP / sizeof MAP[0]; i++)
        if (!strcmp(kind, MAP[i][0])) return MAP[i][1];
    return NULL;
}

cJSON *gw_edge_open_envelope(const char *payload, size_t len, const char *pub, const char *edge_id, char **why) {
    *why = NULL;
    if (len > MAX_MESSAGE) {
        *why = strdup("the config message is too large");
        return NULL;
    }
    cJSON *env = cJSON_ParseWithLength(payload, len);
    const cJSON *text = cJSON_GetObjectItem(env, "config"), *sig = cJSON_GetObjectItem(env, "signature");
    if (!cJSON_IsObject(env) || !cJSON_IsString(text) || !cJSON_IsString(sig)) {
        cJSON_Delete(env);
        *why = strdup("the config message is not {\"config\": \"...\", \"signature\": \"...\"}");
        return NULL;
    }
    if (!gw_sign_verify(pub, text->valuestring, strlen(text->valuestring), sig->valuestring)) {
        cJSON_Delete(env);
        *why = strdup("the signature does not verify with the central part's public key");
        return NULL;
    }
    cJSON *doc = cJSON_Parse(text->valuestring);
    cJSON_Delete(env);
    const cJSON *v = cJSON_GetObjectItem(doc, "version");
    if (!cJSON_IsObject(doc) || !gw_json_is_int(v) || v->valuedouble < 1 || v->valuedouble > 9007199254740991.0) {
        cJSON_Delete(doc);
        *why = strdup("the config is not an object with an integer version >= 1");
        return NULL;
    }
    if (!gw_str_eq(gw_json_str(doc, "edge_id", NULL), edge_id)) {
        *why = gw_printf("the config is for edge '%s', not '%s'", gw_json_str(doc, "edge_id", "?"), edge_id);
        cJSON_Delete(doc);
        return NULL;
    }
    return doc;
}

char *gw_edge_seal(const cJSON *config, const char *priv) {
    char *text = gw_json_print(config);
    char *sig = gw_sign(priv, text, strlen(text));
    char *out = NULL;
    if (sig) {
        cJSON *env = cJSON_CreateObject();
        cJSON_AddStringToObject(env, "config", text);
        cJSON_AddStringToObject(env, "signature", sig);
        out = gw_json_print(env);
        cJSON_Delete(env);
    }
    free(sig);
    free(text);
    return out;
}

#define SECRET_OPEN "${secret:"

static char *resolve(const char *s, const cJSON *secrets, gw_strv *missing) {
    gw_sb sb = {0};
    const char *p = s;
    for (;;) {
        const char *a = strstr(p, SECRET_OPEN);
        const char *b = a ? strchr(a, '}') : NULL;
        if (!a || !b) break;
        gw_sb_addn(&sb, p, (size_t)(a - p));
        char *name = strndup(a + strlen(SECRET_OPEN), (size_t)(b - a - strlen(SECRET_OPEN)));
        const cJSON *v = cJSON_GetObjectItem(secrets, name);
        if (cJSON_IsString(v)) gw_sb_add(&sb, v->valuestring);
        else if (missing) gw_strv_push(missing, name);
        free(name);
        p = b + 1;
    }
    gw_sb_add(&sb, p);
    return gw_sb_take(&sb);
}

void gw_edge_resolve_secrets(cJSON *doc, const cJSON *secrets, gw_strv *missing) {
    cJSON *it;
    cJSON_ArrayForEach(it, doc) {
        if (cJSON_IsString(it) && strstr(it->valuestring, SECRET_OPEN)) {
            char *r = resolve(it->valuestring, secrets, missing);
            cJSON_SetValuestring(it, r);
            free(r);
        } else if (cJSON_IsObject(it) || cJSON_IsArray(it)) {
            gw_edge_resolve_secrets(it, secrets, missing);
        }
    }
}

/* A secret field must be exactly one reference. */
bool gw_edge_is_reference(const char *s) {
    size_t n = strlen(s);
    if (!gw_starts_with(s, SECRET_OPEN) || n < strlen(SECRET_OPEN) + 2 || s[n - 1] != '}') return false;
    for (const char *p = s + strlen(SECRET_OPEN); p < s + n - 1; p++)
        if (*p == '}' || *p == '{' || *p == '$') return false;
    return true;
}

cJSON *gw_fleet_parse_status(const char *payload, size_t len) {
    if (len == 0 || len > MAX_STATUS) return NULL;
    cJSON *s = cJSON_ParseWithLength(payload, len);
    const cJSON *st = cJSON_GetObjectItem(s, "state");
    if (!cJSON_IsObject(s) || !cJSON_IsString(st)) {
        cJSON_Delete(s);
        return NULL;
    }
    const cJSON *a = cJSON_GetObjectItem(s, "applied");
    if (a && !cJSON_IsNull(a) && !gw_json_is_int(a)) {
        cJSON_Delete(s);
        return NULL;
    }
    return s;
}
