#include "ramp_nodeset_loader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef UA_ENABLE_NODESETLOADER
#include <open62541/plugin/nodesetloader.h>
#include "ramp_nodeset_deps.h"

#define UA_BASE_NS_URI "http://opcfoundation.org/UA/"

/* Returns non-zero if `uri` is already satisfied: the base UA namespace, or any
   namespace already registered in the server before this load batch began. */
static int model_already_loaded(const char *uri, void *ctx) {
    if (!uri) return 1; /* dependency-free file */
    if (strcmp(uri, UA_BASE_NS_URI) == 0) return 1;
    UA_Server *server = (UA_Server *)ctx;
    size_t idx = 0;
    UA_StatusCode rc =
        UA_Server_getNamespaceByName(server, UA_STRING((char *)uri), &idx);
    return rc == UA_STATUSCODE_GOOD;
}
#endif

int ramp_nodeset_loader_load_all(UA_Server *server, char **files, size_t files_count) {
    if (files_count == 0) return 0;
#ifdef UA_ENABLE_NODESETLOADER
    /* Parse each file's model header so we can load in dependency order. */
    RampNodesetInfo *infos = (RampNodesetInfo *)calloc(files_count, sizeof(RampNodesetInfo));
    if (!infos) return (int)files_count;
    size_t info_count = 0;
    for (size_t i = 0; i < files_count; i++) {
        if (!files[i]) continue;
        if (ramp_nodeset_parse_models(files[i], &infos[info_count]) == 0) {
            info_count++;
        }
    }

    size_t *order = NULL, order_count = 0;
    ramp_nodeset_topo_sort(infos, info_count, model_already_loaded, server,
                           &order, &order_count);

    int failures = 0;
    /* Track model URIs loaded in this batch to skip duplicate files. */
    for (size_t k = 0; k < order_count; k++) {
        RampNodesetInfo *info = &infos[order[k]];
        const char *path = info->path;
        const char *muri = info->model_uri;

        if (muri && model_already_loaded(muri, server)) {
            fprintf(stderr, "ramp_nodeset_loader: model '%s' already loaded; "
                            "skipping %s\n", muri, path);
            continue;
        }

        fprintf(stderr, "ramp_nodeset_loader: loading %s\n", path);
        UA_StatusCode rc = UA_Server_loadNodeset(server, path, NULL);
        if (rc != UA_STATUSCODE_GOOD) {
            fprintf(stderr, "ramp_nodeset_loader: failed to load %s: 0x%08x\n",
                    path, (unsigned)rc);
            failures++;
            continue;
        }
        if (muri) {
            size_t idx = 0;
            if (UA_Server_getNamespaceByName(server, UA_STRING((char *)muri), &idx)
                == UA_STATUSCODE_GOOD) {
                fprintf(stderr, "ramp_nodeset_loader: loaded model '%s' at ns=%zu\n",
                        muri, idx);
            }
        }
    }

    free(order);
    for (size_t i = 0; i < info_count; i++) ramp_nodeset_info_clear(&infos[i]);
    free(infos);
    return failures;
#else
    (void)server;
    (void)files;
    fprintf(stderr,
            "ramp_nodeset_loader: built without UA_ENABLE_NODESETLOADER; "
            "%zu nodeset file(s) ignored\n", files_count);
    return (int)files_count;
#endif
}
