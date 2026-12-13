#define _GNU_SOURCE
#include "gw_fleet_deploy.h"

#include <ctype.h>
#include <openssl/evp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gw_core.h"

#define PREFIX "opcua-edge-"
#define CONFIG_DIR "/etc/opcua-edge"
#define DATA_DIR "/var/lib/opcua-server/hub"
#define DEFAULT_ID_LEN 63

static char *sha256_hex(const void *data, size_t len, size_t hexlen) {
    unsigned char md[EVP_MAX_MD_SIZE];
    unsigned int n = 0;
    if (!EVP_Digest(data, len, md, &n, EVP_sha256(), NULL)) return strdup("0");
    char *out = calloc(1, 2 * n + 1);
    for (unsigned int i = 0; i < n; i++) sprintf(out + 2 * i, "%02x", md[i]);
    if (hexlen < 2 * n) out[hexlen] = 0;
    return out;
}

char *gw_fleet_kube_name(const char *edge_id) {
    size_t n = strlen(edge_id);
    gw_sb sb = {0};
    gw_sb_add(&sb, PREFIX);
    bool changed = false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)edge_id[i];
        if (isupper(c)) {
            gw_sb_addc(&sb, (char)tolower(c));
            changed = true;
        } else if (islower(c) || isdigit(c) || c == '-') {
            gw_sb_addc(&sb, (char)c);
        } else {
            gw_sb_addc(&sb, '-');
            changed = true;
        }
    }
    char *s = gw_sb_take(&sb);
    size_t len = strlen(s);
    if (s[len - 1] == '-') changed = true; /* must end with a letter or digit */
    if (changed || len > DEFAULT_ID_LEN) {
        char *h = sha256_hex(edge_id, n, 8);
        size_t keep = len < DEFAULT_ID_LEN - 9 ? len : DEFAULT_ID_LEN - 9;
        while (keep > strlen(PREFIX) && s[keep - 1] == '-') keep--;
        char *t = gw_printf("%.*s-%s", (int)keep, s, h);
        free(h);
        free(s);
        s = t;
    }
    return s;
}

char *gw_fleet_kube_fleet_id(const char *public_key) { return sha256_hex(public_key, strlen(public_key), 12); }

char *gw_fleet_kube_selector(const char *fleet_id) {
    /* app.kubernetes.io/managed-by=opcua-server-fleet,opcua-server.io/fleet=<id>, URL-encoded */
    return gw_printf("app.kubernetes.io%%2Fmanaged-by%%3D" GW_KUBE_MANAGER "%%2Copcua-server.io%%2Ffleet%%3D%s", fleet_id);
}

/* ------------------------------------------------------------ secrets */

static void scan_secrets(const cJSON *node, gw_strv *out) {
    const cJSON *it;
    if (cJSON_IsString(node)) {
        const char *p = node->valuestring;
        for (const char *a; (a = strstr(p, "${secret:"));) {
            const char *b = strchr(a, '}');
            if (!b) break;
            char *name = strndup(a + 9, (size_t)(b - a - 9));
            bool seen = false;
            for (size_t i = 0; i < out->n && !seen; i++) seen = !strcmp(out->v[i], name);
            if (!seen && *name) gw_strv_push(out, name);
            free(name);
            p = b + 1;
        }
        return;
    }
    cJSON_ArrayForEach(it, node) scan_secrets(it, out);
}

void gw_fleet_secret_names(const cJSON *doc, gw_strv *out) { scan_secrets(doc, out); }

/* ------------------------------------------------------------ objects */

static cJSON *labels(const gw_fleet_kube_in *in, const char *name) {
    cJSON *l = cJSON_CreateObject();
    cJSON_AddStringToObject(l, GW_KUBE_LABEL_NAME, GW_KUBE_APP);
    cJSON_AddStringToObject(l, "app.kubernetes.io/instance", name);
    cJSON_AddStringToObject(l, GW_KUBE_LABEL_MANAGED, GW_KUBE_MANAGER);
    cJSON_AddStringToObject(l, GW_KUBE_LABEL_FLEET, in->fleet_id);
    cJSON_AddStringToObject(l, GW_KUBE_LABEL_EDGE, name);
    const cJSON *extra;
    cJSON_ArrayForEach(extra, cJSON_GetObjectItem(in->kcfg, "labels")) {
        if (cJSON_IsString(extra) && !cJSON_GetObjectItem(l, extra->string))
            cJSON_AddStringToObject(l, extra->string, extra->valuestring);
    }
    return l;
}

