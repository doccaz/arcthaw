#!/bin/bash
# Compares `arcthaw list` against the reference unarc-ref (built by bootstrap.sh) for every archive: size, CRC, name.
. "$(dirname "$0")/env.sh"; rc=0
for n in 1 2 3 4 5 6; do
  a=$(arc_file "$n") || { rc=1; continue; }
  ref=$("$ARCTHAW_BIN/unarc-ref" v --noarcext "$a" 2>&1 | awk '$3!~/D/ && $1~/^20/ {print $4, tolower($6), $7}' | sort)
  mine=$("$ARCTHAW_ROOT/build/arcthaw" list "$a" | awk '/^ *[0-9]+ [0-9a-f]{8}  b/ && $1>0 {print $1,$2,$4}' | sort)
  if [ "$ref" == "$mine" ]; then echo "archive $n OK ($(echo "$ref" | wc -l) files)"; else echo "archive $n MISMATCH"; rc=1; fi
done; exit $rc
