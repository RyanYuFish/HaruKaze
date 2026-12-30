#!/bin/bash
# Materialize flattened Qt 5.3.2 headers for zig armhf cross-compilation.
# Persists under HaruKaze/runtime/build/qt5-sysroot so /tmp reboots do not wipe it.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
BUILD_DIR="$HERE/../../build"
SRC_DIR="$BUILD_DIR/qtbase-5.3.2"
INC_DIR="${1:-$BUILD_DIR/qt5-sysroot/include}"

if [ -f "$INC_DIR/QtWidgets/qwidget.h" ] && [ -f "$INC_DIR/QtCore/qfeatures.h" ]; then
  echo "Qt 5.3.2 headers already ready at $INC_DIR"
  exit 0
fi

mkdir -p "$BUILD_DIR"
if [ ! -d "$SRC_DIR/src/widgets" ]; then
  rm -rf "$SRC_DIR"
  GIT_HTTP_VERSION=HTTP/1.1 git clone --depth 1 --filter=blob:none --no-checkout \
    --branch v5.3.2 https://github.com/qt/qtbase.git "$SRC_DIR"
  (
    cd "$SRC_DIR"
    git sparse-checkout init --cone
    git sparse-checkout set src/corelib src/gui src/widgets
    git checkout
  )
fi

rm -rf "$INC_DIR/QtCore" "$INC_DIR/QtGui" "$INC_DIR/QtWidgets"
mkdir -p "$INC_DIR/QtCore" "$INC_DIR/QtGui" "$INC_DIR/QtWidgets"

find "$SRC_DIR/src/corelib" -type f -name '*.h' -exec cp {} "$INC_DIR/QtCore/" \;
find "$SRC_DIR/src/gui"     -type f -name '*.h' -exec cp {} "$INC_DIR/QtGui/" \;
find "$SRC_DIR/src/widgets" -type f -name '*.h' -exec cp {} "$INC_DIR/QtWidgets/" \;
cp "$SRC_DIR/src/corelib/global/qconfig-dist.h" "$INC_DIR/QtCore/qconfig.h"

python3 - "$SRC_DIR/src/corelib/global/qfeatures.txt" "$INC_DIR/QtCore/qfeatures.h" "$INC_DIR/QtCore/qtypetraits.h" <<'PY'
import re, sys

feat_txt, feat_h, traits_h = sys.argv[1], sys.argv[2], sys.argv[3]

# 1. Generate qfeatures.h (topologically sorted feature dependencies, matching qtbase.pro)
deps = {}
cur = None
for raw in open(feat_txt, encoding='utf-8'):
    line = raw.strip()
    if line.startswith('Feature:'):
        cur = line.split(':', 1)[1].strip()
        deps.setdefault(cur, [])
    elif line.startswith('Requires:') and cur:
        deps[cur] = line.split(':', 1)[1].split()

visited, order = set(), []
def visit(n):
    if n in visited:
        return
    visited.add(n)
    for d in deps.get(n, []):
        if d in deps:
            visit(d)
    order.append(n)

for k in sorted(deps):
    visit(k)

out = ["/* Generated from qfeatures.txt for Qt 5.3.2 */"]
for ft in order:
    ds = deps.get(ft, [])
    if ds:
        cond = " || ".join(f"defined(QT_NO_{d})" for d in ds)
        out.append(f"#if !defined(QT_NO_{ft}) && ({cond})")
        out.append(f"#  define QT_NO_{ft}")
        out.append("#endif")
open(feat_h, 'w', encoding='utf-8').write("\n".join(out) + "\n")

# 2. Modern Clang C++11 constexpr compatibility for Qt 5.3.2 qtypetraits.h
t = open(traits_h, encoding='utf-8').read()
t_new = t.replace(
    "struct is_unsigned\n    : integral_constant<bool, (T(0) < T(-1))> {};",
    "struct is_unsigned\n    : integral_constant<bool, __is_unsigned(T)> {};"
).replace(
    "struct is_signed\n    : not_< is_unsigned<T> > {};",
    "struct is_signed\n    : integral_constant<bool, __is_signed(T)> {};"
)
assert t_new != t, "qtypetraits.h pattern not matched"
open(traits_h, 'w', encoding='utf-8').write(t_new)
print(f"Generated {feat_h} ({len(order)} features) and patched {traits_h}")
PY

rm -rf "$SRC_DIR"
echo "Qt 5.3.2 headers ready at $INC_DIR"
