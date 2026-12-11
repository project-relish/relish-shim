#!/usr/bin/env python3
"""mkrelishboot.py: one boot image (boot_b) holding one or more OS payloads, compressed, behind the boot menu.

  mkrelishboot.py STOCK_boot.img SHIM.Image OUT.img --payload ios=payload-ios.bin --payload macos=payload-macos.bin

Each --payload is a SWEETXNU payload (mkpayload.py). By default each one is stored as RELISHZ1: a 64-byte header
naming the OS and the payload's RAM window, then the payload as raw DEFLATE; the shim (shim/loader.c, inflate.c)
inflates it at the top of that window and boots it, and the menu shows the OSes the image holds (shim.c). The shim
must be new enough to know RELISHZ1 (2026-12-11); --no-compress stores plain payloads for older shims (then the
order is the menu's: iOS first, macOS second). ABL leaves ~46 MiB for the ramdisk: a bigger one is refused.

--config FILE adds the image's settings (shim/bootopts.h: android=0|1, menu titles, opt=ID|Label|ios,macos|0|words
boot options for the menu's Options screen) as a RELISHC1 entry after the payloads; --set KEY=VALUE adds a line.
Writes nothing to the phone. 2026-12-11 (Relish).
"""
import argparse, os, struct, subprocess, sys, tempfile, zlib

RAMDISK_ROOM = 46 * 1024 * 1024
OS_IDS = {'ios': 1, 'macos': 2}
ZHDR = '<8sIIQQQQ16s'          # magic, version, os, comp_size, raw_size, phys_base, mem_size, reserved
assert struct.calcsize(ZHDR) == 64


def payload_info(blob, path):
    if blob[:8] != b'SWEETXNU':
        sys.exit(f'{path}: not a SWEETXNU payload')
    version, nsegs = struct.unpack_from('<II', blob, 8)
    phys_base, mem_size = struct.unpack_from('<QQ', blob, 56)
    if version != 1:
        sys.exit(f'{path}: payload version {version}, expected 1')
    return phys_base, mem_size


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('stock'); ap.add_argument('shim'); ap.add_argument('out')
    ap.add_argument('--payload', action='append', required=True, metavar='OS=FILE', help='ios=FILE or macos=FILE')
    ap.add_argument('--no-compress', action='store_true')
    ap.add_argument('--config', help='settings text: android=, title.*=, detail.*=, opt= lines')
    ap.add_argument('--set', action='append', default=[], metavar='KEY=VALUE', help='one more settings line')
    a = ap.parse_args()
    shim = open(a.shim, 'rb').read()
    if not a.no_compress and b'RELISHZ1' not in shim:
        sys.exit(f'{a.shim}: this shim does not know compressed payloads (RELISHZ1); rebuild it or use --no-compress')
    seen = set()
    rd = bytearray()
    for spec in a.payload:
        osname, _, path = spec.partition('=')
        osname = osname.lower()
        if osname not in OS_IDS or not path:
            sys.exit(f'--payload {spec}: expected ios=FILE or macos=FILE')
        if osname in seen:
            sys.exit(f'--payload {osname} given twice')
        seen.add(osname)
        blob = open(path, 'rb').read()
        phys_base, mem_size = payload_info(blob, path)
        rd += b'\0' * ((-len(rd)) % 4096)           # each entry on a 4 KiB boundary (shim/loader.c payload_at)
        if a.no_compress:
            rd += blob
            print(f'{osname}: {len(blob)} bytes, stored')
            continue
        c = zlib.compressobj(9, zlib.DEFLATED, -15, 9)
        z = c.compress(blob) + c.flush()
        d = zlib.decompressobj(-15)
        if d.decompress(z) != blob:
            sys.exit(f'{path}: DEFLATE round trip failed')
        rd += struct.pack(ZHDR, b'RELISHZ1', 1, OS_IDS[osname], len(z), len(blob), phys_base, mem_size, b'\0' * 16)
        rd += z
        print(f'{osname}: {len(blob)} -> {len(z)} bytes ({100 * len(z) // len(blob)}%), RAM window '
              f'{phys_base:#x}+{mem_size:#x}')
    cfg = ''
    if a.config:
        cfg += ''.join(l for l in open(a.config).read().splitlines(True) if l.strip() and not l.lstrip().startswith('#'))
    for kv in a.set:
        cfg += kv + '\n'
    if cfg:
        if b'RELISHC1' not in shim:
            sys.exit(f'{a.shim}: this shim does not read image settings (RELISHC1); rebuild it or drop --config/--set')
        if not cfg.endswith('\n'):
            cfg += '\n'
        for l in cfg.splitlines():
            if l.startswith('opt=') and len(l.split('|', 4)) != 5:
                sys.exit(f'bad option line (want opt=ID|Label|ios,macos|0|words): {l}')
        nopt = sum(1 for l in cfg.splitlines() if l.startswith('opt='))
        if nopt > 16:
            sys.exit(f'{nopt} boot options; the shim takes 16')
        body = cfg.encode()
        if len(body) > 8000:
            sys.exit('settings text over 8000 bytes')
        rd += b'\0' * ((-len(rd)) % 4096)
        rd += struct.pack('<8sIIQ40s', b'RELISHC1', 1, 0, len(body), b'\0' * 40) + body
        print(f'settings: {len(body)} bytes, {nopt} boot options')
    room = RAMDISK_ROOM - max(0, len(shim) - 3_500_000)
    print(f'ramdisk {len(rd)} bytes ({len(rd) / 1048576:.1f} MiB) of {room / 1048576:.1f} MiB')
    if len(rd) > room:
        sys.exit('too big for ABL: drop a payload or shrink one')
    with tempfile.TemporaryDirectory() as t:
        rdp = os.path.join(t, 'ramdisk.bin')
        open(rdp, 'wb').write(rd)
        subprocess.check_call([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), 'mkguacboot.py'),
                               a.stock, a.shim, a.out, '--ramdisk', rdp])


if __name__ == '__main__':
    main()
