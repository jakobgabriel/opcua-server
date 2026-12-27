#!/usr/bin/env bash
# Runs the image the way the Kubernetes pod spec does (deploy/kubernetes,
# deploy/helm) and checks each overlay, without a cluster:
#   user 10001, read-only root filesystem, all capabilities dropped, /tmp as
#   tmpfs, the config at /etc/opcua-server/conf/config.json, secrets as
#   environment variables, the pki/ and hub/ volume layout.
#
#   ci/pod-smoke.sh [image]        (default opcua-server:test)
#
# Needs docker, curl, openssl, and the C client examples: from the test image
# ($TEST_IMAGE, e.g. opcua-server:e2e-tests) or from a native build in
# $EXAMPLES_DIR (default server/build).
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="${1:-opcua-server:test}"
EXAMPLES_DIR="${EXAMPLES_DIR:-$REPO_ROOT/server/build}"
OVERLAYS="$REPO_ROOT/deploy/kubernetes/overlays"
UA_PORT="${UA_PORT:-24840}"
HTTP_PORT="${HTTP_PORT:-28080}"
WORK="$(mktemp -d)"
NAME="opcua-pod-smoke-$$"
FAILED=0

cleanup() {
    docker rm -f "$NAME" >/dev/null 2>&1 || true
    # files on the volume belong to uid 10001
    docker run --rm --user 0 -v "$WORK:/w" --entrypoint /bin/sh "$IMAGE" -c 'rm -rf /w/*' >/dev/null 2>&1 || true
    rm -rf "$WORK"
}
trap cleanup EXIT

ok()   { echo "  ok   $*"; }
fail() { echo "  FAIL $*"; FAILED=1; }

