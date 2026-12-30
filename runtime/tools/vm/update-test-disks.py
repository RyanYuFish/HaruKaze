#!/usr/bin/env python3
"""Refresh the two registered HaruKaze test SPVDs (spapp. only, in place).

Requires --allow-spvd-write (owner authorization for THIS run). Never creates a
third SPVD, never touches a NAND journal. Per disk:
  * inbox/ emptied, then filled with exactly: purser, doom, koharu, vbox 2.4, cf6hva 1.4
  * runtime 0.11.6 (AE5i: direct files, AE7: payload.tar.xz)
  * AE7 candidate-063: patch DashTheme01::C2 epilogue -> harukaze_on_home_ready preload cave
    (verified with capstone byte assertions + Unicorn both sym-present & sym-missing paths)
  * bootstrap.sh replaced by the test-disk policy script (spapp = source of
    truth for runtime + inbox, so a persistent instance journal cannot keep a
    stale runtime/inbox; latest apps + both themes auto-installed after hkd is up)
"""
import argparse, hashlib, importlib.util, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[4]
HK = ROOT / "HaruKaze"
SPVD_EDIT = ROOT / "Gemini-Dummy/tools/spvd_edit.py"
AE5I = HK / "dist/vm/ae5i-1.01.15-harukaze.spvd"
AE7 = HK / "dist/vm/ae7-v2.0-candidate-063.spvd"
E2E = HK / "dist/koharu-e2e"
TARGET_SO = "lib/activity/default/libdashclustoractivity.so"

PKGS = [
    HK / "dist/purser/purser-0.3.0.hkp",
    HK / "apps/doom/dist/doom-0.2.1.hkp",
    HK / "dist/koharu/koharu-1.5.0.hkp",
    HK / "dist/themes/com.harukaze.theme.vbox-2.4.0.hkp",
    HK / "dist/themes/com.harukaze.theme.cf6hva-1.4.0.hkp",
]

# AE7 candidate-063 exact offsets verified directly from SPVD libdashclustoractivity.so
AE7_HOOK_SITE = 0x000B9290
AE7_HOOK_ORIG = bytes.fromhex("20460df5157dbde8f08f00bf")
AE7_RESOLVE_VA = 0x01FCFE10
AE7_CAVE_VA = 0x01FD028C
AE7_OLD_LOAD0_SZ = 0x01FD0288
AE7_NEW_LOAD0_SZ = 0x01FD02D4
AE7_LOAD0_LIMIT = 0x01FD05F0

