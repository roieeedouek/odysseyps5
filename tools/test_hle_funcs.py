"""Checks of tools/hle_funcs.py and gen.py --hle-funcs: a packaged build's generator gives a code mod's sdk the
runtime's HLE bodies (runtime/hle/hle.h; docs/AI-HANDOFF.md), and the modded library's id carries that list's hash.

    tools/venv/bin/python tools/test_hle_funcs.py [--sdk extracted/exefs/sdk]
                                                  [--sites data/mods/smoo-plus/SR-1.0.0-recomp.json]

(a) the script's names are gen.py's walk (the same HLE_FUNC("...") regex over runtime/**/*.c) and include
    nvnBootstrapLoader and nvnDeviceGetProcAddress; the code mod's families (mod_call_names) are the walk's, and gen.py
    uses that one filter;
(b) the code mod's hash (mod_call_names_hash, --hash): 16 hex digits, stable for a fixed list, unchanged by a name
    outside the families, changed by one added or removed - end to end on a temporary runtime folder too;
(c) gen.py on the game's sdk with --sites, run from a copy of tools/ whose parent has no runtime/ (a package:
    odysseygen/tools/gen.py next to no sources), writes the mod's nvnBootstrapLoader body as the runtime's
    (hle_lookup_impl("nvnBootstrapLoader") in f_<its address>_original) with --hle-funcs, and exits non-zero with the
    error instead of writing a library that can't run without it.

The sdk NSO and the manifest are the checkout's (extracted/ is the untracked symlink to a test copy). No game file is
written outside a temporary folder. Exits 2 (skipped) without the NSO or the manifest.
"""
import argparse
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import hle_funcs  # noqa: E402

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # the checkout
TOOLS = os.path.join(HERE, 'tools')
RUNTIME = os.path.join(HERE, 'runtime')
HLE_SYMBOLS = os.path.join(RUNTIME, 'hle', 'hle_symbols.txt')

# gen.py's walk before tools/hle_funcs.py: the same files, the same regex. The script must give the same names.
HLE_FUNC_RE = re.compile(r'HLE_FUNC\("([^"]+)"')
FAMILIES = ('nvnBootstrapLoader', 'nvnDeviceGetProcAddress')  # (a code mod's SDK families this checks by name)
# (tools/hle_funcs.py's one tuple: the prefixes a code mod's sdk takes; gen.py's bodies and the id's hash both use it)
FAMILY_PREFIXES = ('_ZN2nn4nifm', '_ZN2nn5swkbd', 'nvnBootstrapLoader', 'nvnDeviceGetProcAddress')


class Checker:
    def __init__(self):
        self.failures = []
        self.passes = 0

    def check(self, condition, label):
        if condition:
            self.passes += 1
            print(f'  ok   {label}')
        else:
            self.failures.append(label)
            print(f'  FAIL {label}')

    def expect_equal(self, actual, expected, label):
        self.check(actual == expected, f'{label}: {actual!r}' + ('' if actual == expected else f' (wanted {expected!r})'))


def walk(runtime_dir):
    """gen.py's walk as it was (the same .c files, the same HLE_FUNC("...") pattern); a set, as gen.py used it."""
    names = set()
    for root, _, files in os.walk(runtime_dir):
        for f in files:
            if f.endswith('.c'):
                with open(os.path.join(root, f), errors='replace') as h:
                    names.update(HLE_FUNC_RE.findall(h.read()))
    return names


def run(argv, **kwargs):
    return subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, **kwargs)


def gen_python():
    """A python that can run the generator (tools/venv's, else the one running this test)."""
    for p in (sys.executable, os.path.join(TOOLS, 'venv', 'bin', 'python'),
              os.path.join(TOOLS, 'venv', 'Scripts', 'python.exe')):
        if p and os.path.exists(p) and run([p, '-c', 'import unicorn, capstone']).returncode == 0:
            return p
    return None


def copy_tools(dst):
    """A package's tools/: the generator and the modules it imports, no runtime/ above them."""
    os.makedirs(dst)
    for f in sorted(os.listdir(TOOLS)):
        if f.endswith('.py'):
            shutil.copy2(os.path.join(TOOLS, f), dst)


