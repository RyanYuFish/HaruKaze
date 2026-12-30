#!/usr/bin/env python3
"""Unicorn ARMv7 Thumb-2 instruction-level verifier for DashTheme01::C2 preload trampolines.

Tests BOTH AE5i Public v1.2 and AE7 Public v1.1 final libdashclustoractivity.so extracted
directly from their final OTA ZIPs at BOTH base=0x0 and PIC base=0x40000000 across:
  - Path A (plugin present): hk_resolve("harukaze_on_home_ready") returns callback stub ->
    verifies callback invoked once with r0==this, SP%8==0, exact symbol name, and C2 returns
    r0==this with r4..r11 and SP 100% restored.
  - Path B (plugin absent): hk_resolve returns 0 -> verifies graceful skip and C2 returns
    r0==this with r4..r11 and SP 100% restored.
"""
from __future__ import annotations

from importlib import import_module
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE
from unicorn.arm_const import (
    UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6,
    UC_ARM_REG_R7, UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11,
    UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC,
)

ROOT = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(ROOT / 'tools/fw'))
v257 = import_module('verify-v257-package')
UNSQUASHFS = ROOT / 'tools/fw/unsquashfs'

TARGETS = [
    ('AE5i-v1.2', ROOT / 'dist/flashpack/ae5i-harukaze-public-v12/OTA_zip_AE5I_HARUKAZE_V1.2.zip',
     0x000B63E8, 0x02105B20, 0x021064A0),
    ('AE7-v1.1',  ROOT / 'dist/flashpack/ae7/public-v1.1/OTA_zip_AE7_HARUKAZE_V1.1.zip',
     0x000B9290, 0x01FD03E4, 0x01FCFF38),
]


def extract_so(zip_path: Path) -> bytes:
    pack = v257.read_zip(zip_path)
    sp = next(r for r in v257.ota.table(pack) if r[1] == 'spapp.')
    with tempfile.TemporaryDirectory() as td:
        sq = Path(td) / 'sp.sqfs'
        sq.write_bytes(pack[0x400 + sp[2]:0x400 + sp[2] + sp[3]])
        return subprocess.check_output([str(UNSQUASHFS), '-cat', str(sq),
                                        'lib/activity/default/libdashclustoractivity.so'])


