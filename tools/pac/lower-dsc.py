#!/usr/bin/env python3
"""Lower a dyld shared cache from arm64e to plain arm64 for a CPU without FEAT_PAuth.

  lower-dsc.py SRC_DIR DST_DIR [copy|lower FIRST LAST|sign|report]

Stages (each resumable, for shells that stop long jobs): copy = copy missing/short files; lower FIRST LAST
= lower images FIRST..LAST-1 (idempotent: a lowered word is no longer a PAC word); sign = recompute every
code-signature page hash that differs (done/ markers per file); report = write lowering-report.txt from the
per-chunk logs. Without a stage: all of them.

Copies every cache file to DST_DIR, then rewrites each non-hint PAC instruction in the code sections
(S_ATTR_PURE_INSTRUCTIONS / SOME_INSTRUCTIONS) of every image with zeta_userland_pauth.lower(), and updates
the page hashes of every CodeDirectory in each file's code signature for the pages that changed.
Words with no exact one-word lowering are left as they are and listed (a kernel trap emulator covers them).
Writes DST_DIR/lowering-report.txt. The SRC_DIR files are only read."""
import collections, glob, hashlib, mmap, os, shutil, struct, sys
sys.path.insert(0, os.path.dirname(__file__))
from zeta_userland_pauth import lower

src, dst = sys.argv[1], sys.argv[2]
stage = sys.argv[3] if len(sys.argv) > 3 else 'all'
import json, time
T0 = time.time()
os.makedirs(dst, exist_ok=True)
names = sorted(os.path.basename(f) for f in glob.glob(os.path.join(src, 'dyld_shared_cache_arm64e*'))
               if not f.endswith(('.map', '.symbols')))
if stage in ('copy', 'all'):
    for n in names:
        s, t = os.path.join(src, n), os.path.join(dst, n)
        if not os.path.exists(t) or os.path.getsize(t) != os.path.getsize(s):
            shutil.copyfile(s + '', t + '.part')
            os.replace(t + '.part', t)
            print('copied', n, file=sys.stderr)
    if stage == 'copy':
        sys.exit(0)

mm, maps = {}, []
for n in names:
    p = os.path.join(dst, n)
    f = open(p, 'r+b')
    m = mmap.mmap(f.fileno(), 0)
    mm[n] = m
    if m[:7] != b'dyld_v1':
        continue
    off, cnt = struct.unpack_from('<II', m, 0x10)
    for i in range(cnt):
        a, sz, fo, mx, ip = struct.unpack_from('<QQQII', m, off + 32 * i)
        maps.append((a, sz, n, fo))

def at(addr):
    for a, sz, n, fo in maps:
        if a <= addr < a + sz:
            return n, fo + addr - a
    return None, None

PREFILTER = ((0xffff0000, 0xdac10000), (0xffe0fc00, 0x9ac03000), (0xfe9f0000, 0xd61f0000), (0xff200400, 0xf8200400))
changed = collections.defaultdict(set)      # file -> set of changed file offsets (word granular)
counts, refused = collections.Counter(), []
main = 'dyld_shared_cache_arm64e'
m = mm[main]
img_off, img_cnt = struct.unpack_from('<II', m, 0x1c0)
seen_sections = set()
first, last = (int(sys.argv[4]), min(int(sys.argv[5]), img_cnt)) if stage == 'lower' else (0, img_cnt if stage == 'all' else 0)
if stage == 'lower':
    print('images', img_cnt, file=sys.stderr)
