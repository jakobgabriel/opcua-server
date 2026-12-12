#!/bin/sh
set -eu

APP_URI="${1:-urn:opcua-server:server}"
APP_NAME="${2:-OPC UA Server}"
OUT_DIR="${3:-/var/lib/opcua-server/pki/own}"

mkdir -p "$OUT_DIR"

CONF="$(mktemp)"
cat > "$CONF" <<EOF
[req]
distinguished_name = req_dn
req_extensions = v3_req
prompt = no

[req_dn]
CN = ${APP_NAME}
O  = opcua-server

[v3_req]
basicConstraints = CA:FALSE
keyUsage = digitalSignature, nonRepudiation, keyEncipherment, dataEncipherment, keyCertSign
extendedKeyUsage = serverAuth, clientAuth
subjectAltName = @alt_names

[alt_names]
URI.1 = ${APP_URI}
DNS.1 = localhost
DNS.2 = $(hostname 2>/dev/null || echo opcua-server)
IP.1  = 127.0.0.1
EOF

openssl req -x509 -newkey rsa:2048 -nodes \
    -keyout "$OUT_DIR/server.key.pem" \
    -out "$OUT_DIR/server.pem" \
    -days 3650 \
    -config "$CONF" \
    -extensions v3_req >/dev/null 2>&1

openssl x509 -in "$OUT_DIR/server.pem" -outform DER -out "$OUT_DIR/server.der"
openssl rsa -in "$OUT_DIR/server.key.pem" -outform DER -out "$OUT_DIR/server.key.der" >/dev/null 2>&1

rm -f "$CONF"
chmod 600 "$OUT_DIR/server.key.pem" "$OUT_DIR/server.key.der"
echo "generate-cert: wrote $OUT_DIR/server.der and server.key.der (SAN URI=$APP_URI)" >&2
