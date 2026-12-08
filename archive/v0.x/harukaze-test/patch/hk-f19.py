
import struct
from capstone import *
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB)
d = bytearray(open('/tmp/hk-f18.so','rb').read())
assert len(d) == 34693952

def build_cave(BASE, emit_fn):
    buf = bytearray(); ldrs = []
    class _H:
        def __call__(self, *hh):
            for x in hh: buf.extend(struct.pack('<H', x))
        def __len__(self): return len(buf)
    h = _H()
    def ldr_pool(target, reg):
        ldrs.append((len(buf), target, reg))
        h(0xF8DF, ((reg & 0xF) << 12) | 0)
    emit_fn(h, ldr_pool)
    if len(buf) % 4: h(0xBF00)
    pools_off = len(buf)
    for i in range(len(ldrs)): buf.extend(struct.pack('<I', 0))
    for k, (site, target, reg) in enumerate(ldrs):
        pool_off = pools_off + 4*k
        pcval = (BASE + site + 4) & ~3
        imm = (BASE + pool_off) - pcval
        assert 0 <= imm <= 0xFFF
        w = struct.unpack_from('<H', buf, site+2)[0]
        struct.pack_into('<H', buf, site+2, (w & 0xF000) | imm)
        struct.pack_into('<I', buf, pool_off, (target - (BASE + site + 8)) & 0xFFFFFFFF)
    return bytes(buf)

def cbz(rn, site, target):
    imm6 = (target - (site + 4)) // 2
    assert 0 <= imm6 < 64
    return 0xB100 | ((imm6 >> 5) << 9) | ((imm6 & 0x1F) << 3) | rn

# ---- cave_uts (icon file paths for HaruKaze art) ----
STR_NOR = 0x2106940; STR_SEL = 0x2106980
def emit_uts(h, lp):
    h(0x2905); BNE=len(h); h(0xD100)
    h(0xB5F0); h(0xB08B); h(0x4604); h(0x4615)
    h(0xF204, 0x60EC)
    lp(0x97830, 7); h(0x447F); h(0x47B8)
    h(0x6A86); h(0x2D00)
    BEQ=len(h); h(0xD000)
    lp(STR_SEL, 1); h(0x4479)
    BJ=len(h); h(0xE000)
    LNOR=len(h)
    lp(STR_NOR, 1); h(0x4479)
    LJOIN=len(h)
    h(0x4668)
    lp(0x94430, 7); h(0x447F); h(0x47B8)
    h(0xA802); h(0x4669); h(0x2200); h(0x2300)
    lp(0x96ca4, 7); h(0x447F); h(0x47B8)
    h(0x4630); h(0xA902)
    lp(0x9a590, 7); h(0x447F); h(0x47B8)
    h(0xA802)
    lp(0x996d4, 7); h(0x447F); h(0x47B8)
    h(0x4668)
    lp(0x99d0c, 7); h(0x447F); h(0x47B8)
    h(0xB00B); h(0xBDF0)
    SKIP5=len(h)
    h(0xB5F0); h(0x4614); h(0xB08F)
    lp(0xaec5d, 12); h(0x44FC); h(0x4760)
    return dict(BNE=BNE, BEQ=BEQ, BJ=BJ, LNOR=LNOR, LJOIN=LJOIN, SKIP5=SKIP5)
fx = {}
def emit_uts_wrap(h, lp):
    fx.update(emit_uts(h, lp))
blob_uts = bytearray(build_cave(0x2106700, emit_uts_wrap))
struct.pack_into('<H', blob_uts, fx['BNE'], 0xD100 | (((fx['SKIP5']-fx['BNE']-4)//2) & 0xFF))
struct.pack_into('<H', blob_uts, fx['BEQ'], 0xD000 | (((fx['LNOR']-fx['BEQ']-4)//2) & 0xFF))
struct.pack_into('<H', blob_uts, fx['BJ'],  0xE000 | (((fx['LJOIN']-fx['BJ']-4)//2) & 0x7FF))

# ---- cave_hkLeft v2 (B exits to instrument through the real back path) ----
fx2 = {}
def emit_left(h, lp):
    h(0xB5F0)                       # push {r4-r7,lr}
    h(0xB083)                       # sub sp,#0xc (5 pushed regs + 3 = 8 words: keeps sp 8-byte aligned; v2 with #8 caused an alignment trap in Qt5Gui vldr at B)
    h(0x2000)
    lp(0x970a4, 7); h(0x447F); h(0x47B8)   # Menu::GetInstance(0)
    h(0x4604)                       # r4 = menu
    h(0x2100)
    h(0xF884, 0x1082)               # [menu+0x82] = 0
    h(0xF8D4, 0x0088)               # r0 = [menu+0x88]
    lp(0x97284, 7); h(0x447F); h(0x47B8)   # QTimer::stop
    h(0x4620)
    lp(0x92ffc, 7); h(0x447F); h(0x47B8)   # Menu::signal_clearSelect
    h(0x6865)                       # r5 = [menu+4]  (d_ptr)
    c1=len(h); h(0xB105)            # cbz r5, Lret
    h(0x68AD)                       # r5 = [r5+8]    parent = DashTheme04
    h(0x686E)                       # r6 = [r5+4]    d_ptr
    c2=len(h); h(0xB106)            # cbz r6, Lret
    h(0x68B6)                       # r6 = [r6+8]    parent = Widget (launcher main)
    c3=len(h); h(0xB106)            # cbz r6, Lret
    h(0x4630)                       # r0 = widget
    lp(0x98e20, 7); h(0x447F); h(0x47B8)   # BaseWidget::slots_button_clicked_back(widget)
    LRET=len(h)
    h(0x2000)                       # return 0
    h(0xB003); h(0xBDF0)
    fx2.update(c1=c1,c2=c2,c3=c3,LRET=LRET)
blob_left = bytearray(build_cave(0x2106800, emit_left))
for c in ('c1','c2','c3'):
    struct.pack_into('<H', blob_left, fx2[c], cbz(5 if c=='c1' else 6, fx2[c], fx2['LRET']))

# ---- write ----
for a,b in ((0x2106700,0x2106800),(0x2106800,0x2106900),(0x2106900,0x2106ad4)):
    for i in range(a,b): d[i]=0
d[0x2106700:0x2106700+len(blob_uts)] = blob_uts
d[0x2106800:0x2106800+len(blob_left)] = blob_left
nor = b"/application/res/AE4i/tabbar_harukaze_nor.png\0"
sel = b"/application/res/AE4i/tabbar_harukaze_sel.png\0"
assert STR_NOR+len(nor) <= STR_SEL and STR_SEL+len(sel) <= 0x2106ad4
d[STR_NOR:STR_NOR+len(nor)] = nor
d[STR_SEL:STR_SEL+len(sel)] = sel
open('/tmp/hk-f19.so','wb').write(bytes(d))
print('uts', len(blob_uts), 'left', len(blob_left))
print('--- uts'); [print(hex(i.address), i.mnemonic, i.op_str) for i in md.disasm(bytes(blob_uts), 0x2106700)]
print('--- left'); [print(hex(i.address), i.mnemonic, i.op_str) for i in md.disasm(bytes(blob_left), 0x2106800)]
print('pools uts:', [hex(w) for w in struct.unpack_from('<%dI' % ((len(blob_uts)//4-39)), blob_uts, 39*4)])
