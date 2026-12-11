#!/usr/bin/env python3
"""payload-reboard.py - move an existing SWEETXNU payload's kernel to another phone's ADT (2026-11-28).

  payload-reboard.py SOURCE.img|payload.bin INDEX NEW.adt OUT.bin --cmdline "..."

SOURCE: a boot image whose ramdisk holds SWEETXNU payloads (a menu image: payload INDEX, 0 = iOS 27, 1 = macOS 27,
each on a 4 KiB boundary) or a bare payload. The kernel segments are kept byte for byte (mkpayload.py already applied
their chained fixups, unslid, so they do not depend on where the RAM is); the ADT at the end is replaced, and the
header's ADT offset/size, phys_base/mem_size (from the new ADT's /chosen dram-base/dram-size, as mkpayload.py takes
them) and command line are rewritten. For when the kernel Mach-O is not at hand (hotdogg's first iOS image: the
kernel that runs on guacamole, from its newest menu image). Writes nothing to a phone.
"""
import argparse, os, struct, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mkpayload  # noqa: E402

HDR = "<8s10I16s512s32s1024sIQIIQ"


def payloads(blob):
    if blob[:8] == b"ANDROID!":
        f = struct.unpack_from(HDR, blob, 0)
        ksz, rsz, page = f[1], f[3], f[8]
        off = page * (1 + (ksz + page - 1) // page)
        blob = blob[off:off + rsz]
    out, o = [], 0
    while o < len(blob):
        if blob[o:o + 8] == b"SWEETXNU":
            nsegs, = struct.unpack_from("<I", blob, o + 12)
            adt_off, adt_size = struct.unpack_from("<QQ", blob, o + 0x20)
            end = o + adt_off + adt_size
            out.append(blob[o:end])
            o = (end + 4095) & ~4095
        else:
            o += 4096
    return out


ap = argparse.ArgumentParser(description=__doc__)
ap.add_argument("source"); ap.add_argument("index", type=int); ap.add_argument("adt"); ap.add_argument("out")
ap.add_argument("--cmdline", required=True)
a = ap.parse_args()
pays = payloads(open(a.source, "rb").read())
if a.index >= len(pays):
    sys.exit(f"{a.source}: {len(pays)} SWEETXNU payload(s), no index {a.index}")
p = bytearray(pays[a.index])
magic, version, nsegs = struct.unpack_from("<8sII", p, 0)
virt_base, entry, adt_off, adt_size, kernel_end, old_base, old_size = struct.unpack_from("<7Q", p, 0x10)
assert magic == b"SWEETXNU" and version == 1
for i in range(nsegs):	# the ADT must be the last thing in the payload, after every segment
    _, _, foff, fsize = struct.unpack_from("<4Q", p, mkpayload.SEG_TABLE + 32 * i)
    assert foff + fsize <= adt_off, "a segment lies after the ADT"
new_adt = open(a.adt, "rb").read()
base, size = mkpayload.adt_dram(new_adt)
out = p[:adt_off] + new_adt
out += b"\0" * (-len(out) & 0xf)
struct.pack_into("<7Q", out, 0x10, virt_base, entry, adt_off, len(new_adt), kernel_end, base, size)
cl = a.cmdline.encode()
if len(cl) >= mkpayload.BOOT_LINE_LENGTH:
    sys.exit(f"command line is {len(cl)} bytes, the payload holds {mkpayload.BOOT_LINE_LENGTH - 1}")
out[mkpayload.CMDLINE:mkpayload.CMDLINE + mkpayload.BOOT_LINE_LENGTH] = cl + b"\0" * (mkpayload.BOOT_LINE_LENGTH - len(cl))
open(a.out, "wb").write(out)
print(f"{a.out}: {len(out)} B, kernel {nsegs} segments kept (entry {entry:#x}), RAM {old_base:#x}+{old_size:#x} -> "
      f"{base:#x}+{size:#x}, ADT {adt_size} -> {len(new_adt)} B")
