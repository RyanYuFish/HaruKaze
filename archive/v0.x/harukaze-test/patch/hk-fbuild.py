#!/usr/bin/env python3
"""HaruKaze FINAL builder — 6th toolbar item + lazy pixmap + HaruKaze page open.
Fix history: no QPixmap load during C2 (E3 bisection: crashes app); pixmap set lazily
in cave_sctc's harukaze branch (runs when user presses D,D — factory-equivalent context)."""
import struct, sys
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB
from elftools.elf.elffile import ELFFile

import os
ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..', '..', '..'))
SO_IN = os.path.join(ROOT, 'dist', 'hk-re', '10115', 'spapp', 'lib', 'activity', 'default', 'libdashclustoractivity.so')
SO_OUT = sys.argv[1] if len(sys.argv) > 1 else '/tmp/hk-final.so'
NOPIX = (len(sys.argv) > 4 and sys.argv[4] == 'nopix')
MODE = sys.argv[2] if len(sys.argv) > 2 else 'F4'
PIXSTR = int(sys.argv[3], 0) if len(sys.argv) > 3 else None  # factory string VA override
print('MODE =', MODE, 'PIXSTR =', PIXSTR)
MODE = sys.argv[2] if len(sys.argv) > 2 else 'F4'
print('MODE =', MODE)

CAVE = 0x2106000
LOAD0_NEW = 0x2106ad4

P_ALLOC=0x98d94; P_NEW=0x972dc; P_GPIX=0x92854; P_QSPPX=0x99c30; P_APPND=0x9240c
P_QSPDX=0x939ec; P_QSTR=0x94430; P_QPMAP=0x96ca4; P_SETPX=0x9a590; P_PMDX=0x996d4
P_QSDX=0x99d0c; P_ENTER=0x94d3c; P_GETW=0x91e78; P_SUSU=0x92860; P_REGW=0x9571c
P_SETCW=0x9a5f4; P_QSOWD=0x992bc; P_SYSU=0x98bc4; P_HIDE=0x92e30; P_QVDATA=0x97830
DELETER_SLOT = 0x2125190

H1_SITE = 0xb5f18;  H1_RESUME = 0xb5f5e
H3_SITE = 0xb916e
H4_SITE = 0x107c90; H4_ORIG_RESUME = 0x107c9c
KC_LIMIT = 0xba030

elf = ELFFile(open(SO_IN, 'rb'))
data = bytearray(open(SO_IN, 'rb').read())
segs = [(s['p_offset'], s['p_filesz'], s['p_memsz'], s['p_vaddr']) for s in elf.iter_segments() if s['p_type'] == 'PT_LOAD']
def va2off(va):
    for off, fsz, msz, vaddr in segs:
        if vaddr <= va < vaddr + fsz: return off + (va - vaddr)

