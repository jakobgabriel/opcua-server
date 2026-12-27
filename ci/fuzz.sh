#!/usr/bin/env bash
# Builds the libFuzzer targets (server/tests/fuzz, clang) and runs each one for FUZZ_SECONDS from the seed corpus.
# A crash, a sanitizer report, a leak, a timeout or running out of memory fails the run; the input that did it is
# left in $OUT as crash-*/leak-*/timeout-*/oom-* and reproduces with: build-fuzz/fuzz_<target> <file>
#
#   OPEN62541_PREFIX=/opt/open62541 FUZZ_SECONDS=60 ci/fuzz.sh [target...]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/server/build-fuzz}"
PREFIX="${OPEN62541_PREFIX:-/opt/open62541}"
OUT="${OUT:-$ROOT/server/build-fuzz/findings}"
SECONDS_EACH="${FUZZ_SECONDS:-60}"
TARGETS=("$@")
[ ${#TARGETS[@]} -gt 0 ] || TARGETS=(sp_decode sp_topic mqtt nodeset_scan value parsers config s7 s7comm s7plus modbus ads fins cip melsec keyence panasonic bacnet pccc edge kube write_policy)

CC="${CC:-clang}" cmake -S "$ROOT/server" -B "$BUILD_DIR" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DCMAKE_PREFIX_PATH="$PREFIX" -DOPCUA_SERVER_FUZZ=ON -DOPCUA_SERVER_TESTS=OFF -DOPCUA_SERVER_EXAMPLES=OFF
ninja -C "$BUILD_DIR" $(printf 'fuzz_%s ' "${TARGETS[@]}")
mkdir -p "$OUT"
export UBSAN_OPTIONS=print_stacktrace=1

rc=0
for t in "${TARGETS[@]}"; do
    work="$OUT/corpus_$t"
    mkdir -p "$work"
    echo "== fuzz_$t (${SECONDS_EACH}s)"
    if ! "$BUILD_DIR/fuzz_$t" "$work" "$ROOT/server/tests/fuzz/corpus/$t" -max_total_time="$SECONDS_EACH" \
        -max_len=8192 -timeout=10 -rss_limit_mb=2048 -print_final_stats=1 -artifact_prefix="$OUT/${t}-" \
        >"$OUT/$t.log" 2>&1; then
        echo "fuzz_$t FAILED:"
        grep -E -A30 "ERROR|runtime error" "$OUT/$t.log" | head -60
        rc=1
    else
        grep -E "stat::number_of_executed_units|cov:" "$OUT/$t.log" | tail -2
    fi
done
exit "$rc"
