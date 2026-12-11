#!/usr/bin/env bash
# Server + hub + Mosquitto in Docker: REST setup, MQTT -> OPC UA, OPC UA -> MQTT, and a
# throughput check (E2E_THROUGHPUT_S seconds at 1000 changes/s; 0 to skip).
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_ROOT"

export HUB_ADMIN_TOKEN="${HUB_ADMIN_TOKEN:-e2e-$(date +%s)}"
export HUB_OPCUA_PASSWORD="${HUB_OPCUA_PASSWORD:-change-me-hub}"
COMPOSE=(docker compose -p opcua-ramp-e2e -f compose/docker-compose.yml -f compose/compose.hub.yml -f ci/compose.e2e.yml)

cleanup() {
    status=$?
    if [ "$status" -ne 0 ]; then
        echo "==> logs"
        "${COMPOSE[@]}" logs --no-color --tail 200 || true
    fi
    "${COMPOSE[@]}" down -v >/dev/null 2>&1 || true
    exit "$status"
}
trap cleanup EXIT

echo "==> compose up (server + hub + mosquitto)"
if [ "${E2E_BUILD:-1}" = "1" ]; then
    "${COMPOSE[@]}" up -d --build
else
    # use prebuilt images ($OPCUA_RAMP_IMAGE, $OPCUA_RAMP_HUB_IMAGE)
    "${COMPOSE[@]}" up -d --no-build
fi

echo "==> python deps"
python3 -m venv .venv-e2e-hub >/dev/null
.venv-e2e-hub/bin/pip install --quiet "asyncua>=1.1" "aiomqtt>=2.3" "httpx>=0.27"

.venv-e2e-hub/bin/python ci/e2e_hub.py \
    --hub http://localhost:8080 --token "$HUB_ADMIN_TOKEN" \
    --opcua opc.tcp://localhost:4840 \
    --mqtt-host localhost --mqtt-port 1883 \
    --broker-url-for-hub mqtt://mosquitto:1883 \
    --throughput "${E2E_THROUGHPUT_S:-30}"
