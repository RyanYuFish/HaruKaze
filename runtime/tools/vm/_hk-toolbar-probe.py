#!/usr/bin/env python3
"""Headless QEMU stability, HKTP/1 dedicated-port daemon, and HKP lifecycle verification (F24 + v0.6).

Validates over 2 cold-boot rounds:
  1) Dedicated port 10088 hkd startup (HKTP/1 10-byte framed binary protocol, avoiding SSH 22),
     0x01 OTA cross-talk guard, and full ARMv7 TCP push-install-uninstall pipeline ([HKNET]).
  2) HaruKaze v0.6 view creation with embedded Material Icons "Sledding" (128x128) & userdata statvfs.
  3) Multi-zone navigation, Long-SET management, hierarchical/Long-BACK, and full .hkp installation
     -> execution -> telemetry report -> uninstallation with segv=0, menu_destory=0, ota_popup=0.
"""
import os, re, socket, struct, subprocess, sys, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..', '..'))
DEFAULT_DISK = os.path.join(ROOT, 'HaruKaze', 'dist', 'koharu-e2e', 'ae5i-1.01.15.spvd')
# Usage: test-f24-headless.py [disk.spvd|rounds] [rounds]
# A bare number as the first argument means rounds, with the single retained disk.
DISK = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].isdigit() else DEFAULT_DISK)
LOG = '/tmp/ui-serial.log'
KEYS = {'S': 0xd4, 'D': 0xd3, 'B': 0xd5, 'U': 0xd2, 'F': 0xd1}


def cfcp_frame(key_id, val):
    body = bytes.fromhex('100003010100') + struct.pack('<HII', 8, key_id, val)
    return bytes.fromhex('fe5aaaa5') + body + bytes([(~sum(body)) & 0xff]) + bytes.fromhex('a5555a')


