#!/usr/bin/env python3
"""boot-swap-kernel.py IN.img KERNEL OUT.img - the same boot image (header v2) with only its kernel replaced (for
the menu images: a new shim Image, the payload, DTB and boot-args kept). 2026-11-30: to test a shim by itself."""
import hashlib, struct, sys
HDR = "<8s10I16s512s32s1024sIQIIQ"
src, kern, out = sys.argv[1:4]
b = open(src, "rb").read()
f = list(struct.unpack_from(HDR, b, 0))
if f[0] != b"ANDROID!" or f[9] != 2:
    sys.exit("not a v2 boot image")
page = f[8]
pad = lambda n: (n + page - 1) // page * page
ksz, rsz, ssz = f[1], f[3], f[5]
rdsz, rdoff, hsz, dsz = f[15], f[16], f[17], f[18]
o = page
o += pad(ksz); ramdisk = b[o:o + rsz]
o += pad(rsz); second = b[o:o + ssz]
o += pad(ssz); rdtbo = b[o:o + rdsz]
o += pad(rdsz); dtb = b[o:o + dsz]
k = open(kern, "rb").read()
f[1] = len(k)
sha = hashlib.sha1()
for blob in (k, ramdisk, second, rdtbo, dtb):
    sha.update(blob); sha.update(struct.pack("<I", len(blob)))
f[13] = sha.digest() + b"\0" * 12
hdr = struct.pack(HDR, *f)
body = hdr + b"\0" * (page - len(hdr))
for blob in (k, ramdisk, second, rdtbo, dtb):
    body += blob + b"\0" * (pad(len(blob)) - len(blob))
open(out, "wb").write(body)
print(f"{out}: kernel {ksz} -> {len(k)} bytes; ramdisk {rsz}, dtb {dsz} kept")
