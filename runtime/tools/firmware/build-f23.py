#!/usr/bin/env python3
"""F23 = F22 + Tier-2 key routing (redirect the SystemUpgrade vtable operator slots to the plugin).

Design (research 117): Menu::slot_keyUp/Do/En/Re forward U/D/S/B to the *current page* through
vtable slots +0xc8/+0xcc/+0xd4/+0xd0. SystemUpgrade (the HaruKaze view's host page) inherits
the OTA operators (scroll / "请回到P档后升级!" popup / ConnectOTA). F23 patches the three slots
that matter (Up, Down, Right) with ABS32 words so that at runtime the slot holds a cave thunk:

  slot word = (thunk | 1) - st_value(factory operator)      [runtime: B + word + st_value]

Each thunk resolves QLibrary::resolve through the GOT anchor (PC-relative, no dlopen import),
builds the path QString on the stack, calls resolve(path, symbol) and calls the export when
non-null (returning 1 = handled); otherwise it tail-jumps to the factory operator.
LEFT stays cave_hkLeft (F20), so BACK keeps its verified "back to instrument" path.

Exports: harukaze_key_up(void *page) -> int, harukaze_key_down(void *page) -> int,
         harukaze_key_enter(void *page, void *qsp_out) -> int   [RightOperator(OperatorWidget*, QSP*)]
A non-zero return means "handled by the plugin"; the thunk then skips the factory operator.
Usage: build-f23.py [f22.so] [f23.so]
"""
import struct, sys, hashlib, os, subprocess, re
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB
from elftools.elf.elffile import ELFFile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..', '..'))
SRC = sys.argv[1] if len(sys.argv) > 1 else ROOT + '/dist/harukaze-e2e/libdashclustoractivity-f22.so'
DST = sys.argv[2] if len(sys.argv) > 2 else ROOT + '/dist/harukaze-e2e/libdashclustoractivity-f23.so'
QTCORE = ROOT + '/virtual/spsdk-root/qt/lib/libQt5Core.so.5.3.2'

b = bytearray(open(SRC, 'rb').read())
assert len(b) == 34693952, len(b)

# ---- fixed addresses (1.01.15 libdashclustoractivity.so, verified) ----
BASE = 0x21064A0      # free cave between the F22 cave (ends 0x210649c) and the F20 pool 0x2106600
PATH_STR = 0x2106654  # the F22 plugin path string (same bytes; reused, not rewritten)
SYM_STR = 0x21066B0  # harukaze_key_* names in the free gap 0x21066b0-0x2106700 (80 B)
P_QSTRING_C1 = 0x94430  # QString::QString(const char*)               [GOT 0x2122ce8]
P_QSTRING_D1 = 0x99d0c  # QString::~QString                           [GOT 0x2124940]
P_ANCHOR = 0x97268     # QString::operator=(const QString&)           [GOT 0x2123ba8, libQt5Core]

# vtable slots (VA; file offset = VA - 0x10000)
SLOT_UP, SLOT_DOWN, SLOT_RIGHT = 0x211f454, 0x211f458, 0x211f460
ST_UP, ST_DOWN, ST_RIGHT = 0x14efcb, 0x14efdf, 0x14f015     # dynsym st_value (Thumb) of the factory operators

PATH = b'/media/flash/userdata/harukaze/libharukaze.so\0'
SYMS = [b'harukaze_key_up\0', b'harukaze_key_down\0', b'harukaze_key_enter\0']
assert SYM_STR + sum(len(s) for s in SYMS) <= 0x2106700, 'symbol names overrun the free gap'
SYM_OFFS = []
_o = SYM_STR
for s in SYMS:
    SYM_OFFS.append(_o)
    _o += len(s)

