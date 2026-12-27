#!/usr/bin/env bash
# Static checks of the Kubernetes deployment, no cluster needed:
#   - every kustomize overlay (and each component on top of demo) builds and
#     passes kubeconform (Kubernetes API schemas, strict);
#   - the Helm chart lints and renders with each values file in ci/, the
#     output passes kubeconform;
#   - the server config each variant renders passes `opcua-server --validate`.
#
# Needs kubectl (or kustomize), helm, kubeconform, python3 with PyYAML, and
# the server: $OPCUA_SERVER_IMAGE (a docker image) or $OPCUA_SERVER_BIN (default
# server/build/opcua-server).
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_ROOT"
BIN="${OPCUA_SERVER_BIN:-server/build/opcua-server}"
K8S_VERSION="${K8S_VERSION:-1.31.0}"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT

kustomize_build() {
    if command -v kustomize >/dev/null; then kustomize build "$1"; else kubectl kustomize "$1"; fi
}

# The schemas come from GitHub: each is fetched once, and a failed download (not an invalid
# manifest) is tried again.
mkdir "$OUT/schemas"
conform() {
    local try out rc
    for try in 1 2 3 4; do
        rc=0
        out=$(kubeconform -strict -summary -cache "$OUT/schemas" -kubernetes-version "$K8S_VERSION" "$1" 2>&1) || rc=$?
        if [ "$rc" = 0 ] || [ "$try" = 4 ] || ! grep -q "failed downloading schema" <<<"$out"; then break; fi
        echo "schema download failed, trying again in $((try * 15)) s" >&2
        sleep $((try * 15))
    done
    printf '%s\n' "$out"
    return "$rc"
}

# Extracts config.json, the conf.d layers (ConfigMaps named *-overrides) and the
# OPCUA__* variables of the workload from a rendered manifest, then validates
# the layered result the way the server will see it.
validate_config() {
    local layers
    layers=$(mktemp -d -p "$OUT")  # fresh per call: the doc examples reuse one output name
    chmod 0755 "$layers"           # mktemp makes it 0700; the image reads it as uid 10001
    python3 - "$1" "$2" "$layers" <<'EOF'
import sys, yaml
found = False
env = []
for d in yaml.safe_load_all(open(sys.argv[1])):
    if not d:
        continue
    data = d.get("data") or {}
    if d.get("kind") == "ConfigMap" and "config.json" in data:
        open(sys.argv[2], "w").write(data["config.json"])
        found = True
    elif d.get("kind") == "ConfigMap" and d["metadata"]["name"].endswith("-overrides"):
        for name, text in data.items():
            open(f"{sys.argv[3]}/{name}", "w").write(text)
    elif d.get("kind") == "Secret":
        # the chart's secretEnv and the overlays' secretGenerator reach the pod as environment
        # variables (envFrom): ${VAR} references in the config resolve against them
        import base64
        for k, v in (d.get("stringData") or {}).items():
            env.append(f"{k}={v}")
        for k, v in (d.get("data") or {}).items():
            env.append(f"{k}={base64.b64decode(v).decode()}")
    elif d.get("kind") in ("StatefulSet", "Deployment"):
        for c in d["spec"]["template"]["spec"]["containers"]:
            for e in c.get("env") or []:
                if e["name"].startswith("OPCUA__") and "value" in e:
                    env.append(f'{e["name"]}={e["value"]}')
open(f"{sys.argv[2]}.env", "w").write("\n".join(env) + ("\n" if env else ""))
sys.exit(0 if found else 1)
EOF
    local envargs=()
    while IFS= read -r line; do [ -n "$line" ] && envargs+=("$line"); done < "$2.env"
    if [ -n "${OPCUA_SERVER_IMAGE:-}" ]; then
        local denv=()
        for e in "${envargs[@]}"; do denv+=(-e "$e"); done
        docker run --rm "${denv[@]}" -v "$2:/check.json:ro" -v "$layers:/check.d:ro" \
            --entrypoint opcua-server "$OPCUA_SERVER_IMAGE" --config-dir /check.d --validate /check.json
    else
        env "${envargs[@]}" "$BIN" --config-dir "$layers" --validate "$2"
    fi
}

