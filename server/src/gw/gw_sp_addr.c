#define _GNU_SOURCE
#include "gw_sp_addr.h"

#include <stdlib.h>
#include <string.h>

#include "gw_util.h"

void gw_sp_addr_clear(gw_sp_addr *a) {
    free(a->group);
    free(a->node);
    free(a->device);
    free(a->metric);
    memset(a, 0, sizeof *a);
}

bool gw_sp_addr_parse(const char *address, gw_sp_addr *a, const char **why) {
    memset(a, 0, sizeof *a);
    const char *colon = strchr(address, ':');
    if (!colon || !colon[1]) {
        *why = "expected <group>/<node>[/<device>]:<metric>";
        return false;
    }
    char *head = strndup(address, (size_t)(colon - address));
    gw_strv ids = gw_split(head, '/', false);
    free(head);
    bool ok = ids.n == 2 || ids.n == 3;
    for (size_t i = 0; ok && i < ids.n; i++) ok = *ids.v[i] != 0;
    if (!ok) {
        gw_strv_free(&ids);
        *why = "expected <group>/<node>[/<device>] before ':'";
        return false;
    }
    a->group = strdup(ids.v[0]);
    a->node = strdup(ids.v[1]);
    a->device = ids.n == 3 ? strdup(ids.v[2]) : NULL;
    a->metric = strdup(colon + 1);
    gw_strv_free(&ids);
    return true;
}

char *gw_sp_addr_str(const char *group, const char *node, const char *device, const char *metric) {
    return device ? gw_printf("%s/%s/%s:%s", group, node, device, metric) : gw_printf("%s/%s:%s", group, node, metric);
}

static bool metric_wild(const char *m) { return !strcmp(m, "#") || gw_ends_with(m, "/#"); }

bool gw_sp_addr_wild(const gw_sp_addr *a) {
    return !strcmp(a->group, "+") || !strcmp(a->node, "+") || (a->device && !strcmp(a->device, "+")) ||
           metric_wild(a->metric);
}

bool gw_sp_id_match(const char *p, const char *v) {
    if (!p || !v) return !p && !v;
    return !strcmp(p, "+") || !strcmp(p, v);
}

static bool metric_match(const char *p, const char *name) {
    if (!strcmp(p, "#")) return true;
    if (gw_ends_with(p, "/#")) return !strncmp(name, p, strlen(p) - 1);
    return !strcmp(p, name);
}

bool gw_sp_addr_match(const gw_sp_addr *p, const char *group, const char *node, const char *device, const char *metric) {
    return gw_sp_id_match(p->group, group) && gw_sp_id_match(p->node, node) && gw_sp_id_match(p->device, device) &&
           metric_match(p->metric, metric);
}