static cJSON *metadata(const gw_fleet_kube_in *in, const char *name) {
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "name", name);
    cJSON_AddStringToObject(m, "namespace", in->ns);
    cJSON_AddItemToObject(m, "labels", labels(in, name));
    cJSON *a = cJSON_AddObjectToObject(m, "annotations");
    cJSON_AddStringToObject(a, GW_KUBE_ANN_EDGE_ID, in->edge_id);
    return m;
}

static cJSON *object(const char *api, const char *kind, cJSON *meta) {
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "apiVersion", api);
    cJSON_AddStringToObject(o, "kind", kind);
    cJSON_AddItemToObject(o, "metadata", meta);
    return o;
}

static const char *deploy_secret(const gw_fleet_kube_in *in) {
    return gw_json_str(cJSON_GetObjectItem(in->entry, "deploy"), "secret", NULL);
}

char *gw_fleet_kube_bootstrap(const gw_fleet_kube_in *in) {
    gw_strv names = {0};
    gw_fleet_secret_names(in->entry, &names);
    cJSON *c = cJSON_CreateObject();
    cJSON *ep = cJSON_AddObjectToObject(c, "endpoint");
    cJSON_AddStringToObject(ep, "host", "0.0.0.0");
    cJSON_AddNumberToObject(ep, "port", 4840);
    char *uri = gw_printf("urn:opcua-server:edge:%s", in->edge_id);
    cJSON_AddStringToObject(ep, "app_uri", uri);
    free(uri);
    char *app = gw_printf("opcua-server edge %s", in->edge_id);
    cJSON_AddStringToObject(ep, "app_name", app);
    free(app);
    cJSON *sec = cJSON_AddObjectToObject(c, "security");
    cJSON_AddItemToObject(sec, "policies", cJSON_CreateStringArray((const char *[]){"None"}, 1));
    cJSON_AddBoolToObject(cJSON_AddObjectToObject(c, "auth"), "anonymous", true);
    cJSON_AddBoolToObject(cJSON_AddObjectToObject(c, "discovery"), "mdns_enabled", false);
    cJSON *demo = cJSON_AddObjectToObject(c, "demo");
    cJSON_AddBoolToObject(demo, "methods", false);
    cJSON_AddBoolToObject(demo, "events", false);
    cJSON_AddItemToObject(c, "log", cJSON_Duplicate(cJSON_GetObjectItem(in->kcfg, "log"), true));
    if (!cJSON_IsObject(cJSON_GetObjectItem(c, "log"))) {
        cJSON_DeleteItemFromObject(c, "log");
        cJSON_AddStringToObject(cJSON_AddObjectToObject(c, "log"), "level", "info");
    }
    cJSON *hub = cJSON_AddObjectToObject(c, "hub");
    cJSON_AddStringToObject(hub, "listen", "127.0.0.1:8080"); /* inside the pod only */
    cJSON_AddBoolToObject(cJSON_AddObjectToObject(hub, "auth"), "allow_anonymous", true);
    cJSON_AddBoolToObject(hub, "persist", true);
    cJSON_AddStringToObject(hub, "state_file", DATA_DIR "/state.json");
    cJSON *edge = cJSON_AddObjectToObject(hub, "edge");
    cJSON_AddStringToObject(edge, "id", in->edge_id);
    cJSON *broker = cJSON_AddObjectToObject(edge, "broker");
    cJSON_AddStringToObject(broker, "broker_url", in->broker_url ? in->broker_url : "");
    if (gw_json_str(in->kcfg, "broker_secret", NULL)) {
        cJSON_AddStringToObject(broker, "username", "${EDGE_BROKER_USERNAME}");
        cJSON_AddStringToObject(broker, "password", "${EDGE_BROKER_PASSWORD}");
    }
    cJSON *central = cJSON_AddObjectToObject(edge, "central");
    cJSON_AddStringToObject(central, "public_key", in->public_key);
    if (in->host_id) cJSON_AddStringToObject(central, "host_id", in->host_id);
    cJSON_AddStringToObject(edge, "config_file", DATA_DIR "/edge-config.json");
    cJSON *secrets = cJSON_AddObjectToObject(edge, "secrets");
    for (size_t i = 0; i < names.n; i++) {
        char *ref = gw_printf("${EDGE_SECRET_%zu}", i);
        cJSON_AddStringToObject(secrets, names.v[i], ref);
        free(ref);
    }
    gw_strv_free(&names);
    char *text = cJSON_Print(c);
    cJSON_Delete(c);
    return text;
}