# Whether the server answers an OPC UA Hello with an Acknowledge. A TCP connection says nothing:
# docker accepts it on the published port before the server listens.
ua_answers() {
    local url="opc.tcp://127.0.0.1:$UA_PORT" size len
    printf -v size '\\x%02x' $((32 + ${#url}))
    printf -v len '\\x%02x' "${#url}"
    # HELF, size, version 0, two 64 kB buffers, no message and chunk limit, the URL
    [ "$( (exec 3<>"/dev/tcp/127.0.0.1/$UA_PORT" &&
        printf "HELF${size}\\0\\0\\0\\0\\0\\0\\0\\0\\0\\x01\\0\\0\\0\\x01\\0\\0\\0\\0\\0\\0\\0\\0\\0${len}\\0\\0\\0%s" "$url" >&3 &&
        timeout 2 head -c 3 <&3) 2>/dev/null)" = ACK ]
}

# Starts the container like the pod: $1 overlay name.
start_pod() {
    local overlay="$1"
    mkdir -p "$WORK/$overlay/conf" "$WORK/$overlay/data/pki" "$WORK/$overlay/data/hub"
    # fsGroup stand-in. Only the directories created here: on a restart the volume
    # holds files of uid 10001 that this user may not change.
    chmod 0777 "$WORK/$overlay/data" "$WORK/$overlay/data/pki" "$WORK/$overlay/data/hub"
    cp "$OVERLAYS/$overlay/config.json" "$WORK/$overlay/conf/config.json" 2>/dev/null \
        || cp "$REPO_ROOT/deploy/kubernetes/base/config.json" "$WORK/$overlay/conf/config.json"
    local envfile=()
    [ -f "$OVERLAYS/$overlay/secrets.env.example" ] && envfile=(--env-file "$OVERLAYS/$overlay/secrets.env.example")
    docker run -d --name "$NAME" \
        --user 10001:10001 --read-only --cap-drop ALL --security-opt no-new-privileges \
        --tmpfs /tmp:size=16m \
        -e OPCUA_CONFIG=/etc/opcua-server/conf/config.json -e OPCUA_PORT=4840 \
        "${envfile[@]}" \
        -v "$WORK/$overlay/conf:/etc/opcua-server/conf:ro" \
        -v "$WORK/$overlay/data/pki:/var/lib/opcua-server/pki" \
        -v "$WORK/$overlay/data/hub:/var/lib/opcua-server/hub" \
        -p "$UA_PORT:4840" -p "$HTTP_PORT:8080" \
        "$IMAGE" >/dev/null
    for _ in $(seq 1 30); do
        if ua_answers; then return 0; fi
        sleep 1
    done
    docker logs "$NAME" 2>&1 | tail -20
    return 1
}

# Like Kubernetes: SIGTERM, then a grace period (terminationGracePeriodSeconds).
stop_pod() {
    docker stop -t 30 "$NAME" >/dev/null 2>&1 || true
    docker rm -f "$NAME" >/dev/null 2>&1 || true
}

example() {
    if [ -n "${TEST_IMAGE:-}" ]; then
        docker run --rm --network host --user "$(id -u):$(id -g)" -v "$WORK:$WORK:ro" \
            -e OPCUA_CLIENT_CERT -e OPCUA_CLIENT_KEY -e OPCUA_SERVER_CERT \
            "$TEST_IMAGE" "./example_$1" "opc.tcp://127.0.0.1:$UA_PORT" "${@:2}" 2>"$WORK/example.err"
    else
        "$EXAMPLES_DIR/example_$1" "opc.tcp://127.0.0.1:$UA_PORT" "${@:2}" 2>"$WORK/example.err"
    fi
}

# expect TEXT NAME EXAMPLE [ARGS...]: the example's output contains TEXT. The output is
# captured first: with pipefail, `example | grep -q` fails when grep stops reading early.
# On failure the output, the example's stderr and the server log are shown.
expect() {
    local want="$1" name="$2" out
    shift 2
    out="$(example "$@")" || true
    if grep -qF -- "$want" <<<"$out"; then
        ok "$name"
    else
        fail "$name"
        { echo "--- output"; echo "$out"; echo "--- stderr"; cat "$WORK/example.err" 2>/dev/null
          echo "--- server log"; docker logs "$NAME" 2>&1 | tail -20; } | sed 's/^/       /'
    fi
}

echo "==> demo overlay"
if start_pod demo; then
    ok "starts as uid 10001 with a read-only root filesystem"
    expect "Sine" "browse + read Demo" browse_read
    expect "Add(2, 3) = 5" "call Demo/Add" call_method
else
    fail "demo pod did not start"
fi
stop_pod

echo "==> gateway overlay"
TOKEN=$(grep '^HUB_ADMIN_TOKEN=' "$OVERLAYS/gateway/secrets.env.example" | cut -d= -f2)
if start_pod gateway; then
    for _ in $(seq 1 20); do curl -fs "http://127.0.0.1:$HTTP_PORT/healthz" >/dev/null && break; sleep 0.5; done
    curl -fs "http://127.0.0.1:$HTTP_PORT/healthz" >/dev/null && ok "/healthz" || fail "/healthz"
    code=$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$HTTP_PORT/api/v1/tags")
    [ "$code" = 401 ] && ok "API refuses requests without a token" || fail "API without token: $code"
    code=$(curl -s -o /dev/null -w '%{http_code}' -X POST "http://127.0.0.1:$HTTP_PORT/api/v1/tags" \
        -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' \
        -d '{"name": "Smoke/Value", "datatype": "double"}')
    [ "$code" = 201 ] && ok "create a tag with the token from the Secret" || fail "create tag: $code"
    stop_pod
    if start_pod gateway; then
        for _ in $(seq 1 20); do curl -fs "http://127.0.0.1:$HTTP_PORT/healthz" >/dev/null && break; sleep 0.5; done
        code=$(curl -s -o /dev/null -w '%{http_code}' "http://127.0.0.1:$HTTP_PORT/api/v1/tags/Smoke%2FValue" \
            -H "Authorization: Bearer $TOKEN")
        [ "$code" = 200 ] && ok "tag survives a restart (state on the volume)" || fail "tag after restart: $code"
    else
        fail "gateway pod did not restart"
    fi
else
    fail "gateway pod did not start"
fi
stop_pod

echo "==> secure overlay"
if start_pod secure; then
    sleep 1
    [ -s "$WORK/secure/data/pki/own/server.der" ] && ok "certificate generated on the volume" || fail "no certificate in pki/own"
    PKI="$WORK/client-pki"
    mkdir -p "$PKI"
    "$REPO_ROOT/docker/generate-cert.sh" urn:opcua-server:example-client "smoke client" "$PKI" >/dev/null 2>&1
    PASS=$(grep '^OPCUA_ADMIN_PASSWORD=' "$OVERLAYS/secure/secrets.env.example" | cut -d= -f2)
    export OPCUA_CLIENT_CERT="$PKI/server.der" OPCUA_CLIENT_KEY="$PKI/server.key.der"
    export OPCUA_SERVER_CERT="$WORK/secure/data/pki/own/server.der"
    example secure_userpass admin "$PASS" >/dev/null && ok "Basic256Sha256 login with the password from the Secret" \
        || fail "secure login"
    example secure_userpass admin wrong >/dev/null && fail "wrong password accepted" || ok "wrong password refused"
    example browse_read >/dev/null && fail "unencrypted anonymous access accepted" || ok "unencrypted anonymous access refused"
else
    fail "secure pod did not start"
fi
stop_pod

[ "$FAILED" = 0 ] && echo "==> pod smoke PASS" || { echo "==> pod smoke FAIL"; exit 1; }
