#!/bin/sh
# Generates the hub's OPC UA client certificate on first start, then runs the hub.
set -eu

CONFIG="${OPCUA_CONFIG:-/etc/opcua-server/config.json}"
PKI="${HUB_PKI_DIR:-/var/lib/opcua-server/hub/pki}"
APP_URI="${HUB_APPLICATION_URI:-urn:opcua-server:hub}"

python -m opcua_hub.certs "$APP_URI" "$PKI"

if [ "$#" -eq 1 ] && [ "$1" = "opcua-hub" ]; then
    exec opcua-hub --config "$CONFIG"
fi
exec "$@"
