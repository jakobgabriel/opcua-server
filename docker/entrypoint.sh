#!/bin/sh
set -eu

CONFIG="${OPCUA_CONFIG:-/etc/opcua-server/config.json}"
export OPCUA_CONFIG="$CONFIG"
PKI_OWN="/var/lib/opcua-server/pki/own"

# A fresh volume (Kubernetes PVC, Docker volume) starts empty: create the PKI layout.
for d in own trusted issuer crl; do
    mkdir -p "/var/lib/opcua-server/pki/$d" 2>/dev/null || true
done

if [ ! -f "$CONFIG" ]; then
    echo "entrypoint: config $CONFIG not found, falling back to /etc/opcua-server/config.json" >&2
    CONFIG="/etc/opcua-server/config.json"
    export OPCUA_CONFIG="$CONFIG"
fi

if command -v jq >/dev/null 2>&1; then
    NEEDS_CERT=$(jq -r '
        (.security.policies // ["None"])
        | map(select(. != "None"))
        | length > 0
    ' "$CONFIG" 2>/dev/null || echo "false")
    HAS_CERT_FILE=$(jq -r '.security.cert_file // ""' "$CONFIG" 2>/dev/null || echo "")

    if [ "$NEEDS_CERT" = "true" ] && [ -z "$HAS_CERT_FILE" ]; then
        if [ ! -s "$PKI_OWN/server.der" ] || [ ! -s "$PKI_OWN/server.key.der" ]; then
            echo "entrypoint: secure policy enabled without cert; auto-generating self-signed certificate" >&2
            APP_URI=$(jq -r '.endpoint.app_uri // "urn:opcua-server:server"' "$CONFIG")
            APP_NAME=$(jq -r '.endpoint.app_name // "OPC UA Server"' "$CONFIG")
            mkdir -p "$PKI_OWN"
            /usr/local/bin/generate-cert.sh "$APP_URI" "$APP_NAME" "$PKI_OWN"
        fi
        TMP_CFG=$(mktemp)
        jq --arg cert "$PKI_OWN/server.der" --arg key "$PKI_OWN/server.key.der" \
           '.security.cert_file = $cert | .security.key_file = $key' \
           "$CONFIG" > "$TMP_CFG"
        export OPCUA_CONFIG="$TMP_CFG"
    fi
fi

echo "entrypoint: starting $* (OPCUA_CONFIG=$OPCUA_CONFIG)" >&2
exec "$@"
