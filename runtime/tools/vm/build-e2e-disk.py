#!/usr/bin/env python3
"""Build the self-contained HaruKaze e2e simulation test disk (1.01.15 base).

Starts from the read-only golden 1.01.15 image (never modifies it) and produces
HaruKaze/dist/koharu-e2e/ae5i-1.01.15.spvd (the single retained HaruKaze SPVD)
whose spapp. carries:
  lib/activity/default/libdashclustoractivity.so  (F24: entry Tab + plugin hook + short/long operator thunks)
  res/AE4i/tabbar_harukaze_{nor,sel}.png          (Tab 6 toolbar icons)
  appinfo.rc                                      (+ harukaze_boot LATERC disabled/oneshot service)
  harukaze/bootstrap.sh, libharukaze.so, bin/{hk-install,hkd,hk-netcheck}, inbox/*.hkp
Also runs prepare_guest_init.py on the output draft disk so ae5i_emu launches immediately
without repacking rootfs. on first boot.
Usage: build-e2e-disk.py --out REGISTERED.spvd --allow-spvd-write [--base GOLDEN.spvd] [--artifact-dir DIR]

The output must already exist under HaruKaze/dist/vm. The explicit flag is
required because this tool writes an SPVD; it never creates a new test disk.
"""
import argparse, hashlib, os, shutil, subprocess, sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..', '..', '..'))
REPACK = os.path.join(ROOT, 'Gemini-Dummy', 'tools', 'repack_spapp.py')
PREPARE_INIT = os.path.join(ROOT, 'Gemini-Dummy', 'tools', 'prepare_guest_init.py')
GOLDEN = os.path.join(ROOT, 'Gemini-Dummy', 'images', 'ae5i-1.01.15.spvd')
FACTORY_RC = os.path.join(ROOT, 'dist', 'hk-re', '10115', 'spapp', 'appinfo.rc')
BOOTSTRAP = os.path.join(HERE, '..', 'firmware', 'bootstrap.sh')
ART_DIR = os.path.join(ROOT, 'HaruKaze', 'art')


def sha(p):
    h = hashlib.sha256()
    with open(p, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''):
            h.update(b)
    return h.hexdigest()


ap = argparse.ArgumentParser()
ap.add_argument('--allow-spvd-write', action='store_true',
                help='authorize updating an existing registered test SPVD')
ap.add_argument('--base', default=GOLDEN, help='read-only 1.01.15 golden SPVD')
ap.add_argument('--out', required=True, help='existing registered SPVD under HaruKaze/dist/vm')
ap.add_argument('--artifact-dir', default=os.path.join(ROOT, 'HaruKaze', 'dist', 'koharu-e2e'))
ap.add_argument('--firmware-so', default=os.path.join(ROOT, 'HaruKaze', 'dist', 'koharu-e2e', 'libdashclustoractivity-f24.so'))
ap.add_argument('--appinfo', default=FACTORY_RC, help='appinfo.rc from the simulation base')
a = ap.parse_args()
out = os.path.abspath(a.out)
vm_dir = os.path.abspath(os.path.join(ROOT, 'HaruKaze', 'dist', 'vm'))
if not a.allow_spvd_write:
    ap.error('--allow-spvd-write is required to modify an SPVD')
if not out.startswith(vm_dir + os.sep) or not os.path.isfile(out):
    ap.error('--out must be an existing registered SPVD under HaruKaze/dist/vm')
if not out.endswith('.spvd'):
    ap.error('--out must name an SPVD')

a.out = out
art = a.artifact_dir
payload = os.path.join(art, 'spapp-payload')
if os.path.isdir(payload):
    shutil.rmtree(payload)
for d in ('harukaze/bin', 'harukaze/inbox'):
    os.makedirs(os.path.join(payload, d))

with open(a.appinfo, encoding='utf-8') as source:
    rc = source.read()
assert 'harukaze_boot' not in rc and rc.splitlines().count('on app_laterc') == 1
rc = (
    rc.replace('on app_laterc\n', 'on app_laterc\n    start harukaze_boot\n', 1).rstrip('\n')
    + '\n\n'
    + 'service harukaze_boot /bin/sh /application/harukaze/bootstrap.sh\n'
    + '    disabled\n'
    + '    oneshot\n'
)
open(os.path.join(payload, 'appinfo.rc'), 'w', encoding='utf-8').write(rc)
shutil.copy(BOOTSTRAP, os.path.join(payload, 'harukaze', 'bootstrap.sh'))
os.chmod(os.path.join(payload, 'harukaze', 'bootstrap.sh'), 0o755)
for src, dst in (('libharukaze.so', 'harukaze/libharukaze.so'),
                 ('hk-install', 'harukaze/bin/hk-install'),
                 ('hkd', 'harukaze/bin/hkd'),
                 ('hk-netcheck', 'harukaze/bin/hk-netcheck')):
    shutil.copy(os.path.join(art, src), os.path.join(payload, dst))
    os.chmod(os.path.join(payload, dst), 0o755)

inbox = sorted(f for f in os.listdir(art) if f.endswith('.hkp'))
assert inbox, 'no .hkp package in ' + art
for f in inbox:
    shutil.copy(os.path.join(art, f), os.path.join(payload, 'harukaze', 'inbox', f))

icon_nor = os.path.join(ART_DIR, 'tabbar_harukaze_nor.png')
icon_sel = os.path.join(ART_DIR, 'tabbar_harukaze_sel.png')
assert os.path.isfile(icon_nor) and os.path.isfile(icon_sel), 'missing HaruKaze tabbar icons'

reps = [
    '--replace', 'lib/activity/default/libdashclustoractivity.so=' + a.firmware_so,
    '--replace', 'res/AE4i/tabbar_harukaze_nor.png=' + icon_nor,
    '--replace', 'res/AE4i/tabbar_harukaze_sel.png=' + icon_sel,
    '--replace', 'appinfo.rc=' + os.path.join(payload, 'appinfo.rc'),
]
for rel in ('bootstrap.sh', 'libharukaze.so', 'bin/hk-install', 'bin/hkd', 'bin/hk-netcheck'):
    reps += ['--replace', 'harukaze/%s=%s' % (rel, os.path.join(payload, 'harukaze', rel))]
for f in inbox:
    reps += ['--replace', 'harukaze/inbox/%s=%s' % (f, os.path.join(payload, 'harukaze', 'inbox', f))]

tmp = a.out + '.tmp'
if os.path.exists(tmp):
    os.remove(tmp)
cmd = [sys.executable, REPACK, '--base', a.base, '--out', tmp] + reps
print(' '.join(cmd), flush=True)
subprocess.check_call(cmd)
subprocess.check_call([sys.executable, PREPARE_INIT, tmp])
os.replace(tmp, a.out)

print('e2e disk:', a.out, os.path.getsize(a.out), 'B sha256', sha(a.out))
for rel in ('appinfo.rc', 'harukaze/bootstrap.sh', 'harukaze/libharukaze.so',
            'harukaze/bin/hk-install', 'harukaze/bin/hkd', 'harukaze/bin/hk-netcheck'):
    print('  %-28s %s' % (rel, sha(os.path.join(payload, rel))))
for f in inbox:
    print('  %-28s %s' % ('harukaze/inbox/' + f, sha(os.path.join(payload, 'harukaze', 'inbox', f))))
print('  %-28s %s' % ('libdashclustoractivity.so', sha(a.firmware_so)))
