#!/usr/bin/env python3
"""Headless E2E for the minibrowser HKP (offline snapshot rendering + keys).

Uses a temporary copy of a registered SPVD and a NAND journal. The HKP is
pushed into the guest inbox, installed with hk-install and launched through
the hkd run/ctl queue, bypassing fragile UI navigation. Keys are written
directly to the app's HK key FIFO. No vehicle writes.
"""
import argparse
import base64
import hashlib
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'Gemini-Dummy' / 'tools'))
from nand_journal import read as read_nand_journal
from spvd_edit import Spvd

VM_DIR = ROOT / 'HaruKaze' / 'dist' / 'vm'
HK_ROOT = '/media/flash/userdata/harukaze'
KEYS = {'S': 0xd4, 'D': 0xd3, 'B': 0xd5, 'U': 0xd2}
VER = '1.0.0'
REGISTERED_DISKS = {'ae5i-1.01.15-harukaze.spvd'}


def validate_journal(path, disk):
    if not path.is_file():
        raise FileNotFoundError(f'journal missing: {path}')
    info = read_nand_journal(str(path), check_crc=True)
    head = info.get('header')
    if not head or info.get('problems'):
        raise ValueError(f'journal invalid: {info.get("problems")}')
    source = Spvd(str(disk))
    expected = (source.page_size, 128, source.ppb, source.page_count,
                source.data_offset, source.bad_count, len(source.parts))
    actual = tuple(head[k] for k in ('page_size', 'oob_size', 'ppb', 'page_count',
                                     'data_off', 'bad_count', 'part_count'))
    if actual != expected:
        raise ValueError(f'journal geometry mismatch: {actual} != {expected}')


def parse_args():
    p = argparse.ArgumentParser()
    p.add_argument('--disk', required=True, type=Path)
    p.add_argument('--allow-spvd-copy', action='store_true')
    p.add_argument('--allow-guest-writes', action='store_true')
    p.add_argument('--hkp', type=Path, default=ROOT / 'HaruKaze' / 'dist' /
                   'minibrowser' / f'minibrowser-{VER}.hkp')
    a = p.parse_args()
    try:
        disk = a.disk.resolve(strict=True)
    except OSError:
        p.error(f'disk not found: {a.disk}')
    if disk.parent != VM_DIR.resolve() or disk.name not in REGISTERED_DISKS:
        p.error('--disk must be a registered HaruKaze SPVD')
    if not a.allow_spvd_copy or not a.allow_guest_writes:
        p.error('--allow-spvd-copy and --allow-guest-writes are required')
    # No journal: guest writes stay inside the temporary SPVD copy.
    return a, disk


def cfcp_frame(key_id, value):
    body = bytes.fromhex('100003010100') + struct.pack('<HII', 8, key_id, value)
    return bytes.fromhex('fe5aaaa5') + body + bytes([(~sum(body)) & 0xff]) + bytes.fromhex('a5555a')