static cJSON *env_secret(const char *env, const char *secret, const char *key) {
    cJSON *e = cJSON_CreateObject();
    cJSON_AddStringToObject(e, "name", env);
    cJSON *ref = cJSON_AddObjectToObject(cJSON_AddObjectToObject(e, "valueFrom"), "secretKeyRef");
    cJSON_AddStringToObject(ref, "name", secret);
    cJSON_AddStringToObject(ref, "key", key);
    return e;
}

static cJSON *volume(const char *name, const char *kind, cJSON *spec) {
    cJSON *v = cJSON_CreateObject();
    cJSON_AddStringToObject(v, "name", name);
    cJSON_AddItemToObject(v, kind, spec);
    return v;
}

static cJSON *mount(const char *name, const char *path, bool ro) {
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "name", name);
    cJSON_AddStringToObject(m, "mountPath", path);
    if (ro) cJSON_AddBoolToObject(m, "readOnly", true);
    return m;
}

static cJSON *probe(int delay, int period) {
    cJSON *p = cJSON_CreateObject();
    cJSON *cmd = cJSON_AddArrayToObject(cJSON_AddObjectToObject(p, "exec"), "command");
    cJSON_AddItemToArray(cmd, cJSON_CreateString("/usr/local/bin/healthcheck.sh"));
    cJSON_AddNumberToObject(p, "initialDelaySeconds", delay);
    cJSON_AddNumberToObject(p, "periodSeconds", period);
    cJSON_AddNumberToObject(p, "timeoutSeconds", 5);
    return p;
}

