#!/usr/bin/env bash
# Chaos run against a sanitizer build of the server (see ci/sanitize.sh): the hub with MQTT, Sparkplug (host and
# edge), Modbus, WebSocket and OPC UA client connectors, routes and bridges (ci/chaos/chaos.json), while
#   - ci/chaos/http_ws_chaos.py sends malformed HTTP, slow and half-open connections, mutated JSON to every API
#     route and WebSocket garbage, calls the s7 and modbus PLC services with hostile arguments, and writes to PLCs
#     under write policies that change while writes are frozen and unfrozen,
#   - ci/chaos/mqtt_garbage.py publishes malformed Sparkplug/JSON payloads to every subscribed topic,
#   - ci/chaos/mqtt_broker_chaos.py corrupts what Mosquitto sends the server's MQTT client (MQTT 5, for an mqtt and a
#     sparkplug connector and their bridges) and plays a broker that answers garbage (MQTT 3.1.1),
#   - ci/chaos/modbus_garbage.py plays a Modbus device that answers wrong, short, late or not at all,
#   - ci/chaos/s7_chaos.py plays an S7comm PLC that answers wrong, short, late or not at all, and corrupts the
#     replies of the S7CommPlus emulator (server/connectors/s7plus/tests/s7plus_emulator.py, when $S7PLUS_PYTHON can run it;
#     restarted now and then), for the s7 and s7plus connectors and their bridges,
#   - ci/chaos/fins_chaos.py corrupts what the FINS emulator (server/connectors/fins/tests/fins_emulator.py; its CPU mode changes
#     and it is restarted now and then) answers over FINS/TCP, and plays an Omron PLC that answers garbage over
#     FINS/TCP and FINS/UDP, for the fins connectors (TCP and UDP) and the fins-to-opcua bridge,
#   - ci/chaos/cip_chaos.py corrupts what the Logix emulator (server/connectors/cip/tests/cip_emulator.py; its mode, faults and
#     connections change and it is restarted now and then) answers over EtherNet/IP, and plays a controller that
#     answers garbage, for the cip connectors and the cip-to-opcua bridge,
#   - ci/chaos/melsec_chaos.py corrupts what the MELSEC emulator (server/connectors/melsec/tests/melsec_emulator.py; it goes to
#     STOP and back and is restarted now and then) answers in MC protocol 3E and 4E frames, and plays a Mitsubishi
#     PLC that answers garbage over TCP and UDP, for the melsec connectors and the melsec-to-opcua bridge,
#   - ci/chaos/keyence_chaos.py corrupts what the KV emulator (server/connectors/keyence/tests/keyence_emulator.py; it goes to
#     PROGRAM, reports errors, answers late, hangs and is restarted now and then) answers in Host Link, and plays a
#     PLC that answers garbage over TCP and UDP, for the keyence connectors and the keyence-to-opcua bridge,
#   - ci/chaos/panasonic_chaos.py corrupts what the FP emulator (server/connectors/panasonic/tests/panasonic_emulator.py; it goes to
#     PROG, reports errors, answers late, hangs, loses its expansion frames and is restarted now and then) answers
#     in MEWTOCOL-COM, and plays a PLC that answers garbage over TCP and UDP, for the panasonic connectors and the
#     panasonic-to-opcua bridge,
#   - ci/chaos/saia_chaos.py corrupts what the PCD emulator (server/connectors/saia/tests/saia_emulator.py; its CPU goes
#     to STOP and HALT, it loses requests, answers late, hangs and is restarted now and then) answers over Ether-S-Bus,
#     and plays a PLC that answers garbage, for the saia connectors and the saia-to-opcua bridge,
#   - ci/chaos/unitronics_chaos.py corrupts what the Unitronics emulator (server/connectors/unitronics/tests/
#     unitronics_emulator.py; it leaves requests unanswered, drops its connections, answers late, hangs and is
#     restarted now and then) answers in PCOM, and plays a PLC that answers garbage, for the unitronics connectors
#     and the unitronics-to-opcua bridge,
#   - ci/chaos/bacnet_chaos.py corrupts what the BACnet emulator (server/connectors/bacnet/tests/bacnet_emulator.py; its system
#     status and objects' fault flags change, it hangs and is restarted now and then) answers over BACnet/IP, and
#     plays a device that answers garbage, for the bacnet connectors (direct and routed) and the bacnet-to-opcua
#     bridge,
#   - ci/chaos/pccc_chaos.py corrupts what the PCCC emulator (server/connectors/pccc/tests/pccc_emulator.py; it goes to program
#     mode and faults, drops its connections, hangs and is restarted now and then) answers over EtherNet/IP, and
#     plays an SLC 500 that answers garbage, for the pccc connectors (connected and unconnected) and the
#     pccc-to-opcua bridge,
#   - the edge fleet runs in the same process (hub.fleet registry and an edge, hub.edge, whose PLC is the ADS proxy):
#     its tag table changes now and then, and the config topic gets garbage, replayed, unsigned and forged configs,
#   - ci/chaos/kube_chaos.py plays the Kubernetes API the fleet deploys that edge to, answering wrong, late, huge
#     or not at all, while the API chaos deploys, undeploys and renders it,
#   - the broker is killed and restarted, and one OPC UA endpoint never exists.
# Fails when the server exits, stops answering /healthz or the sanitizers report anything.
#
#   ci/chaos.sh [path/to/opcua-server] [seconds]      (default: server/build-asan/opcua-server, 120 s)
# Fixed ports: 18830 (MQTT), 15020 (Modbus), 11102 (S7), 11103/11104 (S7CommPlus emulator/proxy),
# 11105/11106/11107 (ADS emulator/proxy/garbage), 11108 (Kubernetes API), 11109/11110/11111 (FINS
# emulator/proxy/garbage, TCP and UDP), 11112/11113/11114 (EtherNet/IP emulator/proxy/garbage), 11115/11116
# (MQTT proxy/garbage broker), 11117/11118/11119 (MELSEC emulator/proxy/garbage, TCP and UDP), 11120/11121/11122
# (BACnet emulator/proxy/garbage, UDP), 11123/11124/11125 (PCCC emulator/proxy/garbage),
# 11126/11127/11128 (Keyence emulator/proxy/garbage, TCP and UDP),
# 11129/11130/11131 (Panasonic emulator/proxy/garbage, TCP and UDP),
# 11132/11133/11134 (Saia emulator/proxy/garbage, UDP),
# 11135/11136/11137 (Unitronics emulator/proxy/garbage), 18510 (OPC UA),
# 18180 (hub API).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="${1:-$ROOT/server/build-asan/opcua-server}"
DURATION="${2:-120}"
WORK="$(mktemp -d)"
PIDS=()
cleanup() {
    for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done
    for f in mosq emu ads fins cip melsec keyence panasonic saia unitronics bacnet pccc; do [ -f "$WORK/$f.pid" ] && kill "$(cat "$WORK/$f.pid")" 2>/dev/null || true; done
}
trap cleanup EXIT

