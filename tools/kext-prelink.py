#!/usr/bin/env python3
"""kext-prelink.py: legacy prelink of native macOS kexts (from a KDK) into the SWEET macOS kernel, binding by NAME.

2026-12-08 (macOS 27 on SWEET, macos27 branch). Replaces tools/apfs-prelink.py for macOS: that one lifted the iOS 27.2
APFS kext out of the 24B119 fileset and bound its imports by ADDRESS (hand-verified tables). The 26B123 KDK ships every
macOS kext as a separate arm64e Mach-O with its imports by name, and the SWEET macOS kernel is a macOS build of the same
KPI, so almost every import resolves from the kernel's own symbol table.

  kext-prelink.py --kernel K --kdk EXT --kexts LIST --lower-script lower-macho.py --outdir OUT [--emit-stubs F.cpp]

  K       the unstripped macOS kernel (MH_EXECUTE with the empty __PRELINK_TEXT/__PRELINK_INFO placeholders)
  EXT     the KDK's System/Library/Extensions
  LIST    a text file, one kext bundle per line, relative to EXT (e.g. IOUSBHostFamily.kext/Contents/PlugIns/AppleUSBHub.kext)

What it does, per kext: the arm64e slice is copied out and lowered (lower-macho.py: PAC instructions the SM8150 lacks);
the image is laid out contiguously after the kernel (Mach-O header at the load address, every segment at load address +
its vmaddr, as a classic prelinked kext); every LC_DYLD_CHAINED_FIXUPS pointer (format 7, arm64e kernel) is applied:
rebases become absolute addresses, binds resolve by symbol name to another kext of the set, else to the kernel, else
(weak) 0, else to a generated panic stub `sweet_kext_missing_<n>` that the kernel must contain (--emit-stubs writes
them; a missing DATA symbol such as a metaClass or vtable cannot be a stub and is listed as needing a stand-in);
segment/section addresses and symbol values are made absolute; kmod_info gets its address and size. The output is the
same as apfs-prelink.py's: OUT/mach.development.sweet.kexts (the kernel with populated __PRELINK_TEXT/__PRELINK_INFO),
OUT/prelink-pages-*.bin and OUT/extra-segments.json for mkpayload.py --extra-segments. The kernel is unslid (slide 0):
OSKext's slidePrelinkedExecutable leaves these absolute values alone and never reads the chained-fixup command.

Dependencies listed in OSBundleLibraries that are not in the set become codeless interface entries (their KDK
Info.plist with OSBundleIsInterface), as apfs-prelink.py did; com.apple.kpi.* are the kernel's own and are left out.
"""
import argparse
import hashlib
import json
import os
import plistlib
import re
import shutil
import struct
import subprocess
import sys

PAGE = 0x4000
CODELESS = 0x7FFFFFFFFFFFFFFF
KMOD_ADDRESS_OFFSET = 0x9c
KMOD_SIZE_OFFSET = 0xa4
KMOD_NAME_OFFSET = 0x10
KMOD_VERSION_OFFSET = 0x50
LC_SEGMENT_64, LC_SYMTAB, LC_DYSYMTAB, LC_CHAINED = 0x19, 0x2, 0xb, 0x80000034
DATA_NAME = re.compile(r'^__ZT[VIS]|^__ZN.*E$')  # vtable/typeinfo, or a mangled variable (functions end in parameter types)


def align(x, a=PAGE):
    return (x + a - 1) & ~(a - 1)



def version_key(v):
    """OSKext's version order, enough for comparing library requests: 1.2.3 then the d/a/b/fc stage and its number
    (1.0.1d1 < 1.0.1)."""
    m = re.match(r'(\d+)(?:\.(\d+))?(?:\.(\d+))?(?:([dabf]c?)(\d+))?', v.strip())
    if not m:
        return (0, 0, 0, 4, 0)
    stage = {'d': 0, 'a': 1, 'b': 2, 'fc': 3, None: 4}.get(m.group(4), 4)
    return (int(m.group(1)), int(m.group(2) or 0), int(m.group(3) or 0), stage, int(m.group(5) or 0))

