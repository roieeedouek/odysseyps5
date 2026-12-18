#!/usr/bin/env python3
"""Names the port's own functions in a crash report's backtrace.

    tools/symbolize.py <report.txt | SuperOdysseyRecomp.log> <release binary>

The release binary is the one the report came from: the Windows zip's SuperOdysseyRecomp.exe, the AppImage itself, or
its usr/bin/SuperOdysseyRecomp. Release builds lose only their debug information (Makefile dist, tools/linux/package.sh:
--strip-debug): every function's name stays in the file's symbol table - statics too - but the crash report's own
backtrace names only exported functions on Linux and none on Windows, so it prints "SuperOdysseyRecomp+c2a48". This
reads that table and prints each such line again with the function and the offset into it.

The report's "Executable fingerprint" (fnv1a64 and size) is checked against the binary: a binary from another build
gives wrong names, so it is refused unless --force. An AppImage is opened with 7-Zip (Windows: C:/Program Files/7-Zip;
elsewhere 7z on PATH) to read its usr/bin/SuperOdysseyRecomp. Standard library only.

    tools/symbolize.py --extract <AppImage> <out file>

writes the AppImage's usr/bin/SuperOdysseyRecomp to <out file> (tools/release.sh keeps each release's binaries so, in
release-binaries/<version>/: the exe and that file, a few MB each instead of the whole AppImage).
"""
import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile


def fnv1a64(data):
    h = 0xcbf29ce484222325
    for b in data:
        h = ((h ^ b) * 0x100000001b3) & 0xffffffffffffffff
    return h


# ---- symbol tables: (address, name) of every function, sorted; addresses as the report's offsets count them
def pe_functions(d):
    pe, = struct.unpack_from('<I', d, 0x3c)
    if d[pe:pe + 4] != b'PE\0\0':
        raise ValueError('not a PE file')
    nsect, = struct.unpack_from('<H', d, pe + 6)
    symptr, nsyms = struct.unpack_from('<II', d, pe + 12)
    optsize, = struct.unpack_from('<H', d, pe + 20)
    if not symptr or not nsyms:
        raise ValueError('the exe has no symbol table (fully stripped)')
    sects = []
    for i in range(nsect):
        o = pe + 24 + optsize + 40 * i
        va, = struct.unpack_from('<I', d, o + 12)
        ch, = struct.unpack_from('<I', d, o + 36)
        sects.append((va, bool(ch & 0x20000000)))  # (IMAGE_SCN_MEM_EXECUTE)
    strtab = symptr + 18 * nsyms
    out = []
    i = 0
    while i < nsyms:
        o = symptr + 18 * i
        raw = d[o:o + 8]
        value, secnum, typ, cls, naux = struct.unpack_from('<IhHBB', d, o + 8)
        i += 1 + naux
        if secnum <= 0 or secnum > len(sects) or not sects[secnum - 1][1] or cls not in (2, 3, 6):
            continue
        if raw[:4] == b'\0\0\0\0':
            off, = struct.unpack_from('<I', raw, 4)
            e = d.index(b'\0', strtab + off)
            name = d[strtab + off:e].decode('utf-8', 'replace')
        else:
            name = raw.rstrip(b'\0').decode('utf-8', 'replace')
        if name.startswith('.') or not name:
            continue
        out.append((sects[secnum - 1][0] + value, name))  # (RVA: the report's +offset is from the image base)
    return out


