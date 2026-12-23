#!/bin/bash
# usage: run_cls.sh <helper e.g. cls-srep|cls-magic2> <d|c> <idx> <infile> <outfile>
# infile/outfile must be under $ARCTHAW_VEC. Run with stdin from /dev/null and stdout piped (| cat): Python-under-Wine dies on file-redirected stdout.
. "$(dirname "$0")/env.sh"
NAME=$1; MODE=$2; IDX=$3; IN=$4; OUT=$5
cd "$ARCTHAW_TOOLS"
exec_wine() { arcthaw_wine --filesystem="$ARCTHAW_TOOLS" --filesystem="$ARCTHAW_WINPY:ro" --filesystem="$ARCTHAW_ROOT/tools:ro" --filesystem="$ARCTHAW_VEC" -- \
  "$ARCTHAW_WINPY/python.exe" -I "$ARCTHAW_ROOT/tools/clsbridge.py" "Z:$ARCTHAW_TOOLS" "$NAME" "$MODE" "$IDX" "Z:$IN" "Z:$OUT"; }
exec_wine
