#!/bin/bash
# Builds everything under $ARCTHAW_WORK from the original setup.exe + the archive that carries the helper tools. Idempotent per step.
# Default steps (what arcthaw needs now that most codecs are native): `inno` (the installer's tools: razor and the helpers),
# `prefix` (the private Wine prefix) and `codecs` (the codec executables from the tools archive; only razor still runs under Wine).
# Needs: innoextract, flatpak (org.winehq.Wine//stable-23.08), g++, cmake, python3.
# Optional steps for the Windows fallbacks (ARCTHAW_SREP_WINE / ARCTHAW_MAGIC2_WINE ...) and the cross-check tool: set
# BOOTSTRAP_FALLBACKS=1 to also build `unarc` (needs git) and fetch the Windows Python host `winpy` (needs curl, unzip).
set -euo pipefail
. "$(dirname "$0")/env.sh"
mkdir -p "$ARCTHAW_WORK" "$ARCTHAW_BIN" "$ARCTHAW_TMP" "$ARCTHAW_VEC" "$ARCTHAW_TOOLS" "$ARCTHAW_CODECS" "$ARCTHAW_WORK/app"

step_unarc() {   # native unarc with the repack's CRC polynomial (lists/extracts non-CLS archives)
  [ -x "$ARCTHAW_BIN/unarc-ref" ] && return
  rm -rf "$ARCTHAW_TMP/xredor"; mkdir -p "$ARCTHAW_TMP/xredor"; git -C "$ARCTHAW_TMP/xredor" init -q   # pinned to the commit that was reviewed
  git -C "$ARCTHAW_TMP/xredor" fetch -q --depth 1 https://github.com/xredor/unarc.git adc333d6cdd76d72da254cc80d766fbbcc683c95 && git -C "$ARCTHAW_TMP/xredor" checkout -q FETCH_HEAD
  cd "$ARCTHAW_TMP/xredor"
  grep -q 0xEDB88320L Environment.cpp; sed -i 's/0xEDB88320L/0x0895171BL/' Environment.cpp
  cat > "$ARCTHAW_TMP/prelude.h" <<'P'
#include <stdio.h>
static inline char* my_gets(char* s){ return fgets(s,4096,stdin); }
#define gets my_gets
P
  make -j"$(nproc)" CXX="g++ -g -fpermissive -w -include $ARCTHAW_TMP/prelude.h -include stdint.h -include string.h -include stdlib.h -include limits.h" UNIX_LINK_FLAGS="-lstdc++ -lrt -lpthread" >/dev/null 2>&1
  cp unarc "$ARCTHAW_BIN/unarc-ref"
}
step_inno() {    # CLS helpers, razor, unarc.dll, ini files from the installer (hosts.exe/host.cmd are NOT copied)
  [ -f "$ARCTHAW_TOOLS/unarc.dll" ] && return
  innoextract -q -d "$ARCTHAW_TMP/inno" "$ARCTHAW_SRC/setup.exe" >/dev/null
  for f in arc.ini CLS.ini unarc.dll CLS-srep.dll cls-srep_x64.exe cls-srep_x86.exe cls-magic2.dll cls-magic2_x64.exe cls-magic2_x86.exe \
           cls-lollypop.dll cls-lollypop_x64.exe razor.dll rz.exe rz-1.03.7-stdio.exe facompress.dll; do cp "$ARCTHAW_TMP/inno/tmp/$f" "$ARCTHAW_TOOLS/"; done
  # {app} = scratch dir for helpers; must be a Windows-style path
  APPW='Z:'$(echo "$ARCTHAW_WORK/app" | sed 's#/#\\#g')
  sed -i "s#{app}#$(echo "$APPW" | sed 's#\\#\\\\#g')#g" "$ARCTHAW_TOOLS/CLS.ini"
  # magic2: cap memory at 1 GiB (output is identical; default 75% of RAM per instance)
  python3 -I - "$ARCTHAW_TOOLS/CLS.ini" <<'PY'
import re,sys
p=sys.argv[1]; s=open(p,newline="").read()
s=re.sub(r"(\[magic2\][^\[]*?MaxMemoryUsage=)[^\r\n]*", r"\g<1>1024m", s, count=1, flags=re.S)
open(p,"w",newline="").write(s)
PY
  sed -i "s#{app}#$(echo "$APPW" | sed 's#\\#\\\\#g')#g" "$ARCTHAW_TOOLS/arc.ini"
}
step_winpy() {   # python.org embeddable Python (win32) used to drive helpers under Wine
  [ -f "$ARCTHAW_WINPY/python.exe" ] && return
  mkdir -p "$ARCTHAW_WINPY"; curl -fsSL -o "$ARCTHAW_TMP/winpy.zip" https://www.python.org/ftp/python/3.12.8/python-3.12.8-embed-win32.zip
  echo "c9500db942a6d4f08248d2c47cb2800dc3737963f2ee8a4db340ae998346a380  $ARCTHAW_TMP/winpy.zip" | sha256sum -c - >/dev/null || { echo "winpy.zip does not match the pinned SHA-256" >&2; exit 1; }
  unzip -q -o "$ARCTHAW_TMP/winpy.zip" -d "$ARCTHAW_WINPY"
}
step_prefix() {   # the private Wine prefix that arcthaw copies per job (needed by the stages that still run Windows tools)
  [ -f "$ARCTHAW_PREFIX/system.reg" ] && [ -f "$ARCTHAW_PREFIX/userdef.reg" ] && return
  timeout 600 bash -c '. "$0"; arcthaw_wine -- wineboot --init' "$(dirname "$0")/env.sh" >/dev/null 2>&1 || true
  for i in $(seq 1 120); do [ -f "$ARCTHAW_PREFIX/system.reg" ] && [ -f "$ARCTHAW_PREFIX/userdef.reg" ] && [ -f "$ARCTHAW_PREFIX/user.reg" ] && break; sleep 1; done   # wineboot returns before it has finished
  sleep 5
  [ -f "$ARCTHAW_PREFIX/system.reg" ] || { echo "could not create the Wine prefix (is flatpak org.winehq.Wine installed?)" >&2; exit 1; }
}
step_codecs() {  # tools archive (rzs+delta+dispack070) -> rpf/ttpf/awc/xtool; rz runs under Wine, delta and dispack070 are native
  [ -f "$ARCTHAW_CODECS/rpf.exe" ] && return
  [ -x "$ARCTHAW_ROOT/build/arcthaw" ] || { cmake -S "$ARCTHAW_ROOT" -B "$ARCTHAW_ROOT/build" -G Ninja >/dev/null && cmake --build "$ARCTHAW_ROOT/build" --target arcthaw; }
  mkdir -p "$ARCTHAW_CODECS"
  local tools_arc; tools_arc=$(arc_tools) || exit 1
  ARCTHAW_ROOT="$ARCTHAW_ROOT" ARCTHAW_WORK="$ARCTHAW_WORK" "$ARCTHAW_ROOT/build/arcthaw" decode "$tools_arc" "$ARCTHAW_CODECS" 2>&1 | tail -3
}
steps="inno prefix codecs"; [ -n "${BOOTSTRAP_FALLBACKS:-}" ] && steps="unarc inno winpy prefix codecs"
for s in $steps; do echo "== $s"; step_$s; done
echo "bootstrap done"; ls "$ARCTHAW_CODECS"
