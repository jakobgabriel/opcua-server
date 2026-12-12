#define _GNU_SOURCE
#include "gw_err.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set(gw_err *err, const char *code, int status, const char *fmt, va_list ap) {
    gw_err_clear(err);
    err->code = strdup(code);
    err->status = status;
    if (vasprintf(&err->message, fmt, ap) < 0) err->message = strdup(code);
}

bool gw_fail(gw_err *err, const char *code, int status, const char *fmt, ...) {
    if (!err) return false;
    va_list ap;
    va_start(ap, fmt);
    set(err, code, status, fmt, ap);
    va_end(ap);
    return false;
}

bool gw_fail_ptr(gw_err *err, const char *code, int status, const char *pointer, const char *pmsg, const char *fmt,
                 ...) {
    if (!err) return false;
    va_list ap;
    va_start(ap, fmt);
    set(err, code, status, fmt, ap);
    va_end(ap);
    gw_err_add(err, pointer, pmsg);
    return false;
}

bool gw_not_found(gw_err *err, const char *what) { return gw_fail(err, "not_found", 404, "%s not found", what); }

bool gw_already_exists(gw_err *err, const char *what) {
    return gw_fail(err, "already_exists", 409, "%s already exists", what);
}

void gw_err_add(gw_err *err, const char *pointer, const char *message) {
    if (!err) return;
    if (!err->errors) err->errors = cJSON_CreateArray();
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer ? pointer : "");
    cJSON_AddStringToObject(e, "message", message ? message : "");
    cJSON_AddItemToArray(err->errors, e);
}

void gw_err_clear(gw_err *err) {
    if (!err) return;
    free(err->code);
    free(err->message);
    cJSON_Delete(err->errors);
    cJSON_Delete(err->extra);
    memset(err, 0, sizeof *err);
}

void gw_err_move(gw_err *dst, gw_err *src) {
    if (!dst) {
        gw_err_clear(src);
        return;
    }
    gw_err_clear(dst);
    *dst = *src;
    memset(src, 0, sizeof *src);
}

cJSON *gw_err_problem(const gw_err *err) {
    const char *code = err->code ? err->code : "internal";
    cJSON *p = cJSON_CreateObject();
    char type[256];
    snprintf(type, sizeof type, "https://github.com/jakobgabriel/opcua-server/blob/main/docs/rest-api.md#%s", code);
    cJSON_AddStringToObject(p, "type", type);
    cJSON_AddStringToObject(p, "title", err->message ? err->message : code);
    cJSON_AddNumberToObject(p, "status", err->status ? err->status : 500);
    cJSON_AddStringToObject(p, "code", code);
    if (cJSON_GetArraySize(err->errors) > 0) cJSON_AddItemToObject(p, "errors", cJSON_Duplicate(err->errors, true));
    const cJSON *it;
    cJSON_ArrayForEach(it, err->extra) {
        if (!cJSON_GetObjectItemCaseSensitive(p, it->string)) /* never shadow the core members */
            cJSON_AddItemToObject(p, it->string, cJSON_Duplicate(it, true));
    }
    return p;
}
