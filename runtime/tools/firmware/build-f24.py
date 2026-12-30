#!/usr/bin/env python3
"""F24 = F23 + Long-SET (RightLongOperator) + hierarchical BACK / Long-BACK thunks.

Extends F23 (which redirected Up +0xc8, Down +0xcc, Right +0xd4 and placed hk_resolve @0x21064a0)
with three additional vtable thunks on SystemUpgrade (vptr 0x211f38c):
  - LeftOperator      +0xd0 (VA 0x211f45c / file 0x210f45c, st_value 0x14f6e1):
      calls harukaze_key_back(page); returns 1 if consumed in-page (closing management modal or
      stepping from App List back to Category Rail), else tail-jumps to cave_hkLeft (0x2106800)
      to exit HaruKaze back to the instrument cluster.
  - LeftLongOperator  +0xe8 (VA 0x211f474 / file 0x210f474, st_value 0x109ab9):
      calls harukaze_key_back_long(page, ms); if <=0, tail-jumps to cave_hkLeft (0x2106800) so
      holding BACK (>=600 ms) from any nested layer exits directly to the instrument cluster.
  - RightLongOperator +0xec (VA 0x211f478 / file 0x210f478, st_value 0x109ab9):
      calls harukaze_key_enter_long(page, ms); returns 1 when handled (opens App Management),
      else tail-jumps to factory OperatorWidget::RightLongOperator (0x109ab9, bx lr).

Usage: build-f24.py [f23.so] [f24.so]
"""
import hashlib, os, struct, sys
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..', '..'))
SRC = sys.argv[1] if len(sys.argv) > 1 else ROOT + '/dist/harukaze-e2e/libdashclustoractivity-f23.so'
DST = sys.argv[2] if len(sys.argv) > 2 else ROOT + '/dist/harukaze-e2e/libdashclustoractivity-f24.so'

b = bytearray(open(SRC, 'rb').read())
assert len(b) == 34693952, len(b)

HELPER_VA = 0x21064A0       # F23 hk_resolve(r1=sym_name) -> r0=fn_ptr or 0 (Thumb)
CAVE_HKLEFT = 0x2106800     # F20 cave_hkLeft -> exit Menu to DashTheme01
assert bytes(b[HELPER_VA:HELPER_VA + 2]) == b'\x30\xb5', 'missing F23 hk_resolve'
assert bytes(b[CAVE_HKLEFT:CAVE_HKLEFT + 2]) == b'\xf0\xb5', 'missing F20 cave_hkLeft'

CODE_BASE = 0x21060E0       # 288 B free cave (0x21060e0..0x2106200)
CODE_LIMIT = 0x2106200
SYM_BASE = 0x210679C        # 100 B free gap (0x210679c..0x2106800)
SYM_LIMIT = 0x2106800

SLOT_LEFT = 0x211F45C
SLOT_LEFT_LONG = 0x211F474
SLOT_RIGHT_LONG = 0x211F478

ST_LEFT = 0x14F6E1
ST_LEFT_LONG = 0x109AB9
ST_RIGHT_LONG = 0x109AB9

SYMS = [
    b'harukaze_key_back\0',
    b'harukaze_key_back_long\0',
    b'harukaze_key_enter_long\0',
]
SYM_OFFS = []
_cur = SYM_BASE
for s in SYMS:
    SYM_OFFS.append(_cur)
    _cur += len(s)
assert _cur <= SYM_LIMIT, hex(_cur)


def build_cave(base, emit):
    code = bytearray()
    pools = []
    def h(hw): code.extend(struct.pack('<H', hw & 0xFFFF))
    def h2(w1, w2): h(w1); h(w2)
    def pos(): return len(code)
    def poke(off, hw): struct.pack_into('<H', code, off, hw & 0xFFFF)
    def align4():
        while len(code) % 4:
            h(0xBF00)
    def ldr_pc(reg):
        off = len(code)
        h2(0xF8DF, (reg << 12))
        return off
    def ref(reg, target):
        off = ldr_pc(reg)
        h(0x4478 | reg)
        pools.append((off, (target - (base + off + 8)) & 0xFFFFFFFF))
    def call(target):
        ref(7, target)
        h(0x47B8)
    def bcc(cond):
        off = len(code)
        h(0xD000 | (cond << 8))
        return off
    def fix_branch(site, target):
        d = (target - (site + 4)) // 2
        assert -128 <= d <= 127 and (target - (site + 4)) % 2 == 0, d
        old = struct.unpack_from('<H', code, site)[0]
        struct.pack_into('<H', code, site, (old & 0xFF00) | (d & 0xFF))
    def tail(target):
        align4()
        off = len(code)
        h2(0xF8DF, 0xC004)           # ldr.w ip,[pc,#4]
        h(0x44FC)                    # add ip,pc
        h(0x4760)                    # bx ip
        h(0xBF00); h(0xBF00)
        struct.pack_into('<I', code, off + 8, ((target | 1) - (base + off + 8)) & 0xFFFFFFFF)
    emit(h, h2, align4, ref, call, bcc, fix_branch, tail, pos, poke)
    align4()
    pool_off = len(code)
    for off, word in pools:
        code.extend(struct.pack('<I', word))
    for i, (off, word) in enumerate(pools):
        va = base + pool_off + 4 * i
        imm = va - ((base + off + 4) & ~3)
        assert 0 <= imm <= 4095, imm
        old = struct.unpack_from('<H', code, off + 2)[0]
        struct.pack_into('<H', code, off + 2, (old & 0xF000) | imm)
    return code


