#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Pack a ramdisk as an init_boot image (header v4, no kernel).

usage: mkinitboot.py RAMDISK IMAGE        pack
       mkinitboot.py -x IMAGE RAMDISK     take the ramdisk out again

KernelSU's patcher reads lz4, gzip and plain ramdisks, but not zstd ones.
"""
import struct, sys

OS_VERSION = 0x18000187  # same as the boot image: must not change (key version binding)
SIZE = 8 << 20

if sys.argv[1] == '-x':
    b = open(sys.argv[2], 'rb').read()
    kernel, size = struct.unpack_from('<2I', b, 8)
    if b[:8] != b'ANDROID!' or kernel:
        raise SystemExit('not an init_boot image')
    open(sys.argv[3], 'wb').write(b[4096:4096 + size])
    sys.exit()

r = open(sys.argv[1], 'rb').read()
hdr = b'ANDROID!' + struct.pack('<4I', 0, len(r), OS_VERSION, 1584) + bytes(16) + struct.pack('<I', 4) + bytes(1536 + 4)
assert len(hdr) == 1584
img = hdr.ljust(4096, b'\0') + r
img += bytes(-len(img) % 4096)
open(sys.argv[2], 'wb').write(img)
print('init_boot %d of %d bytes%s' % (len(img), SIZE, '' if len(img) <= SIZE else ': TOO BIG for the partition'))