def arm64e_slice(b):
    if struct.unpack_from('>I', b, 0)[0] in (0xcafebabe, 0xcafebabf):
        n = struct.unpack_from('>I', b, 4)[0]
        for i in range(n):
            ct, st, off, size, _ = struct.unpack_from('>iiIII', b, 8 + 20 * i)
            if ct == 0x0100000c and (st & 0xff) == 2:
                return bytearray(b[off:off + size])
        raise ValueError('no arm64e slice')
    return bytearray(b)


def load_commands(b):
    ncmds = struct.unpack_from('<I', b, 16)[0]
    o = 32
    for _ in range(ncmds):
        c, sz = struct.unpack_from('<II', b, o)
        yield c, o, sz
        o += sz


def segments(b):
    out = []
    for c, o, sz in load_commands(b):
        if c != LC_SEGMENT_64:
            continue
        name = b[o + 8:o + 24].rstrip(b'\0').decode()
        va, vs, fo, fs = struct.unpack_from('<QQQQ', b, o + 24)
        nsect = struct.unpack_from('<I', b, o + 64)[0]
        secs = [o + 72 + 80 * k for k in range(nsect)]
        out.append(dict(name=name, vmaddr=va, vmsize=vs, fileoff=fo, filesize=fs, cmd=o, sects=secs))
    return out


def symtab(b):
    for c, o, sz in load_commands(b):
        if c == LC_SYMTAB:
            return struct.unpack_from('<IIII', b, o + 8)
    return None


def symbols(b, defined_only=True):
    st = symtab(b)
    out = {}
    if not st:
        return out
    so, ns, sto, _ = st
    for i in range(ns):
        nx, nt, sect, desc, val = struct.unpack_from('<IBBHQ', b, so + 16 * i)
        if nt & 0xe0:
            continue  # stabs
        if defined_only and (nt & 0x0e) != 0x0e:
            continue
        name = bytes(b[sto + nx:b.index(b'\0', sto + nx)]).decode(errors='replace')
        if (nt & 0x01) or name not in out:
            out[name] = val
    return out


def kernel_symbols(path):
    b = open(path, 'rb').read()
    return symbols(b)


