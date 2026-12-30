#!/usr/bin/env python3
"""Build the hk-sysinfo-1.0.0.hkp test HKP application package (with custom res/icon.png)."""
import glob, hashlib, io, json, os, struct, sys, tarfile, zlib

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.abspath(os.path.join(HERE, '..', '..', '..', 'dist', 'koharu-e2e'))
VERSION = '1.0.0'
BIN = os.path.join(OUT, 'hk-sysinfo')
PKG = os.path.join(OUT, f'hk-sysinfo-{VERSION}.hkp')

for pat in ('hk-sysinfo-*.hkp',):
    for old_pkg in glob.glob(os.path.join(OUT, pat)):
        if os.path.abspath(old_pkg) != os.path.abspath(PKG):
            os.remove(old_pkg)


def make_icon_png(w=166, h=166):
    """Pure-Python RGBA PNG generator: deep slate/cyan badge with telemetry bars."""
    rows = []
    for y in range(h):
        row = bytearray([0])  # filter type 0
        for x in range(w):
            t = y / float(h - 1)
            r = int(45 * (1 - t) + 21 * t)
            g = int(127 * (1 - t) + 184 * t)
            b = int(249 * (1 - t) + 166 * t)
            in_b1 = (40 <= x <= 58) and (78 <= y <= 126)
            in_b2 = (74 <= x <= 92) and (52 <= y <= 126)
            in_b3 = (108 <= x <= 126) and (36 <= y <= 126)
            if in_b1 or in_b2 or in_b3:
                r, g, b = 255, 255, 255
            row.extend((r, g, b, 255))
        rows.append(bytes(row))
    raw = b''.join(rows)

    def chunk(tag, data):
        return struct.pack('>I', len(data)) + tag + data + struct.pack('>I', zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)
    return b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) + chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b'')


bin_data = open(BIN, 'rb').read()
icon_data = make_icon_png()

manifest = {
    "schema": 1,
    "id": "hk-sysinfo",
    "name": "系统快照",
    "version": VERSION,
    "category": "system",
    "kind": "process",
    "description": "系统诊断 HKP：采集 AE5i 内核、内存与挂载分区快照并生成诊断报告。",
    "exec": "bin/hk-sysinfo",
    "files": [
        {"path": "bin/hk-sysinfo", "size": len(bin_data), "sha256": hashlib.sha256(bin_data).hexdigest()},
        {"path": "res/icon.png",   "size": len(icon_data), "sha256": hashlib.sha256(icon_data).hexdigest()},
    ],
}
manifest_bytes = json.dumps(manifest, ensure_ascii=False, indent=2).encode('utf-8') + b'\n'

with tarfile.open(PKG, 'w:gz', compresslevel=9) as tf:
    for name, payload in (('manifest.json', manifest_bytes),
                          ('bin/hk-sysinfo', bin_data),
                          ('res/icon.png', icon_data)):
        info = tarfile.TarInfo(name)
        info.size = len(payload)
        info.mode = 0o755 if name.startswith('bin/') else 0o644
        info.mtime = 0
        tf.addfile(info, io.BytesIO(payload))

print(PKG, os.path.getsize(PKG), 'B', hashlib.sha256(open(PKG, 'rb').read()).hexdigest())
