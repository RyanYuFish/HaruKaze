#!/usr/bin/env python3
"""F21 = F20 + system() hook that starts /media/flash/userdata/harukaze/bin/hk-entry.

Uses only the already-imported system@GLIBC_2.4 PLT, so no dynamic metadata is
changed. Hook at 0x2106380 replaces 12 bytes; the cave replays those bytes and
tails back to 0x210638c.
"""
import struct, sys, hashlib
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB

SRC = sys.argv[1] if len(sys.argv) > 1 else '/tmp/hk-f20.so'
DST = sys.argv[2] if len(sys.argv) > 2 else '/tmp/hk-f21.so'
b = bytearray(open(SRC, 'rb').read())
assert len(b) == 34693952, len(b)

LIB_PATH = 0x2106654
SYM_NAME = 0x210668c
CMD = '/media/flash/userdata/harukaze/libharukaze.so'
for va, st in ((LIB_PATH, '/media/flash/userdata/harukaze/libharukaze.so'), (SYM_NAME, 'harukaze_create_widget')):
    d = st.encode() + b'\0'
    assert b[va:va+len(d)] == b'\0' * len(d)
    b[va:va+len(d)] = d

BASE = 0x2106420
P_DLOPEN = 0x92838
P_DLSYM = 0x96e80
HOOK = 0x2106380
RET = 0x210638c

code = bytearray()
pool = []
def h(hw): code.extend(struct.pack('<H', hw & 0xFFFF))
def ldr(reg, target, absolute=False):
    off = len(code)
    h(0xF8DF); h((reg << 12) | 0)
    pool.append([off, target, absolute])
def callplt(target):
    ldr(7, target); h(0x447F); h(0x47B8)

h(0xB4F0); h(0xB082)       # push {r4-r7}; sub sp,#8
h(0x4605)                 # mov r5,r0 parent
ldr(0, LIB_PATH, True); h(0x2201); callplt(P_DLOPEN)
h(0x2800); br0 = len(code); h(0xD000)
h(0x4604)                 # handle
h(0x4620); ldr(1, SYM_NAME, True); callplt(P_DLSYM)
h(0x2800); br1 = len(code); h(0xD000)
h(0x4606)                 # mov r6,r0 factory
h(0x4628)                 # mov r0,r5 parent
h(0x47B0)                 # blx r6
skip = len(code)
h(0xB002); h(0xBCF0)       # add sp,#8; pop {r4-r7}
h(0x2010); ldr(7, 0x972dc); h(0x447F); h(0x47B8); h(0x4605)
ldr(12, RET); h(0x44FC); h(0x4760)

while len(code) % 4: h(0x46C0)
pool_off = BASE + len(code)
for _, target, _abs in pool:
    code.extend(struct.pack('<I', target & 0xFFFFFFFF))
for i, (off, target, absolute) in enumerate(pool):
    word_va = pool_off + 4 * i
    imm = word_va - ((BASE + off + 4) & ~3)
    assert 0 <= imm <= 4095
    old = struct.unpack_from('<H', code, off + 2)[0]
    struct.pack_into('<H', code, off + 2, (old & 0xF000) | imm)
    if not absolute:
        struct.pack_into('<I', code, word_va - BASE, (target - (BASE + off + 8)) & 0xFFFFFFFF)

for br in (br0, br1):
    delta = skip - (br + 2)
    assert 0 <= delta <= 254 and delta % 2 == 0, delta
    struct.pack_into('<H', code, br, 0xD000 | ((delta >> 1) & 0xFF))
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
print('--- F21 cave ---')
for i in md.disasm(bytes(code), BASE):
    print(f'{i.address:#x}: {i.mnemonic} {i.op_str}')
assert len(code) <= 0x2106600 - BASE
b[BASE:BASE+len(code)] = code

site = HOOK
imm = (site + 8) - ((site + 4) & ~3)
tr = struct.pack('<HHH', 0xF8DF, 0xC000 | imm, 0x44FC) + struct.pack('<H', 0x4760)
tr += struct.pack('<I', (BASE | 1) - (site + 8))
assert len(tr) == 12
b[site:site+12] = tr

open(DST, 'wb').write(bytes(b))
print('wrote', DST, hashlib.md5(bytes(b)).hexdigest())
