/* The REST API (/healthz, /readyz, /api/v1/...) and WebSocket endpoints. */
#ifndef GW_API_H
#define GW_API_H

#include "gw_http.h"

void gw_api_handle(gw_gateway *gw, gw_req *req);
const gw_ws_handler *gw_api_ws_route(gw_gateway *gw, const char *path);

/* ---- helpers shared by the API modules */
typedef struct {
    const char *method;
    const char *pattern; /* "/api/v1/tags/{name*}/value"; {x} = one segment, {x*} = the rest */
    int role;            /* gw_role needed; 0 = none (endpoint authenticates itself) */
    void (*fn)(gw_gateway *gw, gw_req *req, char **params);
} gw_api_route;

/* Role of the request's bearer token (GW_ROLE_ADMIN when anonymous access is on).
 * Returns GW_ROLE_NONE and sets err (401) when the token is missing or wrong. *name: the
 * token's name (of the config, borrowed) or "anonymous". */
int gw_api_role_of(gw_gateway *gw, const char *bearer, const char **name, gw_err *err);
bool gw_api_need(gw_gateway *gw, gw_req *req, int role); /* responds 401/403 itself */
/* Validate a body against #/components/schemas/<name> of the OpenAPI document. */
bool gw_api_check_body(const cJSON *body, const char *component, gw_err *err);
bool gw_api_int_param(gw_req *req, const char *key, int def, int min, int max, int *out, gw_err *err);
/* {"items": [...], "next_cursor": ...} over names (borrowed), built by to_json(ctx, index). */
void gw_api_list(gw_req *req, const char *const *names, size_t n, cJSON *(*to_json)(void *ctx, size_t i), void *ctx);
/* A value record from an API body {value, quality, source_ts}; origin "api", stamped; token: who writes it. */
bool gw_api_record(const cJSON *body, const char *token, gw_value *out, gw_err *err);

/* Route tables of the other API modules. */
extern const gw_api_route gw_api_tag_routes[];
extern const gw_api_route gw_api_connector_routes[];
extern const gw_api_route gw_api_route_routes[];
extern const gw_api_route gw_api_bridge_routes[];
extern const gw_api_route gw_api_write_routes[]; /* gw_api_writes.c: /writes, /audit/writes */
extern const gw_api_route gw_api_fleet_routes[]; /* gw_fleet.c: /fleet, /edge, /edges */

#endif