echo chaos-kube-token >"$WORK/kube-token"
# the Kubernetes API the fleet deploys the edge to: answers wrong, late, huge or not at all
python3 "$ROOT/ci/chaos/kube_chaos.py" 11108 "$DURATION" >>"$WORK/kube_chaos.log" 2>&1 &
KUBE=$!
start_broker() { mosquitto -p 18830 >>"$WORK/mosquitto.log" 2>&1 & echo $! >"$WORK/mosq.pid"; sleep 0.5; }
start_broker

ASAN_OPTIONS="detect_leaks=1:log_path=$WORK/asan" LSAN_OPTIONS="suppressions=$ROOT/ci/lsan.supp:print_suppressions=0" \
UBSAN_OPTIONS="print_stacktrace=1:log_path=$WORK/ubsan" HUB_ADMIN_TOKEN=chaos-token \
    "$BIN" -c "$ROOT/config/hub.json" -c "$ROOT/ci/chaos/chaos.json" --set endpoint.port=18510 \
    --set hub.listen=127.0.0.1:18180 --set hub.persist=false --set discovery.mdns_enabled=false \
    --set security.auto_cert.dir="$WORK/pki" --set hub.fleet.dir="$WORK/edges" \
    --set hub.edge.config_file="$WORK/edge-config.json" --set hub.fleet.kubernetes.token_file="$WORK/kube-token" \
    >"$WORK/server.log" 2>&1 &
