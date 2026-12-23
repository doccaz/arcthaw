# Sourced by the other scripts. Override via environment.
ARCTHAW_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
: "${ARCTHAW_WORK:=$ARCTHAW_ROOT/work}"          # gitignored: tools, codecs, wine prefix, vectors
: "${ARCTHAW_SRC:?set ARCTHAW_SRC to the directory holding setup.exe and the archives (<name>-01.bin ... -06.bin)}"
ARCTHAW_TOOLS=$ARCTHAW_WORK/tools      # installer files (CLS helpers, CLS.ini, rz, ...)
ARCTHAW_CODECS=$ARCTHAW_WORK/codecs    # tools extracted from the archive that carries them (rpf/ttpf/awc/xt3/xt3a)
ARCTHAW_VEC=$ARCTHAW_WORK/vec          # test vectors
ARCTHAW_WINPY=$ARCTHAW_WORK/winpy
ARCTHAW_PREFIX=$ARCTHAW_WORK/wine/prefix
ARCTHAW_BIN=$ARCTHAW_WORK/bin
ARCTHAW_TMP=$ARCTHAW_WORK/tmp
# The program: build/arcthaw in a source checkout, ./arcthaw in a release tarball.
if [ -z "${ARCTHAW_EXE:-}" ]; then ARCTHAW_EXE=$ARCTHAW_ROOT/build/arcthaw; [ -x "$ARCTHAW_ROOT/arcthaw" ] && ARCTHAW_EXE=$ARCTHAW_ROOT/arcthaw; fi
export ARCTHAW_EXE ARCTHAW_ROOT ARCTHAW_WORK ARCTHAW_SRC ARCTHAW_TOOLS ARCTHAW_CODECS ARCTHAW_VEC ARCTHAW_WINPY ARCTHAW_PREFIX ARCTHAW_BIN ARCTHAW_TMP
# Sandboxed Wine (no network, no host/home access except the listed dirs). Usage: arcthaw_wine <extra --filesystem args...> -- <wine args...>
arcthaw_wine() {
  local fs=() ; while [ "$1" != "--" ]; do fs+=("$1"); shift; done; shift
  mkdir -p "$ARCTHAW_PREFIX"
  flatpak run --user --nofilesystem=host --nofilesystem=home --unshare=network --unshare=ipc \
    --nosocket=pulseaudio --nosocket=ssh-auth --nodevice=all "${fs[@]}" \
    --filesystem="$ARCTHAW_PREFIX:create" --env=WINEPREFIX="$ARCTHAW_PREFIX" --env=WINEDEBUG="${WDBG:--all}" \
    --env=WINEDLLOVERRIDES="mscoree,mshtml=d" --command=wine org.winehq.Wine "$@"
}

# Path of the Nth archive (1-based) in $ARCTHAW_SRC: the file whose name ends in 0N.bin or 0N.arc (for example name-03.bin).
arc_file() {
  local f
  for f in "$ARCTHAW_SRC"/*0"$1".bin "$ARCTHAW_SRC"/*0"$1".arc; do [ -f "$f" ] && { printf '%s\n' "$f"; return 0; }; done
  echo "no archive number $1 in $ARCTHAW_SRC" >&2; return 1
}
# The archive that carries the helper tools (it lists xt3/xtool.ini); ARCTHAW_TOOLS_ARCHIVE overrides the search.
arc_tools() {
  local f
  [ -n "${ARCTHAW_TOOLS_ARCHIVE:-}" ] && { printf '%s\n' "$ARCTHAW_TOOLS_ARCHIVE"; return 0; }
  for f in "$ARCTHAW_SRC"/*.bin "$ARCTHAW_SRC"/*.arc; do
    [ -f "$f" ] && "$ARCTHAW_EXE" list "$f" 2>/dev/null | grep -q ' xt3/xtool.ini$' && { printf '%s\n' "$f"; return 0; }
  done
  echo "no archive with the helper tools (xt3/xtool.ini) in $ARCTHAW_SRC" >&2; return 1
}