class CaveFn:
    def __init__(self, base):
        self.base = base; self.buf = bytearray(); self.fixups = []
    def h(self, hw): self.buf += struct.pack('<H', hw & 0xFFFF)
    def cur(self): return self.base + len(self.buf)
    def call(self, plt):
        ldr_off = len(self.buf); self.h(0xF8DF); self.h(0x7000)
        add_off = ldr_off + 4; self.h(0x447F); self.h(0x47B8)
        self.fixups.append((ldr_off, add_off, plt, 'rel'))
    def ref(self, reg, target):
        ldr_off = len(self.buf); self.h(0xF8DF); self.h((reg << 12) | 0)
        add_off = ldr_off + 4; self.h(0x4478 | (reg << 3) | reg)
        self.fixups.append((ldr_off, add_off, target, 'rel'))
    def const(self, reg, value):
        ldr_off = len(self.buf); self.h(0xF8DF); self.h((reg << 12) | 0)
        self.fixups.append((ldr_off, None, value, 'abs'))
    def tailto(self, target):
        ldr_off = len(self.buf); self.h(0xF8DF); self.h(0xC004)
        self.h(0x44FC); self.h(0x4760)
        delta = (target | 1) - (self.base + ldr_off + 8)
        self.w(delta)
        imm = (self.base + ldr_off + 8) - ((self.base + ldr_off + 4) & ~3)
        struct.pack_into('<H', self.buf, ldr_off + 2, 0xC000 | imm)
    def w(self, word): self.buf += struct.pack('<I', word & 0xFFFFFFFF)
    def bcc(self, cond):
        slot = len(self.buf); self.h(0xD000 | (cond << 8)); return (slot, cond)
    def patch_b(self, br, target_off):
        slot, cond = br
        off = target_off - (slot + 4)
        assert -256 <= off <= 254 and off % 2 == 0, (off, slot, target_off)
        imm = (off >> 1) & 0xFF
        struct.pack_into('<H', self.buf, slot, 0xD000 | (cond << 8) | imm)
    def finalize(self, resolver):
        while len(self.buf) % 4: self.h(0x46C0)
        pool_base = self.cur()
        words = []
        for (ldr_off, add_off, target, kind) in self.fixups:
            if kind == 'rel':
                val = (resolver(target) - (self.base + add_off + 4)) & 0xFFFFFFFF if isinstance(target, str) else ((target - (self.base + add_off + 4)) & 0xFFFFFFFF)
            else:
                val = (resolver(target) if isinstance(target, str) else target) & 0xFFFFFFFF
            word_va = pool_base + 4 * len(words)
            imm = word_va - ((self.base + ldr_off + 4) & ~3)
            assert 0 <= imm <= 4095, (imm, hex(word_va))
            struct.pack_into('<H', self.buf, ldr_off + 2, (struct.unpack_from('<H', self.buf, ldr_off + 2)[0] & 0xF000) | imm)
            words.append(val)
        for v in words: self.w(v)

md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
def dis(buf, base, note):
    print(f"--- {note} @{base:#x} ---")
    for ins in md.disasm(bytes(buf), base):
        print(f"{ins.address:#x}: {ins.mnemonic} {ins.op_str}")

# ============ cave_build6: 6 points + 6th icon + append (NO pixmap) ============
f1 = CaveFn(CAVE)
f1.h(0xB4F0); f1.h(0xB09E)                    # push {r4-r7}; sub sp,#0x78
f1.ref(2, 'BLOB')
for i in range(12):
    f1.h(0x6800 | (i << 6) | 0x10)
    f1.h(0x9000 | i)
f1.h(0x2100); f1.h(0x2006); f1.call(P_ALLOC) # allocate(6,0)
f1.h(0x4603)                                   # mov r3,r0 (hdr)
f1.h(0x9312)                                   # str r3,[sp,#0x48]
f1.h(0x68C1)                                   # ldr r1,[r0,#0xc]
f1.h(0x2200)                                   # movs r2,#0
f1.h(0x180F)                                   # adds r7,r1,r0
LOOP = len(f1.buf)
f1.h(0xEB0D); f1.h(0x05C2)                     # add.w r5,sp,r2,lsl#3
f1.h(0xEB07); f1.h(0x06C2)                     # add.w r6,r7,r2,lsl#3
f1.h(0x3201)                                   # adds r2,#1
f1.h(0xCD03)                                   # ldm r5,{r0,r1}
f1.h(0x2A06)                                   # cmp r2,#6
f1.h(0xC603)                                   # stm r6,{r0,r1}
BNE = f1.bcc(1)
f1.h(0x605A)                                   # str r2,[r3,#4]
f1.patch_b(BNE, LOOP)
# 6th icon: new(8) + QGraphicsPixmapItem::C1(obj,parent) + QSP + append (NO pixmap)
f1.h(0xF8D4); f1.h(0x1648)                     # ldr.w r1,[r4,#0x648] (anchor)
f1.h(0x9113)                                   # str r1,[sp,#0x4c]
f1.h(0x2900)                                   # cmp r1,#0
BEQ = f1.bcc(0)
f1.h(0x3108)                                   # adds r1,#8
PG = len(f1.buf)
f1.patch_b(BEQ, PG)
f1.h(0x9113)                                   # str r1,[sp,#0x4c] parent
f1.h(0x2008); f1.call(P_NEW)
f1.h(0x9014)                                   # str r0,[sp,#0x50] icon obj
f1.h(0x9B13)                                   # ldr r3,[sp,#0x4c] parent
f1.h(0x4619)                                   # mov r1,r3
f1.h(0x9A14)                                   # ldr r2,[sp,#0x50]
f1.h(0x4610)                                   # mov r0,r2
f1.call(P_GPIX)
f1.h(0x9914)                                   # ldr r1,[sp,#0x50]
f1.h(0xA80C)                                   # add r0,sp,#0x30 (&QSP temp)
f1.call(P_QSPPX)
f1.h(0xF204); f1.h(0x60EC)                     # add.w r0,r4,#0x6ec
f1.h(0xA90C)                                   # add r1,sp,#0x30
f1.call(P_APPND)                               # QVector::append
f1.h(0xA80C); f1.call(P_QSPDX)                 # QSP D1
f1.h(0x9B12)                                   # ldr r3,[sp,#0x48]
f1.h(0xB01E); f1.h(0xBCF0)                     # add sp,#0x78; pop {r4-r7}
f1.tailto(H1_RESUME)