static bool k8s_key_ok(const char *s) {
    if (!*s || strlen(s) > 253) return false;
    for (const char *p = s; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_' && *p != '.') return false;
    return true;
}

static cJSON *resources(const cJSON *kcfg) {
    const cJSON *r = cJSON_GetObjectItem(kcfg, "resources");
    if (cJSON_IsObject(r)) return cJSON_Duplicate(r, true);
    return cJSON_Parse("{\"requests\":{\"cpu\":\"10m\",\"memory\":\"32Mi\"},\"limits\":{\"memory\":\"256Mi\"}}");
}

cJSON *gw_fleet_kube_manifests(const gw_fleet_kube_in *in, char **hash, char **why) {
    *hash = NULL;
    const char *image = gw_json_str(in->kcfg, "image", NULL);
    if (!image || !*image) {
        *why = strdup("hub.fleet.kubernetes.image is not set");
        return NULL;
    }
    gw_strv names = {0};
    gw_fleet_secret_names(in->entry, &names);
    const char *secret = deploy_secret(in);
    for (size_t i = 0; i < names.n; i++) {
        if (!secret) {
            *why = gw_printf("the edge references ${secret:%s}: set deploy.secret to the Secret that holds it", names.v[i]);
            gw_strv_free(&names);
            return NULL;
        }
        if (!k8s_key_ok(names.v[i])) {
            *why = gw_printf("secret name '%s' is not a valid key of a Kubernetes Secret", names.v[i]);
            gw_strv_free(&names);
            return NULL;
        }
    }
    char *name = gw_fleet_kube_name(in->edge_id);
    const cJSON *deploy = cJSON_GetObjectItem(in->entry, "deploy");
    const cJSON *storage = cJSON_GetObjectItem(in->kcfg, "storage");
    cJSON *list = cJSON_CreateArray();

    if (cJSON_IsObject(storage)) {
        cJSON *pvc = object("v1", "PersistentVolumeClaim", metadata(in, name));
        cJSON *spec = cJSON_AddObjectToObject(pvc, "spec");
        cJSON_AddItemToObject(spec, "accessModes", cJSON_CreateStringArray((const char *[]){"ReadWriteOnce"}, 1));
        const char *sc = gw_json_str(storage, "storage_class", NULL);
        if (sc) cJSON_AddStringToObject(spec, "storageClassName", sc);
        cJSON_AddStringToObject(cJSON_AddObjectToObject(cJSON_AddObjectToObject(spec, "resources"), "requests"), "storage",
                                gw_json_str(storage, "size", "64Mi"));
        cJSON_AddItemToArray(list, pvc);
    }

    char *boot = gw_fleet_kube_bootstrap(in);
    char *boot_hash = sha256_hex(boot, strlen(boot), 16);
    cJSON *cm = object("v1", "ConfigMap", metadata(in, name));
    cJSON_AddStringToObject(cJSON_AddObjectToObject(cm, "data"), "config.json", boot);
    cJSON_AddItemToArray(list, cm);
    free(boot);

    cJSON *d = object("apps/v1", "Deployment", metadata(in, name));
    cJSON *spec = cJSON_AddObjectToObject(d, "spec");
    cJSON_AddNumberToObject(spec, "replicas", 1);
    cJSON_AddStringToObject(cJSON_AddObjectToObject(spec, "strategy"), "type", "Recreate");
    cJSON *ml = cJSON_AddObjectToObject(cJSON_AddObjectToObject(spec, "selector"), "matchLabels");
    cJSON_AddStringToObject(ml, GW_KUBE_LABEL_NAME, GW_KUBE_APP);
    cJSON_AddStringToObject(ml, GW_KUBE_LABEL_EDGE, name);
    cJSON *tmpl = cJSON_AddObjectToObject(spec, "template");
    cJSON *tmeta = cJSON_AddObjectToObject(tmpl, "metadata");
    cJSON_AddItemToObject(tmeta, "labels", labels(in, name));
    cJSON *tann = cJSON_AddObjectToObject(tmeta, "annotations");
    cJSON_AddStringToObject(tann, GW_KUBE_ANN_EDGE_ID, in->edge_id);
    cJSON_AddStringToObject(tann, GW_KUBE_ANN_HASH, boot_hash);
    free(boot_hash);
    cJSON *pod = cJSON_AddObjectToObject(tmpl, "spec");
    cJSON_AddBoolToObject(pod, "automountServiceAccountToken", false);
    cJSON_AddBoolToObject(pod, "enableServiceLinks", false);
    cJSON *psc = cJSON_AddObjectToObject(pod, "securityContext");
    cJSON_AddBoolToObject(psc, "runAsNonRoot", true);
    cJSON_AddNumberToObject(psc, "runAsUser", 10001);
    cJSON_AddNumberToObject(psc, "runAsGroup", 10001);
    cJSON_AddNumberToObject(psc, "fsGroup", 10001);
    cJSON_AddStringToObject(cJSON_AddObjectToObject(psc, "seccompProfile"), "type", "RuntimeDefault");
    const cJSON *ns = cJSON_GetObjectItem(deploy, "node_selector");
    if (!cJSON_IsObject(ns)) ns = cJSON_GetObjectItem(in->kcfg, "node_selector");
    if (cJSON_IsObject(ns) && cJSON_GetArraySize(ns)) cJSON_AddItemToObject(pod, "nodeSelector", cJSON_Duplicate(ns, true));
    const cJSON *tol = cJSON_GetObjectItem(in->kcfg, "tolerations");
    if (cJSON_IsArray(tol) && cJSON_GetArraySize(tol)) cJSON_AddItemToObject(pod, "tolerations", cJSON_Duplicate(tol, true));
    const cJSON *pulls = cJSON_GetObjectItem(in->kcfg, "image_pull_secrets");
    if (cJSON_IsArray(pulls) && cJSON_GetArraySize(pulls)) {
        cJSON *ps = cJSON_AddArrayToObject(pod, "imagePullSecrets");
        const cJSON *p;
        cJSON_ArrayForEach(p, pulls) if (cJSON_IsString(p)) {
            cJSON *o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "name", p->valuestring);
            cJSON_AddItemToArray(ps, o);
        }
    }
    cJSON *ctr = cJSON_CreateObject();
    cJSON_AddItemToArray(cJSON_AddArrayToObject(pod, "containers"), ctr);
    cJSON_AddStringToObject(ctr, "name", "edge");
    cJSON_AddStringToObject(ctr, "image", image);
    cJSON_AddStringToObject(ctr, "imagePullPolicy", gw_json_str(in->kcfg, "image_pull_policy", "IfNotPresent"));
    cJSON_AddItemToObject(ctr, "args", cJSON_CreateStringArray((const char *[]){"--config", CONFIG_DIR "/config.json"}, 2));
    cJSON *env = cJSON_AddArrayToObject(ctr, "env");
    for (size_t i = 0; i < names.n; i++) {
        char *e = gw_printf("EDGE_SECRET_%zu", i);
        cJSON_AddItemToArray(env, env_secret(e, secret, names.v[i]));
        free(e);
    }
    const char *bsec = gw_json_str(in->kcfg, "broker_secret", NULL);
    if (bsec) {
        cJSON_AddItemToArray(env, env_secret("EDGE_BROKER_USERNAME", bsec, "username"));
        cJSON_AddItemToArray(env, env_secret("EDGE_BROKER_PASSWORD", bsec, "password"));
    }
    cJSON *port = cJSON_CreateObject();
    cJSON_AddStringToObject(port, "name", "opcua");
    cJSON_AddNumberToObject(port, "containerPort", 4840);
    cJSON_AddItemToArray(cJSON_AddArrayToObject(ctr, "ports"), port);
    cJSON_AddItemToObject(ctr, "resources", resources(in->kcfg));
    cJSON *csc = cJSON_AddObjectToObject(ctr, "securityContext");
    cJSON_AddBoolToObject(csc, "allowPrivilegeEscalation", false);
    cJSON_AddBoolToObject(csc, "readOnlyRootFilesystem", true);
    cJSON_AddItemToObject(cJSON_AddObjectToObject(csc, "capabilities"), "drop", cJSON_CreateStringArray((const char *[]){"ALL"}, 1));
    cJSON_AddItemToObject(ctr, "readinessProbe", probe(5, 10));
    cJSON_AddItemToObject(ctr, "livenessProbe", probe(20, 20));
    cJSON *mounts = cJSON_AddArrayToObject(ctr, "volumeMounts");
    cJSON_AddItemToArray(mounts, mount("config", CONFIG_DIR, true));
    cJSON_AddItemToArray(mounts, mount("data", DATA_DIR, false));
    cJSON_AddItemToArray(mounts, mount("pki", "/var/lib/opcua-server/pki", false));
    cJSON_AddItemToArray(mounts, mount("tmp", "/tmp", false));
    cJSON *vols = cJSON_AddArrayToObject(pod, "volumes");
    cJSON *cmv = cJSON_CreateObject();
    cJSON_AddStringToObject(cmv, "name", name);
    cJSON_AddItemToArray(vols, volume("config", "configMap", cmv));
    if (cJSON_IsObject(storage)) {
        cJSON *pv = cJSON_CreateObject();
        cJSON_AddStringToObject(pv, "claimName", name);
        cJSON_AddItemToArray(vols, volume("data", "persistentVolumeClaim", pv));
    } else {
        cJSON_AddItemToArray(vols, volume("data", "emptyDir", cJSON_CreateObject()));
    }
    cJSON_AddItemToArray(vols, volume("pki", "emptyDir", cJSON_CreateObject()));
    cJSON_AddItemToArray(vols, volume("tmp", "emptyDir", cJSON_CreateObject()));
    cJSON_AddItemToArray(list, d);

    char *text = cJSON_PrintUnformatted(list);
    *hash = sha256_hex(text, strlen(text), 16);
    free(text);
    free(name);
    gw_strv_free(&names);
    return list;
}

