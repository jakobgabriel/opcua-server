#define _GNU_SOURCE
#include "gw_write_policy.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_schema.h"
#include "gw_util.h"

#define MAX_DEPTH 16 /* nesting of a written value that is looked into */
#define REAL_EPS 1.2e-7 /* relative rounding of a 32-bit REAL */

typedef enum { M_OPEN, M_ALLOWLIST, M_READ_ONLY } mode;

typedef struct {
    char *pattern;
    bool has_min, has_max, has_step, has_verify, verify, four_eyes;
    double min, max, step;
    cJSON *values; /* array or NULL */
} limit;

struct gw_wpol {
    mode mode;
    gw_strv allow, deny;
    limit *limits;
    size_t nlimits;
    double per_second, per_address_ms, confirm_within;
    unsigned refuse_when;
    bool verify, previous, has_four_eyes;
    gw_wpol *also; /* a write has to pass this one too */
};

/* ----------------------------------------------------------------- config */

cJSON *gw_wpol_schema(bool run_state) {
    static const char *const TEXT =
        "{\"type\":\"object\",\"additionalProperties\":false,\"required\":[\"mode\"],"
        "\"description\":\"Which addresses may be written, whatever the path (API, routes, bridges)\",\"properties\":{"
        "\"mode\":{\"enum\":[\"read_only\",\"allowlist\",\"open\"],"
        "\"description\":\"read_only: no writes; allowlist: only addresses in allow; open: all but those in deny\"},"
        "\"allow\":{\"type\":\"array\",\"maxItems\":10000,\"items\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":512},"
        "\"description\":\"Address patterns (* and ?) that may be written; call:<method> allows a method that changes "
        "the device\"},"
        "\"deny\":{\"type\":\"array\",\"maxItems\":10000,\"items\":{\"type\":\"string\",\"minLength\":1,\"maxLength\":512},"
        "\"description\":\"Address patterns that may not be written; wins over allow\"},"
        "\"limits\":{\"type\":\"object\",\"description\":\"Address pattern -> limits; all that match apply\","
        "\"additionalProperties\":{\"type\":\"object\",\"additionalProperties\":false,\"properties\":{"
        "\"min\":{\"type\":\"number\"},\"max\":{\"type\":\"number\"},"
        "\"max_step\":{\"type\":\"number\",\"minimum\":0,"
        "\"description\":\"Largest change from the value read just before the write\"},"
        "\"values\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":1000,\"description\":\"The values allowed\"},"
        "\"verify\":{\"type\":\"boolean\",\"description\":\"Overrides verify for these addresses\"},"
        "\"four_eyes\":{\"type\":\"boolean\",\"description\":\"A second API token has to confirm each write; "
        "writes by any other way (OPC UA, routes, bridges) are refused\"}}}},"
        "\"confirm_within_s\":{\"type\":\"integer\",\"minimum\":5,\"maximum\":3600,\"default\":60,"
        "\"description\":\"How long a four_eyes write waits for its confirmation\"},"
        "\"rate\":{\"type\":\"object\",\"additionalProperties\":false,\"properties\":{"
        "\"per_second\":{\"type\":\"number\",\"minimum\":0,\"description\":\"Writes per second to the device; 0: no limit\"},"
        "\"per_address_ms\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":86400000,"
        "\"description\":\"Shortest time between two writes to one address; 0: no limit\"}}},"
        "\"verify\":{\"type\":\"boolean\",\"default\":false,"
        "\"description\":\"Read the address back after a write; a different value fails the write\"},"
        "\"record_previous\":{\"type\":\"boolean\",\"default\":false,"
        "\"description\":\"Read the address before a write and put the value into the audit\"}}}";
    cJSON *s = cJSON_Parse(TEXT);
    if (run_state)
        cJSON_AddItemToObject(
            cJSON_GetObjectItem(s, "properties"), "refuse_when",
            cJSON_Parse("{\"type\":\"array\",\"items\":{\"enum\":[\"program\",\"fault\",\"unknown\"]},"
                        "\"description\":\"PLC states in which writes are refused; unknown: the state was not read\"}"));
    cJSON *also = cJSON_Duplicate(s, true);
    cJSON_DeleteItemFromObject(also, "description");
    cJSON_AddStringToObject(also, "description", "A second policy: a write has to pass both. An edge puts its hub.edge.write_policy here");
    cJSON_AddItemToObject(cJSON_GetObjectItem(s, "properties"), "also", also);
    return s;
}

