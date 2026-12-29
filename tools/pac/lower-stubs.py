#!/usr/bin/env python3
"""Lower the dyld stub islands of a (PAC-lowered) arm64e shared cache.

  lower-stubs.py DSC_DIR [scan|apply]

lower-dsc.py lowers the code sections of the cache's images. The stub-island subcaches (the small
.02/.04/... files) belong to no image, so their stubs kept their PAC branch:
    adrp x17, page ; add x17, x17, off ; ldr x16, [x17] ; braa x16, x17
On a CPU without FEAT_PAuth BRAA is UNDEFINED (first iOS 26 launchd SIGILL). apply rewrites, in every
executable mapping of every cache file, each BRAA x16, x17 that follows LDR x16, [x17] into BR x16, then
refreshes the changed CodeDirectory page hashes of those files. Prints the changed files."""
import hashlib, mmap, os, struct, sys, glob, collections
d, mode = sys.argv[1], (sys.argv[2] if len(sys.argv) > 2 else 'scan')
BRAA_16_17, LDR_16_17, BR_16 = 0xd71f0a11, 0xf9400230, 0xd61f0200
changed = {}
for p in sorted(glob.glob(os.path.join(d, 'dyld_shared_cache_arm64e*'))):
    if p.endswith(('.map', '.symbols')):
        continue
    f = open(p, 'r+b' if mode == 'apply' else 'rb')
    m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_WRITE if mode == 'apply' else mmap.ACCESS_READ)
    if m[:7] != b'dyld_v1':
        continue
    off, cnt = struct.unpack_from('<II', m, 0x10)
    n, hits = 0, []
    for i in range(cnt):
        a, sz, fo, mx, ip = struct.unpack_from('<QQQII', m, off + 32 * i)
        if not ip & 4:
            continue
        # mmap.find() performs the scan in C and avoids a NumPy dependency.
        pattern = struct.pack('<II', LDR_16_17, BRAA_16_17)
        pos, end = fo, fo + sz
        while True:
            found = m.find(pattern, pos, end)
            if found < 0:
                break
            hits.append(found + 4)
            pos = found + 4
    n = len(hits)
    if mode == 'apply':
        for o in hits:
            struct.pack_into('<I', m, o, BR_16)
    if n == 0:
        continue
    changed[os.path.basename(p)] = n
    if mode != 'apply':
        print(os.path.basename(p), n, 'stubs'); continue
    # refresh page hashes
    cso, css = struct.unpack_from('<QQ', m, 0x28)
    lines = []
    if cso and m[cso:cso + 4] == b'\xfa\xde\x0c\xc0':
        count = struct.unpack_from('>I', m, cso + 8)[0]
        for b in range(count):
            btype, boff = struct.unpack_from('>II', m, cso + 12 + 8 * b)
            cd = cso + boff
            if m[cd:cd + 4] != b'\xfa\xde\x0c\x02':
                continue
            length = struct.unpack_from('>I', m, cd + 4)[0]
            hash_off, ident_off, nspecial, ncode, code_limit = struct.unpack_from('>IIIII', m, cd + 16)
            hash_size, hash_type, page_shift = m[cd + 36], m[cd + 37], m[cd + 39]
            algo = {1: 'sha1', 2: 'sha256', 3: 'sha256', 4: 'sha384'}[hash_type]
            page = 1 << page_shift
            old = hashlib.new(algo, m[cd:cd + length]).hexdigest()[:40]
            k = 0
            for pg in range(ncode):
                s = pg * page; e = min(s + page, code_limit)
                h = hashlib.new(algo, m[s:e]).digest()[:hash_size]
                slot = cd + hash_off + pg * hash_size
                if m[slot:slot + hash_size] != h:
                    m[slot:slot + hash_size] = h; k += 1
            lines.append(f'CD {btype:#x} {algo}: {k} pages rehashed, cdhash {old} -> {hashlib.new(algo, m[cd:cd+length]).hexdigest()[:40]}')
    m.flush()
    print(os.path.basename(p), n, 'stubs lowered;', '; '.join(lines) or 'no code signature')
print('total', sum(changed.values()), 'in', len(changed), 'files')
