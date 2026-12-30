#!/usr/bin/env python3
"""F22 = F20 + in-process HaruKaze plugin hook (fixes the F21 SIGSEGV).

F21 crashed because its cave loaded string/function pointers from ABSOLUTE literal words
(file VA without the runtime load bias). F22 uses only PC-relative references.

Hook site: cave_smi+0x80 = 0x2106380 (12 bytes), i.e. right after SystemUpgrade::C1 returned
(r6 = page widget, r4 = Menu). The cave:
  1. computes the runtime address of QLibrary::resolve(const QString &, const char *) as
     GOT[QString::operator=] + (static resolve - static operator=)   [both in libQt5Core; no dlopen/dlsym import]
  2. QString path("/media/flash/userdata/harukaze/libharukaze.so") and calls
     resolve(path, "harukaze_create_widget"); missing plugin => 0, factory path untouched
  3. replays "movs r0,#0x10; new(0x10) -> r5" and tails to 0x210638c
Usage: build-f22.py [f20.so] [f22.so]
"""
import struct, sys, hashlib
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB
from elftools.elf.elffile import ELFFile

HERE = __import__('os').path.dirname(__import__('os').path.abspath(__file__))
ROOT = __import__('os').path.abspath(__import__('os').path.join(HERE, '..', '..', '..', '..'))
SRC = sys.argv[1] if len(sys.argv) > 1 else ROOT + '/dist/harukaze-test/patch/libdashclustoractivity-f20.so'
DST = sys.argv[2] if len(sys.argv) > 2 else ROOT + '/dist/harukaze-e2e/libdashclustoractivity-f22.so'
QTCORE = ROOT + '/virtual/spsdk-root/qt/lib/libQt5Core.so.5.3.2'   # byte-identical to 1.01.15 spsdk (md5 e4190290…)

b = bytearray(open(SRC, 'rb').read())
assert len(b) == 34693952, len(b)

BASE = 0x2106420          # free cave area after the F20 pool (0x21063e4-0x2106420)
HOOK = 0x2106380          # movs r0,#0x10 ; ldr.w r7 ; add r7,pc ; blx r7 ; mov r5,r0
RET = 0x210638c           # str r6,[r5,#0xc]  (factory continues)
PATH_STR = 0x2106654      # zero area inside the extended LOAD#1 (p_memsz 0x2106ad4)
SYM_STR = 0x2106690
P_NEW = 0x972dc           # operator new
P_QSTRING_C1 = 0x94430    # QString::QString(const char*)  (weak copy inside the firmware .so)
P_QSTRING_D1 = 0x99d0c    # QString::~QString
P_ANCHOR = 0x97268        # any PLT entry imported from libQt5Core (resolves to QString::operator=); used as anchor

# optional argv[3]: plugin path override (e.g. the spapp-embedded copy for console-free debugging)
PATH = ((sys.argv[3] if len(sys.argv) > 3 else '/media/flash/userdata/harukaze/libharukaze.so').encode() + b'\0')
assert PATH_STR + len(PATH) <= SYM_STR, 'PATH overlaps SYM_STR'
SYM = b'harukaze_create_widget\0'

# --- static addresses inside libQt5Core.so.5.3.2 (prelinked, bias 0 in the guest, but we stay bias-agnostic)
def qtc_symbol(name):
    import subprocess, re
    out = subprocess.run(['readelf', '--dyn-syms', '-W', QTCORE], capture_output=True, text=True).stdout
    for line in out.splitlines():
        m = re.match(r'\s*\d+:\s+([0-9a-f]+)\s+\d+\s+FUNC\s+GLOBAL\s+DEFAULT\s+\d+\s+' + re.escape(name) + r'$', line)
        if m:
            return int(m.group(1), 16)
    raise SystemExit('symbol not found in Qt5Core: ' + name)

STATIC_RESOLVE = qtc_symbol('_ZN8QLibrary7resolveERK7QStringPKc')
assert STATIC_RESOLVE & 1

