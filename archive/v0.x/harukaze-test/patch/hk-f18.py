import struct, hashlib
src = '/tmp/hk-f17.so'; dst = '/tmp/hk-f18.so'
d = bytearray(open(src,'rb').read())
def h16(v): return struct.pack('<H', v & 0xFFFF)
def h32(v): return struct.pack('<I', v & 0xFFFFFFFF)
def nop(): return b'\x00\xbf'

# 1. sctc truncation (lengths equal: 4 + 84 nops = 88 = 0x2106284-0x210622c)
seg = h16(0xB011) + h16(0xBD38) + nop() * ((0x2106284 - 0x2106230)//2)
assert len(seg) == 0x2106284 - 0x210622c
d[0x210622c:0x2106284] = seg

# 2. cave_uts
UTS = 0x2106700
code = bytearray(); reloc = []; labels = {}
def e2(hw): code.extend(h16(hw))
def e4(a,b): code.extend(h16(a)); code.extend(h16(b))
def mark(n): labels[n] = len(code)
def call7(va, op='blx'):
    reloc.append((len(code), 'pc_abs', va, op))
    e4(0xF8DF, 0x7000); e2(0x447F); e2(0x47B8)
def ref1(va):
    reloc.append((len(code), 'pc_abs', va, 'none'))
    e4(0xF8DF, 0x1000); e2(0x4479)
def br(op, name):
    reloc.append((len(code), 'label', name, op))
    e2(op)

e2(0x2905)
br(0xD100, 'Ltail')
e2(0xB5F0); e2(0xB085); e2(0x4604); e2(0x4615)
e4(0xF204, 0x60EC)
call7(0x97830)
e2(0x6A86)
e2(0x2D00)
br(0xD000, 'Lnor')
ref1(0x2106920)
br(0xE000, 'Lmkq')
mark('Lnor')
ref1(0x2106900)
mark('Lmkq')
e2(0x4668)
call7(0x94430)
e2(0xA801); e2(0x4669); e2(0x2200); e2(0x2300)
call7(0x96ca4)
e2(0x4630); e2(0xA901)
call7(0x9a590)
e2(0xA801)
call7(0x996d4)
e2(0x4668)
call7(0x99d0c)
e2(0xB005); e2(0xBD70)
mark('Ltail')
call7(0xaec51, 'bx')
code[-2:] = h16(0x4738)
while len(code) % 4: e2(0xBF00)
pool_map = []
for (pos, kind, payload, op) in reloc:
    if kind == 'pc_abs':
        add_pc = UTS + pos + 8
        pool_map.append((len(code), pos))
        code.extend(h32((payload - add_pc) & 0xFFFFFFFF))
    else:
        target = UTS + labels[payload]
        site = UTS + pos
        off = target - (site + 4)
        imm8 = off // 2
        hw = struct.unpack('<H', bytes(code[pos:pos+2]))[0] & 0xFF00
        code[pos:pos+2] = h16(hw | imm8)
for (poolpos, pos) in pool_map:
    pcval = (UTS + pos + 4) & ~3
    imm = (UTS + poolpos) - pcval
    w1 = struct.unpack('<H', bytes(code[pos+2:pos+4]))[0]
    code[pos+2:pos+4] = h16(((w1 >> 12) & 0xF) << 12 | imm)
blob = bytes(code)
assert len(blob) == 0x98
d[UTS:UTS+len(blob)] = blob
assert bytes(d[UTS:UTS+4]) == blob[:4]
print('cave_uts end', hex(UTS+len(blob)))

# 3. cave_hkLeft
HKL = 0x2106800
c2 = bytearray(); r2 = []
def g2(hw): c2.extend(h16(hw))
def gcall(va):
    r2.append((len(c2), va))
    c2.extend(struct.pack('<HHHH', 0xF8DF, 0x7000, 0x447F, 0x47B8))
g2(0xB510)
g2(0x2000)
gcall(0x970a4)
g2(0x4604)
g2(0x2100)
g2(0xF884); g2(0x1082)
g2(0x6800 | (0x22<<6) | (4<<3))
gcall(0x97284)
g2(0x4604)
gcall(0x92ffc)
g2(0x2000); g2(0xBD10)
while len(c2) % 4: g2(0xBF00)
pm2 = []
for (pos, va) in r2:
    add_pc = HKL + pos + 8
    pm2.append((len(c2), pos))
    c2.extend(h32((va - add_pc) & 0xFFFFFFFF))
for (poolpos, pos) in pm2:
    pcval = (HKL + pos + 4) & ~3
    imm = (HKL + poolpos) - pcval
    w1 = struct.unpack('<H', bytes(c2[pos+2:pos+4]))[0]
    c2[pos+2:pos+4] = h16(((w1 >> 12) & 0xF) << 12 | imm)
b2 = bytes(c2)
d[HKL:HKL+len(b2)] = b2
assert bytes(d[HKL:HKL+4]) == b2[:4]
print('cave_hkLeft end', hex(HKL+len(b2)))

# 4. uts head trampoline — 12B slice, 12B payload (pad pool word explicitly!)
tramp = h16(0xF8DF) + h16(0xC004) + h16(0x44FC) + h16(0x4760)
assert len(tramp) == 8
delta = ((UTS | 1) - (0xaec54 + 4)) & 0xFFFFFFFF
tramp += h32(delta)
assert len(tramp) == 12
d[0xaec50:0xaec5c] = tramp

# 5. vtable word (slice len 4 == payload len 4)
vw = h32((HKL | 1) - 0x14f6e1)
assert len(vw) == 4
d[0x210f45c:0x210f460] = vw

# 6. strings (0x20 each, equal lengths)
s1 = b':/AE4i/tabbar_ota_nor.png\x00'; s2 = b':/AE4i/tabbar_ota_sel.png\x00'
d[0x2106900:0x2106920] = s1 + b'\x00' * (0x20 - len(s1))
d[0x2106920:0x2106940] = s2 + b'\x00' * (0x20 - len(s2))

assert len(d) == len(open(src,'rb').read()), (len(d), len(open(src,'rb').read()))
out = bytes(d)
open(dst,'wb').write(out)
print('len ok', len(out))
print('sha256', hashlib.sha256(out).hexdigest()[:16])
