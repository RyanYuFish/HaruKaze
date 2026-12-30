#!/usr/bin/env python3
"""Build an experimental .hkp (schema 1) from hk-probe."""
import glob, hashlib, io, json, os, sys, tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = sys.argv[1] if len(sys.argv) > 1 else os.path.abspath(os.path.join(HERE, '..', '..', '..', 'dist', 'koharu-e2e'))
VERSION = '0.2.0'
BIN = os.path.join(OUT, 'hk-probe')
PKG = os.path.join(OUT, f'hk-probe-{VERSION}.hkp')

for old_pkg in glob.glob(os.path.join(OUT, 'hk-probe-*.hkp')):
    if os.path.abspath(old_pkg) != os.path.abspath(PKG):
        os.remove(old_pkg)

data = open(BIN, 'rb').read()
manifest = {
    "schema": 1,
    "id": "hk-probe",
    "name": "探针",
    "version": VERSION,
    "category": "tools",
    "kind": "process",
    "description": "实验性无界面探针：写入运行标记文件后退出，用于验证 HaruKaze 应用启动链路。",
    "exec": "bin/hk-probe",
    "files": [{"path": "bin/hk-probe", "size": len(data),
               "sha256": hashlib.sha256(data).hexdigest()}]
}
m = json.dumps(manifest, ensure_ascii=False, indent=2).encode('utf-8') + b'\n'
with tarfile.open(PKG, 'w:gz', compresslevel=9) as tf:
    for name, payload in (('manifest.json', m), ('bin/hk-probe', data)):
        info = tarfile.TarInfo(name)
        info.size = len(payload)
        info.mode = 0o755 if name.startswith('bin/') else 0o644
        info.mtime = 0
        tf.addfile(info, io.BytesIO(payload))
print(PKG, os.path.getsize(PKG), 'B', hashlib.sha256(open(PKG, 'rb').read()).hexdigest())
