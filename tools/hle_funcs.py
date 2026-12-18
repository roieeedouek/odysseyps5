"""The functions the runtime implements by name (HLE_FUNC("...") in runtime/**/*.c), in one place.

gen.py gives a code mod's sdk those bodies instead of the console's (docs/smoo-plus.md): the mod finds the SDK's
functions itself (LibHakkun's symbol database) and calls them. It used to collect the names by walking ../runtime, which
only a source checkout has; a packaged build (odysseygen) has no runtime/ next to the generator and silently got none,
so the mod's nvnBootstrapLoader ran the console's code against the runtime's stubs. The packages now run this script at
package time (Makefile dist, tools/linux/package.sh, tools/bundle_macos.sh) and ship its list as
gamelib-src/hle_funcs.txt; gen.py reads it with --hle-funcs.

    python3 tools/hle_funcs.py <runtime dir> <out file>   # a package: gamelib-src/hle_funcs.txt
    python3 tools/hle_funcs.py <runtime dir>              # print them
    python3 tools/hle_funcs.py --hash <runtime dir>       # 16 hex digits: the code mod's names, hashed (the library's id)
"""
import hashlib
import os
import re
import sys

# gen.py's pattern and files: HLE_FUNC("symbol", ...) in the runtime's .c files (hle.h's macro)
HLE_FUNC_RE = re.compile(r'HLE_FUNC\("([^"]+)"')

# The families of HLE_FUNC names a code mod's sdk takes, and gen.py gives the runtime's bodies to: only these. The mod
# calls nn::nifm's network functions, nn::swkbd's keyboard and NVN's bootstrap itself, and replacing every HLE_FUNC body
# hangs the SDK's own start-up in its internal calls (gen.py; docs/smoo-plus.md). The one copy of the tuple: gen.py
# and the modded library's id both use mod_call_names.
MOD_CALL_FAMILIES = ('_ZN2nn4nifm', '_ZN2nn5swkbd', 'nvnBootstrapLoader', 'nvnDeviceGetProcAddress')

HEADER = ('# The functions the runtime implements itself (HLE_FUNC("...") in runtime/**/*.c), for gen.py --hle-funcs:\n'
          '# a code mod\'s sdk gets these bodies instead of the console\'s (tools/hle_funcs.py writes this file).\n')


def hle_func_names(runtime_dir):
    """The sorted names of every function the runtime implements by name: HLE_FUNC("...") in <runtime_dir>/**/*.c."""
    names = set()
    for root, _, files in os.walk(runtime_dir):
        for f in files:
            if f.endswith('.c'):
                with open(os.path.join(root, f), errors='replace') as h:
                    names.update(HLE_FUNC_RE.findall(h.read()))
    return sorted(names)


def mod_call_names(names):
    """The names of `names` that a code mod's sdk takes: those in MOD_CALL_FAMILIES, sorted (gen.py's bodies, the id)."""
    return sorted(name for name in names if name.startswith(MOD_CALL_FAMILIES))


def mod_call_names_hash(names):
    """The 16 hex digits the modded library's id carries for that list (runtime/codemod.h HLE_FUNCS_HASH).

    The exact bytes hashed: each name mod_call_names(names) gives (sorted), then a newline ("\\n"); sha256 of that UTF-8
    text; its first 16 hex digits. The names alone are hashed, not this file or the family tuple: what the generated sdk
    gets is those bodies, so a name added or removed is another library, while a change that leaves them as they are
    isn't. Empty list: sha256 of no bytes (e3b0c44298fc1c14).
    """
    text = ''.join(name + '\n' for name in mod_call_names(names))
    return hashlib.sha256(text.encode('utf-8')).hexdigest()[:16]


def read_names(path):
    """The names in a file this script wrote (one per line; '#' lines are comments) - gen.py --hle-funcs."""
    names = []
    with open(path, errors='replace') as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith('#'):
                names.append(line)
    return names


def main(argv):
    args = argv[1:]
    want_hash = bool(args) and args[0] == '--hash'  # (the modded library's id: the Makefile's HLE_FUNCS_HASH)
    if want_hash:
        args = args[1:]
    if len(args) not in (1, 2) or (want_hash and len(args) != 1):
        print('usage: tools/hle_funcs.py [--hash] <runtime dir> [<out file>]', file=sys.stderr)
        return 2
    rt = args[0]
    if not os.path.isdir(rt):
        print(f'hle_funcs.py: {rt}: no such folder (the runtime\'s sources: the checkout\'s runtime/)', file=sys.stderr)
        return 1
    names = hle_func_names(rt)
    if not names:
        print(f'hle_funcs.py: {rt}: no HLE_FUNC("...") in its .c files: a package would ship an empty list', file=sys.stderr)
        return 1
    if want_hash:
        if not mod_call_names(names):
            print(f'hle_funcs.py: {rt}: none of the code mod\'s families ({" ".join(MOD_CALL_FAMILIES)}) is an '
                  f'HLE_FUNC: the modded library\'s id would cover no list', file=sys.stderr)
            return 1
        sys.stdout.write(mod_call_names_hash(names) + '\n')
        return 0
    text = ''.join(n + '\n' for n in names)
    if len(args) == 1:
        sys.stdout.write(text)
        return 0
    try:
        with open(args[1], 'w', newline='\n') as f:  # (LF: the file is read by line on every platform)
            f.write(HEADER + text)
    except OSError as e:
        print(f'hle_funcs.py: {args[1]}: {e}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
