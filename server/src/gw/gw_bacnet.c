/* BACnet addresses: object types, properties and "<object>:<instance>[.<property>][[<index>]]"
 * (gw_bacnet.h). */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "gw_bacnet.h"
#include "gw_util.h"

typedef struct {
    uint32_t id;
    const char *name;
} named;

static const named TYPES[] = {
    {0, "analog-input"},        {1, "analog-output"},
    {2, "analog-value"},        {3, "binary-input"},
    {4, "binary-output"},       {5, "binary-value"},
    {6, "calendar"},            {7, "command"},
    {8, "device"},              {9, "event-enrollment"},
    {10, "file"},               {11, "group"},
    {12, "loop"},               {13, "multi-state-input"},
    {14, "multi-state-output"}, {15, "notification-class"},
    {16, "program"},            {17, "schedule"},
    {18, "averaging"},          {19, "multi-state-value"},
    {20, "trend-log"},          {21, "life-safety-point"},
    {22, "life-safety-zone"},   {23, "accumulator"},
    {24, "pulse-converter"},    {39, "bitstring-value"},
    {40, "characterstring-value"}, {42, "date-value"},
    {44, "datetime-value"},     {45, "integer-value"},
    {46, "large-analog-value"}, {47, "octetstring-value"},
    {48, "positive-integer-value"}, {50, "time-value"},
};

static const named SHORT_TYPES[] = {
    {0, "ai"}, {1, "ao"}, {2, "av"}, {3, "bi"}, {4, "bo"}, {5, "bv"}, {13, "msi"}, {14, "mso"}, {19, "msv"}, {8, "dev"},
};

static const named PROPS[] = {
    {4, "active-text"},
    {12, "application-software-version"},
    {22, "cov-increment"},
    {28, "description"},
    {36, "event-state"},
    {44, "firmware-revision"},
    {45, "high-limit"},
    {46, "inactive-text"},
    {56, "local-date"},
    {57, "local-time"},
    {58, "location"},
    {59, "low-limit"},
    {62, "max-apdu-length-accepted"},
    {65, "max-pres-value"},
    {69, "min-pres-value"},
    {70, "model-name"},
    {74, "number-of-states"},
    {75, "object-identifier"},
    {76, "object-list"},
    {77, "object-name"},
    {79, "object-type"},
    {81, "out-of-service"},
    {84, "polarity"},
    {85, "present-value"},
    {87, "priority-array"},
    {98, "protocol-version"},
    {103, "reliability"},
    {104, "relinquish-default"},
    {106, "resolution"},
    {107, "segmentation-supported"},
    {110, "state-text"},
    {111, "status-flags"},
    {112, "system-status"},
    {117, "units"},
    {120, "vendor-identifier"},
    {121, "vendor-name"},
};

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static const char *name_of(const named *t, size_t n, uint32_t id) {
    for (size_t i = 0; i < n; i++)
        if (t[i].id == id) return t[i].name;
    return NULL;
}

static bool id_of(const named *t, size_t n, const char *s, size_t len, uint32_t *id) {
    for (size_t i = 0; i < n; i++)
        if (strlen(t[i].name) == len && !strncasecmp(t[i].name, s, len)) {
            *id = t[i].id;
            return true;
        }
    return false;
}

const char *bn_type_name(uint16_t type) { return name_of(TYPES, COUNT(TYPES), type); }
const char *bn_prop_name(uint32_t prop) { return name_of(PROPS, COUNT(PROPS), prop); }

char *bn_object_text(uint16_t type, uint32_t instance) {
    const char *n = bn_type_name(type);
    return n ? gw_printf("%s:%u", n, instance) : gw_printf("%u:%u", type, instance);
}

bool bn_is_binary(uint16_t t) { return t == BN_OBJ_BI || t == BN_OBJ_BO || t == BN_OBJ_BV; }
bool bn_is_multistate(uint16_t t) { return t == BN_OBJ_MSI || t == BN_OBJ_MSO || t == BN_OBJ_MSV; }
bool bn_is_analog(uint16_t t) { return t == BN_OBJ_AI || t == BN_OBJ_AO || t == BN_OBJ_AV || t == 46; }

/* a decimal number of at most max, all of [s, s+len) */
static bool number(const char *s, size_t len, uint64_t max, uint64_t *out) {
    if (!len || len > 10) return false;
    uint64_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (!isdigit((unsigned char)s[i])) return false;
        v = v * 10 + (uint64_t)(s[i] - '0');
    }
    if (v > max) return false;
    *out = v;
    return true;
}

