#!/bin/bash
# usage: run_awc_oracle.sh <cases dir> [name prefix ...]   Runs matching NAME.in through the original Windows decoder
# (Wine, sandboxed) and stores NAME.oracle / NAME.rc (124 = timed out). Needs ARCTHAW_SRC set (see env.sh).
. "$(dirname "$0")/env.sh"
if pgrep -f "bwrap.*wine" > /dev/null; then echo "another Wine job is running; this script's timeout cleanup kills every Wine process, so it refuses to start" >&2; exit 1; fi
SRC=$(readlink -f "$1"); shift; W=$ARCTHAW_VEC/awcoracle-run; mkdir -p "$W"
PFX=("$@"); [ ${#PFX[@]} -eq 0 ] && PFX=("")
for f in "$SRC"/*.in; do
  n=$(basename "$f" .in); ok=0
  for p in "${PFX[@]}"; do [[ "$n" == "$p"* ]] && ok=1; done
  [ $ok = 1 ] || continue
  cp "$f" "$W/$n.in"; mkdir -p "$W/scratch-$n"
  timeout 120 "$(dirname "$0")/run_wine_stdio.sh" "$ARCTHAW_CODECS" awc.exe "$W/$n.in" "$W/$n.oracle" -t2 -m1g --scratch="$W/scratch-$n" 2>/dev/null < /dev/null
  rc=$?; echo $rc > "$W/$n.rc"; rm -f "$W/$n.in"
  pgrep -f "bwrap.*wine" > /dev/null && flatpak kill org.winehq.Wine 2>/dev/null   # nothing else runs Wine (checked at start): clear leftovers of this case
  [ $rc = 124 ] && flatpak kill org.winehq.Wine 2>/dev/null
done
echo "oracle results in $W"