def elf_functions(d):
    if d[:4] != b'\x7fELF' or d[4] != 2:
        raise ValueError('not a 64-bit ELF file')
    shoff, = struct.unpack_from('<Q', d, 0x28)
    shentsize, shnum = struct.unpack_from('<HH', d, 0x3a)
    sh = [struct.unpack_from('<IIQQQQIIQQ', d, shoff + shentsize * i) for i in range(shnum)]
    # (sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, sh_link, sh_info, sh_addralign, sh_entsize)
    out = []
    for s in sh:
        if s[1] not in (2, 11):  # SHT_SYMTAB, SHT_DYNSYM
            continue
        stroff = sh[s[6]][4]
        for k in range(s[5] // 24):
            st_name, st_info, _, st_shndx, st_value, _ = struct.unpack_from('<IBBHQQ', d, s[4] + 24 * k)
            if (st_info & 0xf) != 2 or not st_value:  # STT_FUNC, defined
                continue
            e = d.index(b'\0', stroff + st_name)
            out.append((st_value, d[stroff + st_name:e].decode('utf-8', 'replace')))  # (PIE: vaddr = offset from base)
    if not out:
        raise ValueError('the binary has no function symbols')
    return out


def appimage_binary(path):
    """usr/bin/SuperOdysseyRecomp from an AppImage (its squashfs follows the ELF runtime)."""
    d = open(path, 'rb').read()
    shoff, = struct.unpack_from('<Q', d, 0x28)
    shentsize, shnum = struct.unpack_from('<HH', d, 0x3a)
    end = shoff + shentsize * shnum
    if d[end:end + 4] != b'hsqs':
        raise ValueError('no squashfs after the AppImage runtime')
    seven = shutil.which('7z') or shutil.which('7za') or next(
        (p for p in (r'C:\Program Files\7-Zip\7z.exe', r'C:\Program Files (x86)\7-Zip\7z.exe') if os.path.exists(p)), None)
    if not seven:
        raise ValueError('7-Zip is needed to open an AppImage (or pass its usr/bin/SuperOdysseyRecomp)')
    with tempfile.TemporaryDirectory() as tmp:
        sq = os.path.join(tmp, 'fs.squashfs')
        open(sq, 'wb').write(d[end:])
        subprocess.run([seven, 'e', '-y', '-o' + tmp, sq, 'usr/bin/SuperOdysseyRecomp'], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return open(os.path.join(tmp, 'SuperOdysseyRecomp'), 'rb').read()


def load_binary(path):
    d = open(path, 'rb').read()
    if d[:4] == b'\x7fELF' and b'hsqs' in d[:4 << 20] and d[8:11] == b'AI\x02':  # (AppImage type 2 magic)
        d = appimage_binary(path)
    return d


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('report', nargs='?')
    ap.add_argument('binary', nargs='?')
    ap.add_argument('--force', action='store_true', help='use the binary even if its fingerprint differs')
    ap.add_argument('--extract', nargs=2, metavar=('APPIMAGE', 'OUT'), help="write an AppImage's own binary to OUT")
    a = ap.parse_args()
    if a.extract:
        open(a.extract[1], 'wb').write(appimage_binary(a.extract[0]))
        return 0
    if not a.report or not a.binary:
        ap.error('a report and a binary are needed')
    text = open(a.report, encoding='utf-8', errors='replace').read()
    d = load_binary(a.binary)
    m = re.search(r'Executable fingerprint: fnv1a64:([0-9a-f]+) \((\d+) bytes\)', text)
    if m:
        want, size = int(m.group(1), 16), int(m.group(2))
        if len(d) != size or fnv1a64(d) != want:
            print(f'the binary is not the report\'s: {len(d)} bytes, fnv1a64 {fnv1a64(d):016x}; the report wants '
                  f'{size} bytes, {want:016x}', file=sys.stderr)
            if not a.force:
                return 1
    else:
        print('(the report has no executable fingerprint: the names are only right for the same build)', file=sys.stderr)
    funcs = sorted(set(pe_functions(d) if d[:2] == b'MZ' else elf_functions(d)))
    addrs = [f[0] for f in funcs]
    import bisect

    def name(off):
        i = bisect.bisect_right(addrs, off) - 1
        return f'{funcs[i][1]}+{off - funcs[i][0]:#x}' if i >= 0 else '?'

    pat = re.compile(r'SuperOdysseyRecomp(?:\.exe)?\+([0-9a-fA-F]+)')
    shown = 0
    for line in text.splitlines():
        if pat.search(line):
            line = pat.sub(lambda mm: f'{mm.group(0)} [{name(int(mm.group(1), 16))}]', line)
            shown += 1
            print(line)
    if not shown:
        print('no SuperOdysseyRecomp+offset in the report', file=sys.stderr)
    return 0


if __name__ == '__main__':
    sys.exit(main())