def qtc_symbol(name):
    out = subprocess.run(['readelf', '--dyn-syms', '-W', QTCORE], capture_output=True, text=True).stdout
    for line in out.splitlines():
        m = re.match(r'\s*\d+:\s+([0-9a-f]+)\s+\d+\s+FUNC\s+GLOBAL\s+DEFAULT\s+\d+\s+' + re.escape(name) + r'$', line)
        if m:
            return int(m.group(1), 16)
    raise SystemExit('symbol not found in Qt5Core: ' + name)

STATIC_RESOLVE = qtc_symbol('_ZN8QLibrary7resolveERK7QStringPKc')
assert STATIC_RESOLVE & 1

e = ELFFile(open(SRC, 'rb'))
dyn = e.get_section_by_name('.dynsym')
def plt_got(stub):
    """GOT slot of a Thumb PLT entry from its ARM stub (add ip,pc,#X; add ip,ip,#Y; ldr pc,[ip,#Z]), cross-checked with the relocations."""
    segs = [(s['p_offset'], s['p_filesz'], s['p_vaddr']) for s in e.iter_segments() if s['p_type'] == 'PT_LOAD']
    raw = None
    for off, fsz, vaddr in segs:
        if vaddr <= stub < vaddr + fsz:
            base = off + stub - vaddr
            if b[base:base + 2] == b'\x78\x47':      # 'bx pc' Thumb veneer (4778): ARM stub at +4
                base += 4
            raw = bytes(b[base:base + 12])
            break
    w = struct.unpack('<3I', raw)
    def imm(word):
        r = ((word >> 8) & 0xF) * 2
        v = word & 0xFF
        return ((v >> r) | (v << (32 - r))) & 0xFFFFFFFF if r else v
    got = (stub + 8 + imm(w[0]) + imm(w[1]) + (w[2] & 0xFFF)) & 0xFFFFFFFF
    for secn in ('.rel.dyn', '.rel.plt'):
        for rr in e.get_section_by_name(secn).iter_relocations():
            if rr['r_offset'] == got:
                return got, dyn.get_symbol(rr['r_info_sym']).name
    raise SystemExit('GOT slot has no relocation')

GOT_ANCHOR, ANCHOR_NAME = plt_got(P_ANCHOR)
STATIC_ANCHOR = qtc_symbol(ANCHOR_NAME)
assert STATIC_ANCHOR & 1
DELTA = (STATIC_RESOLVE - STATIC_ANCHOR) & 0xFFFFFFFF

# ---------- emitter: PC-relative pools at the end of each cave function ----------
def build_cave(base, emit):
    code = bytearray()
    pools = []
    def h(hw): code.extend(struct.pack('<H', hw & 0xFFFF))
    def h2(w1, w2): h(w1); h(w2)
    def pos(): return len(code)
    def poke(off, hw): struct.pack_into('<H', code, off, hw & 0xFFFF)
    def align4():
        while len(code) % 4: h(0xBF00)
    def ldr_pc(reg):
        off = len(code)
        h2(0xF8DF, (reg << 12))      # ldr.w reg,[pc,#imm]
        return off
    def ref(reg, target):
        off = ldr_pc(reg)
        h(0x4478 | reg)              # add reg,pc  (Rm=pc)
        pools.append((off, (target - (base + off + 8)) & 0xFFFFFFFF))
    def lit(reg, value):
        off = ldr_pc(reg)
        pools.append((off, value & 0xFFFFFFFF))
    def call(target):
        ref(7, target)
        h(0x47B8)                    # blx r7
    def bcc(cond):
        off = len(code)
        h(0xD000 | (cond << 8))       # Bcc T1: 1101 cond imm8 -> high byte 0xD0|cond, imm8 patched by fix_branch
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
        h(0xBF00); h(0xBF00)         # literal (patched)
        struct.pack_into('<I', code, off + 8, ((target | 1) - (base + off + 8)) & 0xFFFFFFFF)
    emit(h, h2, align4, ref, lit, call, bcc, fix_branch, tail, pos, poke)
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