static bool has_num(const cJSON *o, const char *k, double *v) {
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!cJSON_IsNumber(j)) return false;
    *v = j->valuedouble;
    return true;
}

static void add_error(cJSON **errors, const char *pointer, const char *pattern, const char *text) {
    if (!*errors) *errors = cJSON_CreateArray();
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "pointer", pointer);
    char *m = gw_printf("%s: %s", pattern, text);
    cJSON_AddStringToObject(e, "message", m);
    free(m);
    cJSON_AddItemToArray(*errors, e);
}

static void check_limits(cJSON **errors, const cJSON *policy, const char *pointer) {
    const cJSON *l;
    cJSON_ArrayForEach(l, cJSON_GetObjectItemCaseSensitive(policy, "limits")) {
        double lo, hi;
        if (has_num(l, "min", &lo) && has_num(l, "max", &hi) && lo > hi)
            add_error(errors, pointer, l->string, "min is greater than max");
        /* it would look protected without being it */
        if (gw_json_bool(l, "four_eyes", false) && !strncasecmp(l->string, "call:", 5))
            add_error(errors, pointer, l->string, "four_eyes is for addresses; a method is allowed or not");
    }
}

cJSON *gw_wpol_check(const cJSON *policy) {
    cJSON *errors = NULL;
    check_limits(&errors, policy, "/write_policy/limits");
    check_limits(&errors, cJSON_GetObjectItemCaseSensitive(policy, "also"), "/write_policy/also/limits");
    return errors;
}

char *gw_wpol_invalid(const cJSON *policy) {
    cJSON *schema = gw_wpol_schema(true);
    cJSON_DeleteItemFromObject(cJSON_GetObjectItem(schema, "properties"), "also");
    cJSON *errors = gw_schema_validate(schema, schema, policy, "");
    if (!cJSON_GetArraySize(errors)) {
        cJSON_Delete(errors);
        errors = gw_wpol_check(policy);
    }
    const cJSON *e = cJSON_GetArrayItem(errors, 0);
    char *text = e ? gw_printf("%s %s", gw_json_str(e, "pointer", ""), gw_json_str(e, "message", "invalid")) : NULL;
    cJSON_Delete(errors);
    cJSON_Delete(schema);
    return text;
}

cJSON *gw_wpol_both(const cJSON *policy, const cJSON *also) {
    if (!policy) return also ? cJSON_Duplicate(also, true) : NULL;
    cJSON *p = cJSON_Duplicate(policy, true);
    if (!also || !cJSON_IsObject(p)) return p; /* not an object: refused by the schema */
    /* there are two layers and this one wins, also over a key that is there twice */
    while (cJSON_GetObjectItem(p, "also")) cJSON_DeleteItemFromObject(p, "also");
    cJSON_AddItemToObject(p, "also", cJSON_Duplicate(also, true));
    return p;
}

static void patterns(gw_strv *out, const cJSON *a) {
    const cJSON *it;
    cJSON_ArrayForEach(it, a) if (cJSON_IsString(it)) gw_strv_push(out, it->valuestring);
}