# ============ cave_sctc: dispatch 0..4 + harukaze(idx==5) ============
f2 = CaveFn(CAVE + 0x200)
f2.h(0x4620); f2.call(P_HIDE)                  # mov r0,r4; toolbarItemHide
f2.h(0x2D04)                                   # cmp r5,#4
BHI = f2.bcc(8)
f2.ref(2, 0xb9181)                             # r2 -> case tails base
f2.h(0xEB02); f2.h(0x02C5)                     # add.w r2,r2,r5,lsl#3
f2.h(0xEB02); f2.h(0x0245)                     # add.w r2,r2,r5,lsl#1
f2.h(0x4710)                                   # bx r2
HK = len(f2.buf)
f2.patch_b(BHI, HK)
# --- harukaze branch --- (no push: r4/r5 dead after writes; factory pop restores caller)
f2.h(0xB088)                                   # sub sp,#0x20
f2.h(0x230B)                                   # movs r3,#11
f2.h(0xF8C4); f2.h(0x36FC)                     # str.w r3,[r4,#0x6fc]
f2.h(0x230E)                                   # movs r3,#14
f2.h(0xF8C4); f2.h(0x3748)                     # str.w r3,[r4,#0x748]
PIXLEVEL = sys.argv[4] if len(sys.argv) > 4 else 'full'
if MODE == 'F4' and PIXLEVEL != 'nopix':
    f2.h(0xF204); f2.h(0x60EC)                 # add.w r0,r4,#0x6ec
    f2.call(P_QVDATA)                          # QVector::data()
    f2.h(0x6A85)                               # ldr r5,[r0,#0x28] icon5 value
    f2.h(0x9506)                               # str r5,[sp,#0x18] icon spill (above 12B pixmap)
if MODE == 'F4' and PIXLEVEL in ('full', 'pix2'):
    f2.ref(1, PIXSTR if PIXSTR else 'STR_NOR')
    f2.h(0xA800); f2.call(P_QSTR)              # add r0,sp,#0; QString::C1 @sp
    f2.h(0xA900)                               # add r1,sp,#0
    f2.h(0xA802)                               # add r0,sp,#8 (QPixmap dst, 12B spans 8..0x13)
    f2.h(0x2200); f2.h(0x2300)                 # movs r2,#0; movs r3,#0
    f2.call(P_QPMAP)                           # QPixmap::C1
