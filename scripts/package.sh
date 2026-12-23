#!/bin/bash
# Builds the release tarball: a statically linked binary, the setup scripts and the licence texts, plus a SHA-256 file.
# usage: scripts/package.sh [outdir]        (default: dist/)
# Needs the static libraries of glibc, libstdc++, zlib and libzstd; ARCTHAW_STATIC_LIBS may name a directory holding extra
# *.a files. libdeflate is compiled from the pinned upstream release, so every build uses the same one.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT=${1:-$ROOT/dist}; mkdir -p "$OUT"; OUT=$(cd "$OUT" && pwd)
VERSION=$(sed -n 's/^project(arcthaw VERSION \([0-9.]*\).*/\1/p' "$ROOT/CMakeLists.txt")
[ -n "$VERSION" ] || { echo "no version in CMakeLists.txt" >&2; exit 1; }
NAME=arcthaw-$VERSION-linux-x86_64
DEFLATE_VER=1.26
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT

find_static() {   # find_static libfoo.a: from ARCTHAW_STATIC_LIBS, else from the compiler's search path
  local p=${ARCTHAW_STATIC_LIBS:-/nonexistent}/$1
  [ -f "$p" ] || p=$(gcc -print-file-name="$1")
  [ -f "$p" ] && realpath "$p"
}
ZLIB=$(find_static libz.a) || { echo "static zlib (libz.a) not found" >&2; exit 1; }
ZSTD=$(find_static libzstd.a) || { echo "static libzstd (libzstd.a) not found" >&2; exit 1; }

curl -fsSL -o "$TMP/libdeflate.tar.gz" "https://github.com/ebiggers/libdeflate/archive/refs/tags/v$DEFLATE_VER.tar.gz"
echo "$(cat "$ROOT/scripts/libdeflate.sha256")  $TMP/libdeflate.tar.gz" | sha256sum -c - >/dev/null || { echo "libdeflate does not match the pinned SHA-256" >&2; exit 1; }
tar xzf "$TMP/libdeflate.tar.gz" -C "$TMP"
D=$TMP/libdeflate-$DEFLATE_VER
mkdir "$TMP/obj"
for c in "$D"/lib/*.c "$D"/lib/x86/*.c; do o=${c#"$D"/lib/}; gcc -O2 -std=c99 -I"$D" -c "$c" -o "$TMP/obj/${o//\//_}.o"; done
ar rcs "$TMP/libdeflate.a" "$TMP"/obj/*.o

cmake -S "$ROOT" -B "$TMP/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXE_LINKER_FLAGS=-static \
  -DZLIB_LIBRARY="$ZLIB" -DZSTD_LIB="$ZSTD" -DDEFLATE_LIB="$TMP/libdeflate.a" -DDEFLATE_INC="$D" >/dev/null
cmake --build "$TMP/build" --target arcthaw

S=$TMP/$NAME
mkdir -p "$S/scripts" "$S/tools" "$S/licenses" "$S/docs"
cp "$TMP/build/arcthaw" "$S/"; strip "$S/arcthaw"
cp "$ROOT"/scripts/{bootstrap.sh,env.sh} "$S/scripts/"
cp "$ROOT/tools/clsbridge.py" "$S/tools/"
cp "$ROOT"/{README.md,LICENSE,THIRD_PARTY.md} "$S/"
cp "$ROOT/docs/provenance.md" "$S/docs/"
cp "$ROOT/third_party/preflate/LICENSE" "$S/licenses/preflate"
cp "$ROOT/third_party/balrogg/src/opus/parse/COPYING" "$S/licenses/opus-parser"
cp "$D/COPYING" "$S/licenses/libdeflate"
# libstdc++ and libgcc: GPL-3.0 (LICENSE, above) with the runtime library exception
cp "$ROOT/third_party/gcc-runtime/COPYING.RUNTIME" "$S/licenses/gcc-runtime-exception"
for p in glibc libz1 libzstd1; do   # the distribution's licence texts for the other static libraries; none may be missing
  [ -d "/usr/share/licenses/$p" ] || { echo "licence texts of $p not found in /usr/share/licenses" >&2; exit 1; }
  cp -r "/usr/share/licenses/$p" "$S/licenses/"
done

if readelf -l "$S/arcthaw" | grep -q INTERP; then echo "the binary is not static" >&2; exit 1; fi
[ "$("$S/arcthaw" --version)" = "arcthaw $VERSION" ] || { echo "version check failed" >&2; exit 1; }
tar -C "$TMP" --owner=0 --group=0 --sort=name -czf "$OUT/$NAME.tar.gz" "$NAME"
(cd "$OUT" && sha256sum "$NAME.tar.gz" > "$NAME.tar.gz.sha256")
ls -l "$OUT/$NAME".tar.gz*
