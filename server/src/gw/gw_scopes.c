#include "gw_scopes.h"

#include <stdlib.h>
#include <string.h>

#include "gw_tags.h"
#include "gw_util.h"
#include "gw_write_policy.h"

const char *gw_scopes_invalid(const cJSON *scopes) {
    if (!cJSON_IsObject(scopes)) return "scopes must be an object";
    const cJSON *l, *p;
    cJSON_ArrayForEach(l, scopes) {
        if (strcmp(l->string, "connectors") && strcmp(l->string, "tags")) return "scopes has only connectors and tags";
        if (!cJSON_IsArray(l)) return "connectors and tags must be lists of patterns";
        cJSON_ArrayForEach(p, l)
            if (!cJSON_IsString(p) || !*p->valuestring) return "connectors and tags must be lists of patterns";
    }
    return NULL;
}

/* The scopes of a token by its name (unique when it has scopes), NULL when it has none. */
static const cJSON *scopes_of(gw_gateway *gw, const char *token) {
    for (int i = 0; i < gw->cfg.ntokens; i++)
        if (gw->cfg.tokens[i].scopes && !strcmp(gw->cfg.tokens[i].name, token)) return gw->cfg.tokens[i].scopes;
    return NULL;
}

static bool matches(const cJSON *patterns, const char *name) {
    const cJSON *p;
    cJSON_ArrayForEach(p, patterns)
        if (gw_wpol_match(p->valuestring, name)) return true;
    return false;
}

static bool refuse(gw_err *err, const char *token, const char *what, const char *name) {
    return gw_fail(err, "out_of_scope", 403, "token '%s' may not write to %s '%s' (scopes)", token, what, name);
}

bool gw_scope_tag_ok(gw_gateway *gw, const char *token, const char *tag, gw_err *err) {
    const cJSON *s = token ? scopes_of(gw, token) : NULL;
    return !s || matches(cJSON_GetObjectItemCaseSensitive(s, "tags"), tag) || refuse(err, token, "tag", tag);
}

bool gw_scope_op_ok(gw_gateway *gw, const char *conn_id, const gw_op *op, gw_err *err) {
    const char *by = op->value.by;
    if (!by || !gw_starts_with(by, "api:")) return true;
    const char *token = by + 4;
    const cJSON *s = scopes_of(gw, token);
    if (!s) return true;
    const cJSON *conns = cJSON_GetObjectItemCaseSensitive(s, "connectors");
    /* on its way through a tag, which the token may write: only a list of connectors narrows it */
    if (op->via && !conns) return true;
    if (!matches(conns, conn_id)) return refuse(err, token, "connector", conn_id);
    /* "local" reaches the tags of this server by their NodeId: no way around the tags scope */
    const char *id = !op->via && op->type == GW_OP_WRITE && !strcmp(conn_id, "local") ? strstr(op->address, ";s=") : NULL;
    return !id || !gw_tags_find(gw->tags, id + 3) || gw_scope_tag_ok(gw, token, id + 3, err);
}

bool gw_scope_second_ok(gw_gateway *gw, const char *conn_id, const gw_op *op, const char *token, gw_err *err) {
    char *by = gw_printf("api:%s", token);
    gw_op as = {.type = op->type, .address = op->address, .via = op->via, .value.by = by};
    bool ok = gw_scope_op_ok(gw, conn_id, &as, err);
    free(by);
    return ok;
}
