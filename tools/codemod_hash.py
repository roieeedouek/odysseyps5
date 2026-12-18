#!/usr/bin/env python3
"""Code mods: a file's sha256 in hex, as runtime/codemod.c codemod_lib_id has it (the Makefile's CODEMOD_SHA).

Used by the Makefile's `make gen CODEMOD=<the mod's exefs/subsdk4>`: the mod's library is odyssey_game-<its first 8 hex
digits>.<ext>, and its id says all 64 (runtime/codemod.h). Nothing of the mod's own build. Run by python3, the system's.
"""
import hashlib
import sys


def main():
    if len(sys.argv) != 2:
        print('codemod_hash.py <file>', file=sys.stderr)
        return 2
    try:
        with open(sys.argv[1], 'rb') as f:
            h = hashlib.sha256()
            for chunk in iter(lambda: f.read(1 << 20), b''):
                h.update(chunk)
    except OSError as e:
        print(f'codemod_hash.py: {e}', file=sys.stderr)
        return 1
    print(h.hexdigest())
    return 0


if __name__ == '__main__':
    sys.exit(main())
