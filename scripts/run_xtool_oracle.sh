#!/bin/bash
# usage: run_xtool_oracle.sh <cases dir>   Runs every NAME.in through the original Windows decoder (Wine, sandboxed)
# and stores NAME.oracle (stdout) and NAME.rc (exit status; 124 = timed out). Needs ARCTHAW_SRC set (see env.sh).
. "$(dirname "$0")/env.sh"
if pgrep -f "bwrap.*wine" > /dev/null; then echo "another Wine job is running; this script's timeout cleanup kills every Wine process, so it refuses to start" >&2; exit 1; fi
SRC=$(readlink -f "$1"); W=$ARCTHAW_VEC/xtoracle-run; mkdir -p "$W"
for f in "$SRC"/*.in; do
  n=$(basename "$f" .in)
  cp "$f" "$W/$n.in"
  timeout 180 "$(dirname "$0")/run_wine_stdio.sh" "$ARCTHAW_CODECS/xt3a" xtool.exe "$W/$n.in" "$W/$n.oracle" decode -t100p -dm50p - - 2>/dev/null < /dev/null
  echo $? > "$W/$n.rc"
  rm -f "$W/$n.in"
  pgrep -f "bwrap.*wine" > /dev/null && flatpak kill org.winehq.Wine 2>/dev/null   # nothing else runs Wine (checked at start): clear leftovers of this case
done
echo "oracle results in $W"
