#!/usr/bin/env python
"""verify-f20.py — static verifier for the HaruKaze entry-Tab patch (F20, 1.01.15).

usage: <python with capstone+pyelftools> verify-f20.py <patched.so> [factory.so]
Exit 0 only if every hook, pool, string and the factory-diff whitelist hold.
"""
import struct, sys, hashlib
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB

patched = sys.argv[1]
factory = sys.argv[2] if len(sys.argv) > 2 else None
d = open(patched, 'rb').read()
assert len(d) == 34693952, 'size %d' % len(d)
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
fails = []
def check(name, ok, detail=''):
    print('%-34s %s %s' % (name, 'OK ' if ok else 'FAIL', detail))
    if not ok: fails.append(name)
def w32(va): return struct.unpack_from('<I', d, va)[0]
def hw(va): return struct.unpack_from('<H', d, va)[0]

# 1) trampolines: ldr.w ip,[pc,#4]; add ip,pc; bx ip; delta32  ->  ip == cave|1
for site, tgt in ((0xaec50, 0x2106700), (0xb5f18, 0x2106000), (0xb916e, 0x2106200), (0x107c90, 0x2106300)):
    ins = list(md.disasm(d[site:site+8], site))
    txt = ' ; '.join(x.mnemonic + ' ' + x.op_str for x in ins)
    ip = (w32(site+8) + site + 8) & 0xffffffff
    check('tramp@%#x' % site, ip == (tgt | 1) and 'bx ip' in txt and 'add ip, pc' in txt, '%s -> %#x' % (txt, ip))

# 2) byte patches / phdr / vtable
check('keyClickDown limit 3->4', hw(0xba030) == 0x2b04, hex(hw(0xba030)))
check('SystemUpgrade::ReInit -> bx lr', hw(0x14fa04) == 0x4770, hex(hw(0x14fa04)))
check('phdr LOAD#0 filesz/memsz', w32(0x64) == 0x2106ad4 and w32(0x68) == 0x2106ad4, '%#x %#x' % (w32(0x64), w32(0x68)))
vt = (0x14f6e1 + w32(0x210f45c)) & 0xffffffff
check('vtable LeftOperator -> cave_hkLeft', vt == 0x2106801, hex(vt))

# 3) literal pools inside the caves (ldr.w rX,[pc,#imm]; add rX,pc) resolve to the intended targets
def pools(lo, hi):
    out = []
    ins = list(md.disasm(d[lo:hi], lo))
    for k in range(len(ins)-2):
        if ins[k].mnemonic == 'ldr.w' and ins[k+1].mnemonic == 'add' and ins[k+1].op_str.endswith(', pc'):
            reg = ins[k].op_str.split(',')[0]
            if ins[k+1].op_str.split(',')[0] != reg: continue
            imm = int(ins[k].op_str.split('#')[1].split(']')[0], 0)
            pa = ((ins[k].address+4) & ~3) + imm
            w = struct.unpack_from('<I', d, pa)[0]
            out.append((w + ins[k+1].address + 4) & 0xffffffff)
    return out
uts_want = [0x97830, 0x2106980, 0x2106940, 0x94430, 0x96ca4, 0x9a590, 0x996d4, 0x99d0c, 0xaec5d]
left_want = [0x970a4, 0x97284, 0x92ffc, 0x98e20]
check('cave_uts pools', pools(0x2106700, 0x210679c) == uts_want, [hex(x) for x in pools(0x2106700, 0x210679c)])
check('cave_hkLeft pools', pools(0x2106800, 0x210685c) == left_want, [hex(x) for x in pools(0x2106800, 0x210685c)])

# 4) strings (tab icons loaded from spapp files + page re-skin)
def cstr(va): return d[va:d.index(b'\0', va)].decode('utf-8')
check('icon nor path', cstr(0x2106940) == '/application/res/AE4i/tabbar_harukaze_nor.png', cstr(0x2106940))
check('icon sel path', cstr(0x2106980) == '/application/res/AE4i/tabbar_harukaze_sel.png', cstr(0x2106980))
check('page title', cstr(0x21069c0) == 'HaruKaze', cstr(0x21069c0))
check('page hint', cstr(0x21069cc) == 'HaruKaze P1 \u00b7 \u300cBACK\u300d\u8fd4\u56de', cstr(0x21069cc))
check('page body', cstr(0x21069ec).count('\n') == 3 and cstr(0x21069ec).startswith('HaruKaze P1'), repr(cstr(0x21069ec)))
# the SystemUpgrade(QRect) ctor's own literal-pool words now point at the cave strings
for lit, add, want in ((0x14f6b4, 0x14f35c, 0x21069cc), (0x14f6c4, 0x14f448, 0x21069c0), (0x14f6cc, 0x14f462, 0x2106ad0), (0x14f6dc, 0x14f5e4, 0x21069ec)):
    got = (w32(lit) + add + 4) & 0xffffffff
    check('ctor pool %#x' % lit, got == want, '-> %#x' % got)
check('cave tail zero', all(b == 0 for b in d[0x2106a40:0x2106ad4]))

# 5) factory diff whitelist: every changed byte must sit in an allowed window
ALLOWED = ((0x64, 0x6c), (0xaec50, 0xaec5c), (0xb5f18, 0xb5f24), (0xb916e, 0xb917a), (0xba030, 0xba032),
           (0x107c90, 0x107c9c), (0x14fa04, 0x14fa06), (0x14f6b4, 0x14f6e0), (0x2106000, 0x2106ad4), (0x210f45c, 0x210f460))
if factory:
    f = open(factory, 'rb').read()
    assert len(f) == len(d)
    changed = [i for i in range(len(d)) if d[i] != f[i]]
    outside = [i for i in changed if not any(a <= i < b for a, b in ALLOWED)]
    wins = []
    for i in changed:
        if wins and i - wins[-1][1] <= 16: wins[-1][1] = i
        else: wins.append([i, i])
    print('diff vs factory: %d bytes in %d windows: %s' % (len(changed), len(wins), ' '.join('%#x-%#x' % (a, b) for a, b in wins)))
    check('all changes inside allowed windows', not outside and len(changed) > 1000, 'outside=%d' % len(outside))
print('md5', hashlib.md5(d).hexdigest(), 'sha256', hashlib.sha256(d).hexdigest())
print('RESULT:', 'PASS' if not fails else 'FAIL ' + ','.join(fails))
sys.exit(1 if fails else 0)
