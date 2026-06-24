#!/usr/bin/env sh
# Fetch OPC UA companion-specification nodesets into this directory.
#
# These large XML files are NOT vendored in git (see .gitignore) and are NOT
# fetched during the Docker build. Run this once at dev/deploy time, then mount
# the nodesets/ directory into the container (the compose files already do).
#
# The server's loader resolves <RequiredModel> dependencies and loads in the
# correct order, so you may list these in any order in your config's
# "nodeset_files". The real dependency chain here is:
#   DI            -> requires UA base
#   IA            -> requires UA base, DI
#   Machinery     -> requires UA base, DI, IA
#
# Override the source ref with UA_NODESET_REF (default: latest release branch).
set -eu

REF="${UA_NODESET_REF:-latest}"
BASE="https://raw.githubusercontent.com/OPCFoundation/UA-Nodeset/${REF}"
DIR="$(cd "$(dirname "$0")" && pwd)"

# path-in-repo  ->  local filename
fetch() {
    url="$BASE/$1"
    out="$DIR/$(basename "$1")"
    echo "fetching $out"
    curl -sSL --retry 3 -o "$out" "$url"
}

fetch "DI/Opc.Ua.Di.NodeSet2.xml"
fetch "IA/Opc.Ua.IA.NodeSet2.xml"
fetch "Machinery/Opc.Ua.Machinery.NodeSet2.xml"

echo "done. Reference these from config 'nodeset_files' as e.g."
echo "  /var/lib/opcua-ramp/nodesets/companion/Opc.Ua.Machinery.NodeSet2.xml"