echo "==> kustomize overlays"
for dir in deploy/kubernetes/overlays/*/; do
    name=$(basename "$dir")
    # secretGenerator reads secrets.env: use the example for the check.
    created=""
    if [ -f "$dir/secrets.env.example" ] && [ ! -f "$dir/secrets.env" ]; then
        cp "$dir/secrets.env.example" "$dir/secrets.env"
        created="$dir/secrets.env"
    fi
    kustomize_build "$dir" > "$OUT/k-$name.yaml"
    [ -n "$created" ] && rm -f "$created"
    conform "$OUT/k-$name.yaml"
    validate_config "$OUT/k-$name.yaml" "$OUT/k-$name.json"
done

echo "==> kustomize components (on top of demo)"
for comp in deploy/kubernetes/components/*/; do
    name=$(basename "$comp")
    tmp="$OUT/overlay-$name"
    mkdir -p "$tmp"
    cat > "$tmp/kustomization.yaml" <<EOF
apiVersion: kustomize.config.k8s.io/v1beta1
kind: Kustomization
resources:
  - $(realpath --relative-to="$tmp" "$REPO_ROOT/deploy/kubernetes/overlays/demo")
components:
  - $(realpath --relative-to="$tmp" "$REPO_ROOT/$comp")
EOF
    kustomize_build "$tmp" > "$OUT/c-$name.yaml"
    conform "$OUT/c-$name.yaml"
    validate_config "$OUT/c-$name.yaml" "$OUT/c-$name.json"
done

echo "==> helm chart"
CHART=deploy/helm/opcua-server
helm lint "$CHART"
helm template t "$CHART" > "$OUT/h-default.yaml"
conform "$OUT/h-default.yaml"
validate_config "$OUT/h-default.yaml" "$OUT/h-default.json"
for values in "$CHART"/ci/*-values.yaml; do
    name=$(basename "$values" -values.yaml)
    helm lint "$CHART" -f "$values" >/dev/null
    helm template t "$CHART" -f "$values" > "$OUT/h-$name.yaml"
    conform "$OUT/h-$name.yaml"
    validate_config "$OUT/h-$name.yaml" "$OUT/h-$name.json"
done

echo "==> examples in docs/deployment"
# Every yaml block of helm.md is a values file: render it on top of the gateway
# values (an Ingress needs the gateway). The overlay example of kubernetes.md is
# built with this checkout in place of the GitHub URLs.
python3 - "$OUT" <<'PY'
import re, sys
out = sys.argv[1]
s = open("docs/deployment/helm.md").read()
for i, b in enumerate(re.findall(r"```yaml\n(.*?)```", s, re.S)):
    open(f"{out}/doc-values-{i}.yaml", "w").write(b)
s = open("docs/deployment/kubernetes.md").read()
m = re.search(r"```yaml\n# kustomization.yaml\n(.*?)```", s, re.S)
open(f"{out}/doc-kustomization.yaml", "w").write(m.group(1))
PY
for values in "$OUT"/doc-values-*.yaml; do
    helm template t "$CHART" -f "$CHART/ci/gateway-values.yaml" -f "$values" > "$OUT/doc.yaml"
    conform "$OUT/doc.yaml"
    validate_config "$OUT/doc.yaml" "$OUT/doc.json"
done
doc="$OUT/doc-overlay"
mkdir -p "$doc"
rel=$(realpath --relative-to="$doc" "$REPO_ROOT")
sed -e "s#https://github.com/jakobgabriel/opcua-server//#$rel/#" -e 's#?ref=main##' \
    "$OUT/doc-kustomization.yaml" > "$doc/kustomization.yaml"
cp deploy/kubernetes/overlays/gateway/config.json "$doc/config.json"
cp deploy/kubernetes/overlays/gateway/secrets.env.example "$doc/secrets.env"
kustomize_build "$doc" > "$OUT/doc-overlay.yaml"
conform "$OUT/doc-overlay.yaml"

echo "==> chart guards"
if helm template t "$CHART" --set config.endpoint.port=5000 >/dev/null 2>&1; then
    echo "FAIL: a config port other than 4840 was accepted"; exit 1
fi
if helm template t "$CHART" --set ingress.enabled=true >/dev/null 2>&1; then
    echo "FAIL: an Ingress without the gateway was accepted"; exit 1
fi

echo "==> k8s checks PASS"
