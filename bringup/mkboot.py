#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Build the LH7n bring-up boot image (header v4, gzip kernel, lz4 ramdisk).

usage: mkboot.py INIT IMAGE_GZ MODULE_DIR[,MODULE_DIR] OUT_DIR
SKIP_MODULES leaves modules of modules.want out.
SPLIT=1 loads the modules of modules.late last, as with vendor_boot and vendor_dlkm.
DLKM=vendor_dlkm.img (with SPLIT) leaves those to that image, which init expects on
/metadata; they stay in the ramdisk as a fallback.
TREES=DIR[,DIR] adds files to the ramdisk, CMDLINE sets the kernel command line,
NAME sets the image name.
"""
import glob, os, re, shutil, struct, subprocess, sys, zlib

init, kernel, dirs, out = sys.argv[1:5]
here = os.path.dirname(os.path.abspath(__file__))
OS_VERSION = 0x18000187  # same as the stock boot image: must not change (key version binding)
BOOT_SIZE = 64 << 20

mods = {}
for d in dirs.split(','):
    for f in sorted(glob.glob(d + '/*.ko')):
        b = open(f, 'rb').read()
        dep = re.search(rb'\0depends=([^\0]*)\0', b)
        deps = [x.replace('-', '_') for x in dep[1].decode().split(',') if x] if dep else []
        mods.setdefault(os.path.basename(f)[:-3].replace('-', '_'), (f, deps))

lines = [l.split('#')[0].strip() for l in open(here + '/modules.want')]
want = [l for l in lines if l and not l.startswith('!')]
want = [n for n in want if n not in os.environ.get('SKIP_MODULES', '').split()]
want += os.environ.get('EXTRA_MODULES', '').split()  # tests only
never = {l[1:] for l in lines if l.startswith('!')}
order, state = [], {}

def add(n, by):
    if n in never:
        raise SystemExit('%s needs excluded module %s' % (by, n))
    if n not in mods:
        raise SystemExit('module %s (for %s) was not built' % (n, by))
    if state.get(n) == 1:
        raise SystemExit('dependency loop at ' + n)
    if n in state:
        return
    state[n] = 1
    for d in mods[n][1]:
        add(d, n)
    state[n] = 2
    order.append(n)

for n in want:
    add(n, 'modules.want')
if os.environ.get('SPLIT'):
    late = {l.split('#')[0].strip().lstrip('@') for l in open(here + '/modules.late')}
    for n in order:
        if n not in late and late.intersection(mods[n][1]):
            raise SystemExit('early module %s needs a late one' % n)
    order.sort(key=lambda n: n in late)

ino = 0
def entry(name, mode, data=b''):
    global ino
    ino += 1
    nm = name.encode() + b'\0'
    v = (ino, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(nm), 0)
    h = b'070701' + b''.join(b'%08X' % x for x in v) + nm
    h += b'\0' * (-len(h) % 4)
    return h + data + b'\0' * (-len(data) % 4)

files = [os.path.basename(mods[n][0]) for n in order]
c = entry('lh7n', 0o040755) + entry('lh7n/modules', 0o040755)
for n in order:
    c += entry('lh7n/modules/' + os.path.basename(mods[n][0]), 0o100644, open(mods[n][0], 'rb').read())
if os.environ.get('DLKM'):
    b = open(os.environ['DLKM'], 'rb').read()
    n = sum(m not in late for m in order)
    c += entry('lh7n/modules.list', 0o100644, ('\n'.join(files[:n]) + '\n').encode())
    c += entry('lh7n/modules.late', 0o100644, ('\n'.join(files[n:]) + '\n').encode())
    c += entry('lh7n/dlkm', 0o100644, b'%d %08x\n' % (len(b), zlib.crc32(b)))
    print('early modules %d, left to vendor_dlkm %d' % (n, len(files) - n))
else:
    c += entry('lh7n/modules.list', 0o100644, ('\n'.join(files) + '\n').encode())
for tree in filter(None, os.environ.get('TREES', '').split(',')):
    for root, dirs, names in os.walk(tree):
        dirs.sort()
        rel = os.path.relpath(root, tree).replace(os.sep, '/')
        if rel != '.':
            c += entry(rel, 0o040755)
        for n in sorted(names):
            p = n if rel == '.' else rel + '/' + n
            c += entry(p, 0o100750 if p == 'init.android' else 0o100644, open(os.path.join(root, n), 'rb').read())
c += entry('init', 0o100755, open(init, 'rb').read())
c += entry('TRAILER!!!', 0)
c += b'\0' * (-len(c) % 512)
os.makedirs(out, exist_ok=True)
open(out + '/ramdisk.cpio', 'wb').write(c)
if shutil.which('lz4'):
    subprocess.run(['lz4', '-l', '-9', '-f', '-q', out + '/ramdisk.cpio', out + '/ramdisk.lz4'], check=True)
else:
    import lz4.block
    z = struct.pack('<I', 0x184c2102)
    for o in range(0, len(c), 8 << 20):
        b = lz4.block.compress(c[o:o + (8 << 20)], mode='high_compression', store_size=False)
        z += struct.pack('<I', len(b)) + b
    open(out + '/ramdisk.lz4', 'wb').write(z)
r, k = open(out + '/ramdisk.lz4', 'rb').read(), open(kernel, 'rb').read()
pad = lambda b: b + b'\0' * (-len(b) % 4096)
hdr = b'ANDROID!' + struct.pack('<4I', len(k), len(r), OS_VERSION, 1584) + bytes(16) + struct.pack('<I', 4) + os.environ.get('CMDLINE', '').encode().ljust(1536, b'\0') + struct.pack('<I', 0)
assert len(hdr) == 1584
img = pad(hdr) + pad(k) + pad(r)
if len(img) > BOOT_SIZE:
    raise SystemExit('image too big')
open(out + '/' + os.environ.get('NAME', 'lh7n-test-boot.img'), 'wb').write(img)
open(out + '/modules.list', 'w').write('\n'.join(files) + '\n')
print('modules %d, ramdisk %d -> %d, image %d bytes' % (len(order), len(c), len(r), len(img)))