# --- GOT slot of QString::append from the ARM PLT stub (add ip,pc,#X; add ip,ip,#Y; ldr pc,[ip,#Z])
def plt_got(stub):
    segs = [(s['p_offset'], s['p_filesz'], s['p_vaddr']) for s in ELFFile(open(SRC, 'rb')).iter_segments() if s['p_type'] == 'PT_LOAD']
    for off, fsz, vaddr in segs:
        if vaddr <= stub < vaddr + fsz:
            base = off + stub - vaddr
            if b[base:base + 2] == b'\x78\x47':      # 'bx pc' thumb veneer (4778) -> ARM stub at +4
                base += 4
            raw = bytes(b[base:base + 12])
            break
    w = struct.unpack('<3I', raw)
    def imm(word):
        r = ((word >> 8) & 0xF) * 2
        v = word & 0xFF
        return ((v >> r) | (v << (32 - r))) & 0xFFFFFFFF if r else v
    got = (stub + 8 + imm(w[0]) + imm(w[1]) + (w[2] & 0xFFF)) & 0xFFFFFFFF
    # cross-check with the relocation table
    e = ELFFile(open(SRC, 'rb'))
    dyn = e.get_section_by_name('.dynsym')
    for secn in ('.rel.dyn', '.rel.plt'):
        for rr in e.get_section_by_name(secn).iter_relocations():
            if rr['r_offset'] == got:
                nm = dyn.get_symbol(rr['r_info_sym']).name
                return got, nm
    raise SystemExit('GOT slot has no relocation')

GOT_ANCHOR, ANCHOR_NAME = plt_got(P_ANCHOR)
STATIC_ANCHOR = qtc_symbol(ANCHOR_NAME)            # same lib (libQt5Core), so runtime - static bias is identical
assert STATIC_ANCHOR & 1
DELTA = (STATIC_RESOLVE - STATIC_ANCHOR) & 0xFFFFFFFF   # loaded through a 32-bit literal: any value is fine

# --- emitter: PC-relative pools at the end of the cave
code = bytearray()
pools = []   # (ldr_site_off, word_value, fixup_kind)
def h(hw): code.extend(struct.pack('<H', hw & 0xFFFF))
def h2(w1, w2): h(w1); h(w2)
def align4():
    while len(code) % 4: h(0xBF00)
def ldr_pc(reg):
    off = len(code)
    h2(0xF8DF, (reg << 12))      # ldr.w reg,[pc,#imm]  (imm patched later)
    return off
def ref(reg, target):
    assert 0 <= reg < 8
    off = ldr_pc(reg)
    h(0x4478 | reg)              # add reg,pc   (ADD register T2, Rm=pc)
    pools.append((off, (target - (BASE + off + 8)) & 0xFFFFFFFF))
def patch_branch(site, target):
    # fix the imm8 of a 16-bit conditional branch (Bcc T1) emitted at site so it jumps to target
    d = (target - (site + 4)) // 2
    assert -128 <= d <= 127 and (target - (site + 4)) % 2 == 0, d
    old = struct.unpack_from('<H', code, site)[0]
    struct.pack_into('<H', code, site, (old & 0xFF00) | (d & 0xFF))

def call(target):
    ref(7, target)
    h(0x47B8)                    # blx r7
def lit(reg, value):
    off = ldr_pc(reg)
    pools.append((off, value & 0xFFFFFFFF))