class Kext:
    def __init__(self, ext, rel, outdir, lower_script):
        # a list entry is a path inside the KDK's Extensions, or (our own kexts, e.g. SweetUSBPCI.kext built by
        # kexts/SweetUSBPCI/build.sh) an absolute path; $VARS are expanded. Absolute bundles are published as
        # /System/Library/Extensions/<name>.kext.
        rel = os.path.expandvars(rel).rstrip('/')
        self.rel = os.path.basename(rel) if os.path.isabs(rel) else rel
        bundle = rel if os.path.isabs(rel) else os.path.join(ext, rel)
        self.plist = plistlib.load(open(os.path.join(bundle, 'Contents/Info.plist'), 'rb'))
        self.ident = self.plist['CFBundleIdentifier']
        self.version = str(self.plist.get('CFBundleVersion', ''))
        exe = self.plist['CFBundleExecutable']
        src = os.path.join(bundle, 'Contents/MacOS', exe)
        self.exe = exe
        self.thin = os.path.join(outdir, self.ident + '.macho')
        open(self.thin, 'wb').write(arm64e_slice(open(src, 'rb').read()))
        r = subprocess.run([sys.executable, lower_script, self.thin], text=True, capture_output=True)
        if r.returncode:
            raise RuntimeError(f'{self.ident}: lowering failed\n{r.stdout}{r.stderr}')
        self.lower_log = (r.stdout + r.stderr).strip()
        self.b = bytearray(open(self.thin, 'rb').read())
        if struct.unpack_from('<I', self.b, 12)[0] != 0xB:
            raise ValueError(f'{self.ident}: not MH_KEXT_BUNDLE')
        self.segs = segments(self.b)
        if any(s['vmaddr'] for s in self.segs[:1]):
            raise ValueError(f'{self.ident}: first segment not at vmaddr 0')
        self.span = align(max(s['vmaddr'] + s['vmsize'] for s in self.segs))
        self.exports = symbols(self.b)
        self.base = None

    def chained(self):
        """yield (vmaddr of the pointer, raw 64-bit value) and the imports table [(name, weak, addend)]"""
        cmd = next((o for c, o, sz in load_commands(self.b) if c == LC_CHAINED), None)
        if cmd is None:
            # no chained fixups: fine only if there is nothing to fix (a kext linked the classic way would have
            # external relocations or dyld info, whose imports this prelinker does not bind)
            for c, o, sz in load_commands(self.b):
                if c == 0xb and struct.unpack_from('<I', self.b, o + 0x44)[0]:          # LC_DYSYMTAB nextrel
                    raise ValueError(f'{self.ident}: external relocations, no chained fixups (link with -fixup_chains)')
                if c in (0x22, 0x80000022):                                            # LC_DYLD_INFO(_ONLY)
                    raise ValueError(f'{self.ident}: dyld info, no chained fixups (link with -fixup_chains)')
            return [], []
        do, ds = struct.unpack_from('<II', self.b, cmd + 8)
        ver, starts_off, imp_off, sym_off, imp_count, imp_fmt, sym_fmt = struct.unpack_from('<IIIIIII', self.b, do)
        if sym_fmt != 0:
            raise ValueError(f'{self.ident}: compressed chained-fixup symbol names')
        imports = []
        for i in range(imp_count):
            if imp_fmt == 1:
                v = struct.unpack_from('<I', self.b, do + imp_off + 4 * i)[0]
                lib, weak, noff, addend = v & 0xff, (v >> 8) & 1, v >> 9, 0
            elif imp_fmt == 2:
                v, addend = struct.unpack_from('<Ii', self.b, do + imp_off + 8 * i)
                lib, weak, noff = v & 0xff, (v >> 8) & 1, v >> 9
            elif imp_fmt == 3:
                v, addend = struct.unpack_from('<Qq', self.b, do + imp_off + 16 * i)
                lib, weak, noff = v & 0xffff, (v >> 16) & 1, v >> 32
            else:
                raise ValueError(f'{self.ident}: import format {imp_fmt}')
            p = do + sym_off + noff
            name = bytes(self.b[p:self.b.index(b'\0', p)]).decode()
            imports.append((name, weak, addend))
        sis = do + starts_off
        seg_count = struct.unpack_from('<I', self.b, sis)[0]
        sites = []
        for si in range(seg_count):
            off = struct.unpack_from('<I', self.b, sis + 4 + 4 * si)[0]
            if not off:
                continue
            ss = sis + off
            size, page_size, fmt, seg_offset, max_valid, page_count = struct.unpack_from('<IHHQIH', self.b, ss)
            if fmt != 7:
                raise ValueError(f'{self.ident}: chained pointer format {fmt} (expected 7, arm64e kernel)')
            seg = self.segs[si]
            for pg in range(page_count):
                start = struct.unpack_from('<H', self.b, ss + 22 + 2 * pg)[0]
                if start == 0xFFFF:
                    continue
                va = seg['vmaddr'] + pg * page_size + start
                while True:
                    fo = seg['fileoff'] + (va - seg['vmaddr'])
                    raw = struct.unpack_from('<Q', self.b, fo)[0]
                    sites.append((va, raw))
                    nxt = (raw >> 51) & 0x7ff
                    if not nxt:
                        break
                    va += nxt * 4
        return sites, imports


