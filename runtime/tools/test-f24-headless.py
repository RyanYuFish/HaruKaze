#!/usr/bin/env python3
"""F24/HKTP text E2E; all disk-writing effects require explicit flags.

A temporary SPVD working file is created only after --allow-spvd-copy. Guest
NAND writes are enabled only after --allow-guest-writes and use an existing,
layout/CRC-verified per-test journal. Visual acceptance remains owner-operated.
"""
import argparse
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
KEYS = {'S': 0xd4, 'D': 0xd3, 'B': 0xd5, 'U': 0xd2, 'F': 0xd1}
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
                   ('page_size', 'oob_size', 'ppb', 'page_count', 'data_off', 'bad_count', 'part_count'))
    if actual != expected:
        raise ValueError(f'journal NAND layout does not match {disk}: {path}')


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', required=True, type=Path,
                        help='explicit registered SPVD path inside HaruKaze/dist/vm')
    parser.add_argument('--rounds', type=int, default=2)
    parser.add_argument('--allow-spvd-copy', action='store_true',
                        help='authorize a temporary SPVD working file for this invocation')
    parser.add_argument('--allow-guest-writes', action='store_true',
                        help='authorize guest NAND writes for this invocation')
    args = parser.parse_args()
    try:
        disk = args.disk.resolve(strict=True)
    except OSError as error:
        parser.error(str(error))
    if disk.parent != VM_DIR.resolve() or disk.name not in REGISTERED_DISKS:
        parser.error('--disk must name one of the registered HaruKaze/dist/vm SPVDs')
    if args.rounds < 1:
        parser.error('--rounds must be positive')
    if not args.allow_spvd_copy:
        parser.error('refusing temporary SPVD creation; pass --allow-spvd-copy for this run')
    if not args.allow_guest_writes:
        parser.error('refusing guest NAND writes; pass --allow-guest-writes for this run')
    journal = VM_DIR / f'{disk.stem}.nand.journal'
    try:
        validate_journal(journal, disk)
    except (OSError, ValueError) as error:
        parser.error(str(error))
    return args, disk, journal


def cfcp_frame(key_id, value):
    body = bytes.fromhex('100003010100') + struct.pack('<HII', 8, key_id, value)
    return bytes.fromhex('fe5aaaa5') + body + bytes([(~sum(body)) & 0xff]) + bytes.fromhex('a5555a')