BOOTSTRAP = r'''#!/bin/sh
# HaruKaze test-disk bootstrap (busybox ash; started by spapp appinfo.rc LATERC service).
# Test-disk policy: the spapp copy is the source of truth for the runtime and the
# inbox, so a persistent emulator instance (nand journal) cannot keep a stale
# runtime or stale inbox files. Latest apps + themes are installed once hkd is up.
R=/media/flash/userdata/harukaze
U=/media/flash/userdata
SRC=/application/harukaze
log() { echo "[HKBOOT] $*" > /dev/console; }
n=0
until [ -d "$U" ] && touch "$U/.hk_probe" 2>/dev/null; do
  n=$((n+1))
  if [ $n -gt 30 ]; then log "userdata not writable after 30s, giving up"; exit 1; fi
  sleep 1
done
rm -f "$U/.hk_probe"
mkdir -p "$R/apps" "$R/bin" "$R/tmp" "$R/inbox" "$R/run" "$R/themes"

if [ -f "$SRC/payload.tar.xz" ]; then
  want_sz=$(wc -c < "$SRC/payload.tar.xz")
  cur_sz=""
  [ -f "$R/.payload.sz" ] && cur_sz=$(cat "$R/.payload.sz" 2>/dev/null)
  if [ "$cur_sz" = "$want_sz" ] && [ -f "$R/libharukaze.so" ] && [ -x "$R/bin/hkd" ] && [ -x "$R/bin/hk-install" ]; then
    log "payload present ($want_sz bytes)"
  else
    rm -rf "$R/tmp/unpack"
    mkdir -p "$R/tmp/unpack"
    if unxz -c "$SRC/payload.tar.xz" | tar -xf - -C "$R/tmp/unpack"; then
      if [ -f "$R/tmp/unpack/libharukaze.so" ]; then
        mv -f "$R/tmp/unpack/libharukaze.so" "$R/libharukaze.so"
      fi
      for b in hk-install hkd hk-netcheck; do
        if [ -f "$R/tmp/unpack/$b" ]; then
          chmod 0755 "$R/tmp/unpack/$b"
          mv -f "$R/tmp/unpack/$b" "$R/bin/$b"
        fi
      done
      rm -f "$R/runtime.version" /tmp/hk-reboot.flag
      echo "$want_sz" > "$R/.payload.sz"
      log "unpacked payload ($want_sz bytes)"
    else
      log "payload unpack failed"
    fi
    rm -rf "$R/tmp/unpack"
  fi
fi

if [ -f "$SRC/libharukaze.so" ]; then
  if cmp -s "$SRC/libharukaze.so" "$R/libharukaze.so"; then
    log "plugin present $R/libharukaze.so"
  else
    cp "$SRC/libharukaze.so" "$R/libharukaze.so.tmp" && mv -f "$R/libharukaze.so.tmp" "$R/libharukaze.so"
    rm -f "$R/runtime.version" /tmp/hk-reboot.flag
    log "plugin -> $R/libharukaze.so ($(wc -c < "$R/libharukaze.so") bytes)"
  fi
fi

for b in hk-install hkd hk-netcheck; do
  [ -f "$SRC/bin/$b" ] || continue
  if ! cmp -s "$SRC/bin/$b" "$R/bin/$b"; then
    cp "$SRC/bin/$b" "$R/bin/$b.tmp" && chmod 0755 "$R/bin/$b.tmp" && mv -f "$R/bin/$b.tmp" "$R/bin/$b"
    log "bin -> $R/bin/$b"
  fi
done

export LD_LIBRARY_PATH=/tmp/sp/usr/local/qt/lib:/tmp/sp/usr/local/lib:/usr/local/qt/lib:/usr/local/lib
# Mirror inbox: drop anything that is not shipped in spapp (clears stale persisted files).
for f in "$R"/inbox/*; do
  [ -e "$f" ] || continue
  base=$(basename "$f")
  if [ ! -f "$SRC/inbox/$base" ]; then
    rm -f "$f"
    log "removed stale inbox $base"
  fi
done
for h in "$SRC"/inbox/*.hkp; do
  [ -f "$h" ] || continue
  base=$(basename "$h")
  if ! cmp -s "$h" "$R/inbox/$base"; then
    cp "$h" "$R/inbox/$base.tmp" && mv -f "$R/inbox/$base.tmp" "$R/inbox/$base"
    log "staged hkp -> $R/inbox/$base"
  fi
done

ifconfig lo 127.0.0.1 up 2>/dev/null || true
if [ -x "$R/bin/hkd" ] && ! pidof hkd >/dev/null 2>&1; then
  "$R/bin/hkd" --port 10088 --root "$R" >/dev/null 2>&1 &
  sleep 1
  log "hkd started on dedicated port 10088 (HKTP/1, no SSH)"
fi

# Install the latest apps and both schema-2 themes (same-version reinstall is rejected harmlessly).
for h in "$SRC"/inbox/purser-*.hkp "$SRC"/inbox/doom-*.hkp "$SRC"/inbox/koharu-*.hkp "$SRC"/inbox/com.harukaze.theme.*.hkp; do
  [ -f "$h" ] || continue
  base=$(basename "$h")
  out=$("$R/bin/hk-install" "$h" 2>&1)
  log "install $base rc=$? $(echo "$out" | head -n 1)"
done

rm -rf "$R/tmp"/* 2>/dev/null
if [ -f "$R/apps.json" ]; then
  echo "[HKBOOT] apps.json $(tr -d ' \n' < "$R/apps.json")" > /dev/console
  echo > /dev/console
fi
log "done"
exit 0
'''


def sh(cmd):
    subprocess.run([str(c) for c in cmd], check=True)


def sha(p):
    return hashlib.sha256(Path(p).read_bytes()).hexdigest()