def check_script(checker, scratch, python):
    print('[a] tools/hle_funcs.py is gen.py\'s walk')
    names = hle_funcs.hle_func_names(RUNTIME)
    checker.check(names == sorted(names), f'sorted ({len(names)} names)')
    expected = walk(RUNTIME)
    checker.expect_equal(len(set(names)), len(expected), 'the same number of names as the walk')
    checker.check(set(names) == expected, 'the same names as the walk (runtime/**/*.c)')
    checker.check(names == sorted(expected), 'exactly the walk, sorted')
    for family in FAMILIES:
        checker.check(family in names, f'{family} in the list')
    mod_calls = hle_funcs.mod_call_names(names)
    checker.expect_equal(hle_funcs.MOD_CALL_FAMILIES, FAMILY_PREFIXES, 'the code mod\'s families (the one tuple)')
    checker.check(mod_calls == sorted(set(mod_calls)) and mod_calls, f'the code mod\'s families: {len(mod_calls)} names')
    checker.check(set(mod_calls) == {n for n in names if n.startswith(hle_funcs.MOD_CALL_FAMILIES)},
                  'gen.py\'s filter is the walk\'s families (mod_call_names)')
    with open(os.path.join(TOOLS, 'gen.py'), errors='replace') as h:
        gen_src = h.read()
    checker.check('mod_call_names(names)' in gen_src and 'mod_calls = (' not in gen_src,
                  'gen.py uses the one filter, with no family tuple of its own')
    out = os.path.join(scratch, 'hle_funcs.txt')
    result = run([python, os.path.join(TOOLS, 'hle_funcs.py'), RUNTIME, out])
    checker.expect_equal(result.returncode, 0, 'the script writes the file')
    checker.check(os.path.exists(out), out)
    if os.path.exists(out):
        checker.check(hle_funcs.read_names(out) == names, f'the file\'s {len(names)} names are the walk\'s, sorted')
    missing = run([python, os.path.join(TOOLS, 'hle_funcs.py'), os.path.join(scratch, 'no-runtime')])
    checker.check(missing.returncode != 0, 'a folder without the runtime exits non-zero')


def check_hash(checker, scratch, python):
    print('[b] the code mod\'s list, hashed (the modded library\'s id: runtime/codemod.h HLE_FUNCS_HASH)')
    base = ['_ZN2nn4nifm10InitializeEv',
            '_ZN2nn5swkbd12ShowKeyboardEPNS0_6StringERKNS0_15ShowKeyboardArgE',
            'nvnBootstrapLoader', 'nvnDeviceGetProcAddress']
    h = hle_funcs.mod_call_names_hash(base)
    checker.check(re.fullmatch(r'[0-9a-f]{16}', h) is not None, f'16 lowercase hex digits: {h}')
    checker.expect_equal(hle_funcs.mod_call_names_hash(list(reversed(base))), h, 'stable for a fixed list (any order)')
    checker.expect_equal(hle_funcs.mod_call_names_hash(base + ['_ZN2nn3vi11GetDisplayIdEv']), h,
                         'unchanged by a name outside the families')
    checker.check(hle_funcs.mod_call_names_hash(base + ['_ZN2nn4nifm99AnotherFunctionEv']) != h,
                  'changed by a family name added')
    checker.check(hle_funcs.mod_call_names_hash(base[:-1]) != h, 'changed by a family name removed')

    # end to end: a temporary runtime folder, as the Makefile asks the script for the id's hash
    rt = os.path.join(scratch, 'rt')
    os.makedirs(rt)
    src = os.path.join(rt, 'hle.c')

    def hash_of(body):
        with open(src, 'w') as f:
            f.write(body)
        result = run([python, os.path.join(TOOLS, 'hle_funcs.py'), '--hash', rt])
        checker.expect_equal(result.returncode, 0, f'--hash on {body.count("HLE_FUNC")} HLE_FUNC(s)')
        return result.stdout.strip()

    one = hash_of('HLE_FUNC("nvnBootstrapLoader", 1);\nHLE_FUNC("_ZN2nn4nifm10InitializeEv", 2);\n')
    checker.expect_equal(one, hle_funcs.mod_call_names_hash(['nvnBootstrapLoader', '_ZN2nn4nifm10InitializeEv']),
                         'the CLI prints the filtered list\'s hash')
    checker.expect_equal(hash_of('HLE_FUNC("nvnBootstrapLoader", 1);\nHLE_FUNC("_ZN2nn4nifm10InitializeEv", 2);\n'
                                 'HLE_FUNC("_ZN2nn3vi11GetDisplayIdEv", 3);\n'), one,
                         'a non-family HLE_FUNC in the runtime: the same')
    checker.check(hash_of('HLE_FUNC("nvnBootstrapLoader", 1);\nHLE_FUNC("_ZN2nn3vi11GetDisplayIdEv", 3);\n') != one,
                  'a family HLE_FUNC removed from the runtime: another hash')
    with open(src, 'w') as f:
        f.write('HLE_FUNC("_ZN2nn3vi11GetDisplayIdEv", 1);\n')
    no_family = run([python, os.path.join(TOOLS, 'hle_funcs.py'), '--hash', rt])
    checker.check(no_family.returncode != 0 and not no_family.stdout.strip(),
                  'HLE_FUNCs, none in the families: non-zero, no hash')
    with open(src, 'w') as f:
        f.write('# nothing\n')
    empty = run([python, os.path.join(TOOLS, 'hle_funcs.py'), '--hash', rt])
    checker.check(empty.returncode != 0 and not empty.stdout.strip(), 'no HLE_FUNC at all: non-zero, no hash')
    checker.check(run([python, os.path.join(TOOLS, 'hle_funcs.py'), '--hash', RUNTIME, 'extra']).returncode != 0,
                  '--hash with an output file: a usage error')