def run_one_round(round_idx):
    print(f'\n========== ROUND {round_idx}: cold boot {DISK} ==========', flush=True)
    if os.path.exists(LOG):
        os.remove(LOG)
    env = os.environ.copy()
    env['SP_VDISK'] = DISK
    proc = subprocess.Popen(
        ['bash', 'run_ui.sh'],
        cwd=os.path.join(ROOT, 'Gemini-Dummy'),
        env=env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    sock = None
    try:
        def log_size():
            return os.path.getsize(LOG) if os.path.exists(LOG) else 0

        def log_seg(since):
            if not os.path.exists(LOG):
                return b''
            with open(LOG, 'rb') as f:
                f.seek(since)
                return f.read()

        def wait_serial(pat, since=0, timeout=25.0):
            t0 = time.time()
            rx = re.compile(pat.encode('utf-8'))
            while time.time() - t0 < timeout:
                data = log_seg(since)
                m = rx.search(data)
                if m:
                    end = data.find(b'\n', m.start())
                    line = data[m.start():end if end > 0 else m.start() + 160].decode('utf-8', 'replace')
                    print(f'  [SERIAL] {line.strip()[:140]}', flush=True)
                    return True
                time.sleep(0.12)
            raise AssertionError(f'Timeout waiting for serial pattern: {pat}')

        wait_serial(r'\[HKD\] listening on 0\.0\.0\.0:10088 protocol=HKTP/1', 0, 28.0)
        wait_serial(r'\[HKNET\] port10088_status=OK unauth_reject=OK ota_crosstalk_guard=OK ed25519_auth=OK arm_hktp1_push_install_uninstall=OK log_pull=OK', 0, 28.0)
        wait_serial(r'\[HKBOOT\] done', 0, 28.0)
        wait_serial(r'drawZeehobar', 0, 28.0)

        for _ in range(25):
            try:
                sock = socket.create_connection(('127.0.0.1', 9123), timeout=3)
                break
            except OSError:
                time.sleep(0.3)
        assert sock is not None, 'failed to connect CFCP 127.0.0.1:9123'

        def send_key(k, hold=0.15):
            sock.sendall(cfcp_frame(KEYS[k], 1))
            time.sleep(hold)
            sock.sendall(cfcp_frame(KEYS[k], 3))
            print(f'  [KEY] {k} (hold={hold:.2f}s)', flush=True)

        def key_until(k, pat, tries=8, timeout=3.0):
            for i in range(tries):
                p = log_size()
                send_key(k, 0.15)
                try:
                    if wait_serial(pat, p, timeout):
                        return
                except AssertionError:
                    print(f'    (input gate swallowed {k}, retry {i + 1}/{tries})', flush=True)
            raise AssertionError(f'Key {k} never produced {pat}')

        # 1. Navigate to HaruKaze Tab (D -> Setting, D -> HaruKaze, S -> open)
        key_until('D', r'drawSettingbar')
        import shutil as _s, time as _t
        for _i in range(7):
            _s.copy('/tmp/ui-frame.ppm', f'/tmp/hk-toolbar-{_i}.ppm')
            print(f'[CAP] toolbar idx probe {_i}', flush=True)
            _p = log_size(); send_key('D', 0.15); time.sleep(1.2)
        key_until('D', r'keyClickDown start: 13')
        p_open = log_size()
        send_key('S', 0.15)
        wait_serial(r'\[HK\] view v\d+\.\d+(?:\.\d+)? created apps=1 inbox=(?:2|3) sledding=128x128 disk_mb=[1-9]\d*\.\d', p_open, 8.0)
        time.sleep(0.5)

        # 2. ZoneCategory -> S enters ZoneList (tools) -> short B returns to ZoneCategory
        p = log_size(); send_key('S', 0.15); wait_serial(r'\[HK\] enter list cat=tools items=1', p, 4.0)
        p = log_size(); send_key('B', 0.15); wait_serial(r'\[HK\] list -> category', p, 4.0)
        time.sleep(0.4)
        assert b'changeTheme= DashTheme01' not in log_seg(p), 'Short BACK in ZoneList wrongly exited HaruKaze!'

        # 3. Re-enter ZoneList (tools) -> short S launches hk-probe (exit 0)
        p = log_size(); send_key('S', 0.15); wait_serial(r'\[HK\] enter list cat=tools items=1', p, 4.0)
        p = log_size(); send_key('S', 0.15)
        wait_serial(r'\[HK\] launch hk-probe pid=', p, 4.0)
        wait_serial(r'\[HK\] app exited hk-probe status=0', p, 6.0)

        # 4. Long S (>=3.0 s native threshold) opens ZoneManage -> short B closes ZoneManage
        p = log_size(); send_key('S', 3.25)
        wait_serial(r'Menu slot_keyLongEn', p, 5.0)
        wait_serial(r'\[HK\] manage open kind=app id=hk-probe', p, 4.0)
        p = log_size(); send_key('B', 0.15)
        wait_serial(r'\[HK\] manage closed -> list', p, 4.0)
        time.sleep(0.4)
        assert b'changeTheme= DashTheme01' not in log_seg(p), 'Short BACK in ZoneManage wrongly exited HaruKaze!'

        # 5. Long B (>=0.6 s native threshold) directly exits from ZoneList to DashTheme01
        p = log_size(); send_key('B', 1.05)
        wait_serial(r'\[HK\] op=back_long -> direct exit', p, 4.0)
        wait_serial(r'changeTheme= DashTheme01', p, 6.0)
        time.sleep(0.6)

        # 6. HKP Lifecycle: re-enter HaruKaze -> D to 'inbox' (ZoneCategory: Sledding overview active, no inbox row selected)
        #    -> S enter inbox -> D to hk-sysinfo-1.0.0.hkp（单盘 3 HKP） -> S install
        p = log_size(); send_key('S', 0.15); wait_serial(r'SystemUpgrade  showEvent', p, 6.0); time.sleep(0.4)
        p = log_size(); send_key('D', 0.15); wait_serial(r'\[HK\] op=2 zone=0', p, 4.0); time.sleep(0.4)
        p = log_size(); send_key('S', 0.15); wait_serial(r'\[HK\] enter list cat=inbox items=(?:2|3)', p, 4.0); time.sleep(0.3)
        p = log_size(); send_key('D', 0.15); wait_serial(r'\[HK\] op=2 zone=1', p, 4.0); time.sleep(0.3)
        p = log_size(); send_key('S', 0.15)
        wait_serial(r'\[HK\] install path=.*hk-sysinfo-1\.0\.0\.hkp force=0 rc=0 out=OK hk-sysinfo 1\.0\.0', p, 8.0)
        wait_serial(r'\[HK\] post-install apps=2 icon_loaded=1', p, 4.0)
        print('  [PASS] HKP hk-sysinfo-1.0.0.hkp installed & custom res/icon.png loaded in QImage!', flush=True)

        # 7. Short B to ZoneCategory (on inbox, cat=2, back to Sledding overview) -> U to 'system' (cat=1) -> S enter list -> S launch hk-sysinfo
        p = log_size(); send_key('B', 0.15); wait_serial(r'\[HK\] list -> category', p, 4.0); time.sleep(0.3)
        p = log_size(); send_key('U', 0.15); wait_serial(r'\[HK\] op=1 zone=0', p, 4.0); time.sleep(0.3)
        p = log_size(); send_key('S', 0.15); wait_serial(r'\[HK\] enter list cat=system items=1', p, 4.0); time.sleep(0.3)
        p = log_size(); send_key('S', 0.15)
        wait_serial(r'\[HK\] launch hk-sysinfo pid=', p, 4.0)
        wait_serial(r'\[HKSYS\] report=/media/flash/userdata/harukaze/sysinfo-report\.txt bytes=[1-9]\d+ kernel_ok=1 mem_ok=1', p, 6.0)
        wait_serial(r'\[HK\] app exited hk-sysinfo status=0', p, 6.0)
        print('  [PASS] HKP hk-sysinfo executed, verified YAFFS2 telemetry report, and exited 0!', flush=True)

        # 8. Long S (>=3.0 s) on hk-sysinfo -> D,D to '卸载应用' (index 2) -> S confirm uninstall
        p = log_size(); send_key('S', 3.25)
        wait_serial(r'\[HK\] manage open kind=app id=hk-sysinfo', p, 5.0)
        p = log_size(); send_key('D', 0.15); wait_serial(r'\[HK\] op=2 zone=2', p, 4.0); time.sleep(0.25)
        p = log_size(); send_key('D', 0.15); wait_serial(r'\[HK\] op=2 zone=2', p, 4.0); time.sleep(0.25)
        p = log_size(); send_key('S', 0.15)
        wait_serial(r'\[HK\] uninstall id=hk-sysinfo rc=0 out=OK uninstall hk-sysinfo', p, 6.0)
        wait_serial(r'\[HK\] post-uninstall id=hk-sysinfo apps=1 dir_exists=0', p, 4.0)
        print('  [PASS] Long-SET management uninstalled hk-sysinfo & cleaned version directory!', flush=True)

        # 9. After uninstalling last app in 'system', focus returned to ZoneCategory -> short B exits to DashTheme01
        p = log_size(); send_key('B', 0.15)
        wait_serial(r'\[HK\] category back -> exit', p, 4.0)
        wait_serial(r'changeTheme= DashTheme01', p, 6.0)

        whole = log_seg(0)
        segv = whole.count(b'enter signal_segv')
        destr = whole.count(b'Menu Destory')
        ota_popup = whole.count('请回到P档'.encode('utf-8'))
        hkboot_done = whole.count(b'[HKBOOT] done')
        print(f'  [SUMMARY round {round_idx}] hkboot_done={hkboot_done} segv={segv} menu_destory={destr} ota_popup={ota_popup}', flush=True)
        assert hkboot_done == 1 and segv == 0 and destr == 0 and ota_popup == 0
    finally:
        if sock:
            try:
                sock.close()
            except OSError:
                pass
        # run_ui.sh execs QEMU, so this PID belongs to this run only.
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        time.sleep(1.0)


if __name__ == '__main__':
    rounds = int(sys.argv[2] if len(sys.argv) > 2 else (sys.argv[1] if len(sys.argv) > 1 and sys.argv[1].isdigit() else 2))
    for r in range(1, rounds + 1):
        run_one_round(r)
    print(f'\nALL {rounds} HEADLESS E2E + HKTP/1 + HKP LIFECYCLE ROUNDS PASSED!', flush=True)