def build(args):
    os.makedirs(args.outdir, exist_ok=True)
    # list lines: KEXT-PATH [flag...]; flag nopersonalities = link the kext's classes but drop its IOKitPersonalities
    # (for libraries whose drivers would match Apple hardware we don't have, e.g. IOAccessoryManager's dock/iAP ones)
    lines = [l.split('#', 1)[0].split() for l in open(args.kexts)]
    lines = [l for l in lines if l]
    kexts = []
    for r, *flags in lines:
        k = Kext(args.kdk, r, args.outdir, args.lower_script)
        bad = set(flags) - {'nopersonalities'}
        if bad:
            raise ValueError(f'{r}: unknown flag(s) {sorted(bad)}')
        if 'nopersonalities' in flags:
            k.plist.pop('IOKitPersonalities', None)
        kexts.append(k)
    if args.patches:
        apply_patches(kexts, args.patches)
    for k in kexts:
        print(f'{k.ident} {k.version}: span {k.span:#x}; {k.lower_log.splitlines()[-1] if k.lower_log else ""}')
    ids = {k.ident for k in kexts}
    if len(ids) != len(kexts):
        raise ValueError('duplicate bundle identifiers in the kext list')
    ksyms = kernel_symbols(args.kernel)
    kb = bytearray(open(args.kernel, 'rb').read())
    if args.patches:
        apply_kernel_patches(kb, args.patches)
    ksegs = segments(kb)
    end = max(s['vmaddr'] + s['vmsize'] for s in ksegs
              if not s['name'].startswith(('__PRELINK', '__PLK', '__LINKEDIT')) and s['vmsize'])
    base = align(end) + PAGE
    first = base
    for k in kexts:
        k.base = base
        base += k.span + PAGE
    span_total = base - first
    if span_total >= 0x04000000:
        raise ValueError(f'prelink span {span_total:#x} exceeds the 64 MiB guard')
    # set-wide exports at final addresses (first definition wins, like kxld's dependency order)
    set_exports = {}
    for k in kexts:
        for n, v in k.exports.items():
            set_exports.setdefault(n, k.base + v)

    missing = {}   # name -> set of kexts
    resolved_from = {}
    plan = []
    for k in kexts:
        sites, imports = k.chained()
        k.sites, k.imports = sites, imports
        for name, weak, addend in imports:
            if name in set_exports:
                resolved_from[name] = 'set'
            elif name in ksyms:
                resolved_from[name] = 'kernel'
            elif not weak:
                missing.setdefault(name, set()).add(k.ident)
    stub_names = sorted(missing)
    data_missing = [n for n in stub_names if DATA_NAME.search(n)]
    code_missing = [n for n in stub_names if n not in data_missing]
    report = os.path.join(args.outdir, 'missing-symbols.txt')
    with open(report, 'w') as f:
        for n in stub_names:
            f.write(f"{'DATA' if n in data_missing else 'code'}\t{n}\t{','.join(sorted(missing[n]))}\n")
    print(f'imports: {sum(len(k.imports) for k in kexts)}; unresolved (non-weak) {len(stub_names)}: '
          f'{len(code_missing)} functions, {len(data_missing)} data (need stand-ins); list: {report}')

    if args.emit_stubs:
        lines = ['/* Generated by tools/kext-prelink.py --emit-stubs; do not edit. */',
                 '#include <stdint.h>',
                 '#include <kern/debug.h>',
                 '#if XNU_TARGET_OS_OSX && defined(ARM64_BOARD_CONFIG_SWEET)',
                 'extern "C" __attribute__((noreturn, noinline)) void',
                 'sweet_kext_missing_panic(const char *name, uint64_t caller)',
                 '{',
                 '\tpanic("SWEET KEXT: unresolved import %s called from %#llx", name, (unsigned long long)caller);',
                 '}',
                 '#define SWEET_KEXT_STUB(N, S) extern "C" __attribute__((used, noinline, noreturn)) void \\',
                 '\tsweet_kext_missing_##N(void) { sweet_kext_missing_panic(S, (uint64_t)__builtin_return_address(0)); }']
        for n in code_missing:
            tag = hashlib.sha1(n.encode()).hexdigest()[:16]
            lines.append(f'SWEET_KEXT_STUB({tag}, "{n}")')
        lines.append('#endif')
        open(args.emit_stubs, 'w').write('\n'.join(lines) + '\n')
        print(f'wrote {len(code_missing)} panic stubs to {args.emit_stubs} (build them into the kernel, then run again)')
        if data_missing:
            print('DATA symbols with no definition (need kernel stand-ins):')
            for n in data_missing:
                print('   ', n, '<-', ','.join(sorted(missing[n])))
        return

    unresolved = []
    for n in code_missing:
        stub = '_sweet_kext_missing_' + hashlib.sha1(n.encode()).hexdigest()[:16]
        if stub in ksyms:
            resolved_from[n] = 'stub'
            ksyms[n] = ksyms[stub]
        else:
            unresolved.append(n)
    if unresolved or (data_missing and not args.allow_missing_data):
        raise ValueError(f'{len(unresolved)} functions without a kernel stub and {len(data_missing)} data symbols '
                         f'unresolved (see {report}; run with --emit-stubs and rebuild the kernel)')

    page_map = {}
    meta = []
    for k in kexts:
        img = bytearray(k.span)
        for s in k.segs:
            img[s['vmaddr']:s['vmaddr'] + s['filesize']] = k.b[s['fileoff']:s['fileoff'] + s['filesize']]
        nbind = nreb = 0
        for va, raw in k.sites:
            auth, bind = raw >> 63, (raw >> 62) & 1
            if bind:
                ordinal = raw & 0xffff
                name, weak, addend = k.imports[ordinal]
                if not auth:
                    a19 = (raw >> 32) & 0x7ffff
                    addend += a19 - (1 << 19) if a19 & (1 << 18) else a19
                target = set_exports.get(name)
                if target is None:
                    target = ksyms.get(name, 0)
                    if target == 0 and not weak and name not in data_missing:
                        raise ValueError(f'{k.ident}: {name} unresolved at bind time')
                value = (target + addend) & 0xffffffffffffffff if target else 0
                nbind += 1
            else:
                if auth:
                    value = k.base + (raw & 0xffffffff)
                else:
                    value = k.base + (raw & ((1 << 43) - 1)) | (((raw >> 43) & 0xff) << 56)
                nreb += 1
            struct.pack_into('<Q', img, va, value)
        # Mach-O header in the image: absolute segment/section addresses, symbol values
        for s in k.segs:
            struct.pack_into('<Q', img, s['cmd'] + 24, k.base + s['vmaddr'])
            for so in s['sects']:
                addr = struct.unpack_from('<Q', img, so + 32)[0]
                struct.pack_into('<Q', img, so + 32, k.base + addr)
        st = symtab(k.b)
        link = next(s for s in k.segs if s['name'] == '__LINKEDIT')
        if st:
            symoff, nsyms = st[0], st[1]
            p0 = link['vmaddr'] + (symoff - link['fileoff'])
            for i in range(nsyms):
                p = p0 + 16 * i
                nt, sect = img[p + 4], img[p + 5]
                if (nt & 0xe0) or sect == 0:
                    continue
                v = struct.unpack_from('<Q', img, p + 8)[0]
                struct.pack_into('<Q', img, p + 8, k.base + v)
        # LC_SEGMENT_SPLIT_INFO marks a kext whose protections the kernel-collection loader sets; OSKext's
        # setVMAttributes() then returns without making __TEXT_EXEC executable (v8: instruction fetch abort in
        # corecrypto's start). The split info only serves kernel-collection building: make the command inert
        # (LC_DYLIB_CODE_SIGN_DRS has the same linkedit_data_command layout and is not read by the kernel).
        for c, o, sz in load_commands(img):
            if c == 0x1e:
                struct.pack_into('<I', img, o, 0x2b)
        kmod = k.exports.get('_kmod_info')
        if kmod is None:
            raise ValueError(f'{k.ident}: no _kmod_info')
        struct.pack_into('<Q', img, kmod + KMOD_ADDRESS_OFFSET, k.base)
        struct.pack_into('<Q', img, kmod + KMOD_SIZE_OFFSET, k.span)
        kname = bytes(img[kmod + KMOD_NAME_OFFSET:kmod + KMOD_NAME_OFFSET + 64]).split(b'\0')[0].decode()
        if kname != k.ident:
            # AppleMatch's KDK bundle ID is com.apple.kext.AppleMatch while its
            # canonical kmod_info name remains com.apple.kext.Match. OSKext
            # matches dependencies by CFBundleIdentifier, not this diagnostic name.
            print(f'{k.ident}: preserving canonical kmod_info name {kname!r}')
        ver = k.version.encode()
        img[kmod + KMOD_VERSION_OFFSET:kmod + KMOD_VERSION_OFFSET + 64] = ver + bytes(64 - len(ver))
        for off in range(0, k.span, PAGE):
            page_map[k.base + off] = img[off:off + PAGE]
        k.img = img
        meta.append(dict(comp=k.ident, bundleid=k.ident, loadaddr=k.base, sourceaddr=k.base, size=k.span,
                         kmod=k.base + kmod, bundle_version=k.version, binds=nbind, rebases=nreb,
                         path=os.path.abspath(k.thin)))
        print(f'{k.ident}: {k.base:#x}+{k.span:#x}, {nreb} rebases, {nbind} binds, kmod_info {k.base + kmod:#x}')

    # __PRELINK_INFO: the set's own plists, plus codeless interfaces for dependencies outside it
    kdk_plists = {}
    for root, dirs, files in os.walk(args.kdk):
        if root.endswith('/Contents') and 'Info.plist' in files and '.dSYM' not in root:
            try:
                p = plistlib.load(open(os.path.join(root, 'Info.plist'), 'rb'))
                kdk_plists.setdefault(p.get('CFBundleIdentifier'), (p, os.path.dirname(root)))
            except Exception:
                pass
    entries = []
    by_id = {k.ident: (k, m) for k, m in zip(kexts, meta)}
    deps = set()
    for k in kexts:
        e = dict(k.plist)
        e['_PrelinkBundlePath'] = '/System/Library/Extensions/' + k.rel
        e['_PrelinkExecutableRelativePath'] = 'Contents/MacOS/' + k.exe
        e['_PrelinkExecutableLoadAddr'] = k.base
        e['_PrelinkExecutableSourceAddr'] = k.base
        e['_PrelinkExecutableSize'] = k.span
        e['_PrelinkKmodInfo'] = k.base + k.exports['_kmod_info']
        entries.append(e)
        deps |= set(k.plist.get('OSBundleLibraries', {}))
    for d in sorted(deps - ids):
        if d.startswith('com.apple.kpi.'):
            continue
        p, path = kdk_plists.get(d, ({'CFBundleIdentifier': d, 'CFBundleVersion': '9999', 'OSBundleCompatibleVersion': '1.0'}, None))
        # 2026-12-08 (v14: AppleSMC's OSBundleLibraries_arm64 still named AppleA7IOP): OSKext reads KEY_<arch> before
        # KEY (getPropertyForHostArch), so every arch-specific key goes too, IOKitPersonalities_arm64 included
        e = {k2: v for k2, v in p.items() if k2 not in ('CFBundleExecutable', 'IOKitPersonalities')
             and not re.match(r'^[A-Za-z]+_(arm64e?|x86_64|i386)$', k2)}
        # 2026-12-08 (v12: IOUSBHostFamily asks for AppleSMC 1.0.0, the KDK's AppleSMC says compatible-from 1.0.1d1, so
        # OSKext refused the library and no USB kext loaded): a stand-in interface has no code to stay compatible
        # with, so it accepts every request in this set: compatible version = the lowest asked, version >= the highest.
        reqs = [str(x.plist['OSBundleLibraries'][d]) for x in kexts if d in x.plist.get('OSBundleLibraries', {})]
        if reqs:
            lo, hi = min(reqs, key=version_key), max(reqs, key=version_key)
            e['OSBundleCompatibleVersion'] = lo
            if version_key(str(e.get('CFBundleVersion', '0'))) < version_key(hi):
                e['CFBundleVersion'] = hi
        e['OSBundleIsInterface'] = True
        # OSKext::resolveDependencies rejects an empty OSBundleLibraries ("missing/invalid type", v10 log), so a
        # codeless interface depends on a kernel KPI (provided by the kernel, like corecrypto's kpi libraries).
        e['OSBundleLibraries'] = {'com.apple.kpi.libkern': '8.0'}
        e['_PrelinkExecutableLoadAddr'] = CODELESS
        e['_PrelinkBundlePath'] = '/System/Library/Extensions/' + (os.path.relpath(path, args.kdk) if path else d)
        entries.append(e)
        print(f'codeless interface {d} {e.get("CFBundleVersion")}')
    plist = plistlib.dumps({'_PrelinkInfoDictionary': entries}, fmt=plistlib.FMT_XML, sort_keys=False)

    headers = [k.base for k in kexts]
    macho_list = b''.join(struct.pack('<Q', a) for a in headers)
    list_addr = base
    page = bytearray(PAGE)
    page[:len(macho_list)] = macho_list
    page_map[list_addr] = page
    span = list_addr + PAGE - first
    runs = []
    pages = sorted(page_map)
    for p in pages:
        if runs and p == runs[-1][-1] + PAGE:
            runs[-1].append(p)
        else:
            runs.append([p])
    extra = []
    for i, run in enumerate(runs):
        path = os.path.join(args.outdir, f'prelink-pages-{i:02d}.bin')
        with open(path, 'wb') as f:
            for p in run:
                f.write(page_map[p])
        extra.append(dict(vmaddr=run[0], vmsize=len(run) * PAGE, path=os.path.abspath(path)))
    kernel_out = os.path.join(args.outdir, 'mach.development.sweet.kexts')
    info_vm = update_kernel_prelink(kb, kernel_out, first, span, plist, list_addr, len(macho_list))
    manifest = dict(slide='0x0', page_size=PAGE, prelink_text=dict(vmaddr=hex(first), vmsize=hex(span)),
                    modules=meta, macho_list=dict(vmaddr=hex(list_addr), size=len(macho_list),
                                                  headers=[hex(x) for x in headers]),
                    extra_segments=extra, closure_count=len(entries), info_vmaddr=hex(info_vm), info_size=len(plist))
    json.dump(manifest, open(os.path.join(args.outdir, 'extra-segments.json'), 'w'), indent=2)
    print(f'kernel: {kernel_out}')
    print(f'__PRELINK_TEXT {first:#x}+{span:#x} ({span / 1048576:.2f} MiB), {len(entries)} plist entries, '
          f'{len(extra)} page runs; manifest {os.path.join(args.outdir, "extra-segments.json")}')


