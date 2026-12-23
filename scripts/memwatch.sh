#!/bin/bash
# usage: memwatch.sh <GB limit> <seconds>   kills the Wine flatpak (only) if wine-related RSS exceeds the limit or time runs out.
LIM=$(( $1 * 1024 * 1024 )); END=$(( $(date +%s) + $2 )); seen=0
while true; do
  RSS=$(ps -eo rss,args | grep -E "wineserver|\.exe|winpy" | grep -v grep | grep -v "bash -c" | awk '{s+=$1} END{print s+0}')
  N=$(ps -eo args | grep -E "wineserver|winpy|Z:[/\\\\]" | grep -v grep | grep -v "bash -c" | wc -l)
  [ "$N" -gt 0 ] && seen=1
  [ "$seen" = 1 ] && [ "$N" = 0 ] && exit 0
  if [ "$RSS" -gt "$LIM" ] || [ "$(date +%s)" -gt "$END" ]; then echo "memwatch: killing (rss_kb=$RSS)" >&2; flatpak kill org.winehq.Wine; exit 1; fi
  sleep 1
done
