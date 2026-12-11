#!/usr/bin/env python3
"""adt-set-socname.py ADT "Qualcomm Snapdragon 855+": add /product product-soc-name (About This Mac's chip name,
machdep.cpu.brand_string) to an ADT made by mkadt.py, unless it is already there. Edits the file in place.
Moved out of the old tools/hotdogg-macos-boot.sh (2026-12-11) unchanged."""
import struct, sys
path, socname = sys.argv[1], sys.argv[2]
d = bytearray(open(path, 'rb').read()); done = []
def walk(o, top):
    start = o; np_, nc = struct.unpack_from('<II', d, o); o += 8; props = []
    for _ in range(np_):
        name = bytes(d[o:o + 32]).split(b'\0')[0].decode(); ln = struct.unpack_from('<I', d, o + 32)[0] & 0x7fffffff
        props.append((name, o + 36, ln)); o += 36 + ((ln + 3) & ~3)
    nm = next((bytes(d[v:v + l]).rstrip(b'\0').decode() for n, v, l in props if n == 'name'), '')
    if nm == 'product' and top and not any(n == 'product-soc-name' for n, v, l in props):
        soc = socname.encode() + b'\0'
        prop = b'product-soc-name'.ljust(32, b'\0') + struct.pack('<I', len(soc)) + soc + b'\0' * ((-len(soc)) % 4)
        d[o:o] = prop; struct.pack_into('<I', d, start, np_ + 1); o += len(prop); done.append('product-soc-name')
    for _ in range(nc):
        o = walk(o, nm == 'device-tree')
    return o
walk(0, False); open(path, 'wb').write(d); print('ADT /product:', ', '.join(done) or 'unchanged')
