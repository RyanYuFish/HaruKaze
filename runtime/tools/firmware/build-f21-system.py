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

PATH = 0x2106654
CMD = '/media/flash/userdata/harukaze/bin/hk-entry'
d = CMD.encode() + b'\0'
assert b[PATH:PATH+len(d)] == b'\0' * len(d)
b[PATH:PATH+len(d)] = d

BASE = 0x2106420
P_SYSTEM = 0x95a48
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
ldr(0, PATH, True); callplt(P_SYSTEM)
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
