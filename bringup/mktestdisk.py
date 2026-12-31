#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Make a disk with a 'super' partition holding two erofs partitions, for QEMU.

usage: mktestdisk.py OUT
DLKM=FILE adds a vendor_dlkm partition, and an ext4 metadata with FILE as init expects it.
"""
import os, struct, subprocess, sys, tempfile

out = sys.argv[1]
run = lambda *a: subprocess.run(a, check=True, stdout=subprocess.DEVNULL)
SUPER = 48 << 20
FIRST = 2048  # sectors
imgs = []
with tempfile.TemporaryDirectory() as t:
    third = (('vendor_dlkm_a', 'etc/build.prop'),) if os.environ.get('DLKM') else ()
    for name, prop in (('system_a', 'system/build.prop'), ('vendor_a', 'build.prop')) + third:
        os.makedirs(os.path.dirname('%s/%s/%s' % (t, name, prop)), exist_ok=True)
        open('%s/%s/%s' % (t, name, prop), 'w').write('ro.test=%s\n' % name)
        open('%s/%s/big' % (t, name), 'wb').write(os.urandom(6 << 20))
        for x in ('dev', 'proc', 'sys', 'vendor', 'vendor_dlkm', 'etc', 'bin', 'config'):
            os.makedirs('%s/%s/%s' % (t, name, x), exist_ok=True)
        open('%s/%s/etc/fstab.mt6789' % (t, name), 'w').write('/dev/block/by-name/userdata /data f2fs x y\n')
        open('%s/%s/bin/thermal_core' % (t, name), 'w').write('original')
        os.makedirs('%s/%s/system_ext/etc/init' % (t, name))
        open('%s/%s/system_ext/etc/init/oplusHmbirdBpfManager.rc' % (t, name), 'w').write(
            'service oplusHmbirdBpfManager /x\n    user root\n\non boot\n    setprop a 1\n')
        run('mkfs.erofs', t + '/' + name + '.img', t + '/' + name)
        b = open(t + '/' + name + '.img', 'rb').read()
        imgs.append((name, b + b'\0' * (-len(b) % 4096)))
sup = bytearray(SUPER)
at, parts, extents = FIRST, b'', b''
n = 0
for name, b in imgs:
    # Two extents with a gap, like a partition that was resized
    half = len(b) // 8192 * 4096
    pieces = [x for x in (b[:half], b[half:]) if x]
    parts += struct.pack('<36sIIII', name.encode(), 1, n, len(pieces), 0)
    for x in pieces:
        sup[at * 512:at * 512 + len(x)] = x
        extents += struct.pack('<QIQI', len(x) // 512, 0, at, 0)
        at += len(x) // 512 + 2048
        n += 1
tables = parts + extents
hdr = struct.pack('<IHHI32sI32s', 0x414c5030, 10, 2, 256, b'', len(tables), b'')
hdr += struct.pack('<III', 0, len(imgs), 52) + struct.pack('<III', len(parts), n, 24)
hdr += struct.pack('<III', len(tables), 0, 48) + struct.pack('<III', len(tables), 0, 64)
# Only the backup geometry, as on the phone
sup[8192:8196] = struct.pack('<I', 0x616c4467)
sup[12288:12288 + 256 + len(tables)] = hdr.ljust(256, b'\0') + tables
with open(out, 'wb') as f:
    f.truncate(SUPER + ((45 if os.environ.get('DLKM') else 25) << 20))
run('sgdisk', '-n', '1:2048:+48M', '-c', '1:super', '-n', '2:0:+1M', '-c', '2:misc', '-n', '3:0:+16M', '-c', '3:userdata', '-n', '4:0:+1M', '-c', '4:nvdata', '-n', '5:0:+%dM' % (20 if os.environ.get('DLKM') else 1), '-c', '5:metadata', '-n', '6:0:+1M', '-c', '6:frp', out)
with open(out, 'r+b') as f:
    f.seek(1 << 20)
    f.write(sup)
    f.seek(49 << 20)
    f.write(b'lh7n-misc')
    f.seek(50 << 20)
    with tempfile.NamedTemporaryFile() as u:
        u.truncate(16 << 20)
        run('mkfs.ext4', '-q', '-F', u.name)
        f.write(open(u.name, 'rb').read())
    f.seek(66 << 20)
    f.write(b'lh7n-nvdata')
    f.seek(67 << 20)
    if os.environ.get('DLKM'):
        with tempfile.TemporaryDirectory() as t, tempfile.NamedTemporaryFile() as u:
            os.mkdir(t + '/lh7n')
            open(t + '/lh7n/vendor_dlkm.img', 'wb').write(open(os.environ['DLKM'], 'rb').read())
            u.truncate(20 << 20)
            run('mkfs.ext4', '-q', '-F', '-d', t, u.name)
            f.write(open(u.name, 'rb').read())
    else:
        f.write(b'lh7n-metadata')
