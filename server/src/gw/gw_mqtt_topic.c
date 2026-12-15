/* MQTT topic names and filters, broker settings, and the "json"/"raw" payload formats shared
 * by the MQTT-based kinds; see gw_mqtt.h. */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>

#include "gw_mqtt.h"

/* ------------------------------------------------------------------ topics */

const char *gw_mqtt_check_topic(const char *topic, bool wildcards) {
    if (!topic || !*topic) return "topic is empty";
    if (strlen(topic) > 65535) return "topic is too long";
    gw_strv lv = gw_split(topic, '/', false);
    const char *why = NULL;
    for (size_t i = 0; i < lv.n && !why; i++) {
        const char *l = lv.v[i];
        if (strchr(l, '+') || strchr(l, '#')) {
            if (!wildcards) why = "wildcards (+, #) are not allowed in a publish topic";
            else if (strcmp(l, "+") && strcmp(l, "#")) why = "a wildcard must fill a whole level";
            else if (!strcmp(l, "#") && i != lv.n - 1) why = "'#' must be the last level";
        }
    }
    gw_strv_free(&lv);
    return why;
}

bool gw_mqtt_has_wildcards(const char *topic) {
    gw_strv lv = gw_split(topic, '/', false);
    bool w = false;
    for (size_t i = 0; i < lv.n; i++)
        if (!strcmp(lv.v[i], "+") || !strcmp(lv.v[i], "#")) w = true;
    gw_strv_free(&lv);
    return w;
}

bool gw_mqtt_wildcard_parts(const char *pattern, const char *topic, gw_strv *out) {
    memset(out, 0, sizeof *out);
    gw_strv p = gw_split(pattern, '/', false), t = gw_split(topic, '/', false);
    bool ok = true;
    if (p.n && (!strcmp(p.v[0], "+") || !strcmp(p.v[0], "#")) && t.n && t.v[0][0] == '$') ok = false;
    size_t i = 0;
    for (; ok && i < p.n; i++) {
        if (!strcmp(p.v[i], "#")) {
            for (size_t j = i; j < t.n; j++) gw_strv_push(out, t.v[j]);
            goto done;
        }
        if (i >= t.n) ok = false;
        else if (!strcmp(p.v[i], "+")) gw_strv_push(out, t.v[i]);
        else if (strcmp(p.v[i], t.v[i])) ok = false;
    }
    if (ok && p.n != t.n) ok = false;
done:
    gw_strv_free(&p);
    gw_strv_free(&t);
    if (!ok) gw_strv_free(out);
    return ok;
}

bool gw_mqtt_matches(const char *pattern, const char *topic) {
    if (!gw_mqtt_has_wildcards(pattern)) return !strcmp(pattern, topic);
    gw_strv parts;
    bool ok = gw_mqtt_wildcard_parts(pattern, topic, &parts);
    gw_strv_free(&parts);
    return ok;
}

cJSON *gw_mqtt_check_broker_config(const cJSON *config) {
    cJSON *errs = cJSON_CreateArray();
    const cJSON *tls = cJSON_GetObjectItem(config, "tls");
    bool cert = gw_json_str(tls, "client_cert", NULL) && *gw_json_str(tls, "client_cert", "");
    bool key = gw_json_str(tls, "client_key", NULL) && *gw_json_str(tls, "client_key", "");
    if (cert != key) {
        cJSON *e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "pointer", "/tls/client_cert");
        cJSON_AddStringToObject(e, "message", "client_cert and client_key go together");
        cJSON_AddItemToArray(errs, e);
    }
    return errs;
}

/* ---------------------------------------------------------------- payloads */

bool gw_utf8_valid(const void *data, size_t len) {
    const unsigned char *s = data;
    size_t i = 0;
    while (i < len) {
        unsigned char c = s[i];
        size_t n;
        if (c < 0x80) {
            i++;
            continue;
        }
        if (c >= 0xC2 && c <= 0xDF) n = 1;
        else if (c >= 0xE0 && c <= 0xEF) n = 2;
        else if (c >= 0xF0 && c <= 0xF4) n = 3;
        else return false;
        if (i + n >= len) return false;
        for (size_t k = 1; k <= n; k++)
            if ((s[i + k] & 0xC0) != 0x80) return false;
        i += n + 1;
    }
    return true;
}

bool gw_mqtt_decode(const void *payload, int len, const char *fmt, gw_value *out, char **why) {
    if (gw_str_eq(fmt, "raw")) {
        if (!gw_utf8_valid(payload, (size_t)len)) {
            *why = strdup("payload is not UTF-8 text");
            return false;
        }
        char *s = strndup(payload ? payload : "", (size_t)len);
        gw_value_init(out, cJSON_CreateString(s), GW_Q_GOOD);
        free(s);
        return true;
    }
    cJSON *doc = len > 0 ? cJSON_ParseWithLength(payload, (size_t)len) : NULL;
    if (!doc) {
        char shown[41];
        size_t n = len < 40 ? (size_t)len : 40;
        size_t k = 0;
        for (size_t i = 0; i < n; i++) {
            char ch = ((const char *)payload)[i];
            shown[k++] = (ch >= 32 && ch < 127) ? ch : '?';
        }
        shown[k] = 0;
        *why = gw_printf("payload is not JSON: '%s'", shown);
        return false;
    }
    gw_err err = {0};
    if (!gw_value_from_json(doc, out, &err)) {
        *why = strdup(err.message ? err.message : "invalid value");
        gw_err_clear(&err);
        return false;
    }
    return true;
}

char *gw_mqtt_encode(const gw_value *v, const char *fmt, int *len) {
    char *s;
    if (gw_str_eq(fmt, "raw")) {
        s = cJSON_IsString(v->value) ? strdup(v->value->valuestring) : v->value ? gw_json_print(v->value) : strdup("null");
    } else {
        cJSON *doc = cJSON_CreateObject();
        cJSON_AddItemToObject(doc, "value", v->value ? cJSON_Duplicate(v->value, true) : cJSON_CreateNull());
        cJSON_AddStringToObject(doc, "quality", gw_quality_name(v->quality));
        char ts[32];
        int64_t t = v->source_ts ? v->source_ts : v->server_ts ? v->server_ts : gw_now_ms();
        cJSON_AddStringToObject(doc, "timestamp", gw_ts_format(t, ts));
        if (v->quality != GW_Q_GOOD && v->status_detail) cJSON_AddStringToObject(doc, "status", v->status_detail);
        s = gw_json_print(doc);
        cJSON_Delete(doc);
    }
    *len = (int)strlen(s);
    return s;
}