SERVER=$!
PIDS+=("$SERVER" "$KUBE")   # the server first: the end waits for "${PIDS[@]:1}"
for _ in $(seq 1 60); do curl -sf 127.0.0.1:18180/healthz >/dev/null && break; sleep 1; done
if ! curl -sf 127.0.0.1:18180/healthz >/dev/null; then
    echo "chaos: the server did not come up"; tail -60 "$WORK/server.log"
    for f in "$WORK"/asan* "$WORK"/ubsan*; do [ -f "$f" ] && { echo "--- $f"; head -60 "$f"; }; done
    exit 1
fi

# the edge of the fleet: registered here, its PLC behind the mutating ADS proxy; its tag table changes now and then
edge_points() {
    local extra=""; [ $((RANDOM % 2)) = 0 ] && extra=',{"name":"Flag","address":"MAIN.flag","datatype":"bool"}'
    echo '[{"name":"Counter","address":"MAIN.counter","datatype":"int32"},{"name":"Temp","address":"MAIN.temp","writable":true},'\
'{"name":"Motor","address":"GVL.motor","expand":true,"writable":true}'"$extra]"
}
curl -sf -o /dev/null -H "Authorization: Bearer chaos-token" -H "Content-Type: application/json" -X POST \
    127.0.0.1:18180/api/v1/edges -d '{"id":"chaos-edge","uns_path":"Chaos/Site/Line/Cell","group_id":"G1",'\
'"connector":{"kind":"ads","config":{"host":"127.0.0.1","port":11106,"ams_net_id":"127.0.0.1.1.1","timeout_ms":500,'\
'"reconnect":{"initial_ms":100,"max_ms":500}}},"deploy":{"enabled":true},"points":'"$(edge_points)"'}' \
    || { echo "chaos: cannot register the edge"; exit 1; }
curl -sf -H "Authorization: Bearer chaos-token" 127.0.0.1:18180/api/v1/edges/chaos-edge/config >"$WORK/edge-v1.json"
(
    end=$((SECONDS + DURATION))
    while [ $SECONDS -lt "$end" ]; do
        sleep $((4 + RANDOM % 8))
        curl -s -o /dev/null -H "Authorization: Bearer chaos-token" -H "Content-Type: application/json" -X PUT \
            127.0.0.1:18180/api/v1/edges/chaos-edge/points -d "$(edge_points)" || true
    done
) & PIDS+=($!)

python3 "$ROOT/ci/chaos/modbus_garbage.py" 15020 "$DURATION" & PIDS+=($!)
python3 "$ROOT/ci/chaos/mqtt_broker_chaos.py" proxy 11115 18830 "$DURATION" >>"$WORK/mqtt_broker_chaos.log" 2>&1 & PIDS+=($!)
python3 "$ROOT/ci/chaos/mqtt_broker_chaos.py" garbage 11116 "$DURATION" >>"$WORK/mqtt_broker_chaos.log" 2>&1 & PIDS+=($!)
python3 "$ROOT/ci/chaos/s7_chaos.py" s7 11102 "$DURATION" >>"$WORK/s7_chaos.log" 2>&1 & PIDS+=($!)
python3 "$ROOT/ci/chaos/s7_chaos.py" proxy 11104 11103 "$DURATION" >>"$WORK/s7_chaos.log" 2>&1 & PIDS+=($!)
if [ -n "${S7PLUS_PYTHON:-}" ] && "$S7PLUS_PYTHON" -c "import s7commplus.server" 2>/dev/null; then
    start_emu() {
        "$S7PLUS_PYTHON" "$ROOT/server/connectors/s7plus/tests/s7plus_emulator.py" 11103 "$WORK/emu" >>"$WORK/emulator.log" 2>&1 &
        echo $! >"$WORK/emu.pid"
    }
    mkdir -p "$WORK/emu"; start_emu
    (   # the PLC goes away now and then (a download, a power cycle)
        end=$((SECONDS + DURATION))
        while [ $SECONDS -lt "$end" ]; do
            sleep $((15 + RANDOM % 15)); kill "$(cat "$WORK/emu.pid")" 2>/dev/null || true; sleep $((RANDOM % 4)); start_emu
        done
    ) & PIDS+=($!)
else
    echo "chaos: no S7CommPlus emulator (\$S7PLUS_PYTHON cannot import s7commplus); s7plus only sees a dead PLC"