if MODE == 'F4' and PIXLEVEL == 'full':
    f2.h(0x9A06)                               # ldr r2,[sp,#0x18] (icon)
    f2.h(0x4610)                               # mov r0,r2
    f2.h(0xA902)                               # add r1,sp,#8
    f2.call(P_SETPX)                           # setPixmap(icon,pixmap)
if MODE == 'F4' and PIXLEVEL in ('full', 'pix2'):
    f2.h(0xA802); f2.call(P_PMDX)              # QPixmap D1
    f2.h(0xA800); f2.call(P_QSDX)              # QString D1
f2.h(0xB008)                                   # add sp,#0x20
f2.h(0xBD38)                                   # pop {r3,r4,r5,pc} (factory frame)

# ============ cave_smi: SetMenuIndex idx==11 -> HaruKaze page ============
f3 = CaveFn(CAVE + 0x300)
f3.h(0x290B)                                   # cmp r1,#11
BEQ3 = f3.bcc(0)
factory12 = bytes(data[va2off(H4_SITE):va2off(H4_SITE)+12])
f3.buf += factory12
f3.tailto(H4_ORIG_RESUME)
HK3 = len(f3.buf)
f3.patch_b(BEQ3, HK3)
f3.h(0xB5F0); f3.h(0xB091)                     # push{r4-r7,lr}=20B; sub sp,#0x44 → 88 ≡0 mod 8
f3.h(0x4604)                                   # mov r4,r0 (menu)
f3.h(0x4620); f3.call(P_ENTER)                 # signal_enterMenu(menu)
f3.ref(1, 'STR_HKZ')
f3.h(0xA804); f3.call(P_QSTR)                  # add r0,sp,#0x10; QString::C1
f3.h(0xAA04)                                   # add r2,sp,#0x10
f3.h(0x4621)                                   # mov r1,r4
f3.h(0x2300)                                   # movs r3,#0
f3.h(0x9306); f3.h(0x9307)                     # pre-zero QSP
f3.h(0xA806); f3.call(P_GETW)                  # GetWidget(&QSP,menu,&QString)
f3.h(0x9E06)                                   # ldr r6,[sp,#0x18]
f3.h(0x2E00)                                   # cmp r6,#0
BNE3 = f3.bcc(1)
f3.h(0x20B0); f3.call(P_NEW)                   # new(0xb0)
f3.h(0x4606)                                   # mov r6,r0 (obj)
f3.const(5, 600)
f3.h(0x9500)                                   # str r5,[sp] (h)
f3.h(0xAD04)                                   # add r5,sp,#0x10
f3.h(0x9501)                                   # str r5,[sp,#4] (&QString)
f3.h(0x9402)                                   # str r4,[sp,#8] (parent)
f3.h(0x2100); f3.h(0x2200)                     # movs r1,#0; movs r2,#0
f3.const(3, 1024)
f3.h(0x4630); f3.call(P_SYSU)                  # SystemUpgrade::C1(QRect,QString,QWidget*)
f3.h(0x2010); f3.call(P_NEW)                   # new(0x10) ECD
f3.h(0x4605)                                   # mov r5,r0 (ECD)
f3.h(0x60EE)                                   # str r6,[r5,#0xc]
f3.ref(2, DELETER_SLOT)
f3.h(0x6812)                                   # ldr r2,[r2] (deleter)
f3.h(0x60AA)                                   # str r2,[r5,#8]
f3.h(0x2301)                                   # movs r3,#1
f3.h(0x602B); f3.h(0x606B)                     # str 1,[r5]; str 1,[r5,#4]
f3.h(0x4628); f3.h(0x4631)                     # mov r0,r5; mov r1,r6
f3.call(P_SUSU)                                # setQObjectShared(ECD,obj)
f3.h(0x9606)                                   # str r6,[sp,#0x18]
f3.h(0x9507)                                   # str r5,[sp,#0x1c]
f3.h(0x4620)                                   # mov r0,r4
f3.h(0xA904)                                   # add r1,sp,#0x10
f3.h(0xAA06)                                   # add r2,sp,#0x18
f3.call(P_REGW)                                # RegisetWidget
HAVE3 = len(f3.buf)
f3.patch_b(BNE3, HAVE3)
f3.h(0x2201)                                   # movs r2,#1
f3.h(0xA906)                                   # add r1,sp,#0x18
f3.h(0x4620); f3.call(P_SETCW)                 # SetCurrentWidget(menu,&QSP,1)
f3.h(0xA806); f3.call(P_QSOWD)
f3.h(0xA804); f3.call(P_QSDX)
f3.h(0xB011); f3.h(0xBDF0)                     # add sp,#0x44; pop {r4-r7,pc}

