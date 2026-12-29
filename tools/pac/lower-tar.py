#!/usr/bin/env python3
"""Lower the arm64e Mach-O files of a root tar to plain arm64 (CPU without FEAT_PAuth).

  lower-tar.py TAR OUTDIR lower [MAX_SECONDS]   lower the next files (resumable: index.tsv says what is done)
  lower-tar.py TAR OUTDIR overlay OVERLAY.tar  write the lowered files as a tar with the original metadata

For each arm64e slice: every non-hint PAC word in the code sections (S_ATTR_PURE/SOME_INSTRUCTIONS) is
lowered with zeta_userland_pauth.lower(), and every CodeDirectory of the slice's LC_CODE_SIGNATURE gets its
page hashes refreshed. The Mach-O CPU subtype stays arm64e (the kernel runs it as arm64), so dyld still
uses dyld_shared_cache_arm64e. Words without an exact lowering are kept and listed in refused.tsv."""
import collections, hashlib, os, struct, sys, tarfile, time
sys.path.insert(0, os.path.dirname(__file__))
from zeta_userland_pauth import lower

TAR, OUT, MODE = sys.argv[1], sys.argv[2], sys.argv[3]
os.makedirs(os.path.join(OUT, 'files'), exist_ok=True)
INDEX = os.path.join(OUT, 'index.tsv')
done = {}
if os.path.exists(INDEX):
    for line in open(INDEX):
        p, n, words, sig = line.rstrip('\n').split('\t')
        done[p] = n
PRE = ((0xffff0000, 0xdac10000), (0xffe0fc00, 0x9ac03000), (0xfe9f0000, 0xd61f0000), (0xff200400, 0xf8200400))
ALGO = {1: 'sha1', 2: 'sha256', 3: 'sha256', 4: 'sha384'}

def slices(b):
    magic = struct.unpack_from('>I', b)[0]
    if magic in (0xcafebabe, 0xcafebabf):
        n, big = struct.unpack_from('>I', b, 4)[0], magic == 0xcafebabf
        for i in range(n):
            if big:
                cpu, sub, off, size = struct.unpack_from('>iiQQ', b, 8 + 32 * i)
            else:
                cpu, sub, off, size = struct.unpack_from('>iiII', b, 8 + 20 * i)
            yield off, size
    elif struct.unpack_from('<I', b)[0] == 0xfeedfacf:
        yield 0, len(b)

def lower_slice(b, base, refused, path):
    magic, cpu, sub, ft, ncmds, sz = struct.unpack_from('<IiiIII', b, base)
    if magic != 0xfeedfacf or cpu != 0x0100000c or sub & 0xff != 2:
        return 0, None
    words, sig, p = 0, None, base + 32
    for _ in range(ncmds):
        cmd, cs = struct.unpack_from('<II', b, p)
        if cmd == 0x19:
            for k in range(struct.unpack_from('<I', b, p + 64)[0]):
                so = p + 72 + 80 * k
                size, off = struct.unpack_from('<QI', b, so + 40)
                flags = struct.unpack_from('<I', b, so + 64)[0]
                if not flags & 0x80000400 or not off:
                    continue
                o0 = base + off
                for j, (w,) in enumerate(struct.iter_unpack('<I', bytes(b[o0:o0 + (size // 4) * 4]))):
                    for mask, val in PRE:
                        if w & mask == val:
                            break
                    else:
                        continue
                    try:
                        r = lower(w)
                    except ValueError as e:
                        refused.append((path, hex(off + 4 * j), str(e)))
                        continue
                    if r:
                        struct.pack_into('<I', b, o0 + 4 * j, r[1])
                        words += 1
        elif cmd == 0x1d:
            sig = struct.unpack_from('<II', b, p + 8)
        p += cs
    sigres = 'unsigned'
    if sig and words:
        so = base + sig[0]
        if b[so:so + 4] == b'\xfa\xde\x0c\xc0':
            sigres = []
            for i in range(struct.unpack_from('>I', b, so + 8)[0]):
                btype, boff = struct.unpack_from('>II', b, so + 12 + 8 * i)
                cd = so + boff
                if b[cd:cd + 4] != b'\xfa\xde\x0c\x02':
                    continue
                hash_off, _, _, ncode, limit = struct.unpack_from('>IIIII', b, cd + 16)
                hsize, htype, page = b[cd + 36], b[cd + 37], 1 << b[cd + 39]
                if b[cd + 39] == 0:
                    page = limit or 1
                n = 0
                for pg in range(ncode):
                    s = base + pg * page
                    e = base + min(pg * page + page, limit)
                    h = hashlib.new(ALGO[htype], bytes(b[s:e])).digest()[:hsize]
                    slot = cd + hash_off + pg * hsize
                    if b[slot:slot + hsize] != h:
                        b[slot:slot + hsize] = h
                        n += 1
                sigres.append(f'{ALGO[htype]}/{page}:{n}')
            sigres = ','.join(sigres) or 'no CD'
    elif sig:
        sigres = 'signed, unchanged'
    return words, sigres

t = tarfile.open(TAR, 'r')
if MODE == 'lower':
    budget = float(sys.argv[4]) if len(sys.argv) > 4 else 150
    t0, refused, n_new = time.time(), [], 0
    idx = open(INDEX, 'a')
    for m in t:
        if time.time() - t0 > budget:
            print('budget used, run again', file=sys.stderr); break
        if not m.isfile() or m.size < 32 or m.name in done or '/._' in '/' + m.name:
            continue
        f = t.extractfile(m)
        head = f.read(8)
        if struct.unpack_from('<I', head)[0] != 0xfeedfacf and struct.unpack_from('>I', head)[0] not in (0xcafebabe, 0xcafebabf):
            continue
        b = bytearray(head + f.read())
        total, sigs = 0, []
        for off, size in slices(b):
            w, s = lower_slice(b, off, refused, m.name)
            total += w
            if s: sigs.append(s)
        name = '-'
        if total:
            name = f'{len(done):05d}.bin'
            with open(os.path.join(OUT, 'files', name), 'wb') as o:
                o.write(b)
        done[m.name] = name
        idx.write(f'{m.name}\t{name}\t{total}\t{";".join(sigs) or "-"}\n')
        idx.flush()
        n_new += 1
    with open(os.path.join(OUT, 'refused.tsv'), 'a') as r:
        for x in refused:
            r.write('\t'.join(x) + '\n')
    print(f'{n_new} Mach-O files this run, {len(done)} total, {time.time()-t0:.0f}s', file=sys.stderr)
elif MODE == 'overlay':
    o = tarfile.open(sys.argv[4], 'w', format=tarfile.PAX_FORMAT)
    for m in t:
        n = done.get(m.name)
        if not m.isfile() or not n or n == '-':
            continue
        p = os.path.join(OUT, 'files', n)
        m2 = tarfile.TarInfo(m.name)
        m2.size, m2.mode, m2.uid, m2.gid, m2.uname, m2.gname, m2.mtime = os.path.getsize(p), m.mode, m.uid, m.gid, m.uname, m.gname, m.mtime
        with open(p, 'rb') as f:
            o.addfile(m2, f)
    o.close()
