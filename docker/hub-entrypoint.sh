#!/bin/sh
# Generates the hub's OPC UA client certificate on first start, then runs the hub.
set -eu

CONFIG="${OPCUA_CONFIG:-/etc/opcua-ramp/config.json}"
PKI="${HUB_PKI_DIR:-/var/lib/opcua-ramp/hub/pki}"
APP_URI="${HUB_APPLICATION_URI:-urn:opcua-ramp:hub}"

if [ ! -s "$PKI/server.der" ] || [ ! -s "$PKI/server.key.pem" ]; then
    echo "hub-entrypoint: generating OPC UA client certificate in $PKI" >&2
    /usr/local/bin/generate-cert.sh "$APP_URI" "opcua-ramp hub" "$PKI"
fi

if [ "$#" -eq 1 ] && [ "$1" = "opcua-ramp-hub" ]; then
    exec opcua-ramp-hub --config "$CONFIG"
fi
exec "$@"