static gw_wpol *layer(const cJSON *policy) {
    gw_wpol *p = calloc(1, sizeof *p);
    const char *m = gw_json_str(policy, "mode", "read_only"); /* the schema requires it; nothing gives away a write */
    p->mode = !strcmp(m, "open") ? M_OPEN : !strcmp(m, "allowlist") ? M_ALLOWLIST : M_READ_ONLY;
    patterns(&p->allow, cJSON_GetObjectItemCaseSensitive(policy, "allow"));
    patterns(&p->deny, cJSON_GetObjectItemCaseSensitive(policy, "deny"));
    const cJSON *limits = cJSON_GetObjectItemCaseSensitive(policy, "limits"), *l;
    int n = cJSON_GetArraySize(limits);
    p->limits = calloc(n ? (size_t)n : 1, sizeof *p->limits);
    cJSON_ArrayForEach(l, limits) {
        limit *o = &p->limits[p->nlimits++];
        o->pattern = strdup(l->string ? l->string : "");
        o->has_min = has_num(l, "min", &o->min);
        o->has_max = has_num(l, "max", &o->max);
        o->has_step = has_num(l, "max_step", &o->step);
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(l, "verify");
        o->has_verify = cJSON_IsBool(v);
        o->four_eyes = gw_json_bool(l, "four_eyes", false);
        p->has_four_eyes |= o->four_eyes;
        o->verify = cJSON_IsTrue(v);
        v = cJSON_GetObjectItemCaseSensitive(l, "values");
        o->values = cJSON_IsArray(v) ? cJSON_Duplicate(v, true) : NULL;
    }
    const cJSON *rate = cJSON_GetObjectItemCaseSensitive(policy, "rate"), *it;
    p->per_second = gw_json_num(rate, "per_second", 0);
    p->per_address_ms = gw_json_num(rate, "per_address_ms", 0);
    cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(policy, "refuse_when")) {
        if (!cJSON_IsString(it)) continue;
        if (!strcmp(it->valuestring, "program")) p->refuse_when |= GW_PLC_PROGRAM;
        if (!strcmp(it->valuestring, "fault")) p->refuse_when |= GW_PLC_FAULT;
        if (!strcmp(it->valuestring, "unknown")) p->refuse_when |= GW_PLC_UNKNOWN;
    }
    p->confirm_within = gw_json_num(policy, "confirm_within_s", 60);
    p->verify = gw_json_bool(policy, "verify", false);
    p->previous = gw_json_bool(policy, "record_previous", false);
    return p;
}

gw_wpol *gw_wpol_new(const cJSON *policy) {
    if (!cJSON_IsObject(policy)) return NULL;
    gw_wpol *p = layer(policy);
    const cJSON *also = cJSON_GetObjectItemCaseSensitive(policy, "also");
    if (also) p->also = layer(also); /* whatever it is: nothing gives away a write */
    return p;
}

void gw_wpol_free(gw_wpol *p) {
    if (!p) return;
    gw_strv_free(&p->allow);
    gw_strv_free(&p->deny);
    for (size_t i = 0; i < p->nlimits; i++) {
        free(p->limits[i].pattern);
        cJSON_Delete(p->limits[i].values);
    }
    free(p->limits);
    gw_wpol_free(p->also);
    free(p);
}

/* The stricter one of both layers. */
double gw_wpol_confirm_within(const gw_wpol *p) {
    if (!p) return 0;
    return p->also ? fmin(p->confirm_within, p->also->confirm_within) : p->confirm_within;
}
double gw_wpol_per_second(const gw_wpol *p) {
    if (!p) return 0;
    double other = gw_wpol_per_second(p->also);
    return p->per_second > 0 && other > 0 ? fmin(p->per_second, other) : fmax(p->per_second, other);
}
double gw_wpol_per_address_ms(const gw_wpol *p) {
    return p ? fmax(p->per_address_ms, gw_wpol_per_address_ms(p->also)) : 0;
}

/* --------------------------------------------------------------- addresses */

bool gw_wpol_match(const char *pattern, const char *s) {
    const char *star = NULL, *back = NULL;
    while (*s) { /* one point to go back to is enough for '*': no recursion, at most |pattern| * |s| steps */
        if (*pattern == '*') {
            star = ++pattern;
            back = s;
        } else if (*pattern && (*pattern == '?' || tolower((unsigned char)*pattern) == tolower((unsigned char)*s))) {
            pattern++;
            s++;
        } else if (star) {
            pattern = star;
            s = ++back;
        } else {
            return false;
        }
    }
    while (*pattern == '*') pattern++;
    return !*pattern;
}

static bool any(const gw_strv *v, const char *address) {
    for (size_t i = 0; i < v->n; i++)
        if (gw_wpol_match(v->v[i], address)) return true;
    return false;
}

static bool no(const char **why, const char *text) {
    if (why) *why = text;
    return false;
}

