#!/usr/bin/env python3
"""Code mods: subsdk4's base in the guest's memory, as runtime/codemod.c's subsdk4_base has it.

`make gen CODEMOD=<the mod's exefs/subsdk4>`: the first 2 MB boundary after subsdk0's image (after main's, without a
subsdk0) - subsdk4 lies between subsdk0 and sdk, as on the console, and LibHakkun sorts the module list by base (index 0
rtld, 1 main, the last the sdk), so it can't be after the sdk. The images are the sizes exefs/main and exefs/subsdk0's own
headers give (runtime/loader.c's nso_size), at the bases the Makefile generates them at (runtime/rt.h): 1.0.0's give
0x7003800000. Fails - so that `make gen` stops - when the mod given (its own size) would end past
SDK_BASE, or the mod would be over 128 MB from main's base: the code's B / BL (imm26) couldn't reach.
"""
import os
import struct
import sys

MAIN_BASE, SUBSDK0_BASE, SDK_BASE = 0x7000000000, 0x7003000000, 0x7004000000
ALIGN, BRANCH, MAX = 0x200000, 0x8000000, 0x2000000


def nso_size(path):
    """The image load_nso makes of it: the data segment's end (memory offset + size) plus bss, to 16 KB."""
    with open(path, 'rb') as f:
        h = f.read(0x40)
    if len(h) < 0x40 or h[:4] != b'NSO0':
        return 0
    mem_off = struct.unpack_from('<I', h, 0x14 + 0x10 * 2)[0]  # (the data segment's memory offset)
    size = struct.unpack_from('<I', h, 0x18 + 0x10 * 2)[0]
    bss = struct.unpack_from('<I', h, 0x3C)[0]
    return (mem_off + size + bss + 0x3FFF) & ~0x3FFF


def base(exefs, mod=None):
    """subsdk4's base (None, with why, when there is none): the first 2 MB boundary after subsdk0's image (main's without
    one). With the mod's NSO, its own image has to end at or before SDK_BASE and stay within B/BL range of main and sdk."""
    ends = {}
    for name, at, optional in (('main', MAIN_BASE, False), ('subsdk0', SUBSDK0_BASE, True)):
        path = os.path.join(exefs, name)
        if not os.path.isfile(path) and optional:
            continue
        size = nso_size(path) if os.path.isfile(path) else 0
        if not size:
            return None, (f'{path} is {"not a readable NSO" if os.path.isfile(path) else "missing"} '
                          f'(the base of subsdk4 needs it)')
        ends[name] = at + size
    prev = ends.get('subsdk0', ends['main'])
    b = (prev + ALIGN - 1) & ~(ALIGN - 1)
    size = nso_size(mod) if mod else 0
    if mod and not size:
        return None, f'{mod} is not a readable NSO'
    if b + size > SDK_BASE:
        return None, (f'subsdk4 at {b:#x} (subsdk0 ends at {prev:#x}): its image ({size:#x}) would end past the sdk\'s '
                      f'base ({SDK_BASE:#x}), where the sdk has to come after it')
    if b + size - MAIN_BASE > BRANCH or SDK_BASE - b > BRANCH:
        return None, (f'subsdk4 at {b:#x} is over 128 MB from main ({MAIN_BASE:#x}) or sdk ({SDK_BASE:#x}): '
                      f'the code\'s branch range is +-128 MB')
    return b, None


def main():
    if len(sys.argv) not in (2, 3):
        print('codemod_base.py <exefs> [<the mod\'s subsdk4>]', file=sys.stderr)
        return 2
    b, why = base(sys.argv[1], sys.argv[2] if len(sys.argv) == 3 else None)
    if b is None:
        print(f'codemod_base.py: {why}', file=sys.stderr)
        return 1
    print(f'{b:#x}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
