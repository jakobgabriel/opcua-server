/* Error shared by every gateway layer; the API renders it as RFC 9457 problem+json. */
#ifndef GW_ERR_H
#define GW_ERR_H

#include <cJSON.h>
#include <stdbool.h>

typedef struct {
    char *code;    /* machine-readable, e.g. "not_found" */
    char *message;
    int status;    /* HTTP status */
    cJSON *errors; /* array of {"pointer","message"} or NULL */
    cJSON *extra;  /* object merged into the problem document, or NULL */
} gw_err;

/* Set *err (if err != NULL) and return false so callers can `return gw_fail(...)`. */
bool gw_fail(gw_err *err, const char *code, int status, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
bool gw_fail_ptr(gw_err *err, const char *code, int status, const char *pointer, const char *pmsg, const char *fmt,
                 ...) __attribute__((format(printf, 6, 7)));
bool gw_not_found(gw_err *err, const char *what);
bool gw_already_exists(gw_err *err, const char *what);
void gw_err_add(gw_err *err, const char *pointer, const char *message);
void gw_err_clear(gw_err *err);
void gw_err_move(gw_err *dst, gw_err *src);
cJSON *gw_err_problem(const gw_err *err); /* problem+json document */

#endif
