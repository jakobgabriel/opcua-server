#!/usr/bin/env bash
# Builds snap7 (classic S7 protocol, LGPL-3.0) as a shared library and installs libsnap7.so and snap7.h
# under PREFIX. The server loads it at run time (dlopen; OPCUA_SNAP7_LIB names another file), so it can be
# replaced as the LGPL requires.
#
# ci/snap7-bounds.patch is applied first: snap7 copies as many bytes as a PLC's reply claims (read, multi-read,
# SZL, block list) without checking them against the request or what arrived, so a misbehaving peer could
# write past the caller's buffer or snap7's own. The patch turns such replies into errCliInvalidPlcAnswer.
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
PATCH="$(cd "$(dirname "$0")" && pwd)/snap7-bounds.patch"
if git -C "$SRC" apply --check "$PATCH" 2>/dev/null; then
    git -C "$SRC" apply "$PATCH"
elif ! git -C "$SRC" apply --reverse --check "$PATCH" 2>/dev/null; then
    echo "ci/snap7-bounds.patch does not apply to $SRC" >&2
    exit 1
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