def main():
    args, source_disk, journal = parse_args()
    kernel_name = 'ae5i-1.01.15-kernel.bin' if source_disk.name.startswith('ae5i-') else None
    kernel = ROOT / 'Gemini-Dummy' / 'images' / kernel_name if kernel_name else None
    if kernel is not None and not kernel.is_file():
        raise FileNotFoundError(f'required kernel is absent: {kernel}')

    for round_idx in range(1, args.rounds + 1):
        print(f'===== F24 round {round_idx}/{args.rounds}: {source_disk.name} =====', flush=True)
        sock = None
        proc = None
        with tempfile.TemporaryDirectory(prefix='harukaze-f24-') as temp_dir:
            work = Path(temp_dir)
            working_disk = work / source_disk.name
            shutil.copy2(source_disk, working_disk)
            source_hash = hashlib.sha256(source_disk.read_bytes()).hexdigest()
            log_path = work / 'soc-serial.log'
            console_path = work / 'console.sock'
            monitor_path = work / 'monitor.sock'
            env = dict(os.environ, SP_VDISK=str(working_disk),
                       HARUKAZE_TEST_DISK='1', HARUKAZE_ALLOW_SPVD_COPY='1',
                       SP_NAND_JOURNAL=str(journal), AE5I_SPVD_NAME=source_disk.name,
                       AE5I_SERIAL_LOG=str(log_path), AE5I_CONSOLE_SOCK=str(console_path),
                       AE5I_MON_SOCK=str(monitor_path), SP_FB_FRAME=str(work / 'frame.ppm'))
            if kernel is not None:
                env['SP_KERNEL'] = str(kernel)
            proc = subprocess.Popen(['bash', 'run_ui.sh'], cwd=ROOT / 'Gemini-Dummy',
                                    env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            try:
                def log_size():
                    return log_path.stat().st_size if log_path.exists() else 0

                def log_seg(since):
                    if not log_path.exists():
                        return b''
                    with log_path.open('rb') as stream:
                        stream.seek(since)
                        return stream.read()

                def wait_serial(pattern, since=0, timeout=25.0):
                    rx = re.compile(pattern.encode('utf-8'))
                    deadline = time.monotonic() + timeout
                    while time.monotonic() < deadline:
                        match = rx.search(log_seg(since))
                        if match:
                            return match
                        if proc.poll() is not None:
                            raise RuntimeError(f'QEMU exited {proc.returncode} waiting for {pattern}')
                        time.sleep(0.12)
                    raise TimeoutError(f'timed out waiting for serial pattern {pattern}')

                wait_serial(r'\[HKD\] listening on 0\.0\.0\.0:10088 protocol=HKTP/1', timeout=40)
                wait_serial(r'\[HKNET\].*port10088_status=OK', timeout=40)
                wait_serial(r'\[HKBOOT\] done', timeout=40)
                wait_serial(r'drawZeehobar', timeout=40)
                for _ in range(25):
                    try:
                        sock = socket.create_connection(('127.0.0.1', 9123), timeout=3)
                        break
                    except OSError:
                        time.sleep(0.3)
                if sock is None:
                    raise RuntimeError('failed to connect CFCP 127.0.0.1:9123')

                def send_key(name, hold=0.15):
                    sock.sendall(cfcp_frame(KEYS[name], 1))
                    time.sleep(hold)
                    sock.sendall(cfcp_frame(KEYS[name], 3))

                def key_until(name, pattern, tries=8, timeout=3.0):
                    for _ in range(tries):
                        start = log_size()
                        send_key(name)
                        try:
                            wait_serial(pattern, start, timeout)
                            return
                        except TimeoutError:
                            continue
                    raise AssertionError(f'key {name} never produced {pattern}')

                key_until('D', r'drawSettingbar')
                key_until('D', r'keyClickDown start: 13')
                start = log_size(); send_key('S')
                wait_serial(r'\[HK\] view v\d+\.\d+(?:\.\d+)? created', start, 12)
                time.sleep(0.8)
                key_until('S', r'\[HK\] enter list cat=tools items=\d+')
                start = log_size(); send_key('B'); wait_serial(r'\[HK\] list -> category', start, 5)
                start = log_size(); send_key('S'); wait_serial(r'\[HK\] enter list cat=tools items=\d+', start, 5)
                start = log_size(); send_key('S'); wait_serial(r'\[HK\] launch hk-probe pid=', start, 5)
                wait_serial(r'\[HK\] app exited hk-probe status=0', start, 8)
                start = log_size(); send_key('S', 3.25)
                wait_serial(r'\[HK\] manage open kind=app id=hk-probe', start, 7)
                start = log_size(); send_key('B'); wait_serial(r'\[HK\] manage closed -> list', start, 5)
                start = log_size(); send_key('B', 1.05)
                wait_serial(r'\[HK\] op=back_long -> direct exit', start, 5)
                wait_serial(r'changeTheme= DashTheme01', start, 7)
                data = log_seg(0)
                assert b'enter signal_segv' not in data
                assert b'Menu Destory' not in data
                assert '请回到P档'.encode() not in data
                print(f'F24 text round {round_idx} PASS', flush=True)
            finally:
                if sock is not None:
                    sock.close()
                if proc is not None and proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
            if hashlib.sha256(source_disk.read_bytes()).hexdigest() != source_hash:
                raise RuntimeError('registered SPVD changed during test')
    print(f'ALL {args.rounds} F24 text rounds passed', flush=True)


if __name__ == '__main__':
    main()
