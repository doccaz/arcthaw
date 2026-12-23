#!/bin/bash
# usage: run_wine_stdio.sh <exe dir> <exe name> <infile> <outfile> [args...]   (stdin<-infile, stdout->outfile)
. "$(dirname "$0")/env.sh"
DIR=$1; EXE=$2; IN=$3; OUT=$4; shift 4
cd "$DIR"
arcthaw_wine --filesystem="$DIR:ro" --filesystem="$ARCTHAW_VEC" -- "Z:$DIR/$EXE" "$@" < "$IN" > "$OUT"
