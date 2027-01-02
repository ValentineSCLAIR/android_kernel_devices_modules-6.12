#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Split the modules into vendor_boot and vendor_dlkm, with the lists Android's loader reads.

usage: mkdlkm.py MODULES_LIST MODULE_DIR[,MODULE_DIR] OUT_DIR
MODULES_LIST is mkboot.py's list, in load order. Makes OUT_DIR/vendor_boot/lib/modules,
OUT_DIR/vendor_dlkm (contents of the partition) and OUT_DIR/file_contexts.
"""
import glob, os, re, shutil, sys

listing, dirs, out = sys.argv[1:4]
here = os.path.dirname(os.path.abspath(__file__))
norm = lambda s: re.sub(r'\.ko$', '', s).replace('-', '_')

late, by_name = set(), set()
for l in open(here + '/modules.late'):
    l = l.split('#')[0].strip()
    if l:
        late.add(l.lstrip('@'))
        if l[0] == '@':
            by_name.add(l[1:])

path = {}
for d in dirs.split(','):
    for f in sorted(glob.glob(d + '/*.ko')):
        path.setdefault(norm(os.path.basename(f)), f)
order = [norm(l.strip()) for l in open(listing) if l.strip()]
info = {}
for m in order:
    b = open(path[m], 'rb').read()
    tag = lambda t: [x.decode() for x in re.findall(rb'(?<=\0)' + t + rb'=([^\0]*)(?=\0)', b'\0' + b)]
    info[m] = dict(dep=[norm(x) for x in ','.join(tag(b'depends')).split(',') if x],
                   alias=tag(b'alias'), soft=tag(b'softdep'))

def closure(m, group):
    """All modules m needs within its group, the direct ones first, as depmod does"""
    seen, todo = [], list(info[m]['dep'])
    while todo:
        d = todo.pop(0)
        if d in group:
            if d in seen:
                seen.remove(d)
            seen.append(d)
            todo += info[d]['dep']
    return seen

def write(name, group, prefix, dest):
    os.makedirs(dest, exist_ok=True)
    base = {m: os.path.basename(path[m]) for m in group}
    for m in group:
        shutil.copyfile(path[m], dest + '/' + base[m])
    load = [m for m in group if m not in by_name]
    w = lambda n, lines: open(dest + '/' + n, 'w', newline='\n').write(''.join(l + '\n' for l in lines))
    w('modules.load', [base[m] for m in load])
    w('modules.dep', ['%s%s:%s' % (prefix, base[m], ''.join(' ' + prefix + base[d] for d in closure(m, group))) for m in group])
    w('modules.alias', ['# Aliases extracted from modules themselves.'] + ['alias %s %s' % (a, m) for m in group for a in info[m]['alias']])
    soft = []
    for m in group:
        for s in info[m]['soft']:
            words = s.split()
            keep = [x for x in words if x.endswith(':') or norm(x.split(':')[-1]) in group]
            if any(not x.endswith(':') for x in keep):
                soft.append('softdep %s %s' % (m, ' '.join(keep)))
    w('modules.softdep', ['# Soft dependencies extracted from modules themselves.'] + soft)
    # What the loader does: each module after the ones it needs
    done = set()
    for m in load + [x for x in group if x in by_name]:
        for d in reversed(closure(m, group)):
            miss = [x for x in info[d]['dep'] if x in group and x not in done]
            if miss:
                raise SystemExit('%s: %s would load before %s' % (name, d, miss))
            done.add(d)
        done.add(m)
    print('%s: %d modules, %d in modules.load, %.1f MB' % (name, len(group), len(load), sum(os.path.getsize(path[m]) for m in group) / 1e6))
    return base

early = [m for m in order if m not in late]
for m in early:
    for d in info[m]['dep']:
        if d in late:
            raise SystemExit('early module %s needs %s from vendor_dlkm' % (m, d))
# The SELinux rules before the files that they are for
second = sorted((m for m in order if m in late), key=lambda m: m != 'oplus_sepolicy')
shutil.rmtree(out, ignore_errors=True)
vb = out + '/vendor_boot/lib/modules'
write('vendor_boot', early, '/lib/modules/', vb)
shutil.copyfile(vb + '/modules.load', vb + '/modules.load.recovery')
write('vendor_dlkm', second, '/vendor_dlkm/lib/modules/', out + '/vendor_dlkm/lib/modules')
os.makedirs(out + '/vendor_dlkm/etc')
shutil.copyfile(here + '/vendor_dlkm.prop', out + '/vendor_dlkm/etc/build.prop')
for n in 'fs_config_dirs', 'fs_config_files':
    open(out + '/vendor_dlkm/etc/' + n, 'w').close()
open(out + '/file_contexts', 'w', newline='\n').write('''/.* u:object_r:vendor_file:s0
/etc(/.*)? u:object_r:vendor_configs_file:s0
''')