/* ------------------------------------------------------------ state */

static const char *ann(const cJSON *obj, const char *key) {
    const cJSON *v = cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetObjectItem(obj, "metadata"), "annotations"), key);
    return cJSON_IsString(v) ? v->valuestring : NULL;
}

static bool failing_reason(const char *r) {
    static const char *const BAD[] = {"ImagePullBackOff", "ErrImagePull", "CrashLoopBackOff", "CreateContainerConfigError",
                                      "InvalidImageName", "CreateContainerError", "RunContainerError", NULL};
    for (size_t i = 0; r && BAD[i]; i++)
        if (!strcmp(r, BAD[i])) return true;
    return false;
}

static void set_str(cJSON *o, const char *k, const char *v) {
    cJSON_DeleteItemFromObject(o, k);
    if (v) cJSON_AddStringToObject(o, k, v);
}

cJSON *gw_fleet_kube_states(const cJSON *deployments, const cJSON *pods) {
    cJSON *out = cJSON_CreateObject();
    const cJSON *d;
    cJSON_ArrayForEach(d, cJSON_GetObjectItem(deployments, "items")) {
        const char *id = ann(d, GW_KUBE_ANN_EDGE_ID);
        if (!id || !*id || cJSON_GetObjectItem(out, id)) continue;
        const cJSON *st = cJSON_GetObjectItem(d, "status");
        const cJSON *ready = cJSON_GetObjectItem(st, "readyReplicas");
        bool is_ready = cJSON_IsNumber(ready) && ready->valuedouble >= 1;
        cJSON *s = cJSON_CreateObject();
        cJSON_AddStringToObject(s, "state", is_ready ? "running" : "progressing");
        cJSON_AddBoolToObject(s, "ready", is_ready);
        const cJSON *c;
        cJSON_ArrayForEach(c, cJSON_GetObjectItem(st, "conditions")) {
            if (gw_str_eq(gw_json_str(c, "type", ""), "Progressing") && gw_str_eq(gw_json_str(c, "status", ""), "False")) {
                set_str(s, "state", "failed");
                set_str(s, "reason", gw_json_str(c, "reason", "ProgressDeadlineExceeded"));
                set_str(s, "message", gw_json_str(c, "message", NULL));
            }
        }
        cJSON_AddItemToObject(out, id, s);
    }
    const cJSON *p;
    cJSON_ArrayForEach(p, cJSON_GetObjectItem(pods, "items")) {
        const char *id = ann(p, GW_KUBE_ANN_EDGE_ID);
        cJSON *s = id ? cJSON_GetObjectItem(out, id) : NULL;
        if (!s || cJSON_GetObjectItem(s, "pod")) continue; /* the first pod of the edge */
        const cJSON *meta = cJSON_GetObjectItem(p, "metadata");
        if (cJSON_GetObjectItem(meta, "deletionTimestamp")) continue; /* going away */
        set_str(s, "pod", gw_json_str(meta, "name", NULL));
        const cJSON *st = cJSON_GetObjectItem(p, "status");
        set_str(s, "phase", gw_json_str(st, "phase", NULL));
        const cJSON *cs = cJSON_GetArrayItem(cJSON_GetObjectItem(st, "containerStatuses"), 0);
        const cJSON *rc = cJSON_GetObjectItem(cs, "restartCount");
        cJSON_DeleteItemFromObject(s, "restarts");
        cJSON_AddNumberToObject(s, "restarts", cJSON_IsNumber(rc) && rc->valuedouble >= 0 ? rc->valuedouble : 0);
        const cJSON *waiting = cJSON_GetObjectItem(cJSON_GetObjectItem(cs, "state"), "waiting");
        const char *reason = gw_json_str(waiting, "reason", NULL);
        if (failing_reason(reason)) {
            set_str(s, "state", "failed");
            set_str(s, "reason", reason);
            set_str(s, "message", gw_json_str(waiting, "message", NULL));
            cJSON_ReplaceItemInObject(s, "ready", cJSON_CreateFalse());
        } else if (gw_str_eq(gw_json_str(st, "phase", ""), "Failed")) {
            set_str(s, "state", "failed");
            set_str(s, "reason", gw_json_str(st, "reason", "Failed"));
            set_str(s, "message", gw_json_str(st, "message", NULL));
        }
    }
    return out;
}

const char *gw_fleet_kube_message(const cJSON *status) {
    const cJSON *m = cJSON_GetObjectItem(status, "message");
    return cJSON_IsString(m) && m->valuestring[0] ? m->valuestring : NULL; /* "" says nothing: the caller names the status */
}
