#!/usr/bin/env bash
# Builds snap7 (classic S7 protocol, LGPL-3.0) as a shared library and installs libsnap7.so and snap7.h
# under PREFIX, for the tests only: the e2e suite runs a snap7 server as an independent S7 PLC
# (OPCUA_SNAP7_LIB names the library). The server has its own S7comm client and does not use snap7,
# and no image that is shipped contains it.
#
#   ci/build-snap7.sh [PREFIX]          (default /opt/snap7; SNAP7_SRC=<checkout> skips the download)
set -euo pipefail
PREFIX="${1:-/opt/snap7}"
REPO="${SNAP7_REPO:-https://github.com/davenardella/snap7}"
COMMIT="${SNAP7_COMMIT:-30f37da3114024a71ba93f7fd855c680b97a406f}" # 1.4.3, 2025-07-14
SRC="${SNAP7_SRC:-}"
if [ -z "$SRC" ]; then
    SRC="$(mktemp -d)/snap7"
    git init -q "$SRC"
    git -C "$SRC" fetch -q --depth 1 "$REPO" "$COMMIT"
    git -C "$SRC" checkout -q FETCH_HEAD
fi
OBJ="$(mktemp -d)"
CXX="${CXX:-g++}"
for f in "$SRC"/src/sys/*.cpp "$SRC"/src/core/*.cpp "$SRC"/src/lib/*.cpp; do
    "$CXX" -O2 -fPIC -w -I"$SRC/src/sys" -I"$SRC/src/core" -I"$SRC/src/lib" -c "$f" -o "$OBJ/$(basename "$f" .cpp).o"
done
mkdir -p "$PREFIX/lib" "$PREFIX/include" "$PREFIX/share/licenses/snap7"
"$CXX" -shared -fPIC -Wl,-soname,libsnap7.so.1 -o "$PREFIX/lib/libsnap7.so.1" "$OBJ"/*.o -lpthread
ln -sf libsnap7.so.1 "$PREFIX/lib/libsnap7.so"
cp "$SRC/release/wrappers/c-cpp/snap7.h" "$PREFIX/include/"
cp "$SRC/lgpl-3.0.txt" "$SRC/gpl.txt" "$PREFIX/share/licenses/snap7/"
rm -rf "$OBJ"
echo "snap7 installed in $PREFIX"
