#!/bin/sh
# Generates the hub's OPC UA client certificate on first start, then runs the hub.
set -eu

CONFIG="${OPCUA_CONFIG:-/etc/opcua-ramp/config.json}"
PKI="${HUB_PKI_DIR:-/var/lib/opcua-ramp/hub/pki}"
APP_URI="${HUB_APPLICATION_URI:-urn:opcua-ramp:hub}"

python -m opcua_ramp_hub.certs "$APP_URI" "$PKI"

if [ "$#" -eq 1 ] && [ "$1" = "opcua-ramp-hub" ]; then
    exec opcua-ramp-hub --config "$CONFIG"
fi
exec "$@"
