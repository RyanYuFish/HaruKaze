#!/usr/bin/env python3
"""f16 -> f17: pass r5 (6th-icon QGraphicsPixmapItem*) directly to setPixmap
instead of re-loading it from a stack spill slot that the intervening
QString/QPixmap ctor calls had clobbered with a return address.

Root cause (QEMU gdbstub + lldb, see dist/harukaze-test/README.md):
  F16 spilled the icon to [sp,#0x18]; QString::C1 / QPixmap::C1 wrote
  0x415e0818 (a libQt5Core code address) into that slot; setPixmap then
  called prepareGeometryChange on 0x415e0818 whose [this+4] (d_ptr) is
  NULL -> Data Abort DFAR 0xaa (ldrb.w r7,[r2,#0xaa] in Qt5Widgets).

Fix: mov r0,r5 (r5 = icon, callee-saved and verified valid) + nop.
"""
import struct, sys, shutil, hashlib

SRC = sys.argv[1] if len(sys.argv) > 1 else "/tmp/hk-f16.so"
DST = sys.argv[2] if len(sys.argv) > 2 else "/tmp/hk-f17.so"
VA  = 0x210625C   # file VA == file offset inside LOAD#0

old = bytes.fromhex("9a064610")   # ldr r2,[sp,#0x18]; mov r0,r2
new = bytes.fromhex("4628bf00")   # mov r0,r5; nop

data = bytearray(open(SRC, "rb").read())
cur = bytes(data[VA:VA+4])
if cur == new:
    print("already patched, output unchanged")
elif cur != old:
    sys.exit(f"unexpected bytes at {VA:#x}: {cur.hex()} (want {old.hex()})")
else:
    data[VA:VA+4] = new

open(DST, "wb").write(data)
print(f"wrote {DST} sha256={hashlib.sha256(data).hexdigest()}")