# ============ data ============
BLOB = struct.pack('<12i', 9,159, 9,217, 9,275, 9,333, 9,391, 9,449)
STR_HKZ = b'HaruKaze\x00'
STR_NOR = b'://AE4i/tabbar_set_nor.png\x00'
DATA_BASE = CAVE + 0x600
sym = {'BLOB': DATA_BASE, 'STR_HKZ': DATA_BASE + len(BLOB),
       'STR_NOR': DATA_BASE + len(BLOB) + len(STR_HKZ)}

f1.finalize(lambda s: sym.get(s, s) if isinstance(s, str) else s)
f2.finalize(lambda s: sym.get(s, s) if isinstance(s, str) else s)
f3.finalize(lambda s: sym.get(s, s) if isinstance(s, str) else s)

def place():
    buf = bytearray(0x600)
    for f, start in ((f1, 0), (f2, 0x200), (f3, 0x300)):
        assert len(f.buf) <= (0x600 - start), (start, len(f.buf))
        buf[start:start+len(f.buf)] = f.buf
    return buf
cave_region = place() + BLOB + STR_HKZ + STR_NOR
while len(cave_region) % 4: cave_region += b'\x00'
end = CAVE + len(cave_region)
assert end <= LOAD0_NEW, hex(end)

# ============ apply ============
so = bytearray(data)
def put(va, b):
    off = va2off(va)
    if off is None: off = va
    so[off:off+len(b)] = b
def tramp(site, target):
    tr = bytearray()
    imm = (site + 8) - ((site + 4) & ~3)
    tr += struct.pack('<HHH', 0xF8DF, 0xC000 | imm, 0x44FC)
    tr += struct.pack('<H', 0x4760)
    tr += struct.pack('<i', ((target | 1) - (site + 8)) & 0xFFFFFFFF)
    assert len(tr) == 12
    put(site, tr)
    return bytes(tr)

tr1 = tramp(H1_SITE, CAVE)
tr3 = tramp(H3_SITE, CAVE + 0x200) if MODE in ('F3', 'F4') else None
tr4 = tramp(H4_SITE, CAVE + 0x300) if MODE == 'F4' else None
kc = struct.unpack_from('<H', so, va2off(KC_LIMIT))[0]
assert kc == 0x2B03, hex(kc)
struct.pack_into('<H', so, va2off(KC_LIMIT), 0x2B04)
put(CAVE, bytes(cave_region))
phoff = elf.header['e_phoff']; phentsize = elf.header['e_phentsize']
for i, seg in enumerate(elf.iter_segments()):
    if seg['p_type'] == 'PT_LOAD' and seg['p_vaddr'] == 0:
        o = phoff + i * phentsize
        assert struct.unpack_from('<I', so, o + 0x10)[0] == 0x2105b1c
        struct.pack_into('<I', so, o + 0x10, LOAD0_NEW)
        struct.pack_into('<I', so, o + 0x14, LOAD0_NEW)
open(SO_OUT, 'wb').write(bytes(so))
print(f"OK -> {SO_OUT} size {len(so)}; build6 {len(f1.buf)}B sctc {len(f2.buf)}B smi {len(f3.buf)}B end {end:#x}")
dis(f2.buf, CAVE + 0x200, "CAVE sctc (final)")
