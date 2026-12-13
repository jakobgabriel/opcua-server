/* Kubernetes API responses read by the fleet's deploy controller (DeploymentList, PodList,
 * Status), and registry entries rendered into the objects of an edge. */
#include "fuzz_common.h"
#include "gw_fleet_deploy.h"
#include "gw_util.h"

static const char *KCFG = "{\"enabled\":true,\"image\":\"opcua-server:1\",\"broker_secret\":\"mqtt\","
                          "\"storage\":{\"size\":\"1Gi\"},\"labels\":{\"team\":\"a\"},"
                          "\"node_selector\":{\"zone\":\"a\"},\"tolerations\":[{\"key\":\"k\"}]}";

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    static cJSON *kcfg;
    if (!kcfg) kcfg = cJSON_Parse(KCFG);
    char *text = fz_str(data, size);
    cJSON *doc = cJSON_ParseWithLength((const char *)data, size);
    /* the input as API responses: the same document as both lists, and as {deployments, pods} */
    cJSON *st = gw_fleet_kube_states(doc, doc);
    cJSON_Delete(st);
    if (cJSON_IsObject(doc)) {
        st = gw_fleet_kube_states(cJSON_GetObjectItem(doc, "deployments"), cJSON_GetObjectItem(doc, "pods"));
        cJSON_Delete(st);
    }
    (void)gw_fleet_kube_message(doc);
    /* the input as an edge id */
    free(gw_fleet_kube_name(text));
    free(gw_fleet_kube_fleet_id(text));
    free(gw_fleet_kube_selector(text));
    /* the input as a registry entry, with its own kubernetes settings when it has them */
    if (cJSON_IsObject(doc)) {
        const cJSON *k = cJSON_GetObjectItem(doc, "kcfg");
        const cJSON *id = cJSON_GetObjectItem(doc, "id");
        gw_fleet_kube_in in = {
            .edge_id = cJSON_IsString(id) ? id->valuestring : "e1",
            .entry = doc,
            .kcfg = cJSON_IsObject(k) ? k : kcfg,
            .ns = "plant1",
            .public_key = "ed25519:AAAA",
            .host_id = "central",
            .broker_url = "mqtt://broker:1883",
            .fleet_id = "0123456789ab",
        };
        char *hash = NULL, *why = NULL;
        cJSON *objs = gw_fleet_kube_manifests(&in, &hash, &why);
        cJSON_Delete(objs);
        free(hash);
        free(why);
        free(gw_fleet_kube_bootstrap(&in));
        gw_strv names = {0};
        gw_fleet_secret_names(doc, &names);
        gw_strv_free(&names);
    }
    cJSON_Delete(doc);
    free(text);
    return 0;
}
