#!/usr/bin/env python3
"""Package a HaruKaze System-Wide Theme directory into a schema-1 .hkp (kind="theme").

Usage:
  python3 make-theme-hkp.py HaruKaze/themes/vbox [--out-dir HaruKaze/dist/themes]
"""
import argparse
import gzip
import hashlib
import io
import json
import os
import re
import tarfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_OUT = ROOT / "dist" / "themes"


def sha256_bytes(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("theme_dir", type=Path)
    ap.add_argument("--out-dir", type=Path, default=DEFAULT_OUT)
    args = ap.parse_args()

    tdir = args.theme_dir.resolve()
    tjson_path = tdir / "theme.json"
    if not tjson_path.is_file():
        raise SystemExit(f"E_SCHEMA: missing {tjson_path}")

    tj = json.loads(tjson_path.read_text(encoding="utf-8"))
    tid = tj.get("id", "")
    ver = tj.get("version", "")
    name = tj.get("name", "").strip()
    desc = tj.get("description", "").strip()
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{1,47}", tid) or ".." in tid:
        raise SystemExit(f"E_SCHEMA: invalid theme id {tid!r}")
    if not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", ver):
        raise SystemExit(f"E_SCHEMA: invalid SemVer {ver!r}")
    if not (1 <= len(name) <= 24) or len(desc) > 120:
        raise SystemExit("E_SCHEMA: invalid name or description length")

    files = []
    blobs = []
    for p in sorted(tdir.rglob("*")):
        if not p.is_file() or p.name.startswith("."):
            continue
        rel = p.relative_to(tdir).as_posix()
        if rel == "manifest.json":
            continue
        data = p.read_bytes()
        mode = 0o755 if rel.startswith("home/bin/") else 0o644
        files.append({"path": rel, "size": len(data), "sha256": sha256_bytes(data)})
        blobs.append((rel, data, mode))

    if not any(f["path"] == "theme.json" for f in files):
        raise SystemExit("E_SCHEMA: theme.json not collected")

    manifest = {
        "schema": 1,
        "id": tid,
        "name": name,
        "version": ver,
        "category": "themes",
        "kind": "theme",
        "description": desc,
        "files": files,
    }
    mbytes = (json.dumps(manifest, ensure_ascii=False, indent=2) + "\n").encode("utf-8")

    args.out_dir.mkdir(parents=True, exist_ok=True)
    out_pkg = args.out_dir / f"{tid}-{ver}.hkp"
    with out_pkg.open("wb") as raw_f:
        with gzip.GzipFile(filename="", mode="wb", fileobj=raw_f, compresslevel=9, mtime=0) as gz:
            with tarfile.open(fileobj=gz, mode="w") as tf:
                for rel, data, mode in [("manifest.json", mbytes, 0o644)] + blobs:
                    info = tarfile.TarInfo(rel)
                    info.size = len(data)
                    info.mode = mode
                    info.mtime = 0
                    tf.addfile(info, io.BytesIO(data))

    raw = out_pkg.read_bytes()
    print(str(out_pkg))
    print(f"size={len(raw)} sha256={sha256_bytes(raw)}")


if __name__ == "__main__":
    main()
