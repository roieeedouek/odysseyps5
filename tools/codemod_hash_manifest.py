#!/usr/bin/env python3
"""Code mods: a manifest's part of the modded library's id, 16 hex digits, as runtime/codemod.c codemod_lib_id has it
(the Makefile's CODEMOD_MANIFEST).

runtime/codemod.c hashes the generator's --sites file with gamebuild.c's hash2 (two FNV-1a 64 lanes with different seeds)
and takes the first lane; codemod_lib_id then folds in the runtime's HLE_FUNC names a code mod's sdk takes - the list's
hash (tools/hle_funcs.py --hash runtime, runtime/codemod.h HLE_FUNCS_HASH) - with xor, and prints the 16 hex digits. It is
called with both; without the list's hash it prints the manifest's hash alone (what the fold's second operand is). Run by
python3, the system's; the Makefile runs it on the manifest the `make gen CODEMOD=` gives (SITES=).
"""
import sys

SEED = (0xcbf29ce484222325, 0x84222325cbf29ce4)  # (codemod_hash_file: h[0], h[1])
PRIME = 0x100000001b3
ADD = 0x9e37  # (to the second lane only: gamebuild.c's hash2)
MASK = (1 << 64) - 1


def hash2(data):
    """gamebuild.c's hash2 over data: the two lanes."""
    h0, h1 = SEED
    for b in data:
        h0 = ((h0 ^ b) * PRIME) & MASK
        h1 = (((h1 ^ b) * PRIME) & MASK) + ADD & MASK
    return h0, h1


def main():
    if len(sys.argv) not in (2, 3):
        print('codemod_hash_manifest.py <manifest> [<hle funcs hash, 16 hex>]', file=sys.stderr)
        return 2
    try:
        with open(sys.argv[1], 'rb') as f:
            data = f.read()
    except OSError as e:
        print(f'codemod_hash_manifest.py: {e}', file=sys.stderr)
        return 1
    part = hash2(data)[0]
    if len(sys.argv) == 3:
        try:
            part ^= int(sys.argv[2], 16)
        except ValueError:
            print(f'codemod_hash_manifest.py: {sys.argv[2]}: not a hex hash', file=sys.stderr)
            return 2
    print(f'{part:016x}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