static bool fail(char **why, const char *fmt, const char *s) {
    *why = gw_printf(fmt, s);
    return false;
}

bool bn_parse_address(const char *s, bn_addr *a, char **why) {
    *why = NULL;
    memset(a, 0, sizeof *a);
    a->property = BN_PROP_PRESENT_VALUE;
    a->index = BN_NO_INDEX;
    if (!s || !*s) return fail(why, "%sthe address is empty: use <object>:<instance>, e.g. analog-input:3", "");
    const char *colon = strchr(s, ':');
    if (!colon) return fail(why, "'%s' has no instance: use <object>:<instance>, e.g. analog-input:3", s);
    size_t tl = (size_t)(colon - s);
    uint32_t type;
    uint64_t num;
    if (number(s, tl, 1023, &num)) type = (uint32_t)num;
    else if (!id_of(TYPES, COUNT(TYPES), s, tl, &type) && !id_of(SHORT_TYPES, COUNT(SHORT_TYPES), s, tl, &type))
        return fail(why, "unknown object type in '%s' (analog-input, ai, binary-value, device, ... or a number)", s);
    a->type = (uint16_t)type;
    const char *p = colon + 1;
    size_t il = strcspn(p, ".[");
    if (!number(p, il, 4194303, &num)) return fail(why, "the instance in '%s' must be a number from 0 to 4194303", s);
    a->instance = (uint32_t)num;
    p += il;
    if (*p == '.') {
        p++;
        size_t pl = strcspn(p, "[");
        uint32_t prop;
        if (number(p, pl, 4194303, &num)) prop = (uint32_t)num;
        else if (!id_of(PROPS, COUNT(PROPS), p, pl, &prop))
            return fail(why, "unknown property in '%s' (present-value, object-name, status-flags, ... or a number)", s);
        a->property = prop;
        p += pl;
    }
    if (*p == '[') {
        const char *end = strchr(p, ']');
        if (!end || end[1] || !number(p + 1, (size_t)(end - p - 1), 0xFFFFFFFE, &num))
            return fail(why, "the array index in '%s' must be [<number>] at the end", s);
        if (num > INT32_MAX) return fail(why, "the array index in '%s' is too large", s);
        a->index = (int32_t)num;
        p = end + 1;
    }
    if (*p) return fail(why, "unexpected text at the end of '%s'", s);
    return true;
}

bn_wtype bn_write_type(const bn_addr *a) {
    if (a->index != BN_NO_INDEX) return BN_W_NONE;
    switch (a->property) {
    case BN_PROP_PRESENT_VALUE:
        if (a->type == BN_OBJ_AI || a->type == BN_OBJ_BI || a->type == BN_OBJ_MSI) return BN_W_NONE;
        if (bn_is_analog(a->type)) return BN_W_REAL;
        if (bn_is_binary(a->type)) return BN_W_BOOL_ENUM;
        if (bn_is_multistate(a->type) || a->type == 48) return BN_W_UNSIGNED;
        if (a->type == 45) return BN_W_SIGNED;
        if (a->type == 40) return BN_W_STRING;
        return BN_W_NONE;
    case BN_PROP_OBJECT_NAME:
    case 28: /* description */
    case 58: /* location */
        return BN_W_STRING;
    case 81: /* out-of-service */
        return BN_W_BOOL;
    case 22: /* cov-increment */
    case 45: /* high-limit */
    case 59: /* low-limit */
        return BN_W_REAL;
    default: return BN_W_NONE;
    }
}

const char *bn_why_readonly(const bn_addr *a) {
    if (a->index != BN_NO_INDEX) return "array elements are read-only";
    if (a->property == BN_PROP_PRESENT_VALUE)
        return a->type == BN_OBJ_AI || a->type == BN_OBJ_BI || a->type == BN_OBJ_MSI
                   ? "the present-value of an input object is read-only"
                   : "the gateway writes the present-value of analog, binary, multi-state, integer and "
                     "characterstring objects only";
    return "the gateway writes present-value, object-name, description, location, out-of-service, "
           "cov-increment, high-limit and low-limit only";
}

static const char *const SYSTEM_STATUS[] = {"operational",         "operational-read-only", "download-required",
                                            "download-in-progress", "non-operational",       "backup-in-progress"};

const char *bn_system_status_name(uint32_t s) {
    return s < COUNT(SYSTEM_STATUS) ? SYSTEM_STATUS[s] : "an unknown state";
}
