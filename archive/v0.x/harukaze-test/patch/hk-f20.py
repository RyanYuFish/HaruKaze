
#!/usr/bin/env python
# F20 = F19 + HaruKaze page re-skin: redirect the SystemUpgrade(QRect) ctor's own literal-pool words to cave strings.
import struct, hashlib
SRC = '/tmp/hk-f19.so'; DST = '/tmp/hk-f20.so'
b = bytearray(open(SRC, 'rb').read())
assert len(b) == 34693952, len(b)
cave = 0x21069c0
strings = {}
def put(key, s):
    global cave
    data = s.encode('utf-8') + b'\0'
    assert cave + len(data) <= 0x2106ad4, 'cave overflow'
    b[cave:cave+len(data)] = data
    strings[key] = (cave, s)
    cave = (cave + len(data) + 3) & ~3
EMPTY = 0x2106ad0   # last zero byte of the cave (string pool end)
assert b[EMPTY] == 0
put('title', 'HaruKaze')
put('hint', 'HaruKaze P1 \u00b7 \u300cBACK\u300d\u8fd4\u56de')
put('body', 'HaruKaze P1 \u5165\u53e3\u6d4b\u8bd5\nTab \u2192 \u72ec\u7acb\u754c\u9762\u5df2\u6253\u5f00\n\u300cBACK\u300d\u8fd4\u56de\u4eea\u8868\n')
# (lit addr, add site, expected old target, new target)
patches = [
    (0x14f6b4, 0x14f35c, 0x1946b4, strings['hint'][0]),
    (0x14f6c4, 0x14f448, 0x193e6b, strings['title'][0]),
    (0x14f6cc, 0x14f462, 0x1946db, EMPTY),
    (0x14f6dc, 0x14f5e4, 0x1946ef, strings['body'][0]),
]
for lit, add, old, new in patches:
    w = struct.unpack_from('<I', b, lit)[0]
    assert (w + add + 4) & 0xffffffff == old, (hex(lit), hex(w + add + 4))
    struct.pack_into('<I', b, lit, (new - (add + 4)) & 0xffffffff)
    assert (struct.unpack_from('<I', b, lit)[0] + add + 4) & 0xffffffff == new
open(DST, 'wb').write(b)
print('wrote', DST, len(b), hashlib.md5(bytes(b)).hexdigest())
for k, (a, s) in strings.items(): print('  %-6s @%#x %r' % (k, a, s))