def emit_helper():
    """hk_resolve(const char *name): r1 = symbol name -> r0 = QLibrary::resolve(path, name) or 0.
    r4 = symbol name, r5 = QLibrary::resolve (callee-saved: call() clobbers r7)."""
    def emit(h, h2, align4, ref, lit, call, bcc, fix_branch, tail, pos, poke):
        h(0xB530)                       # push {r4,r5,lr}
        h(0xB085)                       # sub sp,#0x14   (QString at [sp]; sp 8-byte aligned at every call)
        h(0x460C)                       # mov r4,r1      (symbol name)
        ref(7, GOT_ANCHOR)              # r7 = &GOT[QString::operator=]
        h2(0xF8D7, 0x7000)              # ldr.w r7,[r7]  -> runtime QString::operator=
        lit(1, DELTA)                   # r1 = static(resolve) - static(operator=)
        h(0x187D)                       # adds r5,r7,r1  -> runtime QLibrary::resolve (ADDS reg T1: 0001100 Rm=1 Rn=7 Rd=5)
        h(0x4668)                       # mov r0,sp
        ref(1, PATH_STR)                # r1 = plugin path
        call(P_QSTRING_C1)              # QString::QString(const char*) at [sp]
        h(0x4668)                       # mov r0,sp
        h(0x4621)                       # mov r1,r4      (symbol name)
        h(0x47A8)                       # blx r5  -> resolve(path, name) -> export addr or 0
        h(0x4604)                       # mov r4,r0
        h(0x4668)                       # mov r0,sp
        call(P_QSTRING_D1)              # QString::~QString
        h(0x4620)                       # mov r0,r4
        h(0xB005)                       # add sp,#0x14   (ADD = 0xB000|imm7; 0xB085 is SUB, verified against the factory prologue 0xB08F = sub sp,#0x3c)
        h(0xBD30)                       # pop {r4,r5,pc}
    return emit

def emit_thunk(sym_off, factory, with_qsp, helper_va):
    """One vtable thunk. Entry: r0 = page, r1 = qsp out (right operator only), lr = Menu::slot_key* return.
    Register plan (callee-saved across the calls): r6 = page, r5 = qsp, r4 = export."""
    def emit(h, h2, align4, ref, lit, call, bcc, fix_branch, tail, pos, poke):
        h(0xB5F0)                       # push {r4-r7,lr}
        h(0xB081)                       # sub sp,#4     (frame 24 B, 8-byte aligned at every call)
        h(0x4606)                       # mov r6,r0      (page)
        h(0x460D)                       # mov r5,r1      (qsp; 0 for up/down)
        ref(1, sym_off)                 # r1 = symbol name
        call(helper_va | 1)             # -> r0 = export or 0   (helper is Thumb: bit 0 set, else blx would switch to ARM = SIGILL)
        h(0x4604)                       # mov r4,r0
        h(0x2C00)                       # cmp r4,#0
        beq = bcc(0)                    # beq Lfactory   (no plugin export)
        h(0x4630)                       # mov r0,r6      (page)
        h(0x4629)                       # mov r1,r5      (qsp; 0 for up/down)
        h(0x47A0)                       # blx r4  -> export(page, qsp) -> int handled
        h(0x2801)                       # cmp r0,#1
        blt = bcc(11)                   # blt Lfactory   (export returned <= 0: not handled)
        h(0x2001)                       # movs r0,#1     (handled: skip the factory operator)
        b = pos(); h(0xE000)            # b Ldone
        # Lfactory: replay the entry arguments and tail-jump to the factory operator
        fix_branch(beq, pos())
        fix_branch(blt, pos())
        h(0x4630)                       # mov r0,r6      (page)
        h(0x4629)                       # mov r1,r5      (qsp)
        h(0xB001)                       # add sp,#4
        h(0xBCF0)                       # pop {r4-r7}
        h(0xBC08)                       # pop {r3}       (saved lr)
        h(0x469E)                       # mov lr,r3      (D=1,Rdn=6 -> r14; sp == entry sp, lr == caller's return)
        tail(factory)
        # Ldone
        d = (pos() - (b + 4)) // 2
        assert 0 <= d <= 2047, d
        poke(b, 0xE000 | d)
        h(0xB001)                       # add sp,#4
        h(0xBDF0)                       # pop {r4-r7,pc}
    return emit

