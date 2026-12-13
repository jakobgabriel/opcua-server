#!/usr/bin/env bash
# Deploys into a kind cluster and checks the running pods:
#   1. the Helm chart with ci/gateway-values.yaml, then `helm test`;
#   2. the kustomize demo overlay;
#   3. through port-forwards: the C examples browse and call methods over
#      OPC UA, the gateway answers /healthz and accepts the Secret's token.
#
#   kind create cluster --name opcua
#   ci/kind-e2e.sh
#
# Env: KIND_CLUSTER (opcua), IMAGE (opcua-server:test, loaded into kind),
# TEST_IMAGE (opcua-server:e2e-tests, the Dockerfile's test stage, runs the
# examples on the host network). Needs kind, kubectl, helm, docker, curl.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_ROOT"
KIND_CLUSTER="${KIND_CLUSTER:-opcua}"
IMAGE="${IMAGE:-opcua-server:test}"
TEST_IMAGE="${TEST_IMAGE:-opcua-server:e2e-tests}"
REPO="${IMAGE%:*}"
TAG="${IMAGE##*:}"
PIDS=()

cleanup() {
    for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
}
trap cleanup EXIT

dump() {
    kubectl get all,pvc -A -l app.kubernetes.io/name=opcua-server || true
    kubectl -n "$1" describe pods || true
    kubectl -n "$1" logs --all-containers --tail=100 -l app.kubernetes.io/name=opcua-server || true
}

wait_ready() {
    if ! kubectl -n "$1" rollout status statefulset/"$2" --timeout=180s; then
        dump "$1"
        exit 1
    fi
}

port_forward() { # ns svc local:remote...
    local ns="$1" svc="$2"
    shift 2
    kubectl -n "$ns" port-forward "svc/$svc" "$@" >/dev/null 2>&1 &
    PIDS+=($!)
    sleep 3
}

example() { docker run --rm --network host "$TEST_IMAGE" "./example_$1" "${@:2}"; }

echo "==> load $IMAGE into kind ($KIND_CLUSTER)"
kind load docker-image "$IMAGE" --name "$KIND_CLUSTER"

echo "==> helm: gateway values"
kubectl create namespace opcua-helm --dry-run=client -o yaml | kubectl apply -f -
helm upgrade --install opcua deploy/helm/opcua-server -n opcua-helm \
    -f deploy/helm/opcua-server/ci/gateway-values.yaml \
    --set image.repository="$REPO" --set image.tag="$TAG" --set image.pullPolicy=Never \
    --wait --timeout 3m || { dump opcua-helm; exit 1; }
wait_ready opcua-helm opcua-opcua-server
# The test pod is deleted when it succeeds (hook-succeeded), so its logs are read only on failure.
helm test opcua -n opcua-helm || {
    kubectl -n opcua-helm logs pod/opcua-opcua-server-test || true
    dump opcua-helm
    exit 1
}

port_forward opcua-helm opcua-opcua-server 14840:4840 18080:8080
TOKEN=$(grep '^  HUB_ADMIN_TOKEN:' deploy/helm/opcua-server/ci/gateway-values.yaml | awk '{print $2}')
curl -fsS http://127.0.0.1:18080/healthz
echo
code=$(curl -s -o /dev/null -w '%{http_code}' -X POST http://127.0.0.1:18080/api/v1/tags \
    -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' \
    -d '{"name": "Kind/Value", "datatype": "double"}')
[ "$code" = 201 ] || { echo "FAIL: create tag returned $code"; exit 1; }
echo "    created tag Kind/Value with the token from the Secret"
example browse_read opc.tcp://127.0.0.1:14840

echo "==> kustomize: demo overlay"
kubectl create namespace opcua-kustomize --dry-run=client -o yaml | kubectl apply -f -
OVERLAY="$(mktemp -d)"
cat > "$OVERLAY/kustomization.yaml" <<EOF
apiVersion: kustomize.config.k8s.io/v1beta1
kind: Kustomization
resources:
  - $(realpath --relative-to="$OVERLAY" "$REPO_ROOT/deploy/kubernetes/overlays/demo")
images:
  - name: ghcr.io/jakobgabriel/opcua-server
    newName: $REPO
    newTag: "$TAG"
patches:
  - target: {kind: StatefulSet, name: opcua-server}
    patch: |
      - op: replace
        path: /spec/template/spec/containers/0/imagePullPolicy
        value: Never
EOF
kubectl apply -n opcua-kustomize -k "$OVERLAY"
rm -rf "$OVERLAY"
wait_ready opcua-kustomize opcua-server
port_forward opcua-kustomize opcua-server 24840:4840
example browse_read opc.tcp://127.0.0.1:24840
example call_method opc.tcp://127.0.0.1:24840

echo "==> kind e2e PASS"