bool gw_wpol_may_write(const gw_wpol *p, const char *address, const char **why) {
    if (!p) return true;
    if (p->mode == M_READ_ONLY) return no(why, "the connector is read-only");
    if (any(&p->deny, address)) return no(why, "the address is denied");
    if (p->mode == M_ALLOWLIST && !any(&p->allow, address)) return no(why, "the address is not in the allowlist");
    return gw_wpol_may_write(p->also, address, why);
}

bool gw_wpol_may_call(const gw_wpol *p, const char *method, const char **why) {
    if (!p) return true;
    if (p->mode == M_READ_ONLY) return no(why, "the connector is read-only");
    char *a = gw_printf("call:%s", method);
    bool denied = any(&p->deny, a), allowed = false;
    /* only an explicit "call:" pattern: "*" is meant for addresses, and a method takes its own */
    for (size_t i = 0; i < p->allow.n && !allowed; i++)
        allowed = !strncasecmp(p->allow.v[i], "call:", 5) && gw_wpol_match(p->allow.v[i], a);
    free(a);
    if (denied) return no(why, "the method is denied");
    if (!allowed) return no(why, "the method changes the device and allow has no call: entry for it");
    return gw_wpol_may_call(p->also, method, why);
}

/* ------------------------------------------------------------------ values */

static bool refuse(gw_err *err, const char *address, const limit *l, const char *what) {
    return gw_fail(err, "value_out_of_limits", 422, "%s: %s (write_policy limit '%s')", address, what, l->pattern);
}

static bool in_limit(const limit *l, const char *address, const cJSON *v, int depth, gw_err *err) {
    if (cJSON_IsArray(v)) {
        if (depth >= MAX_DEPTH) return refuse(err, address, l, "the value is nested too deeply");
        const cJSON *e;
        cJSON_ArrayForEach(e, v) if (!in_limit(l, address, e, depth + 1, err)) return false;
        return true;
    }
    if (l->has_min || l->has_max || l->has_step) {
        if (!cJSON_IsNumber(v)) return refuse(err, address, l, "the value is not a number");
        double d = v->valuedouble;
        char msg[96];
        if (l->has_min && !(d >= l->min)) {
            snprintf(msg, sizeof msg, "%g is below the minimum %g", d, l->min);
            return refuse(err, address, l, msg);
        }
        if (l->has_max && !(d <= l->max)) {
            snprintf(msg, sizeof msg, "%g is above the maximum %g", d, l->max);
            return refuse(err, address, l, msg);
        }
    }
    if (!l->values) return true;
    const cJSON *a;
    cJSON_ArrayForEach(a, l->values) if (v && gw_json_equal(a, v)) return true;
    return refuse(err, address, l, "the value is not one of those allowed");
}

static bool value_ok(const gw_wpol *p, const char *address, const cJSON *v, int depth, gw_err *err) {
    for (size_t i = 0; i < p->nlimits; i++)
        if (gw_wpol_match(p->limits[i].pattern, address) && !in_limit(&p->limits[i], address, v, 0, err)) return false;
    if (!cJSON_IsObject(v)) return true;
    /* a whole structure: its members have addresses of their own */
    if (depth >= MAX_DEPTH)
        return gw_fail(err, "value_out_of_limits", 422, "%s: the value is nested too deeply", address);
    const cJSON *m;
    cJSON_ArrayForEach(m, v) {
        char *a = gw_printf("%s.%s", address, m->string ? m->string : "");
        bool ok = true;
        if (any(&p->deny, a)) ok = gw_fail(err, "write_refused", 403, "%s: the address is denied (write_policy)", a);
        ok = ok && value_ok(p, a, m, depth + 1, err);
        free(a);
        if (!ok) return false;
    }
    return true;
}

bool gw_wpol_value_ok(const gw_wpol *p, const char *address, const cJSON *v, gw_err *err) {
    return !p || (value_ok(p, address, v, 0, err) && gw_wpol_value_ok(p->also, address, v, err));
}

