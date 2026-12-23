#!/bin/bash
# Runs the repack's real installer (setup.exe) in the offline Wine sandbox, with only archive $1 (e.g. 03) real and the
# others replaced by symlinks to the tools archive, to obtain ground-truth output. Stops after $2 seconds or when the install dir
# exceeds $3 MB. Output lands in $ARCTHAW_WORK/inst-probe. Needs the sandbox GUI (X11/Wayland) for the installer window.
. "$(dirname "$0")/env.sh"
REAL=${1:-03}; MAXS=${2:-300}; MAXMB=${3:-4000}
STAGE=$ARCTHAW_WORK/stage; INST=$ARCTHAW_WORK/inst-probe; LOGS=$ARCTHAW_WORK/tmp/probe; U=$(ls "$ARCTHAW_PREFIX/drive_c/users" | grep -v -E "^(Public|root)$" | head -1)
TEMP=$ARCTHAW_PREFIX/drive_c/users/$U/Temp
rm -rf "$STAGE" "$INST" "$LOGS"; mkdir -p "$STAGE" "$INST" "$LOGS"
ln -s "$ARCTHAW_SRC/setup.exe" "$STAGE/setup.exe"
for n in 01 02 03 04 05 06; do
  real=$(arc_file "${n#0}") || exit 1; name=$(basename "$real")   # the installer looks for the archives under their original names
  if [ "$n" = "$REAL" ] || [ "$n" = 05 ] || [ "$n" = 06 ]; then ln -s "$real" "$STAGE/$name"; else ln -s "$(arc_file 6)" "$STAGE/$name"; fi
done
touch "$LOGS/start"
# Wine can't find the Inno tools in {tmp}; symlink the tools temp dir (holds ISDone.dll) into the setup.tmp dir (see docs).
( while flatpak ps 2>/dev/null | grep -q org.winehq.Wine || [ ! -e "$LOGS/seen" ]; do
    flatpak ps 2>/dev/null | grep -q org.winehq.Wine && touch "$LOGS/seen"
    for app in "$TEMP"/is-*.tmp; do [ -e "$app/setup.tmp" ] || continue
      for tools in "$TEMP"/is-*.tmp; do [ "$tools" != "$app" ] && [ -e "$tools/ISDone.dll" ] && [ "$tools" -nt "$LOGS/start" ] || continue
        for f in "$tools"/*; do b=$(basename "$f"); [ -e "$app/$b" ] || ln -s "$f" "$app/$b" 2>/dev/null; done; done; done
    sleep 0.3; done ) &
LW=$!
( start=$(date +%s); sleep 5
  while flatpak ps 2>/dev/null | grep -q org.winehq.Wine; do
    sz=$(du -sm "$INST" 2>/dev/null | cut -f1)
    echo "$(date +%T) install=${sz}MB" >> "$LOGS/watch.log"
    if [ "${sz:-0}" -gt "$MAXMB" ] || [ $(( $(date +%s) - start )) -gt "$MAXS" ]; then echo "limit reached -> kill" >> "$LOGS/watch.log"; flatpak kill org.winehq.Wine; break; fi
    sleep 5; done ) &
WD=$!
cd "$ARCTHAW_WORK"
flatpak run --user --nofilesystem=host --nofilesystem=home --unshare=network --unshare=ipc --nosocket=pulseaudio --nosocket=ssh-auth --nodevice=all \
  --filesystem="$STAGE:ro" --filesystem="$ARCTHAW_SRC:ro" --filesystem="$INST" --filesystem="$ARCTHAW_PREFIX:create" --filesystem="$LOGS" \
  --env=WINEPREFIX="$ARCTHAW_PREFIX" --env=WINEDEBUG=${WDBG:--all} --env=WINEDLLOVERRIDES="mscoree,mshtml=d" --command=wine org.winehq.Wine \
  "$STAGE/setup.exe" /SILENT /SUPPRESSMSGBOXES /DIR="Z:$INST" /LOG="Z:$LOGS/inno.log" > "$LOGS/wine.out" 2>&1
kill $LW $WD 2>/dev/null; echo "probe finished"; ls -l "$INST" "$INST"/* 2>/dev/null | head -20
