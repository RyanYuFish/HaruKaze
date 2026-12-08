#!/usr/bin/env python3
"""Port the HaruKaze F24 patch set onto the v25.7 libdashclustoractivity.so.

The F17..F24 chain was built against the 1.01.15 factory library. v25.7 is the same-size
library with in-place patches (power gauge, language, RCW, EC, RCC resources). This tool:
  1. computes the F24 delta against the 1.01.15 factory library,
  2. asserts every F24 byte window (+/-64 B guard) is untouched by v25.7,
  3. asserts the LOAD#1 extension cave (0x2105b1c..0x2106ad4) is zero in v25.7,
  4. copies the F24 delta onto v25.7 and writes a JSON report.
Usage: port-v258.py FACTORY_10115.so V257.so F24.so OUT.so [REPORT.json]
"""
import hashlib, json, sys

FAC, V257, F24, OUT = sys.argv[1:5]
REPORT = sys.argv[5] if len(sys.argv) > 5 else None
f = open(FAC, 'rb').read(); b = bytearray(open(V257, 'rb').read()); p = open(F24, 'rb').read()
SIZE = 34693952
assert len(f) == len(b) == len(p) == SIZE, (len(f), len(b), len(p))
sha = lambda x: hashlib.sha256(x).hexdigest()
assert sha(f) == sha(open(FAC, 'rb').read())

delta = [i for i in range(SIZE) if f[i] != p[i]]
v_changed = set(i for i in range(SIZE) if f[i] != b[i])
GUARD = 64
collisions = [i for i in delta if any((i + k) in v_changed for k in range(-GUARD, GUARD + 1))]
assert not collisions, 'F24 window collides with v25.7 change at %s' % [hex(i) for i in collisions[:8]]
CAVE = (0x2105b1c, 0x2106ad4)
assert not any(b[CAVE[0]:CAVE[1]]), 'v25.7 cave region is not free'
# LOAD#1 header bytes in v25.7 must still be factory values (F17 extends them)
assert b[0x64:0x6a] == f[0x64:0x6a], 'v25.7 program header differs from factory'

for i in delta:
    b[i] = p[i]
open(OUT, 'wb').write(b)

windows = []
s = q = None
for i in delta:
    if s is None or i > q + 16:
        if s is not None:
            windows.append([hex(s), q - s + 1])
        s = i
    q = i
windows.append([hex(s), q - s + 1])
rep = {
    'factory_sha256': sha(f), 'v257_sha256': sha(bytes(open(V257, 'rb').read())),
    'f24_sha256': sha(p), 'out_sha256': sha(bytes(b)),
    'f24_delta_bytes': len(delta), 'v257_changed_bytes': len(v_changed),
    'guard_bytes': GUARD, 'collisions': 0, 'cave_free': True, 'windows': windows,
}
print(json.dumps(rep, indent=1))
if REPORT:
    open(REPORT, 'w').write(json.dumps(rep, indent=1))
