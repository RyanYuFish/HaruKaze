#!/bin/bash
# Build HaruKaze v0.10.0+ unified out-of-process armhf artifacts (zero public/personal fork).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../../.." && pwd)
QTINC=${QTINC:-$HERE/../../build/qt5-sysroot/include}
if [ ! -f "$QTINC/QtWidgets/qwidget.h" ]; then
  bash "$HERE/setup-qt5-headers.sh" "$QTINC"
fi
QTLIB=${QTLIB:-$ROOT/virtual/spsdk-root/qt/lib}
SPLIB=${SPLIB:-$ROOT/virtual/spsdk-root/lib}
OUT=${OUT:-$ROOT/HaruKaze/dist/koharu-e2e}
ZIG=${ZIG:-zig}
TARGET=arm-linux-gnueabihf.2.30
OPT=${OPT:--Os}
EXTRA_CFLAGS=${EXTRA_CFLAGS:-}
COMMON="-target $TARGET -mcpu=cortex_a7 -std=gnu++11 -DQT_POINTER_SIZE=4 -DQT_ARCH_ARM -DQT_NO_WHEELEVENT -DQT_NO_CONTEXTMENU -DQT_COORD_TYPE=float $OPT $EXTRA_CFLAGS -ffunction-sections -fdata-sections"
incs=(-I"$HERE/../../include" -I"$QTINC" -I"$QTINC/QtCore" -I"$QTINC/QtGui" -I"$QTINC/QtWidgets" -I/opt/homebrew/opt/zlib/include)
mkdir -p "$OUT"

echo "[1/7] libharukaze.so (ultra-thin zero-blocking Launcher bridge + HkHomeOverlayWidget)"
$ZIG c++ $COMMON -fPIC -shared -DQT_WIDGETS_LIB -DQT_GUI_LIB -DQT_CORE_LIB \
  "${incs[@]}" "$HERE/../../src/hk_bridge.cpp" \
  -L"$QTLIB" -L"$SPLIB" -lQt5Widgets -lQt5Gui -lQt5Core -lpthread -ldl -lm -Wl,--gc-sections,--strip-all -o "$OUT/libharukaze.so"

echo "[2/7] hk-entry"
$ZIG c++ $COMMON -fPIC -DQT_WIDGETS_LIB -DQT_GUI_LIB -DQT_CORE_LIB "${incs[@]}" \
  "$HERE/../../src/hk_entry.cpp" "$HERE/../../src/hk_bridge.cpp" \
  -L"$QTLIB" -L"$SPLIB" -lQt5Widgets -lQt5Gui -lQt5Core -lpthread -ldl -lm -Wl,--gc-sections,--strip-all -o "$OUT/hk-entry"

echo "[3/7] hk-install (multi-call installer + theme validator + out-of-process hk-shell host)"
$ZIG c++ $COMMON -DQT_GUI_LIB -DQT_CORE_LIB "${incs[@]}" \
  "$HERE/../../src/hk_install.cpp" "$HERE/../../src/hk_shell.cpp" "$HERE/../../src/hk_theme_engine.cpp" \
  -L"$QTLIB" -L"$SPLIB" -lQt5Widgets -lQt5Gui -lQt5Core -lz -ldl -lm -Wl,--gc-sections,--strip-all -o "$OUT/hk-install"

HK_VER=$(sed -n 's/.*kRuntimeVersion[[:space:]]*=[[:space:]]*"\([^"]*\)".*/\1/p' "$HERE/../../src/hk_shell.cpp" | head -n 1)
if [ -z "$HK_VER" ]; then
  echo "E_VERSION: kRuntimeVersion not found in hk_shell.cpp" >&2
  exit 1
fi
echo "[4/7] hkd (zero-Qt multi-call: port 10088 daemon + --theme + --anim-apply, unified runtime v$HK_VER)"
$ZIG cc -target $TARGET -mcpu=cortex_a7 -std=gnu11 $OPT -DHK_RUNTIME_VERSION="\"$HK_VER\"" $EXTRA_CFLAGS \
  -ffunction-sections -fdata-sections -I"$HERE/../../include" -c "$HERE/../../src/hkd.c" -o "$OUT/.hkd.o"
$ZIG c++ -target $TARGET -mcpu=cortex_a7 -std=gnu++11 -fno-exceptions -fno-rtti $OPT $EXTRA_CFLAGS \
  -ffunction-sections -fdata-sections -I"$HERE/../../include" -c "$HERE/../../src/hk_theme_engine.cpp" -o "$OUT/.hk_theme.o"
$ZIG c++ -target $TARGET -mcpu=cortex_a7 -std=gnu++11 -fno-exceptions -fno-rtti $OPT $EXTRA_CFLAGS \
  -ffunction-sections -fdata-sections -I"$HERE/../../include" -c "$HERE/../../src/hk_anim_apply.cpp" -o "$OUT/.hk_anim.o"
$ZIG c++ -target $TARGET -mcpu=cortex_a7 -fno-exceptions -fno-rtti $OPT \
  "$OUT/.hkd.o" "$OUT/.hk_theme.o" "$OUT/.hk_anim.o" \
  -ldl -lm -Wl,--gc-sections,--strip-all -o "$OUT/hkd"
rm -f "$OUT/.hkd.o" "$OUT/.hk_theme.o" "$OUT/.hk_anim.o"

echo "[5/7] hk-netcheck (ARMv7 HKTP/1 self-test)"
$ZIG cc -target $TARGET -mcpu=cortex_a7 -std=gnu11 $OPT -ffunction-sections -fdata-sections -I"$HERE/../../include" -Wl,--gc-sections,--strip-all \
  "$HERE/../../src/hk_netcheck.c" -o "$OUT/hk-netcheck"

echo "[6/7] hk-probe"
$ZIG cc -target $TARGET -mcpu=cortex_a7 $OPT -Wl,--strip-all \
  "$HERE/../../src/hk_probe.c" -o "$OUT/hk-probe"

echo "[7/7] hk-sysinfo"
$ZIG cc -target $TARGET -mcpu=cortex_a7 $OPT -Wl,--strip-all \
  "$HERE/../../src/hk_sysinfo.c" -o "$OUT/hk-sysinfo"

(cd "$OUT" && COPYFILE_DISABLE=1 tar -cf - libharukaze.so hk-install hkd | xz -9e > payload.tar.xz)
echo "artifacts in $OUT"
file "$OUT/libharukaze.so" "$OUT/hk-install" "$OUT/hkd" "$OUT/hk-netcheck" "$OUT/hk-probe" "$OUT/hk-sysinfo"
ls -lh "$OUT/libharukaze.so" "$OUT/hk-install" "$OUT/hkd" "$OUT/payload.tar.xz"
