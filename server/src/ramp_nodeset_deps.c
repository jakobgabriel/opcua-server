#include "ramp_nodeset_deps.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libxml/parser.h>
#include <libxml/tree.h>

static char *dup_cstr(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* First element child of `parent` whose local name matches `name`. */
static xmlNode *child_by_name(xmlNode *parent, const char *name) {
    for (xmlNode *c = parent ? parent->children : NULL; c; c = c->next) {
        if (c->type == XML_ELEMENT_NODE && c->name &&
            strcmp((const char *)c->name, name) == 0) {
            return c;
        }
    }
    return NULL;
}

static char *attr_dup(xmlNode *node, const char *attr) {
    xmlChar *v = xmlGetProp(node, (const xmlChar *)attr);
    if (!v) return NULL;
    char *out = dup_cstr((const char *)v);
    xmlFree(v);
    return out;
}

static void append_required(RampNodesetInfo *info, char *uri) {
    if (!uri) return;
    /* skip duplicates and self-references */
    if (info->model_uri && strcmp(info->model_uri, uri) == 0) { free(uri); return; }
    for (size_t i = 0; i < info->required_count; i++) {
        if (strcmp(info->required_uris[i], uri) == 0) { free(uri); return; }
    }
    char **grown = (char **)realloc(info->required_uris,
                                    (info->required_count + 1) * sizeof(char *));
    if (!grown) { free(uri); return; }
    info->required_uris = grown;
    info->required_uris[info->required_count++] = uri;
}

int ramp_nodeset_parse_models(const char *path, RampNodesetInfo *out) {
    memset(out, 0, sizeof(*out));
    out->path = dup_cstr(path);

    xmlDoc *doc = xmlReadFile(path, NULL, XML_PARSE_NONET | XML_PARSE_NOBLANKS);
    if (!doc) {
        fprintf(stderr, "ramp_nodeset_deps: cannot parse %s\n", path);
        return -1;
    }
    xmlNode *root = xmlDocGetRootElement(doc);
    if (!root || strcmp((const char *)root->name, "UANodeSet") != 0) {
        fprintf(stderr, "ramp_nodeset_deps: %s missing UANodeSet root\n", path);
        xmlFreeDoc(doc);
        return -1;
    }

    xmlNode *models = child_by_name(root, "Models");
    if (models) {
        out->has_models = 1;
        for (xmlNode *m = models->children; m; m = m->next) {
            if (m->type != XML_ELEMENT_NODE || !m->name ||
                strcmp((const char *)m->name, "Model") != 0) {
                continue;
            }
            char *muri = attr_dup(m, "ModelUri");
            if (muri && !out->model_uri) {
                out->model_uri = dup_cstr(muri);
            }
            for (xmlNode *r = m->children; r; r = r->next) {
                if (r->type == XML_ELEMENT_NODE && r->name &&
                    strcmp((const char *)r->name, "RequiredModel") == 0) {
                    append_required(out, attr_dup(r, "ModelUri"));
                }
            }
            free(muri);
        }
    } else {
        /* No <Models>: fall back to the first <NamespaceUris>/<Uri>. */
        xmlNode *nsu = child_by_name(root, "NamespaceUris");
        xmlNode *uri = child_by_name(nsu, "Uri");
        if (uri) {
            xmlChar *txt = xmlNodeGetContent(uri);
            if (txt) {
                out->model_uri = dup_cstr((const char *)txt);
                xmlFree(txt);
            }
        }
    }

    if (!out->model_uri) {
        fprintf(stderr, "ramp_nodeset_deps: %s declares no model URI; "
                        "treating as dependency-free\n", path);
    }
    xmlFreeDoc(doc);
    return 0;
}

void ramp_nodeset_info_clear(RampNodesetInfo *info) {
    if (!info) return;
    free(info->path);
    free(info->model_uri);
    for (size_t i = 0; i < info->required_count; i++) free(info->required_uris[i]);
    free(info->required_uris);
    memset(info, 0, sizeof(*info));
}

/* Find the file index whose primary model URI equals `uri`, else -1. */
static long index_for_uri(const RampNodesetInfo *infos, size_t n, const char *uri) {
    if (!uri) return -1;
    for (size_t i = 0; i < n; i++) {
        if (infos[i].model_uri && strcmp(infos[i].model_uri, uri) == 0) {
            return (long)i;
        }
    }
    return -1;
}

int ramp_nodeset_topo_sort(const RampNodesetInfo *infos, size_t n,
                           int (*already_loaded)(const char *uri, void *ctx),
                           void *ctx,
                           size_t **out_order, size_t *out_order_count) {
    *out_order = NULL;
    *out_order_count = 0;
    if (n == 0) return 0;

    size_t *indeg = (size_t *)calloc(n, sizeof(size_t));
    /* adjacency: edges[a] lists dependents that require a (a -> dependent) */
    size_t *order = (size_t *)calloc(n, sizeof(size_t));
    unsigned char *emitted = (unsigned char *)calloc(n, sizeof(unsigned char));
    if (!indeg || !order || !emitted) { free(indeg); free(order); free(emitted); return -1; }

    /* Compute in-degree: a node depends on each required model that maps to
       another file in the set and is not already satisfied. */
    for (size_t i = 0; i < n; i++) {
        for (size_t r = 0; r < infos[i].required_count; r++) {
            const char *req = infos[i].required_uris[r];
            if (already_loaded && already_loaded(req, ctx)) continue;
            long dep = index_for_uri(infos, n, req);
            if (dep < 0) {
                fprintf(stderr, "ramp_nodeset_deps: WARNING required model '%s' for "
                                "%s not in file set and not already loaded; "
                                "loading best-effort\n",
                        req, infos[i].path ? infos[i].path : "?");
                continue;
            }
            if ((size_t)dep == i) continue;
            indeg[i]++;
        }
    }

    size_t emitted_count = 0;
    /* Kahn's algorithm; ties broken by input order for determinism. */
    for (size_t pass = 0; pass < n; pass++) {
        long pick = -1;
        for (size_t i = 0; i < n; i++) {
            if (!emitted[i] && indeg[i] == 0) { pick = (long)i; break; }
        }
        if (pick < 0) break; /* cycle: remaining handled below */
        emitted[pick] = 1;
        order[emitted_count++] = (size_t)pick;
        /* Decrement in-degree of nodes that required this model. */
        for (size_t j = 0; j < n; j++) {
            if (emitted[j]) continue;
            for (size_t r = 0; r < infos[j].required_count; r++) {
                const char *req = infos[j].required_uris[r];
                if (already_loaded && already_loaded(req, ctx)) continue;
                if (index_for_uri(infos, n, req) == pick && indeg[j] > 0) {
                    indeg[j]--;
                }
            }
        }
    }

    if (emitted_count < n) {
        fprintf(stderr, "ramp_nodeset_deps: WARNING dependency cycle or unresolved "
                        "order; appending %zu remaining nodeset(s) in input order\n",
                n - emitted_count);
        for (size_t i = 0; i < n; i++) {
            if (!emitted[i]) order[emitted_count++] = i;
        }
    }

    free(indeg);
    free(emitted);
    *out_order = order;
    *out_order_count = emitted_count;
    return 0;
}