cave = bytearray()
def cave_align():
    while len(cave) % 4: cave.extend(b'\x00\xbf')   # nop (BF00) so every function is 4-aligned
cave_align()
HELPER_VA = BASE + len(cave)
cave.extend(build_cave(HELPER_VA, emit_helper()))
thunk_va = {}
for (name, sym_off, factory, with_qsp) in (('up', SYM_OFFS[0], ST_UP, False),
                                           ('down', SYM_OFFS[1], ST_DOWN, False),
                                           ('right', SYM_OFFS[2], ST_RIGHT, True)):
    cave_align()
    thunk_va[name] = BASE + len(cave)
    cave.extend(build_cave(thunk_va[name], emit_thunk(sym_off, factory, with_qsp, HELPER_VA)))
assert BASE + len(cave) <= PATH_STR, hex(BASE + len(cave))
assert b[BASE:BASE + len(cave)] == b'\0' * len(cave), 'cave area not free'

# strings
for off, s in zip(SYM_OFFS, SYMS):
    assert b[off:off + len(s)] == b'\0' * len(s), 'string area not free'
    b[off:off + len(s)] = s
assert bytes(b[PATH_STR:PATH_STR + len(PATH)]) == PATH, 'F22 path string differs'
b[BASE:BASE + len(cave)] = cave

# vtable slot words: runtime slot = load_bias + word + st_value  (R_ARM_ABS32 against the factory symbol)
for name, slot, st in (('up', SLOT_UP, SLOT_RIGHT * 0 + ST_UP), ('down', SLOT_DOWN, ST_DOWN), ('right', SLOT_RIGHT, ST_RIGHT)):
    word = ((thunk_va[name] | 1) - st) & 0xFFFFFFFF
    off = slot - 0x10000
    old = struct.unpack_from('<I', b, off)[0]
    assert old == 0, (name, hex(old))
    struct.pack_into('<I', b, off, word)

open(DST, 'wb').write(bytes(b))
print('anchor %s GOT=%#x static=%#x ; static resolve=%#x ; delta=%#x' % (ANCHOR_NAME, GOT_ANCHOR, STATIC_ANCHOR, STATIC_RESOLVE, DELTA))
print('helper=%#x' % HELPER_VA)
print('thunks: ' + '  '.join('%s=%#x' % (k, v) for k, v in thunk_va.items()))
print('cave %#x-%#x (%d B); strings %#x+%d, syms %s' % (BASE, BASE + len(cave), len(cave), PATH_STR, len(PATH), [hex(x) for x in SYM_OFFS]))
for name, slot, st in (('up', SLOT_UP, ST_UP), ('down', SLOT_DOWN, ST_DOWN), ('right', SLOT_RIGHT, ST_RIGHT)):
    w = struct.unpack_from('<I', b, slot - 0x10000)[0]
    print('slot %-5s %#x word=%#x -> runtime thunk %#x (factory st_value %#x)' % (name, slot, w, (w + st) & 0xFFFFFFFF, st))
print('wrote %s md5 %s sha256 %s' % (DST, hashlib.md5(bytes(b)).hexdigest(), hashlib.sha256(bytes(b)).hexdigest()))

md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
for name in ('up', 'down', 'right'):
    print('--- thunk %s @ %#x ---' % (name, thunk_va[name]))
    n = 0
    for ins in md.disasm(bytes(b[thunk_va[name]:thunk_va[name] + 0x90]), thunk_va[name]):
        print('%#x: %-10s %s' % (ins.address, ins.mnemonic, ins.op_str))
        n += 1
        if ins.mnemonic == 'bx' and ins.op_str == 'lr': break
