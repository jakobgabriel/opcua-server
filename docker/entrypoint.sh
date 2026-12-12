#!/bin/sh
# The server does the rest itself: config layering (OPCUA_CONFIG, OPCUA_CONFIG_DIR,
# OPCUA__* variables, --set), certificate generation (security.auto_cert) and validation.
set -eu

# A fresh volume (Kubernetes PVC, Docker volume) starts empty: create the PKI layout.
for d in own trusted issuer crl; do
    mkdir -p "/var/lib/opcua-server/pki/$d" 2>/dev/null || true
done

# `docker run IMAGE --set endpoint.port=4841` passes options to the server.
case "${1:-}" in
    -*) set -- /usr/local/bin/opcua-server "$@" ;;
esac

exec "$@"
