#!/usr/bin/env bash
# Builds the server and its tests with AddressSanitizer + UndefinedBehaviorSanitizer and runs the unit tests and
# the whole end-to-end suite against that build. Fails on any test failure and on any sanitizer report from the
# tests or from a server the suite started (memory errors, leaks, undefined behaviour such as NULL to memcpy).
#
#   OPEN62541_PREFIX=/opt/open62541 ci/sanitize.sh            # needs mosquitto on PATH, like the e2e suite
#   E2E_THROUGHPUT_S=5 BUILD_DIR=/tmp/asan ci/sanitize.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/server/build-asan}"
PREFIX="${OPEN62541_PREFIX:-/opt/open62541}"
LOGS="$(mktemp -d)"
SAN="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined"

cmake -S "$ROOT/server" -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_PREFIX_PATH="$PREFIX" \
    -DCMAKE_C_FLAGS="$SAN" -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined" -DOPCUA_SERVER_EXAMPLES=OFF
ninja -C "$BUILD_DIR"

export ASAN_OPTIONS="detect_leaks=1:abort_on_error=1:log_path=$LOGS/asan"
export LSAN_OPTIONS="suppressions=$ROOT/ci/lsan.supp:print_suppressions=0"
export UBSAN_OPTIONS="print_stacktrace=1:log_path=$LOGS/ubsan"

rc=0
"$BUILD_DIR/test_gw_core" || rc=1
"$BUILD_DIR/test_js" || rc=1
"$BUILD_DIR/test_writes" || rc=1
"$BUILD_DIR/test_quarantine" || rc=1
"$BUILD_DIR/test_wqueue" || rc=1
for f in "$ROOT"/server/connectors/*/tests/test_*.c; do # the unit tests of the connector modules
    "$BUILD_DIR/$(basename "$f" .c)" || rc=1
done
E2E_THROUGHPUT_S="${E2E_THROUGHPUT_S:-5}" "$BUILD_DIR/test_e2e" "$BUILD_DIR/opcua-server" || rc=1

reports=$(grep -lE "ERROR: |runtime error" "$LOGS"/* 2>/dev/null || true)
if [ -n "$reports" ]; then
    echo "== sanitizer reports"
    for f in $reports; do echo "--- $f"; head -40 "$f"; done
    rc=1
fi
[ "$rc" = 0 ] && echo "sanitizers: clean"
exit "$rc"
