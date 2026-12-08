#!/usr/bin/env python3
"""Build the HaruKaze framework hot-update .hkp (kind=runtime, schema 1).

This package is NOT a normal app. It is installed only by hk-install >= 0.6.2:
  - replaces /media/flash/userdata/harukaze/bin/hk-install
  - replaces /media/flash/userdata/harukaze/libharukaze.so
  - writes runtime.version and /tmp/hk-reboot.flag
A dashboard restart is required for the new libharukaze.so to be loaded.

Usage:
  make-runtime-hkp.py [--artifact-dir DIR] [--out-dir DIR] [--version X.Y.Z]

  --artifact-dir  directory containing freshly built hk-install and libharukaze.so
                  (default: HaruKaze/dist/koharu-e2e)
  --out-dir       destination for the .hkp; kept separate from the simulation
                  disk artifact dir so the e2e inbox stays unchanged
                  (default: HaruKaze/dist/runtime-update)
  --version       defaults to kRuntimeVersion in runtime/src/harukaze_view.cpp
"""
import argparse
import gzip
import hashlib
import io
import json
import os
import re
import tarfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
VIEW = os.path.join(ROOT, "runtime", "src", "harukaze_view.cpp")
DEFAULT_ARTIFACTS = os.path.join(ROOT, "dist", "koharu-e2e")
DEFAULT_OUT = os.path.join(ROOT, "dist", "runtime-update")
RUNTIME_ID = "harukaze-runtime"


def source_version():
    text = open(VIEW, "r", encoding="utf-8").read()
    m = re.search(r'kRuntimeVersion\s*=\s*"([0-9]+\.[0-9]+\.[0-9]+)"', text)
    if not m:
        raise SystemExit("E_VERSION: kRuntimeVersion not found in harukaze_view.cpp")
    return m.group(1)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--artifact-dir", default=DEFAULT_ARTIFACTS)
    ap.add_argument("--out-dir", default=DEFAULT_OUT)
    ap.add_argument("--version", default=None)
    args = ap.parse_args()

    artifacts = os.path.abspath(args.artifact_dir)
    out = os.path.abspath(args.out_dir)
    version = args.version or source_version()
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", version):
        raise SystemExit("E_VERSION: expected three-part SemVer")

    payloads = [
        ("bin/hk-install", os.path.join(artifacts, "hk-install"), 0o755),
        ("lib/libharukaze.so", os.path.join(artifacts, "libharukaze.so"), 0o644),
    ]
    files = []
    blobs = []
    for path, src, mode in payloads:
        if not os.path.isfile(src):
            raise SystemExit("E_IO: missing build artifact: " + src)
        data = open(src, "rb").read()
        if not data:
            raise SystemExit("E_IO: empty build artifact: " + src)
        files.append({"path": path, "size": len(data), "sha256": digest(data)})
        blobs.append((path, data, mode))

    manifest = {
        "schema": 1,
        "id": RUNTIME_ID,
        "name": "HaruKaze 运行时",
        "version": version,
        "category": "system",
        "kind": "runtime",
        "description": "HaruKaze 框架热更新 v%s；安装后重启仪表生效。" % version,
        "files": files,
    }
    mbytes = (json.dumps(manifest, ensure_ascii=False, indent=2) + "\n").encode("utf-8")

    os.makedirs(out, exist_ok=True)
    pkg = os.path.join(out, "%s-%s.hkp" % (RUNTIME_ID, version))
    for old in os.listdir(out):
        if old.startswith(RUNTIME_ID + "-") and old.endswith(".hkp") and old != os.path.basename(pkg):
            os.remove(os.path.join(out, old))

    with open(pkg, "wb") as raw_file:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw_file, compresslevel=9, mtime=0) as gz:
            with tarfile.open(fileobj=gz, mode="w") as tf:
                for name, data, mode in [("manifest.json", mbytes, 0o644)] + blobs:
                    info = tarfile.TarInfo(name)
                    info.size = len(data)
                    info.mode = mode
                    info.mtime = 0
                    tf.addfile(info, io.BytesIO(data))

    raw = open(pkg, "rb").read()
    print(pkg)
    print("size=%d sha256=%s" % (len(raw), digest(raw)))


if __name__ == "__main__":
    main()
