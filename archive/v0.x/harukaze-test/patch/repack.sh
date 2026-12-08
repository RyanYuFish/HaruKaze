#!/bin/bash
# Rebuild the HaruKaze test disk from the gold 1.01.15 image (never modify the gold image itself).
# usage: repack.sh <out.spvd>   (basename must stay ae5i-1.01.15.spvd so the emulator profile resolves)
set -euo pipefail
PY=${PY:-/tmp/hkvenv/bin/python}
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../../.." && pwd)
OUT=${1:?out path}
$PY "$REPO/Gemini-Dummy/tools/repack_spapp.py" --base "$REPO/Gemini-Dummy/images/ae5i-1.01.15.spvd" --out "$OUT" \
  --replace lib/activity/default/libdashclustoractivity.so="$HERE/libdashclustoractivity-f20.so" \
  --replace res/AE4i/tabbar_harukaze_nor.png="$REPO/HaruKaze/art/tabbar_harukaze_nor.png" \
  --replace res/AE4i/tabbar_harukaze_sel.png="$REPO/HaruKaze/art/tabbar_harukaze_sel.png"
