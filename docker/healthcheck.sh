#!/bin/sh
set -eu

PORT="${OPCUA_PORT:-4840}"

if /usr/local/bin/opcua-healthprobe --endpoint "opc.tcp://127.0.0.1:${PORT}" 2>/dev/null; then
    exit 0
fi

if command -v nc >/dev/null 2>&1; then
    nc -z localhost "$PORT" && exit 0
fi

exit 1
