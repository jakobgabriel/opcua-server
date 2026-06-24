#ifndef RAMP_NODESET_DEPS_H
#define RAMP_NODESET_DEPS_H

#include <stddef.h>

/* Parsed model header of a single NodeSet2.xml file. */
typedef struct {
    char  *path;            /* strdup of the file path */
    char  *model_uri;       /* primary model URI (or first NamespaceUri), may be NULL */
    char **required_uris;   /* declared RequiredModel URIs (may be empty) */
    size_t required_count;
    int    has_models;      /* 0 => only <NamespaceUris> was present */
} RampNodesetInfo;

/* Parse the <Models>/<Model>/<RequiredModel> (or <NamespaceUris>) header of one
   file. Returns 0 on success, non-zero on parse error. Fills *out, which the
   caller releases with ramp_nodeset_info_clear(). */
int  ramp_nodeset_parse_models(const char *path, RampNodesetInfo *out);
void ramp_nodeset_info_clear(RampNodesetInfo *info);

/* Topologically sort the parsed infos into a dependency-respecting load order.
   already_loaded(uri, ctx) must return non-zero for a model URI that is already
   satisfied (e.g. the base UA namespace or an already-registered namespace); such
   URIs create no edges. On success returns 0 and sets *out_order (an array of
   indices into infos[], length *out_order_count) which the caller frees().
   Missing required models are logged and skipped (best effort). On a dependency
   cycle the remaining nodes are appended in input order. */
int  ramp_nodeset_topo_sort(const RampNodesetInfo *infos, size_t n,
                            int (*already_loaded)(const char *uri, void *ctx),
                            void *ctx,
                            size_t **out_order, size_t *out_order_count);

#endif
