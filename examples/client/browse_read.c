/* Browse the Demo folder and read each variable.
 *   browse_read [opc.tcp://localhost:4840] */
#include <string.h>

#include "common.h"

int main(int argc, char **argv) {
    const char *url = argc > 1 ? argv[1] : DEFAULT_URL;
    UA_Client *c = example_client();
    if (UA_Client_connect(c, url) != UA_STATUSCODE_GOOD) {
        fprintf(stderr, "cannot connect to %s\n", url);
        UA_Client_delete(c);
        return 1;
    }
    UA_UInt16 ns = example_ns(c, DEMO_NS);
    printf("connected to %s (demo namespace index=%u)\n", url, ns);

    UA_BrowseRequest req;
    UA_BrowseRequest_init(&req);
    UA_BrowseDescription bd;
    UA_BrowseDescription_init(&bd);
    bd.nodeId = UA_NODEID_STRING(ns, "Demo");
    bd.browseDirection = UA_BROWSEDIRECTION_FORWARD;
    bd.referenceTypeId = UA_NODEID_NUMERIC(0, UA_NS0ID_HIERARCHICALREFERENCES);
    bd.includeSubtypes = true;
    bd.resultMask = UA_BROWSERESULTMASK_ALL;
    req.nodesToBrowse = &bd;
    req.nodesToBrowseSize = 1;
    UA_BrowseResponse resp = UA_Client_Service_browse(c, req);
    int rc = resp.responseHeader.serviceResult == UA_STATUSCODE_GOOD && resp.resultsSize ? 0 : 1;
    int values = 0;
    for (size_t i = 0; !rc && i < resp.results[0].referencesSize; i++) {
        UA_ReferenceDescription *r = &resp.results[0].references[i];
        printf("  %-12.*s ", (int)r->browseName.name.length, (char *)r->browseName.name.data);
        if (r->nodeClass != UA_NODECLASS_VARIABLE) {
            printf("[%s]\n", r->nodeClass == UA_NODECLASS_METHOD ? "Method" : "Object");
            continue;
        }
        UA_Variant v;
        UA_Variant_init(&v);
        UA_StatusCode st = UA_Client_readValueAttribute(c, r->nodeId.nodeId, &v);
        if (st == UA_STATUSCODE_GOOD) {
            printf("[Variable] = ");
            example_print(&v);
            printf("\n");
            values++;
        } else {
            printf("[Variable] (no value: %s)\n", UA_StatusCode_name(st));
        }
        UA_Variant_clear(&v);
    }
    UA_BrowseResponse_clear(&resp);
    UA_Client_disconnect(c);
    UA_Client_delete(c);
    return rc || values == 0;
}