def load_ae5_helper():
    path = ROOT / "tools/fw/build-ae5i-harukaze-public-v12.py"
    spec = importlib.util.spec_from_file_location("ae5_v12_helper", path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def unicorn_verify_trampoline(so_bytes: bytes, hook_site: int, cave_va: int, resolve_va: int, label: str):
    """Verify patched DashTheme01::C2 epilogue in Unicorn for both sym-present and sym-missing."""
    from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE
    from unicorn.arm_const import (
        UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6,
        UC_ARM_REG_R7, UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11,
        UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC,
    )

    ret_sentinel = 0x00001000
    fake_cb = 0x00002000
    sp_base = 0x03000000
    frame_sz = 0x254
    this_ptr = 0x04001234

    for mode_present in (False, True):
        mu = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
        # Map hook region, cave/resolve region, stack, and sentinel pages
        mu.mem_map(0x00000000, 0x00004000)
        hk_page = hook_site & ~0xFFF
        mu.mem_map(hk_page, 0x4000)
        mu.mem_write(hook_site, so_bytes[hook_site:hook_site + 12])

        res_page = (min(resolve_va, cave_va) & ~0xFFF)
        res_end = ((max(resolve_va, cave_va) + 0x200 + 0xFFF) & ~0xFFF)
        mu.mem_map(res_page, res_end - res_page)
        mu.mem_write(cave_va, so_bytes[cave_va:cave_va + 0x60])
        # Stub resolve_va: mov r0, #0 / bx lr OR intercepted via hook
        mu.mem_write(resolve_va, bytes.fromhex("7047"))  # bx lr
        mu.mem_write(fake_cb, bytes.fromhex("7047"))     # bx lr

        mu.mem_map(sp_base - 0x4000, 0x8000)
        sp_entry = sp_base
        # Prepare saved {r4..r11, pc} at sp_entry + 0x254
        saved_regs = [0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, ret_sentinel | 1]
        mu.mem_write(sp_entry + frame_sz, struct.pack("<9I", *saved_regs))

        mu.reg_write(UC_ARM_REG_SP, sp_entry)
        mu.reg_write(UC_ARM_REG_R4, this_ptr)
        mu.reg_write(UC_ARM_REG_LR, 0xDEAD0001)

        seen = {"resolved_sym": None, "cb_arg": None}

        def hook_code(uc, addr, size, user_data):
            if addr == resolve_va:
                ptr = uc.reg_read(UC_ARM_REG_R1)
                raw = bytes(uc.mem_read(ptr, 32)).split(b"\x00", 1)[0]
                seen["resolved_sym"] = raw.decode("ascii", "replace")
                uc.reg_write(UC_ARM_REG_R0, (fake_cb | 1) if mode_present else 0)
            elif addr == fake_cb:
                seen["cb_arg"] = uc.reg_read(UC_ARM_REG_R0)

        mu.hook_add(UC_HOOK_CODE, hook_code)
        mu.emu_start(hook_site | 1, ret_sentinel, count=64)

        assert seen["resolved_sym"] == "harukaze_on_home_ready", f"{label}: bad sym {seen['resolved_sym']!r}"
        if mode_present:
            assert seen["cb_arg"] == this_ptr, f"{label}: bad callback arg {hex(seen['cb_arg'] or 0)}"
        else:
            assert seen["cb_arg"] is None, f"{label}: callback called when symbol absent"
        assert mu.reg_read(UC_ARM_REG_R0) == this_ptr, f"{label}: r0 != this"
        assert mu.reg_read(UC_ARM_REG_SP) == sp_entry + frame_sz + 36, f"{label}: SP unbalanced"
        assert mu.reg_read(UC_ARM_REG_R4) == 0x14 and mu.reg_read(UC_ARM_REG_R11) == 0x1B, f"{label}: callee-saved mismatch"
    print(f"[{label}] Unicorn trampoline verify PASS (sym_present=False & True)")


def patch_ae7_preload(so_path: Path) -> None:
    so = bytearray(so_path.read_bytes())
    cur_hook = bytes(so[AE7_HOOK_SITE:AE7_HOOK_SITE + 12])
    ae5 = load_ae5_helper()
    expected_tramp = ae5.make_pic_trampoline(AE7_HOOK_SITE, AE7_CAVE_VA)
    expected_cave = ae5.build_preload_cave(AE7_CAVE_VA, AE7_RESOLVE_VA)

    if cur_hook == expected_tramp and bytes(so[AE7_CAVE_VA:AE7_CAVE_VA + len(expected_cave)]) == expected_cave:
        print("[ae7] DashTheme01::C2 preload trampoline already installed")
        unicorn_verify_trampoline(bytes(so), AE7_HOOK_SITE, AE7_CAVE_VA, AE7_RESOLVE_VA, "ae7")
        return

    assert cur_hook == AE7_HOOK_ORIG, f"AE7 HOOK_SITE mismatch: {cur_hook.hex()}"
    assert bytes(so[AE7_RESOLVE_VA:AE7_RESOLVE_VA + 4]) == bytes.fromhex("30b585b0"), "AE7 hk_resolve signature mismatch"
    assert AE7_CAVE_VA + len(expected_cave) <= AE7_NEW_LOAD0_SZ <= AE7_LOAD0_LIMIT, "AE7 cave overflow"
    assert not any(so[AE7_CAVE_VA:AE7_NEW_LOAD0_SZ]), "AE7 cave region not zero"

    e_phoff = struct.unpack_from("<I", so, 0x1C)[0]
    e_phentsize = struct.unpack_from("<H", so, 0x2A)[0]
    e_phnum = struct.unpack_from("<H", so, 0x2C)[0]
    load0_off = None
    for idx in range(e_phnum):
        po = e_phoff + idx * e_phentsize
        pt, p_off, p_va, _, p_fsz, p_msz = struct.unpack_from("<6I", so, po)
        if pt == 1 and p_off == 0 and p_va == 0:
            assert p_fsz == AE7_OLD_LOAD0_SZ and p_msz == AE7_OLD_LOAD0_SZ, (
                f"Unexpected AE7 LOAD#0 size: {hex(p_fsz)}/{hex(p_msz)}"
            )
            load0_off = po
            break
    assert load0_off is not None, "AE7 PT_LOAD#0 not found"

    so[AE7_HOOK_SITE:AE7_HOOK_SITE + len(expected_tramp)] = expected_tramp
    so[AE7_CAVE_VA:AE7_CAVE_VA + len(expected_cave)] = expected_cave
    struct.pack_into("<II", so, load0_off + 16, AE7_NEW_LOAD0_SZ, AE7_NEW_LOAD0_SZ)
    final = bytes(so)
    unicorn_verify_trampoline(final, AE7_HOOK_SITE, AE7_CAVE_VA, AE7_RESOLVE_VA, "ae7")
    so_path.write_bytes(final)
    print(f"[ae7] patched DashTheme01::C2 @ {hex(AE7_HOOK_SITE)} -> cave @ {hex(AE7_CAVE_VA)} ({len(expected_cave)}B), LOAD#0 -> {hex(AE7_NEW_LOAD0_SZ)}")


def update(disk: Path, kind: str):
    work = Path(tempfile.mkdtemp(prefix=f"hk-upd-{kind}-"))
    try:
        old = work / "old.sqfs"
        sh([sys.executable, SPVD_EDIT, "extract", disk, "spapp.", old])
        dlen = old.stat().st_size
        tree = work / "tree"
        sh(["unsquashfs", "-q", "-no-xattrs", "-d", tree, old])
        if kind == "ae7":
            patch_ae7_preload(tree / TARGET_SO)
        hk = tree / "harukaze"
        inbox = hk / "inbox"
        shutil.rmtree(inbox)
        inbox.mkdir()
        for p in PKGS:
            shutil.copy2(p, inbox / p.name)
            (inbox / p.name).chmod(0o644)
        if kind == "ae7":
            shutil.copy2(E2E / "payload.tar.xz", hk / "payload.tar.xz")
            (hk / "payload.tar.xz").chmod(0o644)
        else:
            for src, dst in [("libharukaze.so", "libharukaze.so"), ("hk-install", "bin/hk-install"),
                             ("hkd", "bin/hkd"), ("hk-netcheck", "bin/hk-netcheck")]:
                shutil.copy2(E2E / src, hk / dst)
                (hk / dst).chmod(0o755)
        (hk / "bootstrap.sh").write_text(BOOTSTRAP, encoding="utf-8")
        (hk / "bootstrap.sh").chmod(0o755)
        new = work / "new.sqfs"
        sh(["mksquashfs", tree, new, "-comp", "lzo", "-Xcompression-level", "9", "-b", "32768",
            "-noappend", "-all-root", "-no-exports", "-no-xattrs", "-no-progress"])
        size = new.stat().st_size
        assert size <= dlen, f"[{kind}] spapp overflow: {size} > {dlen}"
        print(f"[{kind}] new spapp squashfs {size:,} B / {dlen:,} B (free {dlen - size:,} B)")
        sh([sys.executable, SPVD_EDIT, "replace", disk, "spapp.", new, "--inplace"])
    finally:
        shutil.rmtree(work, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--allow-spvd-write", action="store_true")
    a = ap.parse_args()
    if not a.allow_spvd_write:
        sys.exit("refusing: pass --allow-spvd-write (owner authorization required)")
    for p in PKGS + [E2E / "payload.tar.xz", E2E / "libharukaze.so", E2E / "hkd", E2E / "hk-install"]:
        if not p.is_file():
            sys.exit(f"missing {p}")
    for kind, disk in (("ae5i", AE5I), ("ae7", AE7)):
        print(f"[{kind}] before {sha(disk)}")
        update(disk, kind)
        print(f"[{kind}] after  {sha(disk)}")


if __name__ == "__main__":
    main()
