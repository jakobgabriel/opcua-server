#!/usr/bin/env bash
# End-to-end checks, all in C:
#   1. the runtime image starts and becomes healthy;
#   2. the C client examples browse, subscribe and call methods against it;
#   3. the test image runs ctest: unit tests and server/tests/test_e2e.c (every
#      bridge direction against Mosquitto, plus 1000 changes/s for
#      $E2E_THROUGHPUT_S seconds).
# DOCKER_BUILD_ARGS is passed to docker build, e.g. "--network host" behind a proxy.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$REPO_ROOT"

IMAGE="${OPCUA_SERVER_IMAGE:-opcua-server:test}"
TEST_IMAGE="${OPCUA_SERVER_TEST_IMAGE:-opcua-server:e2e-tests}"
CONTAINER="${OPCUA_SERVER_CONTAINER:-opcua-server-e2e}"
PORT="${OPCUA_PORT:-4840}"
ENDPOINT="opc.tcp://localhost:${PORT}"

cleanup() {
    docker rm -f "$CONTAINER" >/dev/null 2>&1 || true
}
trap cleanup EXIT

if [ "${E2E_BUILD:-1}" = "1" ]; then
    echo "==> docker build (runtime and test images)"
    docker build ${DOCKER_BUILD_ARGS:-} -t "$IMAGE" -f docker/Dockerfile .
    docker build ${DOCKER_BUILD_ARGS:-} --target test -t "$TEST_IMAGE" -f docker/Dockerfile .
fi

echo "==> docker run"
docker run -d --name "$CONTAINER" -p "$PORT:4840" "$IMAGE" >/dev/null

echo -n "==> waiting for health"
status=starting
for i in $(seq 1 30); do
    status=$(docker inspect --format '{{.State.Health.Status}}' "$CONTAINER" 2>/dev/null || echo "starting")
    if [ "$status" = "healthy" ]; then
        echo " - healthy after ${i}s"
        break
    fi
    sleep 1
    echo -n "."
done
[ "$status" = "healthy" ] || { echo "FAIL: container never became healthy"; docker logs "$CONTAINER"; exit 1; }

run_example() {
    docker run --rm --network host "$TEST_IMAGE" "./example_$1" "$ENDPOINT" "${@:2}"
}

echo "==> browse + read"
run_example browse_read
echo "==> subscribe (10 samples)"
run_example subscribe 10
echo "==> call methods"
run_example call_method

echo "==> ctest (unit + bridge e2e + throughput)"
docker run --rm -e E2E_THROUGHPUT_S="${E2E_THROUGHPUT_S:-30}" "$TEST_IMAGE"

echo "==> e2e PASS"