def check_gen(checker, python, sdk, sites, scratch):
    print('[c] gen.py on sdk with --sites from a copy of tools/ that has no ../runtime (a package)')
    pkg = os.path.join(scratch, 'pkg')
    copy_tools(os.path.join(pkg, 'tools'))
    checker.check(not os.path.exists(os.path.join(pkg, 'runtime')), 'the package folder has no runtime/')
    hle_funcs_file = os.path.join(pkg, 'hle_funcs.txt')
    result = run([python, os.path.join(TOOLS, 'hle_funcs.py'), RUNTIME, hle_funcs_file])
    checker.expect_equal(result.returncode, 0, 'the package\'s hle_funcs.txt')

    def gen(outdir, extra):
        return run([python, os.path.join(pkg, 'tools', 'gen.py'), 'sdk', sdk, '0x7004000000', outdir,
                    '--hle', HLE_SYMBOLS, '--sites', sites, '--simd', 'c'] + extra)

    without = gen(os.path.join(pkg, 'sdk-no-file'), [])
    checker.check(without.returncode != 0, 'without --hle-funcs it exits non-zero')
    last = without.stderr.strip().splitlines()[-1] if without.stderr.strip() else '(no stderr)'
    checker.check('a code mod\'s sdk needs the runtime\'s HLE_FUNC names' in without.stderr,
                  f'the error says what is missing: ...{last[-160:]}')
    checker.check(not glob.glob(os.path.join(pkg, 'sdk-no-file', '*.c')), 'without it, no C is written')

    outdir = os.path.join(pkg, 'sdk')
    with_file = gen(outdir, ['--hle-funcs', hle_funcs_file])
    checker.expect_equal(with_file.returncode, 0, 'with --hle-funcs it generates the sdk')
    counts = re.search(r'sdk: (\d+) functions the runtime implements by name', with_file.stderr)
    checker.check(counts is not None and int(counts.group(1)) > 0,
                  f'the generator found the runtime\'s bodies: {counts.group(0) if counts else "(no line)"}')

    # the mod's nvnBootstrapLoader site (sdk_sites.c registers it against the SDK's own address) must have the
    # runtime's body, not the lifted console code
    site_file = os.path.join(outdir, 'sdk_sites.c')
    addr = None
    if os.path.exists(site_file):
        with open(site_file) as h:
            m = re.search(r'codemod_register_site\(0x([0-9a-f]+)ull, 0x[0-9a-f]+, \d+, f_[0-9a-f]+_original, "sdk"\);'
                          r'\s*// nvnBootstrapLoader', h.read())
        addr = int(m.group(1), 16) if m else None
    checker.check(addr is not None, 'sdk_sites.c registers nvnBootstrapLoader\'s entry site')
    if addr is not None:
        body = None
        for path in sorted(glob.glob(os.path.join(outdir, '*.c'))):
            with open(path, errors='replace') as h:
                text = h.read()
            i = text.find(f'void f_{addr:x}_original(Cpu *c) {{')
            if i >= 0:
                body = text[i:text.find('}', i) + 1]
                break
        checker.check(body is not None, f'f_{addr:x}_original was written')
        if body is not None:
            checker.check('hle_lookup_impl("nvnBootstrapLoader")' in body,
                          f'f_{addr:x}_original is the runtime\'s body (hle_lookup_impl("nvnBootstrapLoader"))')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--sdk', default=os.path.join(HERE, 'extracted', 'exefs', 'sdk'))
    ap.add_argument('--sites', default=os.path.join(HERE, 'data', 'mods', 'smoo-plus', 'SR-1.0.0-recomp.json'))
    args = ap.parse_args()
    missing = [p for p in (args.sdk, args.sites, HLE_SYMBOLS) if not os.path.exists(p)]
    if missing:
        print(f'test_hle_funcs: skipped, no {", ".join(missing)} (the game\'s sdk and its manifest are needed)')
        return 2
    python = gen_python()
    if python is None:
        print('test_hle_funcs: no python that imports the generator\'s packages (capstone, unicorn): '
              'run it with tools/venv/bin/python')
        return 2
    checker = Checker()
    scratch = tempfile.mkdtemp(prefix='hle-funcs-')
    try:
        check_script(checker, scratch, python)
        check_hash(checker, scratch, python)
        check_gen(checker, python, args.sdk, args.sites, scratch)
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
    print(f'{checker.passes} checks ok, {len(checker.failures)} failed')
    for failure in checker.failures:
        print(f'  FAILED: {failure}')
    return 0 if not checker.failures else 1


if __name__ == '__main__':
    sys.exit(main())