def apply_patches(kexts, path):
    """code patches, one per line: BUNDLE-ID  VMADDR  OLD  NEW  comment... (VMADDR inside the kext, before the
    load address is added; each OLD word is checked first)"""
    by = {k.ident: k for k in kexts}
    for line in open(path):
        line = line.split('#', 1)[0].strip()
        if not line:
            continue
        f = line.split(None, 4)
        ident, va, old, new = f[0], int(f[1], 16), int(f[2], 16), int(f[3], 16)
        what = f[4] if len(f) > 4 else ''
        k = by.get(ident)
        if k is None:
            continue
        seg = next((s for s in k.segs if s['vmaddr'] <= va < s['vmaddr'] + s['filesize']), None)
        if seg is None:
            raise ValueError(f'patch {ident} {va:#x}: not in a file-backed segment')
        fo = seg['fileoff'] + va - seg['vmaddr']
        cur = struct.unpack_from('<I', k.b, fo)[0]
        if cur != old:
            raise ValueError(f'patch {ident} {va:#x} ({what}): found {cur:#010x}, expected {old:#010x}')
        struct.pack_into('<I', k.b, fo, new)
        print(f'patch {ident} {va:#x}: {old:#010x} -> {new:#010x} {what}')


def apply_kernel_patches(kernel, path):
    """Apply checked instruction patches to file-backed kernel segments."""
    if not path:
        return
    segs = segments(kernel)
    for line in open(path):
        line = line.split('#', 1)[0].strip()
        if not line:
            continue
        f = line.split(None, 4)
        if f[0] != '__KERNEL__':
            continue
        _, va, old, new, *what = f
        va, old, new = int(va, 16), int(old, 16), int(new, 16)
        label = what[0] if what else ''
        seg = next((s for s in segs if s['vmaddr'] <= va < s['vmaddr'] + s['filesize']), None)
        if seg is None:
            raise ValueError(f'kernel patch {va:#x} ({label}): not in a file-backed segment')
        fo = seg['fileoff'] + va - seg['vmaddr']
        cur = struct.unpack_from('<I', kernel, fo)[0]
        if cur != old:
            raise ValueError(f'kernel patch {va:#x} ({label}): found {cur:#010x}, expected {old:#010x}')
        struct.pack_into('<I', kernel, fo, new)
        print(f'patch __KERNEL__ {va:#x}: {old:#010x} -> {new:#010x} {label}')