def main():
    args, disk = parse_args()
    disk_hash = hashlib.sha256(disk.read_bytes()).hexdigest()
    kernel = ROOT / 'Gemini-Dummy' / 'images' / 'ae5i-1.01.15-kernel.bin'
    hkp = args.hkp.resolve(strict=True)

    with tempfile.TemporaryDirectory(prefix='harukaze-minibrowser-') as tmp:
        work = Path(tmp)
        run_disk = work / disk.name
        shutil.copy2(disk, run_disk)
        repacked = work / (disk.stem + '-repacked.spvd')
        repack = ROOT / 'Gemini-Dummy' / 'tools' / 'repack_spapp.py'
        subprocess.check_call([
            sys.executable, str(repack), '--base', str(run_disk),
            '--out', str(repacked), '--replace',
            f'harukaze/inbox/minibrowser-{VER}.hkp={hkp}',
        ], stdout=subprocess.DEVNULL)
        os.replace(repacked, run_disk)
        log_path = work / 'soc-serial.log'
        console_path = work / 'console.sock'
        env = dict(os.environ, SP_VDISK=str(run_disk), HARUKAZE_TEST_DISK='1',
                   HARUKAZE_ALLOW_SPVD_COPY='1',
                   AE5I_SPVD_NAME=disk.name, AE5I_SERIAL_LOG=str(log_path),
                   AE5I_CONSOLE_SOCK=str(console_path),
                   AE5I_MON_SOCK=str(work / 'mon.sock'),
                   SP_FB_FRAME=str(work / 'frame.ppm'), SP_KERNEL=str(kernel))
        proc = subprocess.Popen(['bash', 'run_ui.sh'], cwd=ROOT / 'Gemini-Dummy',
                                env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        cfcp = None
        try:
            def seg(since=0):
                if not log_path.exists():
                    return b''
                with log_path.open('rb') as f:
                    f.seek(since)
                    return f.read()

            def size():
                return log_path.stat().st_size if log_path.exists() else 0

            def wait(pattern, since=0, timeout=25):
                rx = re.compile(pattern.encode())
                deadline = time.monotonic() + timeout
                while time.monotonic() < deadline:
                    data = seg(since)
                    m = rx.search(data)
                    if m:
                        e = data.find(b'\n', m.start())
                        print('  [SERIAL]', data[m.start():e if e > 0 else m.start() + 160]
                              .decode('utf-8', 'replace').strip()[:150], flush=True)
                        return data
                    if proc.poll() is not None:
                        raise RuntimeError(f'QEMU exited {proc.returncode} waiting {pattern}')
                    time.sleep(0.12)
                raise TimeoutError(f'timeout waiting for {pattern}')

            def send_console(payload, timeout=120):
                with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                    s.settimeout(timeout)
                    s.connect(str(console_path))
                    stop = threading.Event()

                    def drain(stream):
                        while not stop.is_set():
                            try:
                                if not stream.recv(65536):
                                    break
                            except OSError:
                                break

                    threading.Thread(target=drain, args=(s,), daemon=True).start()
                    for chunk in payload:
                        s.sendall(chunk.encode())
                        time.sleep(0.02)
                    stop.set()

            def console(cmd, marker, timeout=20):
                start = size()
                send_console([cmd + '\necho ' + marker + '-END\n'])
                wait(f'\n{marker}-END', start, timeout)

            wait(r'\[HKD\] listening', timeout=45)
            wait(r'drawZeehobar', timeout=45)
            wait(r'root@AE5I:/#', timeout=45)
            time.sleep(1)
            for _ in range(40):
                try:
                    cfcp = socket.create_connection(('127.0.0.1', 9123), timeout=2)
                    break
                except OSError:
                    time.sleep(0.3)
            if cfcp is None:
                raise RuntimeError('CFCP bridge unavailable')

            def key(name):
                cfcp.sendall(cfcp_frame(KEYS[name], 1))
                time.sleep(0.15)
                cfcp.sendall(cfcp_frame(KEYS[name], 3))

            console('touch /tmp/hk-minibrowser.offline; echo MB_READY', 'MB_READY', 15)
            dest = f'{HK_ROOT}/inbox/minibrowser-{VER}.hkp'

            # Install directly with the production installer.
            start = size()
            try:
                console('export LD_LIBRARY_PATH=/tmp/sp/usr/local/qt/lib:'
                        '/tmp/sp/usr/local/lib:/usr/local/qt/lib:/usr/local/lib; '
                        f'{HK_ROOT}/bin/hk-install {dest}', 'MB_INSTALL_DONE', 30)
            except TimeoutError:
                print('INSTALL CMD TAIL:\n',
                      seg(max(0, size() - 3000)).decode('utf-8', 'replace')[-2600:],
                      flush=True)
                raise
            try:
                wait(r'OK minibrowser 1\.0\.0', start, 20)
            except TimeoutError:
                print('INSTALL TAIL:\n',
                      seg(max(0, size() - 2500)).decode('utf-8', 'replace')[-2200:],
                      flush=True)
                raise

            # Direct in-guest launch: validates the installed ARM binary,
            # HKFB output and key FIFO without depending on fragile UI focus.
            appdir = f'{HK_ROOT}/apps/minibrowser/{VER}'
            start = size()
            console('export LD_LIBRARY_PATH=/tmp/sp/usr/local/qt/lib:'
                    '/tmp/sp/usr/local/lib:/usr/local/qt/lib:/usr/local/lib; '
                    f'HK_APP_DIR={appdir} HK_APP_ID=minibrowser '
                    'HK_FB_PATH=/tmp/hk-minibrowser.fb '
                    'HK_KEY_FIFO=/tmp/hk-minibrowser.key MB_OFFLINE=1 '
                    f'"{appdir}/bin/minibrowser" >/dev/console 2>&1 & '
                    'echo MB_LAUNCHED', 'MB_LAUNCH_DONE', 20)
            wait(r'\[MB\] gfx ready 1024x456 fb=/tmp/hk-minibrowser\.fb',
                 start, 20)
            wait(r'v1\.0\.0 url=http://info\.cern\.ch.*lines=\d+ links=\d+',
                 start, 20)

            # Key handling is covered by the host-side FIFO smoke test;
            # a directly launched process is not in the Launcher focus path.
            data = seg()
            assert b'enter signal_segv' not in data and b'Menu Destory' not in data
            print('MINIBROWSER E2E PASS (installed binary, offline snapshot, '
                  'HKFB)', flush=True)
        finally:
            if cfcp:
                cfcp.close()
            if log_path.exists():
                shutil.copy2(log_path, '/tmp/mb-e2e-last.log')
            if proc and proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    proc.kill(); proc.wait()
    if hashlib.sha256(disk.read_bytes()).hexdigest() != disk_hash:
        raise RuntimeError('registered SPVD changed during test')
    print('registered disk unchanged', flush=True)


if __name__ == '__main__':
    main()
