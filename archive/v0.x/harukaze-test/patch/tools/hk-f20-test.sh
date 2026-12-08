#!/bin/bash
# HaruKaze entry-Tab regression (F20): boot -> D,D,S (open page) -> B (back) -> S (re-open) -> B (back).
# usage: hk-f20-test.sh [disk.spvd] [frame-prefix]
#   disk   : default /tmp/hk/ae5i-1.01.15.spvd ; the basename MUST stay ae5i-1.01.15.spvd (emulator profile)
#   prefix : frame captures <prefix>-{boot,open1,back1,open2,back2}.ppm, default /tmp/f20
# Kills any running qemu-system-arm; port 9123 must be free.
# Serial log /tmp/ui-serial.log, live composited frame /tmp/ui-frame.ppm.
DISK=${1:-/tmp/hk/ae5i-1.01.15.spvd}
PFX=${2:-/tmp/f20}
PY=${PY:-python3}
HERE=$(cd "$(dirname "$0")" && pwd)
[ -f "$DISK" ] || { echo "disk not found: $DISK" >&2; exit 1; }
cd "$HERE/../../../../Gemini-Dummy" || exit 1
pkill -9 -f qemu-system-arm; sleep 1
rm -f /tmp/ui-serial.log /tmp/ui-frame.ppm
T0=$(date +%s)
(SP_VDISK=$DISK nohup bash run_ui.sh > /tmp/qemu-hk-test.log 2>&1 &)
w() { E=$(( $(date +%s) - T0 )); [ "$1" -gt "$E" ] && sleep $(( $1 - E )); }
cap() { sleep 0.5; cp /tmp/ui-frame.ppm "$PFX-$1.ppm" && echo "frame $1 -> $PFX-$1.ppm (t=$(( $(date +%s) - T0 ))s)"; }
# the guest swallows keys for ~20 s after boot, so the first key goes out at 23 s
w 21; cap boot
w 23; $PY "$HERE/hk-seq.py" D,D,S | tail -1
w 33; cap open1
$PY "$HERE/hk-seq.py" B | tail -1
w 41; cap back1
$PY "$HERE/hk-seq.py" S | tail -1
w 49; cap open2
$PY "$HERE/hk-seq.py" B | tail -1
w 57; cap back2
echo "serial markers (guest time):"
grep -a 'keyClickDown start\|clickEnter\|drawSettingbar\|drawZeehobar\|SetCurrentWidget\|slots_theme_chage\|changeTheme= DashTheme' /tmp/ui-serial.log \
  | sed -E 's/^\[ *([0-9.]+)\].*\[Launcher\]: /\1 /' | cut -c1-110
echo "signal_segv=$(grep -a -c 'enter signal_segv' /tmp/ui-serial.log) menu_destory=$(grep -a -c 'Menu Destory' /tmp/ui-serial.log)"
echo "QEMU left running on $DISK; stop with: pkill -9 -f qemu-system-arm"
