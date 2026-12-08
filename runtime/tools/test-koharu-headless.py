#!/usr/bin/env python3
"""Headless QEMU test: install KoHaru from inbox, launch GUI HKP, scan/clean OTA leftovers, Back exit.

Usage: test-koharu-headless.py <disk.spvd> [rounds]
Evidence is textual (serial markers). Frame is copied to /tmp/koharu-frame-<round>.ppm for the
owner's manual visual check only; no pixel-based acceptance.
"""
import os, re, shutil, socket, struct, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..'))
DISK = os.path.abspath(sys.argv[1])
LOG = '/tmp/ui-serial.log'
CONSOLE = '/tmp/ui-console.sock'
KEYS = {'S': 0xd4, 'D': 0xd3, 'B': 0xd5, 'U': 0xd2}
UD = '/media/flash/userdata'


def cfcp_frame(key_id, val):
    body = bytes.fromhex('100003010100') + struct.pack('<HII', 8, key_id, val)
    return bytes.fromhex('fe5aaaa5') + body + bytes([(~sum(body)) & 0xff]) + bytes.fromhex('a5555a')


def run_round(n):
    print(f'\n===== ROUND {n}: {DISK} =====', flush=True)
    if os.path.exists(LOG):
        os.remove(LOG)
    env = dict(os.environ, SP_VDISK=DISK)
    proc = subprocess.Popen(['bash', 'run_ui.sh'], cwd=os.path.join(ROOT, 'Gemini-Dummy'), env=env,
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    sock = None
    try:
        def size():
            return os.path.getsize(LOG) if os.path.exists(LOG) else 0

        def seg(since):
            if not os.path.exists(LOG):
                return b''
            with open(LOG, 'rb') as f:
                f.seek(since)
                return f.read()

        def wait(pat, since=0, timeout=25.0):
            rx = re.compile(pat.encode()); t0 = time.time()
            while time.time() - t0 < timeout:
                d = seg(since); m = rx.search(d)
                if m:
                    e = d.find(b'\n', m.start())
                    print('  [SERIAL]', d[m.start():e if e > 0 else m.start() + 160].decode('utf-8', 'replace').strip()[:150], flush=True)
                    return d
                time.sleep(0.12)
            raise AssertionError(f'timeout waiting for {pat}')

        def cons(cmd, marker, timeout=12.0):
            p = size()
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM); s.connect(CONSOLE)
            s.sendall(('\n' + cmd + f'; echo {marker}\"\"-END\n').encode())
            try:
                d = wait(f'\n{marker}-END', p, timeout)
            finally:
                s.close()
            return d.decode('utf-8', 'replace')

        wait(r'\[HKBOOT\] done', 0, 40.0)
        wait(r'drawZeehobar', 0, 40.0)
        for _ in range(25):
            try:
                sock = socket.create_connection(('127.0.0.1', 9123), timeout=3); break
            except OSError:
                time.sleep(0.3)
        assert sock

        def key(k, hold=0.15):
            sock.sendall(cfcp_frame(KEYS[k], 1)); time.sleep(hold); sock.sendall(cfcp_frame(KEYS[k], 3))
            print(f'  [KEY] {k}', flush=True)

        def key_until(k, pat, tries=8, timeout=3.0):
            for i in range(tries):
                p = size(); key(k)
                try:
                    wait(pat, p, timeout); return
                except AssertionError:
                    print(f'    (retry {i + 1})', flush=True)
            raise AssertionError(pat)

        # plant OTA leftovers + a protected decoy inside harukaze/
        time.sleep(4.0)
        out = cons(f'echo xx > {UD}/update.zip; dd if=/dev/zero of={UD}/GEMINI_PACK.BIN bs=1k count=64 2>/dev/null; '
                   f'echo keep > {UD}/harukaze/update.zip; [ -f {UD}/update.zip ] && [ -f {UD}/GEMINI_PACK.BIN ] && echo PLANT""OK', 'PLANT')
        assert 'PLANTOK' in out, out[-400:]
        print('  [PASS] decoys planted', flush=True)

        key_until('D', r'drawSettingbar'); key_until('D', r'keyClickDown start: 13')
        p = size(); key('S'); wait(r'\[HK\] view v0\.\d+(?:\.\d+)? created', p, 10.0); time.sleep(0.5)

        # install koharu from inbox (cat=inbox is cat 1, rows: hk-probe, hk-sysinfo, koharu)
        p = size(); key('D'); wait(r'\[HK\] op=2 zone=0', p, 4); time.sleep(0.3)
        p = size(); key('S'); wait(r'\[HK\] enter list cat=inbox', p, 4); time.sleep(0.3)
        for _ in range(2):
            p = size(); key('D'); wait(r'\[HK\] op=2 zone=1', p, 4); time.sleep(0.3)
        p = size(); key('S')
        wait(r'\[HK\] install path=.*koharu-1\.0\.0\.hkp force=0 rc=0 out=OK koharu 1\.0\.0', p, 10.0)
        print('  [PASS] koharu installed via UI', flush=True)
        if os.environ.get('KH_DEBUG'):
            print(cons(f'ls -la {UD} | grep -a "update\\|GEMINI"; KOHARU_NOGUI=1 {UD}/harukaze/apps/koharu/1.0.0/bin/koharu 2>&1 | grep -a scan', 'DBG'), flush=True)

        # navigate to system category and launch
        p = size(); key('B'); wait(r'\[HK\] list -> category', p, 4); time.sleep(0.3)
        p = size(); key('U'); wait(r'\[HK\] op=1 zone=0', p, 4); time.sleep(0.3)
        p = size(); key('S'); wait(r'\[HK\] enter list cat=system', p, 4); time.sleep(0.3)
        p = size(); key('S')
        wait(r'\[HK\] launch koharu pid=', p, 5)
        d = wait(r'\[KOHARU\] (gui ready|gfx init failed rc=\d+)|\[HK\] app exited koharu', p, 15.0)
        tail = seg(p).decode('utf-8', 'replace')
        assert '[KOHARU] gui ready' in tail, 'KoHaru GUI did not start:\n' + tail[-1500:]
        wait(r'\[KOHARU\] os=SW\.1\.01\.15 proj=AE5I', p, 5)
        wait(r'\[KOHARU\] stat cpu=\d+% mem_total_kb=[1-9]\d+', p, 5)
        wait(r'\[HK\] hkfb first frame=', p, 6)
        print('  [PASS] KoHaru GUI up, OS version + stats read', flush=True)
        time.sleep(3.0)
        if os.path.exists('/tmp/ui-frame.ppm'):
            shutil.copy('/tmp/ui-frame.ppm', f'/tmp/koharu-frame-{n}.ppm')

        # Launcher alive? (still no segv) then scan/clean via forwarded keys
        out = cons(f'ls {UD} | grep -a "GEMINI\\|update"; dd if=/dev/zero of={UD}/GEMINI_PACK.BIN bs=1k count=64 2>/dev/null; echo REPLANT""OK', 'REPL')
        print('  [INFO] pre-scan listing:', [l for l in out.splitlines() if 'GEMINI' in l or 'update' in l][:4], flush=True)
        p = size(); key('S'); wait(r'\[HK\] fwd S -> koharu', p, 4); wait(r'\[KOHARU\] scan hits=2 bytes=[1-9]\d+', p, 6)
        time.sleep(1.0)
        p = size(); key('S'); wait(r'\[KOHARU\] clean ok=2 fail=0 freed=', p, 6)
        out = cons(f'[ -f {UD}/harukaze/update.zip ] && echo KEEP""OK; [ ! -e {UD}/update.zip ] && [ ! -e {UD}/GEMINI_PACK.BIN ] && echo CLEAN""OK', 'AFTER')
        assert 'KEEPOK' in out, 'protected decoy missing: ' + out[-400:]
        assert 'CLEANOK' in out, 'leftovers not cleaned: ' + out[-400:]
        print('  [PASS] update.zip + GEMINI_PACK.BIN cleaned, harukaze/ untouched', flush=True)

        # Back: exits child, HaruKaze still responds
        p = size(); key('B')
        wait(r'\[HK\] fwd B -> koharu', p, 4); wait(r'\[HK\] app exited koharu', p, 8)
        time.sleep(0.5)
        p = size(); key('D'); wait(r'\[HK\] op=2', p, 4)
        print('  [PASS] Back closed KoHaru, HaruKaze responsive', flush=True)

        whole = seg(0)
        segv = whole.count(b'enter signal_segv'); destr = whole.count(b'Menu Destory')
        print(f'  [SUMMARY round {n}] segv={segv} menu_destory={destr}', flush=True)
        assert segv == 0 and destr == 0
    finally:
        if sock:
            sock.close()
        subprocess.run(['pkill', '-TERM', '-P', str(proc.pid)], check=False)
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        subprocess.run(['pkill', '-f', 'qemu-system-arm.*ae5i'], check=False)
        time.sleep(1.0)


if __name__ == '__main__':
    rounds = int(sys.argv[2]) if len(sys.argv) > 2 else 1
    for r in range(1, rounds + 1):
        run_round(r)
    print('\nKOHARU HEADLESS TEST PASSED', flush=True)
