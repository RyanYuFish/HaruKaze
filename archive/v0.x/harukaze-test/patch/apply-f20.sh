#!/bin/bash
# Rebuild libdashclustoractivity-f20.so from the authoritative F17 base by replaying the builder chain.
# Needs a python with capstone + pyelftools (e.g. /tmp/hkvenv/bin/python).  Paths inside the builders are absolute (/tmp).
set -euo pipefail
PY=${PY:-/tmp/hkvenv/bin/python}
HERE=$(cd "$(dirname "$0")" && pwd)
cp "$HERE/libdashclustoractivity-f17.so" /tmp/hk-f17.so
cp "$HERE/hk-f18.py" "$HERE/hk-f19.py" "$HERE/hk-f20.py" /tmp/
$PY /tmp/hk-f18.py >/dev/null
$PY /tmp/hk-f19.py >/dev/null
$PY /tmp/hk-f20.py >/dev/null
cp /tmp/hk-f20.so "$HERE/libdashclustoractivity-f20.so"
echo "f17 $(md5 -q /tmp/hk-f17.so)"
echo "f18 $(md5 -q /tmp/hk-f18.so)  (expect cdd78a0814bd362859dd70b140d9ceb4)"
echo "f19 $(md5 -q /tmp/hk-f19.so)  (expect aa39ef99f4ce0722d4b871ad63cb0627)"
echo "f20 $(md5 -q /tmp/hk-f20.so)  (expect 0a194bd019c7c2e26978d9a332f18751)"
$PY "$HERE/verify-f20.py" /tmp/hk-f20.so "$HERE/../../hk-re/10115/spapp/lib/activity/default/libdashclustoractivity.so"
