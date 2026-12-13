#!/usr/bin/env bash
# Load test of the central part of an edge fleet: how many edges and tags one central server
# handles. For each scenario it starts Mosquitto and a fresh central server (registry, Sparkplug
# host, sparkplug-to-opcua bridge with {uns}), then runs server/tests/fleet_load, which registers
# the edges, plays them on the broker (births, then DDATA at the given rate) and measures the
# server: memory, CPU, delivered changes, latency to an OPC UA subscriber and browse times.
# The last scenario also runs one real edge process with a Modbus PLC of 1,000 registers.
#
#   ci/load-fleet.sh [build dir] [out dir]       (default: /opt/build/server or server/build, ./load-report)
#   SCENARIOS="100x100@1000 1000x100@10000" SECONDS_PER=30 ci/load-fleet.sh
#
# A scenario is EDGESxPOINTS@CHANGES_PER_SECOND. Writes <out>/<scenario>.json and <out>/report.md.
# Use a release build: sanitizer builds are several times slower. The server runs with
# MALLOC_ARENA_MAX=2 as in the image (override with MALLOC_ARENA_MAX=...).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${1:-}"
if [ -z "$BUILD" ]; then
    if [ -x /opt/build/server/fleet_load ]; then BUILD=/opt/build/server; else BUILD="$ROOT/server/build"; fi
fi
OUT="${2:-$PWD/load-report}"
SCENARIOS="${SCENARIOS:-100x100@1000 100x100@10000 100x1000@10000 500x200@10000 1000x100@10000 100x1000@50000 1000x100@50000}"
SECONDS_PER="${SECONDS_PER:-30}"
EDGE_POINTS="${EDGE_POINTS:-1000}"
MQ=19830 UA=18600 HTTP=18280
BIN="$BUILD/opcua-server" LOAD="$BUILD/fleet_load"
[ -x "$BIN" ] && [ -x "$LOAD" ] || { echo "load-fleet: build opcua-server and fleet_load in $BUILD first"; exit 1; }
command -v mosquitto >/dev/null || [ -x /usr/sbin/mosquitto ] || { echo "load-fleet: needs mosquitto"; exit 1; }
MOSQUITTO="$(command -v mosquitto || echo /usr/sbin/mosquitto)"
ulimit -n 65536 2>/dev/null || ulimit -n "$(ulimit -Hn)"
mkdir -p "$OUT"
WORK="$(mktemp -d)"
MQ_PID="" SRV_PID=""
stop_all() {
    if [ -n "$SRV_PID" ]; then
        kill "$SRV_PID" 2>/dev/null || true
        for _ in $(seq 1 30); do kill -0 "$SRV_PID" 2>/dev/null || break; sleep 0.5; done
        kill -9 "$SRV_PID" 2>/dev/null || true
        wait "$SRV_PID" 2>/dev/null || true
    fi
    [ -n "$MQ_PID" ] && { kill "$MQ_PID" 2>/dev/null || true; wait "$MQ_PID" 2>/dev/null || true; }
    SRV_PID="" MQ_PID=""
}
trap 'stop_all; rm -rf "$WORK"' EXIT

cat >"$WORK/mosquitto.conf" <<EOF
listener $MQ 127.0.0.1
allow_anonymous true
max_queued_messages 1000000
EOF
cat >"$WORK/central.json" <<EOF
{
  "endpoint": {"port": $UA},
  "security": {"policies": ["None"]},
  "auth": {"anonymous": true},
  "discovery": {"mdns_enabled": false},
  "demo": {"methods": false, "events": false},
  "log": {"level": "warn"},
  "limits": {"publishing_interval_ms": {"min": 10}, "sampling_interval_ms": {"min": 0}},
  "hub": {
    "listen": "127.0.0.1:$HTTP",
    "auth": {"allow_anonymous": true},
    "persist": false,
    "state_file": "$WORK/central/state.json",
    "fleet": {"broker": {"broker_url": "mqtt://127.0.0.1:$MQ"}, "dir": "$WORK/central/edges",
              "sparkplug_connector": "spb", "client_id": "load-central"},
    "connectors": [{"id": "spb", "kind": "sparkplug",
                    "config": {"broker_url": "mqtt://127.0.0.1:$MQ", "role": "host", "host_id": "central"}}],
    "bridges": [{"id": "uns", "type": "sparkplug-to-opcua", "source": {"connector": "spb"},
                 "target": {"root": "UNS", "name_template": "{root}/{uns}/{metric}"},
                 "options": {"max_items": 5000000, "remove_grace_s": 5}}]
  }
}
EOF

