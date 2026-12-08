#!/usr/bin/env python3
"""Add the bilingual SET hint to the pinned v25.8 HaruKaze toolbar."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

from elftools.elf.elffile import ELFFile

BASE_SHA256 = '86a557668b0d243dc377dca84222ddd7ae5ced8c4b069c896903d963aca50e17'
BASE = 0x2106200
SOURCE = Path(__file__).with_name('f25-hint.S')
WINDOWS = (
    (0x00c, 0x00e, bytes.fromhex('07d8')),
    (0x030, 0x084, bytes.fromhex('00bf') * 42),
    (0x668, 0x700, bytes(152)),
    (0x88c, 0x8d0, bytes(68)),
)


def patch(original: bytes) -> bytes:
    if hashlib.sha256(original).hexdigest() != BASE_SHA256:
        raise ValueError('Expected the pinned v25.8 HaruKaze library')
    with tempfile.TemporaryDirectory(prefix='f25-hint-') as temp:
        obj = Path(temp) / 'f25-hint.o'
        subprocess.run(['clang', '-target', 'armv7-linux-gnueabihf', '-c',
                        SOURCE, '-o', obj], check=True)
        with obj.open('rb') as f:
            elf = ELFFile(f)
            if any(s['sh_type'] in ('SHT_REL', 'SHT_RELA') for s in elf.iter_sections()):
                raise ValueError('Hint code must be position independent without relocations')
            code = elf.get_section_by_name('.text').data()
    if len(code) > WINDOWS[-1][1]:
        raise ValueError('Hint strings overlap the existing F20 sentinel')

    result = bytearray(original)
    remaining = bytearray(code)
    for start, stop, expected in WINDOWS:
        if original[BASE + start:BASE + stop] != expected:
            raise ValueError(f'Unexpected existing bytes in window {BASE + start:#x}')
        fragment = code[start:stop]
        result[BASE + start:BASE + start + len(fragment)] = fragment
        remaining[start:start + len(fragment)] = bytes(len(fragment))
    if any(remaining):
        raise ValueError('Assembler emitted bytes outside the allowed windows')
    return bytes(result)


def main() -> None:
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument('base', type=Path)
    cli.add_argument('output', type=Path)
    args = cli.parse_args()
    if args.base.resolve() == args.output.resolve():
        cli.error('output must differ from base')
    patched = patch(args.base.read_bytes())
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(patched)
    print(hashlib.sha256(patched).hexdigest(), args.output)


if __name__ == '__main__':
    main()
