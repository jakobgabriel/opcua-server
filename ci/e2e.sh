#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_ROOT"

IMAGE="${OPCUA_SERVER_IMAGE:-opcua-server:test}"
CONTAINER="${OPCUA_SERVER_CONTAINER:-opcua-server-e2e}"
PORT="${OPCUA_PORT:-4840}"
ENDPOINT="opc.tcp://localhost:${PORT}"

cleanup() {
    docker rm -f "$CONTAINER" >/dev/null 2>&1 || true
}
trap cleanup EXIT

echo "==> docker build"
docker build -t "$IMAGE" -f docker/Dockerfile .

echo "==> docker run"
docker run -d --name "$CONTAINER" -p "$PORT:4840" "$IMAGE" >/dev/null

echo -n "==> waiting for health"
for i in $(seq 1 30); do
    status=$(docker inspect --format '{{.State.Health.Status}}' "$CONTAINER" 2>/dev/null || echo "starting")
    if [ "$status" = "healthy" ]; then
        echo " — healthy after ${i}s"
        break
    fi
    sleep 1
    echo -n "."
done
[ "$status" = "healthy" ] || { echo "FAIL: container never became healthy"; docker logs "$CONTAINER"; exit 1; }

if [ -d python ]; then
    echo "==> set up python deps"
    python3 -m venv .venv-e2e >/dev/null
    .venv-e2e/bin/pip install --quiet "asyncua>=1.0"
    PY=.venv-e2e/bin/python
else
    PY=python3
fi

echo "==> browse + read"
$PY examples/asyncua_browse_read.py "$ENDPOINT"

echo "==> subscribe (10 samples)"
$PY examples/asyncua_subscribe.py "$ENDPOINT" 10

echo "==> call methods"
$PY examples/asyncua_call_method.py "$ENDPOINT"

if [ "${E2E_HUB:-0}" = "1" ]; then
    echo "==> hub e2e"
    cleanup
    ci/e2e-hub.sh
fi

echo "==> e2e PASS"