fi
# ADS: a mutating proxy in front of the ADS emulator (11106 -> 11105) and a garbage PLC (11107)
start_ads() {
    python3 "$ROOT/server/connectors/ads/tests/ads_emulator.py" 11105 "$WORK/ads" >>"$WORK/ads_emulator.log" 2>&1 &
    echo $! >"$WORK/ads.pid"
}
mkdir -p "$WORK/ads"; start_ads
python3 "$ROOT/ci/chaos/ads_chaos.py" proxy 11106 11105 "$DURATION" >>"$WORK/ads_chaos.log" 2>&1 & PIDS+=($!)
python3 "$ROOT/ci/chaos/ads_chaos.py" garbage 11107 "$DURATION" >>"$WORK/ads_chaos.log" 2>&1 & PIDS+=($!)
(   # online changes, STOP/RUN, and now and then the PLC goes away
    end=$((SECONDS + DURATION))
    while [ $SECONDS -lt "$end" ]; do
        sleep $((3 + RANDOM % 6))
        case $((RANDOM % 4)) in
        0) touch "$WORK/ads/symver" ;;
        1) echo 6 >"$WORK/ads/state"; sleep 1; echo 5 >"$WORK/ads/state" ;;
        2) kill "$(cat "$WORK/ads.pid")" 2>/dev/null || true; sleep $((RANDOM % 3)); start_ads ;;
        *) echo "GVL.motor $(head -c 36 /dev/urandom | od -An -tx1 | tr -d ' \n')" >"$WORK/ads/poke" ;;
        esac
    done
) & PIDS+=($!)
# FINS: a mutating proxy in front of the FINS emulator (11110 -> 11109) and a garbage PLC (11111, TCP and UDP)
start_fins() {
    python3 "$ROOT/server/connectors/fins/tests/fins_emulator.py" 11109 "$WORK/fins" >>"$WORK/fins_emulator.log" 2>&1 &
    echo $! >"$WORK/fins.pid"
}
mkdir -p "$WORK/fins"; start_fins
python3 "$ROOT/ci/chaos/fins_chaos.py" proxy 11110 11109 "$DURATION" >>"$WORK/fins_chaos.log" 2>&1 & PIDS+=($!)
python3 "$ROOT/ci/chaos/fins_chaos.py" garbage 11111 "$DURATION" >>"$WORK/fins_chaos.log" 2>&1 & PIDS+=($!)
(   # PROGRAM/RUN, fatal errors, dropped connections, a hanging PLC, random words, and now and then the PLC goes away
    end=$((SECONDS + DURATION))
    while [ $SECONDS -lt "$end" ]; do
        sleep $((2 + RANDOM % 5))
        case $((RANDOM % 7)) in
        0) echo 0 >"$WORK/fins/mode"; sleep 1; rm -f "$WORK/fins/mode" ;;
        4) touch "$WORK/fins/drop" ;;
        5) echo 0040 >"$WORK/fins/fatal"; sleep 1; rm -f "$WORK/fins/fatal" ;;
        1) touch "$WORK/fins/mute"; sleep $((1 + RANDOM % 3)); rm -f "$WORK/fins/mute" ;;
        2) kill "$(cat "$WORK/fins.pid")" 2>/dev/null || true; sleep $((RANDOM % 3)); start_fins ;;
        3) touch "$WORK/fins/refuse"; sleep 1; rm -f "$WORK/fins/refuse" ;;
        *) echo "D100 $(head -c 8 /dev/urandom | od -An -tx1 | tr -d ' \n')" >"$WORK/fins/poke" ;;
        esac
    done
) & PIDS+=($!)
# EtherNet/IP: a mutating proxy in front of the Logix emulator (11113 -> 11112) and a garbage controller (11114)
start_cip() {
    python3 "$ROOT/server/connectors/cip/tests/cip_emulator.py" 11112 "$WORK/cip" >>"$WORK/cip_emulator.log" 2>&1 &
    echo $! >"$WORK/cip.pid"
}
mkdir -p "$WORK/cip"; start_cip
python3 "$ROOT/ci/chaos/cip_chaos.py" proxy 11113 11112 "$DURATION" >>"$WORK/cip_chaos.log" 2>&1 & PIDS+=($!)
python3 "$ROOT/ci/chaos/cip_chaos.py" garbage 11114 "$DURATION" >>"$WORK/cip_chaos.log" 2>&1 & PIDS+=($!)
(   # PROGRAM/RUN, major faults, no Multiple Service Packet, dropped connections, a hanging controller, random
    # values, and now and then the controller goes away
    end=$((SECONDS + DURATION))
    while [ $SECONDS -lt "$end" ]; do
        sleep $((2 + RANDOM % 5))
        case $((RANDOM % 8)) in
        0) echo program >"$WORK/cip/mode"; sleep 1; rm -f "$WORK/cip/mode" ;;
        1) touch "$WORK/cip/fault"; sleep 1; rm -f "$WORK/cip/fault" ;;
        2) touch "$WORK/cip/nomsp"; sleep 2; rm -f "$WORK/cip/nomsp" ;;
        3) touch "$WORK/cip/drop" ;;
        4) touch "$WORK/cip/mute"; sleep $((1 + RANDOM % 3)); rm -f "$WORK/cip/mute" ;;
        5) kill "$(cat "$WORK/cip.pid")" 2>/dev/null || true; sleep $((RANDOM % 3)); start_cip ;;
        *) echo "Count $((RANDOM - 16384))" >"$WORK/cip/poke" ;;
        esac
    done
) & PIDS+=($!)
# MELSEC: a mutating proxy in front of the MELSEC emulator (11118 -> 11117) and a garbage PLC (11119, TCP and UDP)
start_melsec() {
    python3 "$ROOT/server/connectors/melsec/tests/melsec_emulator.py" 11117 "$WORK/melsec" >>"$WORK/melsec_emulator.log" 2>&1 &
    echo $! >"$WORK/melsec.pid"
}
mkdir -p "$WORK/melsec"; start_melsec
python3 "$ROOT/ci/chaos/melsec_chaos.py" proxy 11118 11117 "$DURATION" >>"$WORK/melsec_chaos.log" 2>&1 & PIDS+=($!)
python3 "$ROOT/ci/chaos/melsec_chaos.py" garbage 11119 "$DURATION" >>"$WORK/melsec_chaos.log" 2>&1 & PIDS+=($!)
(   # STOP/PAUSE/RUN, dropped connections, a hanging PLC, refused batches, random words, and now and then the PLC
    # goes away
    end=$((SECONDS + DURATION))
    while [ $SECONDS -lt "$end" ]; do
        sleep $((2 + RANDOM % 5))
        case $((RANDOM % 7)) in
        0) echo $((2 + RANDOM % 2)) >"$WORK/melsec/mode"; sleep 1; rm -f "$WORK/melsec/mode" ;;
        1) touch "$WORK/melsec/drop" ;;
        2) touch "$WORK/melsec/mute"; sleep $((1 + RANDOM % 3)); rm -f "$WORK/melsec/mute" ;;
        3) kill "$(cat "$WORK/melsec.pid")" 2>/dev/null || true; sleep $((RANDOM % 3)); start_melsec ;;
        4) touch "$WORK/melsec/refuse"; sleep 1; rm -f "$WORK/melsec/refuse" ;;
        *) echo "D100 $(head -c 8 /dev/urandom | od -An -tx1 | tr -d ' \n')" >"$WORK/melsec/poke" ;;
        esac
    done
) & PIDS+=($!)
# Keyence: a mutating proxy in front of the Keyence emulator (11127 -> 11126) and a garbage PLC (11128, TCP and UDP)
start_keyence() {
    python3 "$ROOT/server/connectors/keyence/tests/keyence_emulator.py" 11126 "$WORK/keyence" >>"$WORK/keyence_emulator.log" 2>&1 &
    echo $! >"$WORK/keyence.pid"
}
mkdir -p "$WORK/keyence"; start_keyence
python3 "$ROOT/ci/chaos/keyence_chaos.py" proxy 11127 11126 "$DURATION" >>"$WORK/keyence_chaos.log" 2>&1 & PIDS+=($!)
python3 "$ROOT/ci/chaos/keyence_chaos.py" garbage 11128 "$DURATION" >>"$WORK/keyence_chaos.log" 2>&1 & PIDS+=($!)
(   # PROGRAM, errors, dropped connections, a hanging PLC, refused batches, random words, and now and then the PLC
    # goes away
    end=$((SECONDS + DURATION))
    while [ $SECONDS -lt "$end" ]; do
        sleep $((2 + RANDOM % 5))
        case $((RANDOM % 9)) in
        0) echo 0 >"$WORK/keyence/mode"; sleep 1; rm -f "$WORK/keyence/mode" ;;
        1) touch "$WORK/keyence/drop" ;;
        2) touch "$WORK/keyence/mute"; sleep $((1 + RANDOM % 3)); rm -f "$WORK/keyence/mute" ;;
        3) kill "$(cat "$WORK/keyence.pid")" 2>/dev/null || true; sleep $((RANDOM % 3)); start_keyence ;;
        4) touch "$WORK/keyence/refuse"; sleep 1; rm -f "$WORK/keyence/refuse" ;;
        5) touch "$WORK/keyence/late"; sleep 1; rm -f "$WORK/keyence/late" ;;
        6) echo $((RANDOM % 200)) >"$WORK/keyence/error"; sleep 1; rm -f "$WORK/keyence/error" ;;
        *) echo "DM100 $((RANDOM * 2)) $((RANDOM * 2)) $((RANDOM * 2)) $((RANDOM * 2))" >"$WORK/keyence/poke" ;;
        esac
    done
) & PIDS+=($!)
# Panasonic: a mutating proxy in front of the Panasonic emulator (11130 -> 11129) and a garbage PLC (11131, TCP and UDP)
start_panasonic() {
    python3 "$ROOT/server/connectors/panasonic/tests/panasonic_emulator.py" 11129 "$WORK/panasonic" >>"$WORK/panasonic_emulator.log" 2>&1 &
    echo $! >"$WORK/panasonic.pid"
}
mkdir -p "$WORK/panasonic"; start_panasonic
python3 "$ROOT/ci/chaos/panasonic_chaos.py" proxy 11130 11129 "$DURATION" >>"$WORK/panasonic_chaos.log" 2>&1 & PIDS+=($!)
python3 "$ROOT/ci/chaos/panasonic_chaos.py" garbage 11131 "$DURATION" >>"$WORK/panasonic_chaos.log" 2>&1 & PIDS+=($!)
(   # PROG, errors, dropped connections, a hanging PLC, refused batches, random words, and now and then the PLC
    # goes away
    end=$((SECONDS + DURATION))
    while [ $SECONDS -lt "$end" ]; do
        sleep $((2 + RANDOM % 5))
        case $((RANDOM % 10)) in
        0) echo 0 >"$WORK/panasonic/mode"; sleep 1; rm -f "$WORK/panasonic/mode" ;;
        1) touch "$WORK/panasonic/drop" ;;
        2) touch "$WORK/panasonic/mute"; sleep $((1 + RANDOM % 3)); rm -f "$WORK/panasonic/mute" ;;
        3) kill "$(cat "$WORK/panasonic.pid")" 2>/dev/null || true; sleep $((RANDOM % 3)); start_panasonic ;;
        4) touch "$WORK/panasonic/refuse"; sleep 1; rm -f "$WORK/panasonic/refuse" ;;
        5) touch "$WORK/panasonic/late"; sleep 1; rm -f "$WORK/panasonic/late" ;;
        6) echo $((RANDOM % 200)) >"$WORK/panasonic/error"; sleep 1; rm -f "$WORK/panasonic/error" ;;
        7) touch "$WORK/panasonic/standard"; sleep 1; rm -f "$WORK/panasonic/standard" ;;
        *) echo "D100 $((RANDOM * 2)) $((RANDOM * 2)) $((RANDOM * 2)) $((RANDOM * 2))" >"$WORK/panasonic/poke" ;;
        esac
    done
) & PIDS+=($!)
# Saia: a mutating proxy in front of the PCD emulator (11133 -> 11132) and a garbage PLC (11134), UDP
start_saia() {
    python3 "$ROOT/server/connectors/saia/tests/saia_emulator.py" 11132 "$WORK/saia" >>"$WORK/saia_emulator.log" 2>&1 &
    echo $! >"$WORK/saia.pid"
}
mkdir -p "$WORK/saia"; start_saia
python3 "$ROOT/ci/chaos/saia_chaos.py" proxy 11133 11132 "$DURATION" >>"$WORK/saia_chaos.log" 2>&1 & PIDS+=($!)
python3 "$ROOT/ci/chaos/saia_chaos.py" garbage 11134 "$DURATION" >>"$WORK/saia_chaos.log" 2>&1 & PIDS+=($!)
(   # STOP, HALT, lost requests, a hanging PLC, refused batches, random registers, and now and then the PLC goes away
    end=$((SECONDS + DURATION))
    while [ $SECONDS -lt "$end" ]; do
        sleep $((2 + RANDOM % 5))
        case $((RANDOM % 10)) in
        0) echo S >"$WORK/saia/mode"; sleep 1; rm -f "$WORK/saia/mode" ;;
        1) echo H >"$WORK/saia/mode"; sleep 1; rm -f "$WORK/saia/mode" ;;
        2) touch "$WORK/saia/mute"; sleep $((1 + RANDOM % 3)); rm -f "$WORK/saia/mute" ;;
        3) kill "$(cat "$WORK/saia.pid")" 2>/dev/null || true; sleep $((RANDOM % 3)); start_saia ;;
        4) touch "$WORK/saia/refuse"; sleep 1; rm -f "$WORK/saia/refuse" ;;
        5) touch "$WORK/saia/late"; sleep 1; rm -f "$WORK/saia/late" ;;
        6) touch "$WORK/saia/lose"; sleep 1; rm -f "$WORK/saia/lose" ;;
        7) touch "$WORK/saia/protect" "$WORK/saia/nostation"; sleep 1; rm -f "$WORK/saia/protect" "$WORK/saia/nostation" ;;
        *) echo "R100 $((RANDOM * RANDOM * 2)) $((RANDOM * RANDOM * 2)) -$RANDOM" >"$WORK/saia/poke" ;;
        esac
    done
) & PIDS+=($!)
# Unitronics: a mutating proxy in front of the emulator (11136 -> 11135) and a garbage PLC (11137), TCP
start_unitronics() {
    python3 "$ROOT/server/connectors/unitronics/tests/unitronics_emulator.py" 11135 "$WORK/unitronics" >>"$WORK/unitronics_emulator.log" 2>&1 &
    echo $! >"$WORK/unitronics.pid"
}
mkdir -p "$WORK/unitronics"; start_unitronics
python3 "$ROOT/ci/chaos/unitronics_chaos.py" proxy 11136 11135 "$DURATION" >>"$WORK/unitronics_chaos.log" 2>&1 & PIDS+=($!)
python3 "$ROOT/ci/chaos/unitronics_chaos.py" garbage 11137 "$DURATION" >>"$WORK/unitronics_chaos.log" 2>&1 & PIDS+=($!)
(   # dropped connections, a hanging PLC, refused batches, late answers, random values, and now and then the PLC goes away
    end=$((SECONDS + DURATION))
    while [ $SECONDS -lt "$end" ]; do
        sleep $((2 + RANDOM % 5))
        case $((RANDOM % 8)) in
        0) touch "$WORK/unitronics/drop" ;;
        1) touch "$WORK/unitronics/mute"; sleep $((1 + RANDOM % 3)); rm -f "$WORK/unitronics/mute" ;;
        2) kill "$(cat "$WORK/unitronics.pid")" 2>/dev/null || true; sleep $((RANDOM % 3)); start_unitronics ;;
        3) touch "$WORK/unitronics/refuse"; sleep 1; rm -f "$WORK/unitronics/refuse" ;;
        4) touch "$WORK/unitronics/late"; sleep 1; rm -f "$WORK/unitronics/late" ;;
        5) touch "$WORK/unitronics/empty" "$WORK/unitronics/refuse"; sleep 1; rm -f "$WORK/unitronics/empty" "$WORK/unitronics/refuse" ;;
        *) echo "MI100 $RANDOM -$RANDOM $RANDOM" >"$WORK/unitronics/poke" ;;
        esac
    done
) & PIDS+=($!)
# BACnet: a mutating proxy in front of the BACnet emulator (11121 -> 11120) and a garbage device (11122), UDP
start_bacnet() {
    python3 "$ROOT/server/connectors/bacnet/tests/bacnet_emulator.py" 11120 "$WORK/bacnet" >>"$WORK/bacnet_emulator.log" 2>&1 &
    echo $! >"$WORK/bacnet.pid"
}
mkdir -p "$WORK/bacnet"; start_bacnet
python3 "$ROOT/ci/chaos/bacnet_chaos.py" proxy 11121 11120 "$DURATION" >>"$WORK/bacnet_chaos.log" 2>&1 & PIDS+=($!)
python3 "$ROOT/ci/chaos/bacnet_chaos.py" garbage 11122 "$DURATION" >>"$WORK/bacnet_chaos.log" 2>&1 & PIDS+=($!)
(   # system status and fault flags change, the device hangs, random present values, and now and then it goes away
    end=$((SECONDS + DURATION))
    while [ $SECONDS -lt "$end" ]; do
        sleep $((2 + RANDOM % 5))
        case $((RANDOM % 6)) in
        0) echo $((2 + RANDOM % 3)) >"$WORK/bacnet/status"; sleep 1; rm -f "$WORK/bacnet/status" ;;
        1) echo "analog-input:$((RANDOM % 4))" >"$WORK/bacnet/fault"; sleep 1; rm -f "$WORK/bacnet/fault" ;;
        2) touch "$WORK/bacnet/mute"; sleep $((1 + RANDOM % 3)); rm -f "$WORK/bacnet/mute" ;;
        3) kill "$(cat "$WORK/bacnet.pid")" 2>/dev/null || true; sleep $((RANDOM % 3)); start_bacnet ;;
        *) echo "ai:0 $((RANDOM % 1000 - 500)).$((RANDOM % 100))" >"$WORK/bacnet/poke" ;;
        esac
    done
) & PIDS+=($!)
# PCCC: a mutating proxy in front of the PCCC emulator (11124 -> 11123) and a garbage processor (11125)
start_pccc() {
    python3 "$ROOT/server/connectors/pccc/tests/pccc_emulator.py" 11123 "$WORK/pccc" >>"$WORK/pccc_emulator.log" 2>&1 &
    echo $! >"$WORK/pccc.pid"
}
mkdir -p "$WORK/pccc"; start_pccc
python3 "$ROOT/ci/chaos/pccc_chaos.py" proxy 11124 11123 "$DURATION" >>"$WORK/pccc_chaos.log" 2>&1 & PIDS+=($!)
python3 "$ROOT/ci/chaos/pccc_chaos.py" garbage 11125 "$DURATION" >>"$WORK/pccc_chaos.log" 2>&1 & PIDS+=($!)
(   # program mode, major faults, dropped connections, a hanging processor, random words, and now and then the
    # processor goes away
    end=$((SECONDS + DURATION))
    while [ $SECONDS -lt "$end" ]; do
        sleep $((2 + RANDOM % 5))
        case $((RANDOM % 7)) in
        0) echo program >"$WORK/pccc/mode"; sleep 1; rm -f "$WORK/pccc/mode" ;;
        1) touch "$WORK/pccc/fault"; sleep 1; rm -f "$WORK/pccc/fault" ;;
        2) touch "$WORK/pccc/drop" ;;
        3) touch "$WORK/pccc/mute"; sleep $((1 + RANDOM % 3)); rm -f "$WORK/pccc/mute" ;;
        4) kill "$(cat "$WORK/pccc.pid")" 2>/dev/null || true; sleep $((RANDOM % 3)); start_pccc ;;
        *) echo "N7:0 $((RANDOM % 65536 - 32768))" >"$WORK/pccc/poke" ;;
        esac
    done
) & PIDS+=($!)
(   # broker: garbage for a few seconds, every fifth round a kill and restart
    end=$((SECONDS + DURATION)); n=0
    while [ $SECONDS -lt "$end" ]; do
        python3 "$ROOT/ci/chaos/mqtt_garbage.py" 18830 4 "$WORK/edge-v1.json" >>"$WORK/mqtt_garbage.log" 2>&1 || true
        n=$((n + 1))
        if [ $((n % 5)) = 0 ]; then kill "$(cat "$WORK/mosq.pid")" 2>/dev/null || true; sleep $((RANDOM % 4)); start_broker; fi
        sleep 1
    done
) & PIDS+=($!)

rc=0
python3 "$ROOT/ci/chaos/http_ws_chaos.py" 127.0.0.1:18180 chaos-token "$SERVER" "$DURATION" || rc=1
wait "${PIDS[@]:1}" 2>/dev/null || true
kill -0 "$SERVER" 2>/dev/null || { echo "server exited"; rc=1; }
kill -TERM "$SERVER" 2>/dev/null || true   # (set -e: the server may be gone already)
wait "$SERVER" 2>/dev/null || true         # the leak check runs at exit
reports=$(grep -lE "ERROR: |runtime error" "$WORK"/asan* "$WORK"/ubsan* 2>/dev/null || true)
if [ -n "$reports" ]; then
    for f in $reports; do echo "--- $f"; head -60 "$f"; done
    rc=1
fi
if [ "$rc" != 0 ]; then echo "== server log (tail)"; tail -40 "$WORK/server.log"; else echo "chaos: server survived, sanitizers clean"; fi
exit "$rc"