def run_case(name: str, so: bytes, hook_va: int, cave_va: int, resolve_va: int,
             base: int, plugin_present: bool) -> None:
    mu = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
    # Map hook page, cave page, resolve page, stub page, stack page
    mapped = set()

    def ensure_map(addr: int, size: int = 0x4000):
        p0 = addr & ~0xFFF
        p1 = (addr + size + 0xFFF) & ~0xFFF
        for p in range(p0, p1, 0x1000):
            if p not in mapped:
                mu.mem_map(p, 0x1000)
                mapped.add(p)

    # Map and populate hook window & cave window (and resolve stub page)
    ensure_map(base + hook_va, 0x1000)
    mu.mem_write(base + (hook_va & ~0xFFF), so[(hook_va & ~0xFFF):(hook_va & ~0xFFF) + 0x1000])
    ensure_map(base + cave_va, 0x2000)
    cpage = cave_va & ~0xFFF
    mu.mem_write(base + cpage, so[cpage:min(len(so), cpage + 0x2000)])
    ensure_map(base + resolve_va, 0x1000)

    # Stub region for callback & return sentinel
    STUB_BASE = 0x70000000
    ensure_map(STUB_BASE, 0x2000)
    CB_ADDR = STUB_BASE + 0x100
    RET_SENTINEL = STUB_BASE + 0x200
    # Write bx lr (70 47) at resolve_va and CB_ADDR
    mu.mem_write(base + resolve_va, b'\x70\x47')
    mu.mem_write(CB_ADDR, b'\x70\x47')

    # Stack: simulate state right after `push {r4..fp, lr}; sub sp, #0x254`
    STACK_TOP = 0x60010000
    ensure_map(STACK_TOP - 0x4000, 0x4000)
    saved_regs = [0x11110004, 0x11110005, 0x11110006, 0x11110007,
                  0x11110008, 0x11110009, 0x1111000A, 0x1111000B, RET_SENTINEL | 1]
    sp_entry = STACK_TOP - 0x28  # after push of 9 regs (36B), 4B offset -> wait:
    # Make caller_sp 8-byte aligned (0x60010000), push 9 regs (36B) -> 0x6000FFDC, sub 0x254 -> 0x6000FD88 (8B aligned!)
    caller_sp = STACK_TOP
    sp_after_push = caller_sp - 36
    sp_at_hook = sp_after_push - 0x254
    assert sp_at_hook % 8 == 0
    mu.mem_write(sp_after_push, struct.pack('<9I', *saved_regs))

    THIS_PTR = 0x55AA1234
    mu.reg_write(UC_ARM_REG_R4, THIS_PTR)
    mu.reg_write(UC_ARM_REG_SP, sp_at_hook)

    obs = {'resolve_calls': 0, 'sym': None, 'resolve_sp': None, 'cb_calls': 0, 'cb_arg0': None, 'cb_sp': None}

    def on_code(uc, addr, size, user_data):
        if addr == base + resolve_va:
            obs['resolve_calls'] += 1
            obs['resolve_sp'] = uc.reg_read(UC_ARM_REG_SP)
            sym_ptr = uc.reg_read(UC_ARM_REG_R1)
            raw = bytes(uc.mem_read(sym_ptr, 32))
            obs['sym'] = raw.split(b'\x00', 1)[0].decode('ascii')
            uc.reg_write(UC_ARM_REG_R0, (CB_ADDR | 1) if plugin_present else 0)
        elif addr == CB_ADDR:
            obs['cb_calls'] += 1
            obs['cb_arg0'] = uc.reg_read(UC_ARM_REG_R0)
            obs['cb_sp'] = uc.reg_read(UC_ARM_REG_SP)

    mu.hook_add(UC_HOOK_CODE, on_code)
    mu.emu_start((base + hook_va) | 1, RET_SENTINEL, count=200)

    assert obs['resolve_calls'] == 1, f'{name}: resolve_calls={obs["resolve_calls"]}'
    assert obs['sym'] == 'harukaze_on_home_ready', f'{name}: sym={obs["sym"]!r}'
    assert obs['resolve_sp'] % 8 == 0, f'{name}: unaligned SP at hk_resolve: {hex(obs["resolve_sp"])}'
    if plugin_present:
        assert obs['cb_calls'] == 1 and obs['cb_arg0'] == THIS_PTR, f'{name}: cb={obs}'
        assert obs['cb_sp'] % 8 == 0, f'{name}: unaligned SP at callback: {hex(obs["cb_sp"])}'
    else:
        assert obs['cb_calls'] == 0, f'{name}: unexpected callback when absent'

    # Verify constructor return value & callee-saved registers & SP
    assert mu.reg_read(UC_ARM_REG_R0) == THIS_PTR, f'{name}: r0 != this'
    assert mu.reg_read(UC_ARM_REG_SP) == caller_sp, f'{name}: SP mismatch'
    for reg, want in zip(
        (UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
         UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11),
        saved_regs[:8]
    ):
        got = mu.reg_read(reg)
        assert got == want, f'{name}: reg {reg} clobbered ({hex(got)} != {hex(want)})'


def main() -> None:
    total = 0
    for name, zp, hook_va, cave_va, resolve_va in TARGETS:
        so = extract_so(zp)
        for base in (0x0, 0x40000000):
            for present in (True, False):
                run_case(name, so, hook_va, cave_va, resolve_va, base, present)
                total += 1
                print(f'PASS {name} base={hex(base)} plugin={present}')
    print(f'ALL {total}/{total} UNICORN PRELOAD TRAMPOLINE TESTS PASSED')


if __name__ == '__main__':
    main()
