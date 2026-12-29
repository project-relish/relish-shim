#!/usr/bin/env python3
"""Overlay tar(s) with the lowered shared cache, metadata from the SystemOS cryptex tar.
  dsc-overlay.py SYSOS.tar DSC_ARM64_DIR OUT_PREFIX     -> OUT_PREFIX-N.tar (split at ~1.5 GB, resumable)"""
import os, sys, tarfile, time
src, d, pre = sys.argv[1:4]
t = tarfile.open(src)
ms = [m for m in t if 'com.apple.dyld/dyld_shared_cache_arm64e' in m.name and os.path.exists(os.path.join(d, m.name.rsplit('/', 1)[1]))]
ms.sort(key=lambda m: m.name)
groups, cur, size = [], [], 0
for m in ms:
    if size + m.size > 1500 << 20 and cur:
        groups.append(cur); cur, size = [], 0
    cur.append(m); size += m.size
groups.append(cur)
t0 = time.time()
for i, g in enumerate(groups):
    out = f'{pre}-{i}.tar'
    if os.path.exists(out):
        continue
    if time.time() - t0 > 100:
        print('run again'); break
    o = tarfile.open(out + '.part', 'w', format=tarfile.PAX_FORMAT)
    for m in g:
        p = os.path.join(d, m.name.rsplit('/', 1)[1])
        ti = tarfile.TarInfo(m.name)
        ti.size, ti.mode, ti.uid, ti.gid, ti.uname, ti.gname, ti.mtime = os.path.getsize(p), m.mode, m.uid, m.gid, m.uname, m.gname, m.mtime
        with open(p, 'rb') as f:
            o.addfile(ti, f)
    o.close()
    os.replace(out + '.part', out)
    print('wrote', out, len(g), 'files')
print(len(groups), 'groups')