static bool four_eyes(const gw_wpol *p, const char *address, const cJSON *v, int depth) {
    for (size_t i = 0; i < p->nlimits; i++)
        if (p->limits[i].four_eyes && gw_wpol_match(p->limits[i].pattern, address)) return true;
    if (!cJSON_IsObject(v)) return false;
    if (depth >= MAX_DEPTH) return true;
    const cJSON *m;
    cJSON_ArrayForEach(m, v) {
        char *a = gw_printf("%s.%s", address, m->string ? m->string : "");
        bool yes = four_eyes(p, a, m, depth + 1);
        free(a);
        if (yes) return true;
    }
    return false;
}

bool gw_wpol_four_eyes(const gw_wpol *p, const char *address, const cJSON *v) {
    return p && ((p->has_four_eyes && four_eyes(p, address, v, 0)) || gw_wpol_four_eyes(p->also, address, v));
}

gw_wpol_io gw_wpol_io_for(const gw_wpol *p, const char *address) {
    gw_wpol_io io = {0};
    if (!p) return io;
    io.verify = p->verify;
    io.previous = p->previous;
    io.refuse_when = p->refuse_when;
    for (size_t i = 0; i < p->nlimits; i++) {
        const limit *l = &p->limits[i];
        if ((!l->has_step && !l->has_verify) || !gw_wpol_match(l->pattern, address)) continue;
        if (l->has_step) {
            io.max_step = io.step ? fmin(io.max_step, l->step) : l->step;
            io.step = true;
        }
        if (l->has_verify) io.verify = l->verify;
    }
    if (!p->also) return io;
    gw_wpol_io b = gw_wpol_io_for(p->also, address);
    if (b.step) io.max_step = io.step ? fmin(io.max_step, b.max_step) : b.max_step;
    io.step |= b.step;
    io.verify |= b.verify;
    io.previous |= b.previous;
    io.refuse_when |= b.refuse_when;
    return io;
}

bool gw_wpol_step_ok(double max, const char *address, const cJSON *cur, const cJSON *v, gw_err *err) {
    if (cJSON_IsArray(v) && cJSON_IsArray(cur) && cJSON_GetArraySize(v) == cJSON_GetArraySize(cur)) {
        const cJSON *c = cur->child, *e;
        cJSON_ArrayForEach(e, v) {
            if (!gw_wpol_step_ok(max, address, c, e, err)) return false;
            c = c->next;
        }
        return true;
    }
    if (!cJSON_IsNumber(v) || !cJSON_IsNumber(cur))
        return gw_fail(err, "value_out_of_limits", 422, "%s: max_step cannot be checked against the present value",
                       address);
    double d = fabs(v->valuedouble - cur->valuedouble);
    /* a step of exactly max_step stays allowed when a REAL is rounded */
    if (d <= max + REAL_EPS * fmax(fabs(v->valuedouble), fabs(cur->valuedouble))) return true;
    return gw_fail(err, "value_out_of_limits", 422, "%s: %g is %g away from the present value %g; max_step is %g",
                   address, v->valuedouble, d, cur->valuedouble, max);
}

static bool as_num(const cJSON *v, double *d) {
    if (cJSON_IsBool(v)) *d = cJSON_IsTrue(v);
    else if (cJSON_IsNumber(v)) *d = v->valuedouble;
    else return false;
    return true;
}

static size_t padded_len(const char *s) {
    size_t n = strlen(s);
    while (n && s[n - 1] == ' ') n--;
    return n;
}

static bool same(const cJSON *w, const cJSON *r, int depth) {
    double a, b;
    if (as_num(w, &a) && as_num(r, &b)) return a == b || fabs(a - b) <= REAL_EPS * fmax(fabs(a), fabs(b));
    if (cJSON_IsString(w) && cJSON_IsString(r)) {
        size_t n = padded_len(w->valuestring);
        return n == padded_len(r->valuestring) && !memcmp(w->valuestring, r->valuestring, n);
    }
    if (cJSON_IsArray(w) && cJSON_IsArray(r) && depth < MAX_DEPTH) {
        const cJSON *x = w->child, *y = r->child;
        for (; x && y; x = x->next, y = y->next)
            if (!same(x, y, depth + 1)) return false;
        return !x && !y;
    }
    return w && r && gw_json_equal(w, r);
}

bool gw_wpol_same(const cJSON *written, const cJSON *read) { return same(written, read, 0); }