def emit_thunk(sym_off, fallback_target):
    """Preserves r0 (page), r1 (arg1: op or ms), r2 (arg2: op for LongOperator), and 8-byte SP alignment."""
    def emit(h, h2, align4, ref, call, bcc, fix_branch, tail, pos, poke):
        h(0xB5F0)                       # push {r4-r7,lr}  (5 words = 20 B)
        h(0xB083)                       # sub sp,#0xc      (+12 B => 32 B frame, 8-byte aligned)
        h2(0xF8CD, 0x2000)              # str.w r2,[sp,#0] (preserve r2 across helper/export)
        h(0x4606)                       # mov r6,r0        (page)
        h(0x460D)                       # mov r5,r1        (arg1)
        ref(1, sym_off)                 # r1 = symbol name
        call(HELPER_VA | 1)             # hk_resolve(sym) -> r0 = export or 0
        h(0x4604)                       # mov r4,r0
        h(0x2C00)                       # cmp r4,#0
        beq = bcc(0)                    # beq Lfallback
        h(0x4630)                       # mov r0,r6        (page)
        h(0x4629)                       # mov r1,r5        (arg1: ms or op)
        h(0x47A0)                       # blx r4 -> export(page, arg1) -> int handled
        h(0x2801)                       # cmp r0,#1
        blt = bcc(11)                   # blt Lfallback
        h(0x2001)                       # movs r0,#1
        b_done = pos(); h(0xE000)       # b Ldone
        # Lfallback
        fix_branch(beq, pos())
        fix_branch(blt, pos())
        h(0x4630)                       # mov r0,r6
        h(0x4629)                       # mov r1,r5
        h2(0xF8DD, 0x2000)              # ldr.w r2,[sp,#0]
        h(0xB003)                       # add sp,#0xc
        h(0xBCF0)                       # pop {r4-r7}
        h(0xBC08)                       # pop {r3}
        h(0x469E)                       # mov lr,r3
        tail(fallback_target)
        # Ldone
        d = (pos() - (b_done + 4)) // 2
        assert 0 <= d <= 2047, d
        poke(b_done, 0xE000 | d)
        h(0xB003)                       # add sp,#0xc
        h(0xBDF0)                       # pop {r4-r7,pc}
    return emit


cave = bytearray()
thunk_va = {}
specs = [
    ('left',       SYM_OFFS[0], CAVE_HKLEFT,   SLOT_LEFT,       ST_LEFT,       0x1FB7120),
    ('left_long',  SYM_OFFS[1], CAVE_HKLEFT,   SLOT_LEFT_LONG,  ST_LEFT_LONG,  0x0),
    ('right_long', SYM_OFFS[2], ST_RIGHT_LONG, SLOT_RIGHT_LONG, ST_RIGHT_LONG, 0x0),
]

for name, sym_off, fallback, _, _, _ in specs:
    while len(cave) % 4:
        cave.extend(b'\x00\xbf')
    va = CODE_BASE + len(cave)
    thunk_va[name] = va
    cave.extend(build_cave(va, emit_thunk(sym_off, fallback)))

assert CODE_BASE + len(cave) <= CODE_LIMIT, f'cave overflow: {CODE_BASE + len(cave):#x} > {CODE_LIMIT:#x}'
assert b[CODE_BASE:CODE_BASE + len(cave)] == b'\0' * len(cave), 'code cave area not free'

for off, s in zip(SYM_OFFS, SYMS):
    assert b[off:off + len(s)] == b'\0' * len(s), f'string area not free at {off:#x}'
    b[off:off + len(s)] = s

b[CODE_BASE:CODE_BASE + len(cave)] = cave

for name, _, _, slot, st, expected_old in specs:
    off = slot - 0x10000
    old = struct.unpack_from('<I', b, off)[0]
    assert old == expected_old, (name, hex(old), hex(expected_old))
    word = ((thunk_va[name] | 1) - st) & 0xFFFFFFFF
    struct.pack_into('<I', b, off, word)

open(DST, 'wb').write(bytes(b))
print('cave %#x-%#x (%d / %d B); syms %s' % (
    CODE_BASE, CODE_BASE + len(cave), len(cave), CODE_LIMIT - CODE_BASE, [hex(x) for x in SYM_OFFS]))
for name, _, fallback, slot, st, _ in specs:
    w = struct.unpack_from('<I', b, slot - 0x10000)[0]
    print('slot %-10s %#x word=%#x -> runtime thunk %#x (fallback %#x)' % (
        name, slot, w, (w + st) & 0xFFFFFFFF, fallback))
print('wrote %s md5 %s sha256 %s' % (
    DST, hashlib.md5(bytes(b)).hexdigest(), hashlib.sha256(bytes(b)).hexdigest()))

md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
for name in ('left', 'left_long', 'right_long'):
    print('--- thunk %s @ %#x ---' % (name, thunk_va[name]))
    for ins in md.disasm(bytes(b[thunk_va[name]:thunk_va[name] + 0x60]), thunk_va[name]):
        print('  %#x: %-10s %s' % (ins.address, ins.mnemonic, ins.op_str))
        if ins.mnemonic == 'pop' and 'pc' in ins.op_str:
            break
