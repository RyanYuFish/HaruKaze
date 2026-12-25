#!/usr/bin/env python3
"""Headless Chrome Dino E2E with explicit SPVD/journal write authorization.

Mirrors test-koharu-headless.py governance: registered disk only, explicit
--allow-spvd-copy / --allow-guest-writes flags, journal checked before launch.
The script pushes dino-1.2.1.hkp into the guest inbox over the console, installs
and launches it through the HaruKaze UI, then verifies jump/duck/exit by serial
markers.  It does NOT read frame pixels as a pass criterion.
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
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'Gemini-Dummy' / 'tools'))
from nand_journal import read as read_nand_journal
from spvd_edit import Spvd

VM_DIR = ROOT / 'HaruKaze' / 'dist' / 'vm'
KEYS = {'S': 0xd4, 'D': 0xd3, 'B': 0xd5, 'U': 0xd2}
DINO_VER = '1.2.1'
USERDATA = '/media/flash/userdata'
INBOX = USERDATA + '/harukaze/inbox'
REGISTERED_DISKS = {'ae5i-1.01.15-harukaze.spvd', 'ae7-v2.0-candidate-063.spvd'}


def validate_journal(path: Path, disk: Path) -> None:
    if not path.is_file():
        raise FileNotFoundError(f'journal not initialized; explicit authorization required: {path}')
    info = read_nand_journal(str(path), check_crc=True)
    head = info.get('header')
    if not head or info.get('problems'):
        raise ValueError(f'journal CRC/header validation failed: {path}: {info.get("problems")}')
    source = Spvd(str(disk))
    expected = (source.page_size, 128, source.ppb, source.page_count,
                source.data_offset, source.bad_count, len(source.parts))
    actual = tuple(head[k] for k in
                   ('page_size', 'oob_size', 'ppb', 'page_count',
                    'data_off', 'bad_count', 'part_count'))
    if actual != expected:
        raise ValueError(f'journal geometry mismatch: {actual} != {expected}')


def parse_args():
    p = argparse.ArgumentParser()
    p.add_argument('--disk', required=True, type=Path,
                   help='registered SPVD under HaruKaze/dist/vm')
    p.add_argument('--rounds', type=int, default=1)
    p.add_argument('--allow-spvd-copy', action='store_true')
    p.add_argument('--allow-guest-writes', action='store_true')
    p.add_argument('--hkp', type=Path,
                   default=ROOT / 'HaruKaze' / 'dist' / 'dino' / 'dino-1.2.1.hkp')
    args = p.parse_args()
    try:
        disk = args.disk.resolve(strict=True)
    except OSError:
        p.error(f'disk not found: {args.disk}')
    if disk.parent != VM_DIR.resolve() or disk.name not in REGISTERED_DISKS:
        p.error('--disk must be one of the registered HaruKaze/dist/vm SPVDs')
    if args.rounds < 1:
        p.error('--rounds must be positive')
    if not args.allow_spvd_copy:
        p.error('--allow-spvd-copy is required for this test')
    if not args.allow_guest_writes:
        p.error('--allow-guest-writes is required for this test')
    hkp = args.hkp.resolve(strict=True)
    journal = VM_DIR / f'{disk.stem}.nand.journal'
    try:
        validate_journal(journal, disk)
    except (OSError, ValueError) as e:
        p.error(str(e))
    return args, disk, journal, hkp


def cfcp_frame(key_id: int, value: int) -> bytes:
    body = bytes.fromhex('100003010100') + struct.pack('<HII', 8, key_id, value)
    return bytes.fromhex('fe5aaaa5') + body + bytes([(~sum(body)) & 0xff]) + bytes.fromhex('a5555a')


def main():
    args, disk, journal, hkp = parse_args()
    disk_hash = hashlib.sha256(disk.read_bytes()).hexdigest()
    kernel = ROOT / 'Gemini-Dummy' / 'images' / 'ae5i-1.01.15-kernel.bin' if disk.name.startswith('ae5i-') else None
    if kernel is not None and not kernel.is_file():
        raise FileNotFoundError(f'required kernel absent: {kernel}')

    for round_idx in range(1, args.rounds + 1):
        print(f'===== DINO round {round_idx}: {disk.name} =====', flush=True)
        proc = None
        sock = None
        with tempfile.TemporaryDirectory(prefix='harukaze-dino-') as temp_dir:
            work = Path(temp_dir)
            run_disk = work / disk.name
            shutil.copy2(disk, run_disk)
            log_path, console_path, monitor_path = (
                work / n for n in ('soc-serial.log', 'console.sock', 'monitor.sock'))
            env = dict(os.environ, SP_VDISK=str(run_disk), HARUKAZE_TEST_DISK='1',
                       HARUKAZE_ALLOW_SPVD_COPY='1', SP_NAND_JOURNAL=str(journal),
                       AE5I_SPVD_NAME=disk.name, AE5I_SERIAL_LOG=str(log_path),
                       AE5I_CONSOLE_SOCK=str(console_path), AE5I_MON_SOCK=str(monitor_path),
                       SP_FB_FRAME=str(work / 'frame.ppm'))
            if kernel is not None:
                env['SP_KERNEL'] = str(kernel)
            proc = subprocess.Popen(['bash', 'run_ui.sh'], cwd=ROOT / 'Gemini-Dummy', env=env,
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                def seg(since=0):
                    if not log_path.exists():
                        return b''
                    with log_path.open('rb') as stream:
                        stream.seek(since)
                        return stream.read()

                def size():
                    return log_path.stat().st_size if log_path.exists() else 0

                def wait(pattern, since=0, timeout=25.0):
                    rx = re.compile(pattern.encode())
                    deadline = time.monotonic() + timeout
                    while time.monotonic() < deadline:
                        data = seg(since)
                        match = rx.search(data)
                        if match:
                            end = data.find(b'\n', match.start())
                            line = data[match.start():end if end > 0 else match.start() + 160]
                            print('  [SERIAL]', line.decode('utf-8', 'replace').strip()[:150], flush=True)
                            return data
                        if proc.poll() is not None:
                            raise RuntimeError(f'QEMU exited {proc.returncode}, waiting for {pattern}')
                        time.sleep(0.12)
                    raise TimeoutError(f'timeout waiting for {pattern}')

                def console(cmd, marker, timeout=20.0):
                    start = size()
                    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as stream:
                        stream.settimeout(30)
                        stream.connect(str(console_path))
                        stream.sendall(cmd.encode() + f'\necho {marker}""-END\n'.encode())
                    data = wait(f'\n{marker}-END', start, timeout)
                    return data.decode('utf-8', 'replace')

                wait(r'\[HKD\] listening on 0\.0\.0\.0:10088 protocol=HKTP/1', timeout=40)
                wait(r'drawZeehobar', timeout=40)
                for _ in range(25):
                    try:
                        sock = socket.create_connection(('127.0.0.1', 9123), timeout=3)
                        break
                    except OSError:
                        time.sleep(0.3)
                if sock is None:
                    raise RuntimeError('failed to connect CFCP 127.0.0.1:9123')

                def key(name, hold=0.15):
                    sock.sendall(cfcp_frame(KEYS[name], 1))
                    time.sleep(hold)
                    sock.sendall(cfcp_frame(KEYS[name], 3))

                def key_until(name, pattern, tries=8, timeout=3):
                    for _ in range(tries):
                        start = size()
                        key(name)
                        try:
                            wait(pattern, start, timeout)
                            return
                        except TimeoutError:
                            continue
                    raise AssertionError(pattern)

                # --- push HKP: 96-char base64 lines in a quoted heredoc.
                # Long single lines push the guest TTY into shell continuation.
                blob = base64.b64encode(hkp.read_bytes()).decode()
                lines = [blob[i:i + 96] for i in range(0, len(blob), 96)]
                dest = f'{INBOX}/dino-1.2.1.hkp'
                with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as stream:
                    stream.settimeout(30)
                    stream.connect(str(console_path))
                    stream.sendall(f'mkdir -p {INBOX}; rm -f {dest} /tmp/_dino.b64\n'.encode())
                    stream.sendall(b"cat > /tmp/_dino.b64 <<'DINO_B64_EOF'\n")
                    for i, line in enumerate(lines):
                        stream.sendall((line + '\n').encode())
                        if (i + 1) % 8 == 0:
                            time.sleep(0.05)
                    stream.sendall(b'DINO_B64_EOF\n')
                    stream.sendall(f'base64 -d /tmp/_dino.b64 > {dest} && '
                                   'echo DINO_PUSH_OK; echo DINO_PUSH_END\n')
                start = size()
                wait(r'DINO_PUSH_OK', start, 20)

                # --- UI: inbox -> install dino (sorted first) -> tools -> launch
                key_until('D', r'drawSettingbar')
                key_until('D', r'keyClickDown start: 13')
                start = size(); key('S'); wait(r'\[HK\] view v\d+\.\d+(?:\.\d+)? created', start, 12)
                start = size(); key('D'); wait(r'\[HK\] op=2 zone=0', start, 4)
                start = size(); key('S'); wait(r'\[HK\] enter list cat=inbox', start, 4)

                installed = False
                for offset in range(4):
                    for _ in range(offset):
                        start = size(); key('D'); wait(r'\[HK\] op=2 zone=1', start, 4)
                    start = size(); key('S')
                    try:
                        wait(r'\[HK\] install path=.*dino-1\.0\.0\.hkp force=0 rc=0 out=OK Chrome Dino 1\.0\.0',
                             start, 12)
                        installed = True
                        break
                    except TimeoutError:
                        continue
                assert installed, 'dino HKP was not installed from inbox'

                start = size(); key('B'); wait(r'\[HK\] list -> category', start, 4)
                entered = False
                for ups in range(2, 6):
                    for _ in range(ups):
                        start = size(); key('U'); wait(r'\[HK\] op=1 zone=\d+', start, 4)
                    start = size(); key('S')
                    try:
                        wait(r'\[HK\] enter list cat=tools', start, 4)
                        entered = True
                        break
                    except TimeoutError:
                        key('B'); wait(r'\[HK\] list -> category', size(), 4)
                assert entered, 'could not enter tools category'

                start = size(); key('S'); wait(r'\[HK\] launch dino pid=', start, 5)
                tail = wait(r'\[DINO\] (gui ready|gfx init failed rc=\d+)|\[HK\] app exited dino', start, 18)
                assert b'[DINO] gui ready' in tail, tail[-1200:]
                wait(r'\[HK\] hkfb first frame=', start, 8)

                # --- gameplay: start/jump, hold-to-duck, jump again, exit
                start = size(); key('U')
                wait(r'\[DINO\] start #\d+ hi=\d+', start, 5)
                wait(r'\[DINO\] jump #\d+ y=\d+', start, 5)

                start = size(); key('D', hold=0.6)
                wait(r'\[DINO\] duck on', start, 5)
                wait(r'\[DINO\] duck off', start, 5)

                time.sleep(0.8)   # let the dino land before the next jump
                start = size(); key('U')
                wait(r'\[DINO\] jump #\d+ y=\d+', start, 5)

                start = size(); key('B')
                wait(r'\[HK\] app exited dino', start, 8)
                wait(r'\[DINO\] exit score=\d+ hi=\d+', size() - 4096, 5)

                data = seg()
                assert b'enter signal_segv' not in data and b'Menu Destory' not in data
                assert (work / 'frame.ppm').exists(), 'no composited frame captured'
                print(f'DINO text round {round_idx} PASS', flush=True)
            finally:
                if sock:
                    sock.close()
                if proc and proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=8)
                    except subprocess.TimeoutExpired:
                        proc.kill(); proc.wait()
        if hashlib.sha256(disk.read_bytes()).hexdigest() != disk_hash:
            raise RuntimeError('registered SPVD changed during test')
    print(f'ALL {args.rounds} DINO text rounds passed', flush=True)


if __name__ == '__main__':
    main()