machine="$(nproc) CPUs, $(awk '/MemTotal/ {printf "%.0f GB", $2/1048576}' /proc/meminfo), $(uname -sr)"
cpu_model="$(awk -F': ' '/model name/ {print $2; exit}' /proc/cpuinfo)"
last="${SCENARIOS##* }"
for s in $SCENARIOS; do
    n="${s%%x*}" rest="${s#*x}"; m="${rest%%@*}" r="${s##*@}"
    echo "== $n edges x $m points at $r changes/s ($SECONDS_PER s)"
    stop_all
    rm -rf "$WORK/central"; mkdir -p "$WORK/central"
    "$MOSQUITTO" -c "$WORK/mosquitto.conf" >"$WORK/mosquitto.log" 2>&1 & MQ_PID=$!
    sleep 0.5
    env MALLOC_ARENA_MAX="${MALLOC_ARENA_MAX:-2}" "$BIN" --config "$WORK/central.json" >"$WORK/central-$s.log" 2>&1 & SRV_PID=$!
    for _ in $(seq 1 60); do curl -sf "127.0.0.1:$HTTP/healthz" >/dev/null && break; sleep 0.5; done
    if ! kill -0 "$SRV_PID" 2>/dev/null || ! curl -sf "127.0.0.1:$HTTP/healthz" >/dev/null; then
        echo "load-fleet: the central server did not start (ports $MQ, $UA, $HTTP in use?)"; tail -5 "$WORK/central-$s.log"; exit 1
    fi
    extra=()
    [ "$s" = "$last" ] && extra=(--edge-bin "$BIN" --edge-points "$EDGE_POINTS" --edge-port 17600 --workdir "$WORK")
    "$LOAD" --pid "$SRV_PID" --hub "http://127.0.0.1:$HTTP" --broker "mqtt://127.0.0.1:$MQ" \
        --opcua "opc.tcp://127.0.0.1:$UA" --edges "$n" --points "$m" --rate "$r" --seconds "$SECONDS_PER" \
        --json "$OUT/$s.json" "${extra[@]}" >/dev/null || echo "load-fleet: $s failed"
    kill -0 "$SRV_PID" 2>/dev/null || { echo "load-fleet: the central server died, see its log:"; tail -20 "$WORK/central-$s.log"; }
done
stop_all

python3 - "$OUT" "$machine" "$cpu_model" $SCENARIOS <<'EOF'
import json, os, sys
out, machine, model, scen = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4:]
rows, edge = [], None
for s in scen:
    p = os.path.join(out, s + ".json")
    if not os.path.exists(p):
        continue
    d = json.load(open(p))
    l, mem, cpu = d["latency_ms"], d["rss_mb"], d["cpu_cores"]
    rows.append(f"| {d['edges']:,} | {d['points']:,} | {d['tags']:,} | {d['rate']:,} | {d['delivered_changes_per_s']:,} "
                f"| {mem['placed']:.0f} / {mem['max']:.0f} | {d['bytes_per_tag']:,} | {cpu['idle']:.2f} / {cpu['load']:.2f} "
                f"| {l['p50']} / {l['p95']} / {l['p99']} | {d['register_s']} / {d['births_to_tags_s']} "
                f"| {d['browse'].get('machine_ms', '-')} |")
    edge = d.get("edge") or edge
md = [f"Measured on {machine} ({model}).", "",
      "| Edges | Points each | Tags | Changes/s sent | Delivered/s | RSS MB placed / max | Bytes per tag "
      "| CPU cores idle / load | Latency ms p50 / p95 / p99 | Register s / births to tags s | Browse machine folder ms |",
      "|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|"] + rows
if edge and "rss_mb" in edge:
    md += ["", f"One edge process with {edge['points']:,} Modbus registers polled every second "
               f"({edge['points']:,} changes/s): {edge['rss_mb']} MB RSS (max {edge['rss_max_mb']} MB), "
               f"{edge['cpu_cores']} CPU cores."]
open(os.path.join(out, "report.md"), "w").write("\n".join(md) + "\n")
print("\n".join(md))
EOF
