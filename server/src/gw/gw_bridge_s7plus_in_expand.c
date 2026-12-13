/* s7plus-to-opcua bridge: expand: true, a struct or array symbol as one variable per
 * member, from browsing the connector. */
#define _GNU_SOURCE
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_bridge.h"
#include "gw_tags.h"
#include "gw_bridge_s7plus_in_int.h"

/* ------------------------------------------------------------ expansion */

/* "motor.rpm" -> "motor/rpm", "levels[1]" -> "levels/1", "grid[0,1]" -> "grid/0/1" */
static char *member_path(const char *m) {
    gw_sb sb = {0};
    for (const char *p = m; *p; p++) {
        if (*p == ']') continue;
        char c = *p == '.' || *p == '[' || *p == ',' ? '/' : *p;
        if (c == '/' && (sb.len == 0 || sb.buf[sb.len - 1] == '/')) continue;
        gw_sb_addc(&sb, c);
    }
    return gw_sb_take(&sb);
}

/* The bridge's items: the points, expanded ones replaced by the members found so far. */
static cJSON *items_of(gw_bridge *b) {
    pbi *t = b->st;
    cJSON *found = cJSON_CreateObject();
    const cJSON *p;
    cJSON_ArrayForEach(p, bs7p_points(b->spec)) {
        const char *name = gw_json_str(p, "name", "");
        if (!gw_json_bool(p, "expand", false)) {
            cJSON_AddItemToObject(found, name, cJSON_Duplicate(p, true));
            continue;
        }
        const cJSON *leaf;
        cJSON_ArrayForEach(leaf, cJSON_GetObjectItem(t->leaves, name)) {
            const char *member = gw_json_str(leaf, "member", "");
            char *path = member_path(member), *key = gw_printf("%s/%s", name, path);
            cJSON *q = cJSON_Duplicate(p, true);
            static const char *const DROP[] = {"name", "address", "expand", "datatype", "unit", "eu_range", NULL};
            for (size_t i = 0; DROP[i]; i++) cJSON_DeleteItemFromObject(q, DROP[i]);
            cJSON_AddStringToObject(q, "name", key);
            cJSON_AddStringToObject(q, "address", gw_json_str(leaf, "address", ""));
            cJSON_AddStringToObject(q, "datatype", gw_json_str(leaf, "datatype", "double"));
            cJSON_AddStringToObject(q, "member", member);
            if (!cJSON_GetObjectItem(found, key)) cJSON_AddItemToObject(found, key, q);
            else cJSON_Delete(q);
            free(path);
            free(key);
        }
    }
    return found;
}

void bs7p_reconcile_items(gw_bridge *b) {
    cJSON *found = items_of(b);
    gw_bridge_reconcile(b, found, NULL, NULL);
    cJSON_Delete(found);
}

typedef struct {
    uint64_t gen;
    char *point, *member;
} exp_ctx;

static void exp_ctx_free(void *arg) {
    exp_ctx *x = arg;
    free(x->point);
    free(x->member);
    free(x);
}

static size_t leaf_count(const pbi *t) {
    size_t n = 0;
    const cJSON *a;
    cJSON_ArrayForEach(a, t->work) n += (size_t)cJSON_GetArraySize(a);
    return n;
}

static void browse_node(gw_bridge *b, const char *point, const char *member, const char *address);

static void exp_done(gw_bridge *b, void *ctx, gw_op *op) {
    exp_ctx *x = ctx;
    if (!b || !b->st) return;
    pbi *t = b->st;
    if (x->gen != t->exp_gen) return;
    t->exp_pending--;
    if (op->err.code) {
        t->exp_failed = true;
        gw_bridge_warn(b, "expand", x->point, "%s", op->err.message ? op->err.message : "browse failed");
    } else {
        cJSON *leaves = cJSON_GetObjectItem(t->work, x->point);
        const cJSON *it;
        cJSON_ArrayForEach(it, op->result) {
            const char *label = gw_json_str(it, "name", ""), *addr = gw_json_str(it, "address", "");
            char *member = !*x->member ? strdup(label) : label[0] == '[' ? gw_printf("%s%s", x->member, label)
                                                                          : gw_printf("%s.%s", x->member, label);
            if (leaf_count(t) + (size_t)t->exp_pending >= MAX_EXPAND) {
                gw_bridge_warn(b, "expand", x->point, "more than %d members: the rest is left out", MAX_EXPAND);
            } else if (gw_json_bool(it, "has_children", false)) {
                browse_node(b, x->point, member, addr);
            } else {
                cJSON *l = cJSON_CreateObject();
                cJSON_AddStringToObject(l, "member", member);
                cJSON_AddStringToObject(l, "address", addr);
                const char *dt = gw_json_str(it, "datatype", NULL);
                cJSON_AddStringToObject(l, "datatype", dt ? dt : "double");
                cJSON_AddItemToArray(leaves, l);
            }
            free(member);
        }
    }
    if (t->exp_pending) return;
    if (!t->exp_failed) {
        cJSON *a;
        cJSON_ArrayForEach(a, t->work) if (!cJSON_GetArraySize(a))
            gw_bridge_warn(b, "expand", a->string, "has no members: expand needs a struct or array");
        cJSON_Delete(t->leaves);
        t->leaves = t->work;
        t->work = NULL;
        bs7p_reconcile_items(b);
        gw_bridge_health(b);
    }
}

static void browse_node(gw_bridge *b, const char *point, const char *member, const char *address) {
    pbi *t = b->st;
    gw_op *op = gw_op_new(GW_OP_BROWSE, NULL, NULL);
    op->address = strdup(address);
    exp_ctx *x = calloc(1, sizeof *x);
    x->gen = t->exp_gen;
    x->point = strdup(point);
    x->member = strdup(member);
    t->exp_pending++;
    gw_bridge_run(b, gw_bridge_src_conn(b), op, exp_done, x, exp_ctx_free);
}

/* Browse the expanded points' members (connected only). */
void bs7p_expand_points(gw_bridge *b) {
    pbi *t = b->st;
    if (!gw_bridge_connector_active(b, gw_bridge_src_conn(b))) return;
    t->exp_gen++;
    t->exp_pending = 0;
    t->exp_failed = false;
    cJSON_Delete(t->work);
    t->work = cJSON_CreateObject();
    const cJSON *p;
    cJSON_ArrayForEach(p, bs7p_points(b->spec)) {
        if (!gw_json_bool(p, "expand", false)) continue;
        const char *name = gw_json_str(p, "name", "");
        cJSON_AddArrayToObject(t->work, name);
        browse_node(b, name, "", gw_json_str(p, "address", ""));
    }
}