for i in range(first, last):
    addr, _, _, poff, _ = struct.unpack_from('<QQQII', m, img_off + 32 * i)
    path = m[poff:m.find(b'\0', poff)].decode()
    hn, ho = at(addr)
    if hn is None:
        continue
    hm = mm[hn]
    ncmds = struct.unpack_from('<I', hm, ho + 16)[0]
    p = ho + 32
    for _ in range(ncmds):
        cmd, cs = struct.unpack_from('<II', hm, p)
        if cmd == 0x19:
            for k in range(struct.unpack_from('<I', hm, p + 64)[0]):
                so = p + 72 + 80 * k
                saddr, ssize = struct.unpack_from('<QQ', hm, so + 32)
                if not struct.unpack_from('<I', hm, so + 64)[0] & 0x80000400 or saddr in seen_sections:
                    continue
                seen_sections.add(saddr)
                cn, co = at(saddr)
                if cn is None:
                    continue
                cm = mm[cn]
                for j, (w,) in enumerate(struct.iter_unpack('<I', cm[co:co + (ssize // 4) * 4])):
                    for mask, val in PREFILTER:
                        if w & mask == val:
                            break
                    else:
                        continue
                    try:
                        r = lower(w)
                    except ValueError as e:
                        refused.append((path, hex(saddr + 4 * j), str(e)))
                        continue
                    if r:
                        o = co + 4 * j
                        struct.pack_into('<I', cm, o, r[1])
                        changed[cn].add(o)
                        counts[r[0]] += 1
        p += cs
    if i % 500 == 0:
        print(f'image {i}/{img_cnt}', file=sys.stderr)

if stage == 'lower':
    for x in mm.values():
        x.flush()
    os.makedirs(os.path.join(dst, 'chunks'), exist_ok=True)
    with open(os.path.join(dst, 'chunks', f'{first:05d}-{last:05d}.json'), 'w') as f:
        json.dump({'counts': counts, 'refused': refused, 'sections': len(seen_sections)}, f)
    print(f'lowered images {first}..{last}: {sum(counts.values()):,} words, {time.time()-T0:.0f}s', file=sys.stderr)
    sys.exit(0)

if stage == 'report':
    counts, refused, nsec = collections.Counter(), [], 0
    for c in sorted(glob.glob(os.path.join(dst, 'chunks', '*.json'))):
        j = json.load(open(c)); counts.update(j['counts']); refused += j['refused']; nsec += j['sections']
    seen_sections = range(nsec)
    sig_report = [open(x).read().strip() for x in sorted(glob.glob(os.path.join(dst, 'done', '*.sig')))]

# Code signatures: refresh every page hash that no longer matches, in every CodeDirectory.
if stage in ('sign', 'all'):
  sig_report = []
  os.makedirs(os.path.join(dst, 'done'), exist_ok=True)
  for n in names:
    cm = mm[n]
    marker = os.path.join(dst, 'done', n + '.sig')
    if cm[:7] != b'dyld_v1' or os.path.exists(marker):
        continue
    if time.time() - T0 > 140:
        print('time budget used; run sign again', file=sys.stderr)
        break
    cso, css = struct.unpack_from('<QQ', cm, 0x28)
    if not cso or cm[cso:cso + 4] != b'\xfa\xde\x0c\xc0':
        open(marker, 'w').write(f'{n}: no code signature\n')
        continue
    count = struct.unpack_from('>I', cm, cso + 8)[0]
    for b in range(count):
        btype, boff = struct.unpack_from('>II', cm, cso + 12 + 8 * b)
        cd = cso + boff
        if cm[cd:cd + 4] != b'\xfa\xde\x0c\x02':
            continue
        length = struct.unpack_from('>I', cm, cd + 4)[0]
        hash_off, ident_off, nspecial, ncode, code_limit = struct.unpack_from('>IIIII', cm, cd + 16)
        hash_size, hash_type, platform, page_shift = cm[cd + 36], cm[cd + 37], cm[cd + 38], cm[cd + 39]
        algo = {1: 'sha1', 2: 'sha256', 3: 'sha256', 4: 'sha384'}.get(hash_type)
        page = 1 << page_shift
        old_cdhash = hashlib.new(algo, cm[cd:cd + length]).hexdigest()[:40]
        pages = []
        for pg in range(ncode):
            start = pg * page
            end = min(start + page, code_limit)
            h = hashlib.new(algo, cm[start:end]).digest()[:hash_size]
            slot = cd + hash_off + pg * hash_size
            if cm[slot:slot + hash_size] != h:
                cm[slot:slot + hash_size] = h
                pages.append(pg)
        new_cdhash = hashlib.new(algo, cm[cd:cd + length]).hexdigest()[:40]
        line = (f'{n}: CD type {btype:#x} {algo} page {page}: {len(pages)} pages rehashed, '
                f'cdhash {old_cdhash} -> {new_cdhash}')
        sig_report.append(line)
        cm.flush()
        with open(marker, 'a') as mk:
            mk.write(line + '\n')
    if not os.path.exists(marker):
        open(marker, 'w').write(f'{n}: no CodeDirectory\n')
  if stage == 'sign':
    sys.exit(0)
for x in mm.values():
    x.flush()

with open(os.path.join(dst, 'lowering-report.txt'), 'w') as r:
    r.write(f'lowered {sum(counts.values()):,} PAC instructions in {len(seen_sections):,} code sections\n')
    for k, v in counts.most_common():
        r.write(f'  {k:8s} {v:,}\n')
    r.write(f'left as they are (no one-word lowering): {len(refused)}\n')
    for x in refused:
        r.write('  ' + ' '.join(x) + '\n')
    r.write('\ncode signatures:\n' + '\n'.join(sig_report) + '\n')
print(open(os.path.join(dst, 'lowering-report.txt')).read()[:3000])
