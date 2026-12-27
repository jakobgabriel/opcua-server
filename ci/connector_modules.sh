#!/usr/bin/env bash
# Proves that connectors are separable: the server builds and passes its unit tests without any connector module,
# and with one module (default modbus) that was copied out of the source tree and is built from there, next to the
# example module examples/connector-memory. Then the sources and the compiled symbols are checked (ci/connector_modules.py).
#
#   OPEN62541_PREFIX=/opt/open62541 ci/connector_modules.sh [module]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PREFIX="${OPEN62541_PREFIX:-/opt/open62541}"
MODULE="${1:-modbus}"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

build() { # name, cmake options...
    local dir="$WORK/$1"
    shift
    cmake -S "$ROOT/server" -B "$dir" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_PREFIX_PATH="$PREFIX" \
        -DOPCUA_SERVER_EXAMPLES=OFF "$@" | grep "Connector modules"
    ninja -C "$dir" >"$dir.log" 2>&1 || { tail -40 "$dir.log"; return 1; }
    (cd "$dir" && ctest --output-on-failure -E '^e2e$')
}

echo "== without any connector module"
build none -DOPCUA_CONNECTORS=none
kind='{"hub":{"connectors":[{"id":"c","kind":"'$MODULE'","config":{}}]}}'
echo "$kind" >"$WORK/config.json"
if "$WORK/none/opcua-server" --validate "$WORK/config.json" >"$WORK/validate.log" 2>&1; then
    echo "a config with a $MODULE connector was accepted by a build without it"
    exit 1
fi
grep "connector kind '$MODULE' is not in this build" "$WORK/validate.log"

echo "== $MODULE and examples/connector-memory from directories outside the source tree"
mkdir "$WORK/elsewhere"
cp -r "$ROOT/server/connectors/$MODULE" "$WORK/elsewhere/$MODULE"
build outside -DOPCUA_CONNECTORS=none -DOPCUA_EXTRA_CONNECTORS="$WORK/elsewhere/$MODULE;$ROOT/examples/connector-memory"

python3 "$ROOT/ci/connector_modules.py" "$WORK/outside"
