#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Move the drivers out of init_boot: they belong into vendor_boot.

usage: mksplit.py BOOT VENDOR_BOOT OUT_DIR

BOOT is mkboot.py's image with the early modules, VENDOR_BOOT one with the
recovery. In a normal start the bootloader only adds vendor_boot's platform
ramdisk, not the recovery's, so the modules go into the first one. Makes
OUT_DIR/vendor_boot.img, and boot.img + init_boot.img without any module.

lh7n-permissive.ko only goes to the recovery: Android must run enforcing.
"""
import os, struct, sys
import lz4.block

PAGE = 4096
OS_VERSION = 0x18000187  # must not change (key version binding)
MAGIC = 0x184C2102
up = lambda n: (n + PAGE - 1) // PAGE * PAGE
pad = lambda b: b + bytes(-len(b) % PAGE)

def unlz4(b):
    out, p = [], 0
    while p + 4 <= len(b):
        n, = struct.unpack_from('<I', b, p)
        p += 4
        if n == MAGIC:
            continue
        if not n:
            break
        out.append(lz4.block.decompress(b[p:p + n], uncompressed_size=8 << 20))
        p += n
    return b''.join(out)

def lz4l(b):
    out = [struct.pack('<I', MAGIC)]
    for i in range(0, len(b), 8 << 20):
        c = lz4.block.compress(b[i:i + (8 << 20)], mode='high_compression', compression=12, store_size=False)
        out += [struct.pack('<I', len(c)), c]
    return b''.join(out)

def cpio(b):
    """(name, raw entry) of each file, without the trailer"""
    p = 0
    while True:
        if b[p:p + 6] not in (b'070701', b'070702'):
            raise SystemExit('bad cpio at %d' % p)
        size, nlen = int(b[p + 54:p + 62], 16), int(b[p + 94:p + 102], 16)
        name = b[p + 110:p + 109 + nlen].decode()
        end = ((p + 110 + nlen + 3) & ~3) + size
        end = (end + 3) & ~3
        if name == 'TRAILER!!!':
            return
        yield name, b[p:end]
        p = end

def body(raw):
    size, n = int(raw[54:62], 16), int(raw[94:102], 16)
    start = (110 + n + 3) & ~3
    return raw[start:start + size]

def make(name, data):
    n = name.encode() + b'\0'
    b = b'070701' + b'%08X' * 13 % (900000 + len(n), 0o100644, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(n), 0) + n
    b += bytes(-len(b) % 4) + data
    return b + bytes(-len(b) % 4)

TRAILER = b'070701' + b'%08X' * 13 % (0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 11, 0) + b'TRAILER!!!\0'
TRAILER += bytes(-len(TRAILER) % 4)

boot, vendor, out = open(sys.argv[1], 'rb').read(), open(sys.argv[2], 'rb').read(), sys.argv[3]
os.makedirs(out, exist_ok=True)

ksize, rsize, osv, _ = struct.unpack_from('<4I', boot, 8)
assert boot[:8] == b'ANDROID!' and osv == OS_VERSION
start = PAGE + up(ksize)
drivers, rest = [], []
for name, raw in cpio(unlz4(boot[start:start + rsize])):
    mine = name == 'lh7n' or name == 'lh7n/modules' or name == 'lh7n/modules.list' or name.startswith('lh7n/modules/')
    if mine:
        drivers.append((name, raw))
    if not mine or name == 'lh7n':
        rest.append((name, raw))
PERMISSIVE, LIST = 'lh7n-permissive.ko', 'lib/modules/modules.load.recovery'
permissive = [body(r) for n, r in drivers if n == 'lh7n/modules/' + PERMISSIVE]
drivers = [(n, make(n, body(r).replace(PERMISSIVE.encode() + b'\n', b'')) if n == 'lh7n/modules.list' else r)
           for n, r in drivers if n != 'lh7n/modules/' + PERMISSIVE]
if any(n.endswith('.ko') for n, _ in rest):
    raise SystemExit('a module would stay in init_boot')

small = lz4l(b''.join(r for _, r in rest) + TRAILER)
h = bytearray(boot[:PAGE])
struct.pack_into('<I', h, 12, len(small))
struct.pack_into('<I', h, 1580, 0)                      # no signature
open(out + '/boot.img', 'wb').write(bytes(h) + pad(boot[PAGE:PAGE + ksize]) + pad(small))
struct.pack_into('<I', h, 8, 0)
h[44:1580] = bytes(1536)
open(out + '/init_boot.img', 'wb').write(bytes(h) + pad(small))

assert vendor[:8] == b'VNDRBOOT' and struct.unpack_from('<2I', vendor, 8) == (4, PAGE)
vsize, = struct.unpack_from('<I', vendor, 24)
hsize, dsize = struct.unpack_from('<2I', vendor, 2096)
tsize, count, esize, bsize = struct.unpack_from('<4I', vendor, 2112)
base = up(hsize)
dtb = base + up(vsize)
table = dtb + up(dsize)
conf = table + up(tsize)
entry = [bytearray(vendor[table + i * esize:table + (i + 1) * esize]) for i in range(count)]
part = []
for e in entry:
    s, o, _ = struct.unpack_from('<3I', e, 0)
    part.append(vendor[base + o:base + o + s])
assert struct.unpack_from('<I', entry[0], 8)[0] == 1    # platform: loaded in every start
old = [(n, r) for n, r in cpio(unlz4(part[0])) if not (n == 'lh7n' or n.startswith('lh7n/'))]
part[0] = lz4l(b''.join(r for _, r in old + drivers) + TRAILER)
if permissive:
    assert struct.unpack_from('<I', entry[1], 8)[0] == 2    # recovery: only loaded in recovery mode
    have, = [body(r) for n, r in cpio(unlz4(part[1])) if n == LIST]
    part[1] += lz4l(make('lib/modules/' + PERMISSIVE, permissive[0]) + make(LIST, PERMISSIVE.encode() + b'\n' + have) + TRAILER)
o = 0
for e, p in zip(entry, part):
    struct.pack_into('<2I', e, 0, len(p), o)
    o += len(p)
head = bytearray(vendor[:base])
struct.pack_into('<I', head, 24, o)
img = bytes(head) + pad(b''.join(part)) + vendor[dtb:table] + pad(b''.join(map(bytes, entry))) + vendor[conf:conf + up(bsize)]
print('vendor_boot: %d modules, %d of %d bytes, ramdisks %d -> %d' % (sum(n.endswith('.ko') for n, _ in drivers), len(img), len(vendor), vsize, o))
if len(img) > len(vendor):
    raise SystemExit('TOO BIG for the partition')
open(out + '/vendor_boot.img', 'wb').write(img.ljust(len(vendor), b'\0'))
print('init_boot, boot: %d files, 0 modules, ramdisk %d bytes' % (len(rest), len(small)))