def update_kernel_prelink(b, kernel_out, prelink_base, prelink_size, info_plist, macho_list_addr, macho_list_size):
    """as tools/apfs-prelink.py: fill the kernel's empty __PRELINK_TEXT/__PRELINK_INFO placeholders, add the
    __macho_list section (kalloc_type_view_parse walks kexts by it), put the plist after __PRELINK_TEXT and
    __LINKEDIT after the plist"""
    if struct.unpack_from('<I', b, 12)[0] != 2:
        raise ValueError('kernel must be MH_EXECUTE')
    segs = segments(b)
    pre = next(s for s in segs if s['name'] == '__PRELINK_TEXT')
    info = next(s for s in segs if s['name'] == '__PRELINK_INFO')
    sizeofcmds = struct.unpack_from('<I', b, 20)[0]
    old = struct.unpack_from('<I', b, pre['cmd'] + 4)[0]
    if old != 72 + 80 or len(pre['sects']) != 1:
        raise ValueError('unexpected __PRELINK_TEXT placeholder (already populated?)')
    tail_start, tail_end = pre['cmd'] + old, 32 + sizeofcmds
    first_data = min(struct.unpack_from('<I', b, so + 48)[0] for s in segs for so in s['sects']
                     if struct.unpack_from('<Q', b, so + 40)[0] and struct.unpack_from('<I', b, so + 48)[0])
    if tail_end + 80 >= first_data:
        raise ValueError('no Mach-O header padding for the __macho_list section')
    tail = bytes(b[tail_start:tail_end])
    b[tail_start:tail_end] = b'\0' * len(tail)
    b[tail_start + 80:tail_end + 80] = tail
    struct.pack_into('<I', b, 20, sizeofcmds + 80)
    struct.pack_into('<I', b, pre['cmd'] + 4, old + 80)
    struct.pack_into('<I', b, pre['cmd'] + 64, 2)
    shift = lambda o: o + 80 if o > pre['cmd'] else o
    info_cmd = shift(info['cmd'])
    info_sect = shift(info['sects'][0])
    pre_sect = pre['sects'][0]
    struct.pack_into('<16s16sQQIIIIIIII', b, pre['cmd'] + 72 + 80, b'__macho_list'.ljust(16, b'\0'),
                     b'__PRELINK_TEXT'.ljust(16, b'\0'), macho_list_addr, macho_list_size, 0, 3, 0, 0, 0, 0, 0, 0)
    struct.pack_into('<4Q', b, pre['cmd'] + 24, prelink_base, prelink_size, 0, 0)
    struct.pack_into('<QQI', b, pre_sect + 32, prelink_base, prelink_size, 0)
    info_off = align(len(b))
    b.extend(b'\0' * (info_off - len(b)))
    b.extend(info_plist)
    info_vm = align(prelink_base + prelink_size)
    info_size = align(len(info_plist))
    struct.pack_into('<4Q', b, info_cmd + 24, info_vm, info_size, info_off, len(info_plist))
    struct.pack_into('<I', b, info_cmd + 64, 1)
    struct.pack_into('<QQI', b, info_sect + 32, info_vm, len(info_plist), info_off)
    link = next(s for s in segments(b) if s['name'] == '__LINKEDIT')
    struct.pack_into('<Q', b, link['cmd'] + 24, align(info_vm + info_size))
    open(kernel_out, 'wb').write(b)
    return info_vm


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('--kernel', required=True)
    ap.add_argument('--kdk', required=True, help="the KDK's System/Library/Extensions")
    ap.add_argument('--kexts', required=True, help='file: one kext bundle per line, relative to --kdk')
    ap.add_argument('--lower-script', required=True)
    ap.add_argument('--outdir', required=True)
    ap.add_argument('--emit-stubs', help='write panic stubs for unresolved functions to this C++ file and stop')
    ap.add_argument('--patches', help='file of checked code patches (BUNDLE-ID VMADDR OLD NEW comment)')
    ap.add_argument('--allow-missing-data', action='store_true', help='bind unresolved data symbols to 0 (testing)')
    build(ap.parse_args())
