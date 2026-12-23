#!/bin/bash
# Stage vectors (Wine as oracle) into $ARCTHAW_VEC. usage: make_vectors.sh [02|03 ...]  (default: 02 03)
. "$(dirname "$0")/env.sh"; T=$ARCTHAW_ROOT/scripts; C=$ARCTHAW_VEC; mkdir -p "$C"
run() { echo "### $*"; "$@" < /dev/null 2>&1 | grep -a -E "done:|ERROR|failed|helper|EOF|rc=" | cut -c1-220; }
for n in "${@:-02 03}"; do for n in $n; do
  python3 -I "$T/cutseg.py" "$(arc_file "$n")" "$C/arc${n}_seg1.bin" 2 | tail -1
  run $T/run_cls.sh cls-magic2 d 0 "$C/arc${n}_seg1.bin" "$C/arc${n}_magic2_out.bin"
  run $T/run_cls.sh cls-srep d 1 "$C/arc${n}_magic2_out.bin" "$C/arc${n}_srep_out.bin"
  case $n in 02) EXE=ttpf; ;; 03) EXE=awc; ;; esac
  echo "### $EXE"; ( time $T/run_wine_stdio.sh "$ARCTHAW_CODECS" $EXE.exe "$C/arc${n}_srep_out.bin" "$C/arc${n}_${EXE}_out.bin" -t100p -m4g; echo "rc=$?" ) 2>&1 | grep -a -E "rc=|real"
done; done
ls -l "$C"/*_out.bin; (cd "$C" && sha256sum *.bin > manifest.sha256)