h(0xB4F0)                         # push {r4-r7}
h(0xB084)                         # sub sp,#0x10  (0xB084 = SUB sp, 0xB004 = ADD sp; imm7 = 0x10/4; SP must stay 8-byte aligned at every call: Qt/dlopen use ldrd/vldr on the stack; a 0xc frame gave SIGBUS BUS_ADRALN on the stack)
ref(7, GOT_ANCHOR)                # r7 = &GOT[QString::operator=] (runtime)
h2(0xF8D7, 0x7000)                # ldr.w r7,[r7]  -> runtime QString::operator=
lit(1, DELTA)                     # r1 = static(resolve) - static(operator=)
h(0x187D)                         # adds r5,r7,r1  -> runtime QLibrary::resolve(const QString&, const char*)
h(0x4668)                         # mov r0,sp
ref(1, PATH_STR)                  # r1 = '/media/flash/userdata/harukaze/libharukaze.so'
call(P_QSTRING_C1)                # QString::QString(const char*)  at [sp]
h(0x4668)                         # mov r0,sp          (&QString)
ref(1, SYM_STR)                   # r1 = 'harukaze_create_widget'
h(0x47A8)                         # blx r5  -> QLibrary::resolve(path, symbol) -> entry point or 0
h(0x4604)                         # mov r4,r0          (entry point; r4-r7 callee-saved across the calls)
h(0x4668)                         # mov r0,sp
call(P_QSTRING_D1)                # QString::~QString
h(0x2C00)                         # cmp r4,#0
beq = len(code); h(0xD000)        # beq Lskip   (no plugin -> factory path untouched)
h(0x4630)                         # mov r0,r6          (parent = HaruKaze page shell)
h(0x47A0)                         # blx r4  -> harukaze_create_widget(parent) -> QWidget* (ignored)
patch_branch(beq, len(code))      # Lskip:
h(0xB004)                         # add sp,#0x10  (0xB004 = ADD sp; the swapped pair exposed the pushed r4-r7 below sp and callees clobbered them => garbage Menu pointer => QMap crash)
h(0xBCF0)                         # pop {r4-r7}
h(0x2010)                         # movs r0,#0x10          (replay of the overwritten 12 bytes)
call(P_NEW)                       # new(0x10)
h(0x4605)                         # mov r5,r0
align4()
tail = len(code)
h2(0xF8DF, 0xC004)                # ldr.w ip,[pc,#4]
h(0x44FC)                         # add ip,pc
h(0x4760)                         # bx ip
h(0xBF00); h(0xBF00)              # placeholder for the literal word (patched)
struct.pack_into('<I', code, tail + 8, ((RET | 1) - (BASE + tail + 8)) & 0xFFFFFFFF)
align4()
pool_off = len(code)
for off, word in pools:
    code.extend(struct.pack('<I', word))
for i, (off, word) in enumerate(pools):
    va = BASE + pool_off + 4 * i
    imm = va - ((BASE + off + 4) & ~3)
    assert 0 <= imm <= 4095, imm
    old = struct.unpack_from('<H', code, off + 2)[0]
    struct.pack_into('<H', code, off + 2, (old & 0xF000) | imm)
assert BASE + len(code) <= PATH_STR, hex(BASE + len(code))

# --- write cave, strings, trampoline
assert b[BASE:BASE + len(code)] == b'\0' * len(code), 'cave area not free'
b[BASE:BASE + len(code)] = code
assert b[PATH_STR:PATH_STR + len(PATH)] == b'\0' * len(PATH)
assert b[SYM_STR:SYM_STR + len(SYM)] == b'\0' * len(SYM)
b[PATH_STR:PATH_STR + len(PATH)] = PATH
b[SYM_STR:SYM_STR + len(SYM)] = SYM

site = HOOK
assert site % 4 == 0
tr = struct.pack('<HHHH', 0xF8DF, 0xC004, 0x44FC, 0x4760) + struct.pack('<I', ((BASE | 1) - (site + 8)) & 0xFFFFFFFF)
assert len(tr) == 12
b[site:site + 12] = tr

open(DST, 'wb').write(bytes(b))
print('anchor %s GOT=%#x static=%#x ; static resolve=%#x ; delta=%#x' % (ANCHOR_NAME, GOT_ANCHOR, STATIC_ANCHOR, STATIC_RESOLVE, DELTA))
print('cave %#x-%#x (%d B), strings %#x / %#x, wrote %s md5 %s' % (BASE, BASE + len(code), len(code), PATH_STR, SYM_STR, DST, hashlib.md5(bytes(b)).hexdigest()))

md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
print('--- cave ---')
for ins in md.disasm(bytes(code[:tail + 12]), BASE):
    print('%#x: %-10s %s' % (ins.address, ins.mnemonic, ins.op_str))
print('--- hook ---')
for ins in md.disasm(bytes(tr[:8]), site):
    print('%#x: %-10s %s' % (ins.address, ins.mnemonic, ins.op_str))
