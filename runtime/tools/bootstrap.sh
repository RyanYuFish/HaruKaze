#!/bin/sh
# HaruKaze first-boot bootstrap (busybox ash; started by spapp appinfo.rc LATERC service).
# Supports both compressed spapp payload (payload.tar.xz, used in OTA to fit spapp dlen)
# and direct files (libharukaze.so / bin/*, used in e2e dev disks).
R=/media/flash/userdata/harukaze
U=/media/flash/userdata
SRC=/application/harukaze
log() { echo "[HKBOOT] $*" > /dev/console; }
n=0
until [ -d "$U" ] && touch "$U/.hk_probe" 2>/dev/null; do
  n=$((n+1))
  if [ $n -gt 30 ]; then log "userdata not writable after 30s, giving up"; exit 1; fi
  sleep 1
done
rm -f "$U/.hk_probe"
mkdir -p "$R/apps" "$R/bin" "$R/tmp" "$R/inbox" "$R/run"

if [ -f "$SRC/payload.tar.xz" ]; then
  # Seed-once: never overwrite an existing userdata runtime so wirelessly
  # hot-updated runtimes (hk-install kind=runtime via 10088) survive OTA & reboots.
  if [ -f "$R/libharukaze.so" ] && [ -x "$R/bin/hkd" ] && [ -x "$R/bin/hk-install" ]; then
    log "runtime present in userdata (seed-once, skipping payload.tar.xz)"
  else
    want_sz=$(wc -c < "$SRC/payload.tar.xz")
    rm -rf "$R/tmp/unpack"
    mkdir -p "$R/tmp/unpack"
    if unxz -c "$SRC/payload.tar.xz" | tar -xf - -C "$R/tmp/unpack"; then
      if [ -f "$R/tmp/unpack/libharukaze.so" ]; then
        mv -f "$R/tmp/unpack/libharukaze.so" "$R/libharukaze.so.tmp" && mv -f "$R/libharukaze.so.tmp" "$R/libharukaze.so"
      fi
      for b in hk-install hkd hk-netcheck; do
        if [ -f "$R/tmp/unpack/$b" ]; then
          chmod 0755 "$R/tmp/unpack/$b"
          mv -f "$R/tmp/unpack/$b" "$R/bin/$b.tmp" && mv -f "$R/bin/$b.tmp" "$R/bin/$b"
        fi
      done
      rm -f "$R/runtime.version" /tmp/hk-reboot.flag
      echo "$want_sz" > "$R/.payload.sz.tmp" && mv -f "$R/.payload.sz.tmp" "$R/.payload.sz"
      log "unpacked payload ($want_sz bytes)"
    else
      log "payload unpack failed"
    fi
    rm -rf "$R/tmp/unpack"
  fi
fi

if [ -f "$SRC/libharukaze.so" ]; then
  # Seed-once: never overwrite an existing userdata runtime, so a hot-updated
  # runtime (hk-install kind=runtime) survives reboots exactly as on the car.
  if [ -f "$R/libharukaze.so" ]; then
    log "plugin present $R/libharukaze.so"
  else
    cp "$SRC/libharukaze.so" "$R/libharukaze.so.tmp" && mv -f "$R/libharukaze.so.tmp" "$R/libharukaze.so"
    log "plugin -> $R/libharukaze.so ($(wc -c < "$R/libharukaze.so") bytes)"
  fi
fi

for b in hk-install hkd hk-netcheck; do
  [ -f "$SRC/bin/$b" ] || continue
  if [ ! -f "$R/bin/$b" ]; then
    cp "$SRC/bin/$b" "$R/bin/$b.tmp" && chmod 0755 "$R/bin/$b.tmp" && mv -f "$R/bin/$b.tmp" "$R/bin/$b"
    log "bin -> $R/bin/$b"
  fi
done

# Start hkd before inbox staging so the active theme begins rendering immediately at boot.
ifconfig lo 127.0.0.1 up 2>/dev/null || true
if [ -x "$R/bin/hkd" ] && ! pidof hkd >/dev/null 2>&1; then
  "$R/bin/hkd" --port 10088 --root "$R" >/dev/null 2>&1 &
  log "hkd started early on dedicated port 10088 (HKTP/1, no SSH)"
fi

export LD_LIBRARY_PATH=/tmp/sp/usr/local/qt/lib:/tmp/sp/usr/local/lib:/usr/local/qt/lib:/usr/local/lib
for h in "$SRC"/inbox/*.hkp; do
  [ -f "$h" ] || continue
  base=$(basename "$h")
  if ! cmp -s "$h" "$R/inbox/$base"; then
    cp "$h" "$R/inbox/$base.tmp" && mv -f "$R/inbox/$base.tmp" "$R/inbox/$base"
    log "staged hkp -> $R/inbox/$base"
  fi
done

for h in "$SRC"/inbox/hk-probe-*.hkp; do
  [ -f "$h" ] || continue
  base=$(basename "$h")
  out=$("$R/bin/hk-install" "$h" 2>&1)
  log "install $base rc=$? $out"
done

if [ -x "$R/bin/hk-netcheck" ]; then
  net_out=$("$R/bin/hk-netcheck" "$R/bin/hkd" "$R/bin/hk-install" "$R/inbox/hk-sysinfo-1.0.0.hkp" 2>&1)
  echo "$net_out" > /dev/console
fi

rm -rf "$R/tmp"/* 2>/dev/null
if [ -f "$R/apps.json" ]; then
  echo "[HKBOOT] apps.json $(tr -d ' \n' < "$R/apps.json")" > /dev/console
  echo > /dev/console
fi
log "done"
exit 0
