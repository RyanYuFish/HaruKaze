
# proper Thumb literal-pool xref scanner: ldr rX,[pc,#imm] -> literal word W ; add rX,pc within next 12 insns -> target
import struct, sys
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CS_MODE_LITTLE_ENDIAN
so = open(sys.argv[1],'rb').read()
targets = set(int(t,16) for t in sys.argv[2:])
lo, hi = 0x9a8c0, 0x178280
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB|CS_MODE_LITTLE_ENDIAN)
hits = {}
# scan every 2-byte aligned position; for each ldr rX,[pc,#imm] decode manually (T1: 01001 RTT(3) IMM8)
for a in range(lo, hi-3, 2):
    hw = struct.unpack_from('<H', so, a)[0]
    if (hw >> 11) != 0b01001: continue
    rt = (hw >> 8) & 7; imm = (hw & 0xFF) * 4
    lit = ((a + 4) & ~3) + imm
    if not (lo <= lit < hi-3): continue
    w = struct.unpack_from('<I', so, lit)[0]
    if w == 0 or w > 0x2000000: continue
    # look for add rt, pc (0x4478 | rt) within next 40 bytes (skip 2 or 4 byte insns roughly)
    for d in range(2, 44, 2):
        h2 = struct.unpack_from('<H', so, a+d)[0]
        if h2 == (0x4478 | rt):
            tgt = (w + (a+d) + 4) & 0xFFFFFFFF
            if tgt in targets:
                hits.setdefault(tgt, []).append('ldr@%#x lit@%#x add@%#x' % (a, lit, a+d))
            break
        if (h2 >> 11) == 0b11101 and (h2 & 0xF800) in (0xF000, 0xF800, 0xE800) :
            pass
for t in sorted(targets):
    print('%#x:' % t, hits.get(t, []))
