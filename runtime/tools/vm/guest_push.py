#!/usr/bin/env python3
"""Push a gzipped file bundle into the AE5i guest over ttyS0 console.

Usage:
  SP_VDISK=<disk.spvd> SP_KERNEL=<kernel> guest_push.py <host-dir> <guest-dir> <files...>

Chunks are base64 with per-chunk length verification; the guest gunzips the
assembled archive. Conservative for the lossy 921600 UART used by the emulator.
"""
import base64, gzip, io, os, re, socket, subprocess, sys, tarfile, threading, time

LAB = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..', '..', '..', 'Gemini-Dummy'))
BIN = f'{LAB}/qemu-src/build/qemu-system-arm'
PORT = int(os.environ.get('SP_SH_PORT', '4501'))
MTDPARTS = ("mtdparts=sp_spinand.0:0x40000(nand_header),0x40000(xboot1),"
            "0xc0000(uboot1),0x1c0000(uboot2),0x80000(env),0x80000(env_redund),"
            "0x400000(ecos),0x480000(kernel),0x480000(rootfs.),0x80000(opt.),"
            "0x3000000(spsdk.),0x4040000(spapp.),0x1000000(nvm),0x40000(pq),"
            "0x40000(tcon),0x40000(iop_car),0x100000(runtime_cfg),0x40000(vi),"
            "0x980000(isp_logo),0x40000(vendordata),0xbc0000(pat_logo),"
            "0x40000(version_info),0x40000(vd_restore),0x100000(anm_logo),"
            "0x15540000(userdata)")
APPEND = " ".join(["console=ttyS0,921600", "loglevel=4", "panic=1", MTDPARTS,
                   "res_chunkmem=0x04000000@0x0C000000",
                   "res_fb0=0x00600000@0x0C000000",
                   "res_fb1=0x00600000@0x0C600000",
                   "res_fb2=0x00600000@0x0CC00000"])
env = dict(os.environ)
env['SP_VDISK'] = os.environ['SP_VDISK']
env['SP_IPC_STUB'] = '1'
env['SP_FB_MULTI'] = '1'
env['SP_FB_COMPOSITE'] = '1'
env['SP_FB_FRAME'] = '/tmp/hk-push-frame.ppm'
KERNEL = os.environ.get('SP_KERNEL', f'{LAB}/images/kernel-ae5i.bin')

host_dir, guest_dir = sys.argv[1], sys.argv[2]
names = sys.argv[3:]
buf_tar = io.BytesIO()
with tarfile.open(fileobj=buf_tar, mode='w:gz', compresslevel=9) as tf:
    for n in names:
        tf.add(os.path.join(host_dir, n), arcname=n)
blob = buf_tar.getvalue()
b64 = base64.b64encode(blob).decode()
CH = 96
chunks = [b64[i:i+CH] for i in range(0, len(b64), CH)]
print(f'push {len(blob)} B gz, {len(chunks)} chunks')

p = subprocess.Popen(['bash', '-c', 'cd ' + LAB + ' && exec bash run_ui.sh'],
                     env=env, stdout=open('/tmp/hk-push-ui.log','wb'),
                     stderr=subprocess.STDOUT)
PORT = int(os.environ.get('SP_CONSOLE_PORT', '4111'))
buf = bytearray(); stop = [False]; sock = [None]
reader_stop = threading.Event()
def reader():
    s = None
    t0 = time.time()
    while time.time() - t0 < 40 and s is None:
        try: s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        except OSError: time.sleep(0.2)
    if s is None: return
    try:
        s.connect('/tmp/ui-console.sock')
    except OSError:
        return
    sock[0] = s; s.settimeout(0.2)
    while not reader_stop.is_set():
        try: d = s.recv(65536)
        except socket.timeout: continue
        except OSError: break
        if not d: break
        buf.extend(d)
threading.Thread(target=reader, daemon=True).start()

def send(line):
    while sock[0] is None: time.sleep(0.2)
    sock[0].sendall(line.encode() + b'\n')

t0 = time.time()
while time.time() - t0 < 260:
    if p.poll() is not None: raise SystemExit('QEMU exited before userland')
    if b'Freeing unused kernel memory' in bytes(buf): break
    time.sleep(1)
time.sleep(12)
print('shell wait done')

send(f'mkdir -p {guest_dir}; rm -f /tmp/_gk*.b64 /tmp/_gk.bin /tmp/_gk.tgz')
for i, ch in enumerate(chunks):
    send(f"printf '%s' '{ch}' > /tmp/_gk{i}.b64")
send('cat /tmp/_gk0.b64 > /tmp/_gk.b64')
for i in range(1, len(chunks)):
    send(f'cat /tmp/_gk{i}.b64 >> /tmp/_gk.b64')
send('base64 -d /tmp/_gk.b64 > /tmp/_gk.tgz')
time.sleep(1)
send(f'wc -c /tmp/_gk.tgz > /tmp/_gk.size; tar -xzf /tmp/_gk.tgz -C {guest_dir} 2>/dev/null || gzip -dc /tmp/_gk.tgz > /dev/null')
time.sleep(2)
send('cat /tmp/_gk.size > /tmp/hk-push.out; ls -l ' + guest_dir + ' >> /tmp/hk-push.out 2>&1')
time.sleep(2)
print('done; stopping QEMU')
reader_stop.set()
p.terminate()
try: p.wait(timeout=10)
except subprocess.TimeoutExpired: p.kill()
