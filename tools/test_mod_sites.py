"""Checks of tools/mod_sites.py against a SMOO-Plus release tree and the manifest in this repo (read-only, no game
files).

    python3 tools/test_mod_sites.py [--release SR-1.0.0] [--src <SMOO-Plus source tree>]
                                    [--json data/mods/smoo-plus/<release>.json]

--release selects the per-release EXPECTED table (default 0.6.0-pre). Without --src it takes --json (default
data/mods/smoo-plus/<release>.json) and checks the manifest in the repo: known sites, then every site's target in the
generator's form. With --src it also runs the tool on that tree (a temp file) and checks the same sites against its
output. Both are checked against the same expectations below. Exits non-zero if a check fails.
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
import traceback

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mod_sites  # noqa: E402

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

MAIN_INIT = '_ZN16HakoniwaSequence4initERKN2al16SequenceInitInfoE'

# (description, module, source, kind, expected target keywords, write, words), per release key in mod_sites.RELEASES.
EXPECTED = {
    '0.6.0-pre': [
        ('GameSystem::init hook, first install in hkMain',
         'main', 'src/main.cpp:708', 'hook', {'symbol': '_ZN10GameSystem4initEv'}, 'trampoline', 1),
        ('bl at main 0x20cb4c (ModeE3 play guide)',
         'main', 'src/main.cpp:753', 'patch', {'offset': 0x20cb4c}, 'bl', 1),
        ('nop at main 0x4DB934 (LifeUpMaxItem demo skip)',
         'main', 'src/main.cpp:793', 'patch', {'offset': 0x4DB934}, 'insn:nop', 1),
        ('nop at main 0x2D250C (notes demo skip)',
         'main', 'src/main.cpp:794', 'patch', {'offset': 0x2D250C}, 'insn:nop', 1),
        ('R_hakoniwaSetNerveCount = _ZN16HakoniwaSequence4initERKN2al16SequenceInitInfoE + 0x4e0, mov w2, #0x1f',
         'main', 'src/main.cpp:785', 'patch', {'symbol': MAIN_INIT, 'addend': 0x4e0}, 'insn:mov w2 #0x1f', 1),
        ('nvnBootstrapLoader hook in sdk (Nvn addon)',
         'sdk', 'sys/addons/Nvn/src/hk/gfx/NvnBootstrapOverride.cpp:144', 'hook', {'symbol': 'nvnBootstrapLoader'},
         'trampoline', 1),
        ('nn::socket::Initialize hook installed inside the GameSystem::init hook',
         'sdk', 'src/main.cpp:102', 'hook', {'symbol': '_ZN2nn6socket10InitializeEPvmmi'}, 'trampoline', 1),
    ],
    # SR-1.0.0: CTAD/lambda declarations, an HkReplaceVarArgs function-name declaration, inline replace/trampoline
    # lambdas (one with a ';' in its body), multiline installAtSym, a writeBranchLinkAtSym and two assemble patches.
    'SR-1.0.0': [
        ('GameSystem::init hook (HkTrampoline name = [](TrampolineStatic(), ...))',
         'main', 'src/hooks/initHooks.cpp:140', 'hook', {'symbol': '_ZN10GameSystem4initEv'}, 'trampoline', 1),
        ('nn::socket::Initialize replace installed inside the gameSystemInit hook',
         'sdk', 'src/hooks/initHooks.cpp:38', 'hook', {'symbol': '_ZN2nn6socket10InitializeEPvmmi'},
         'replace', 1),
        ('nvnBootstrapLoader hook in sdk (Nvn addon, CTAD declaration)',
         'sdk', 'sys/addons/Nvn/src/hk/gfx/NvnBootstrapOverride.cpp:144', 'hook', {'symbol': 'nvnBootstrapLoader'},
         'trampoline', 1),
        ('sead::system::Print HkReplaceVarArgs name = function; (always B in this pin)',
         'main', 'src/hooks/hooks.cpp:183', 'hook', {'symbol': '_ZN4sead6system5PrintEPKcz'}, 'replace', 1),
        ('HakoniwaSequence::init hook',
         'main', 'src/hooks/initHooks.cpp:141', 'hook', {'symbol': MAIN_INIT}, 'trampoline', 1),
        ('initActorInitInfo hook through R_ZN2al17initActorInitInfo',
         'main', 'src/hooks/initHooks.cpp:142', 'hook',
         {'symbol': '_ZN2al17initActorInitInfoEPNS_13ActorInitInfoEPKNS_5SceneEPKNS_13PlacementInfoEPKNS_14LayoutInitInfoE'
                    'PKNS_12ActorFactoryEPNS_12SceneMsgCtrlEPNS_18GameDataHolderBaseE'},
         'trampoline', 1),
        ('unlockCostumeDoorsHook, installAtSym<...> spanning two lines',
         'main', 'src/hooks/qolHooks.cpp:38', 'hook',
         {'symbol': '_ZN2al19listenStageSwitchOnEPNS_15IUseStageSwitchEPKcRKNS_11FunctorBaseE'},
         'trampoline', 1),
        ('writeBranchLinkAtSym R_metroCostumeDoor (+0x40)',
         'main', 'src/hooks/qolHooks.cpp:40', 'patch',
         {'symbol': '_ZN8DoorCity4initERKN2al13ActorInitInfoE', 'addend': 0x40}, 'bl', 1),
        ('inline hk::hook::replace([] {}) (no -> void, no RET special case)',
         'main', 'src/hooks/qolHooks.cpp:34', 'hook', {'symbol': '_ZN2rs16isHoldAmiiboModeEPKN2al18IUseSceneObjHolderE'},
         'replace', 1),
        ("inline hk::hook::trampoline([] { return true; }) (a ';' inside the lambda)",
         'main', 'src/hooks/qolHooks.cpp:49', 'hook', {'symbol': '_ZNK9MapLayout22isEnableCheckpointWarpEv'},
         'trampoline', 1),
        ('writeBranchLinkAtSym R_hakoniwaSetNerveSetup (+0x880)',
         'main', 'src/speedboot/BootHooks.hpp:41', 'patch', {'symbol': MAIN_INIT, 'addend': 0x880}, 'bl', 1),
        ('assemble mov w2, #0x1f at R_hakoniwaSetNerveCount (+0x4e0)',
         'main', 'src/speedboot/BootHooks.hpp:42', 'patch', {'symbol': MAIN_INIT, 'addend': 0x4e0},
         'insn:mov w2 #0x1f', 1),
        ('assemble mov w2, #5 at R_ZN24StageSceneStatePauseMenuNrvStateCount (+0x378)',
         'main', 'src/hooks/modMenuHooks.cpp:80', 'patch',
         {'symbol': '_ZN24StageSceneStatePauseMenuC1EPKcPN2al5SceneEPNS2_25SimpleLayoutAppearWaitEndEP14GameDataHolderRKNS2_13SceneInitInfoERKNS2_13ActorInitInfoERKNS2_14LayoutInitInfoEPNS2_13WindowConfirmEP16StageSceneLayoutbP31SceneAudioSystemPauseController',
          'addend': 0x378}, 'insn:mov w2 #5', 1),
        ('initNerveStateHook (multiline declaration)',
         'main', 'src/hooks/modMenuHooks.cpp:83', 'hook',
         {'symbol': '_ZN24StageSceneStatePauseMenuC1EPKcPN2al5SceneEPNS2_25SimpleLayoutAppearWaitEndEP14GameDataHolderRKNS2_13SceneInitInfoERKNS2_13ActorInitInfoERKNS2_14LayoutInitInfoEPNS2_13WindowConfirmEP16StageSceneLayoutbP31SceneAudioSystemPauseController'},
         'trampoline', 1),
        ('sendShinePacketHook',
         'main', 'src/hooks/syncHooks.cpp:154', 'hook',
         {'symbol': '_ZN16GameDataFunction11setGotShineE20GameDataHolderWriterPK9ShineInfo'}, 'trampoline', 1),
        ('saveWriteHook',
         'main', 'src/hooks/hooks.cpp:189', 'hook', {'symbol': '_ZN14GameConfigData5writeEPN2al11ByamlWriterE'},
         'trampoline', 1),
        ('prepareSpeedBootHook',
         'main', 'src/speedboot/BootHooks.hpp:44', 'hook',
         {'symbol': '_ZN10BootLayoutC1ERKN2al14LayoutInitInfoE'}, 'trampoline', 1),
    ],
}
# The recomp fork builds the same SR-1.0.0 source (its changes add and move no site: tools/mod_sites.py's site list for
# the fork tree is the official manifest's, byte for byte), so it is checked against SR-1.0.0's table too.
EXPECTED['SR-1.0.0-recomp'] = EXPECTED['SR-1.0.0']

# Sites whose "when" must not be "always" (installed at run time, inside another hook).
CONDITIONAL = {
    '0.6.0-pre': {'src/main.cpp:102'},
    'SR-1.0.0': {'src/hooks/initHooks.cpp:38'},
}
CONDITIONAL['SR-1.0.0-recomp'] = CONDITIONAL['SR-1.0.0']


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


def find(sites, module, source, kind):
    return [s for s in sites if s['module'] == module and s['source'] == source and s['kind'] == kind]


def check_sites(sites, checker, label, release):
    expected, conditional = EXPECTED[release], CONDITIONAL[release]
    print(f'[{label}] known sites ({release})')
    for description, module, source, kind, target, write, words in expected:
        matches = find(sites, module, source, kind)
        if len(matches) != 1:
            checker.check(False, f'{description}: {len(matches)} sites at {module} {source} {kind}')
            continue
        site = matches[0]
        checker.check(True, f'{description}: {module} {source}')
        for key, value in target.items():
            checker.expect_equal(site['target'].get(key), value, f'  target {key}')
        checker.expect_equal(site['write'], write, '  write')
        checker.expect_equal(site['words'], words, '  words')
        if source in conditional:
            checker.check(site['when'] != 'always' and site['when'], f'  when is a condition: {site["when"]!r}')
        else:
            checker.check(site['when'].startswith('always'), f'  when starts with always: {site["when"]!r}')


def check_manifest(manifest, checker, label, release):
    print(f'[{label}] manifest header and rules')
    config = mod_sites.RELEASES[release]
    checker.expect_equal(manifest['mod'], 'SMOO-Plus', 'mod')
    checker.expect_equal(manifest['release'], release, 'release')
    checker.expect_equal(manifest['commit'], config['commit'], 'commit')
    checker.expect_equal(manifest['subsdk4_sha256'], config['subsdk4_sha256'], 'subsdk4_sha256')
    checker.expect_equal(manifest['game'],
                         {'version': config['game_version'], 'main_build': '3ca12dfaaf9c82da'}, 'game')
    checker.expect_equal(manifest['hook_words'], config['hook_words'], 'hook_words')
    checker.check(isinstance(manifest['trampoline'], str) and 'B' in manifest['trampoline'], 'trampoline layout')
    checker.check(isinstance(manifest['notes'], str) and manifest['notes'], 'notes text')
    checker.expect_equal(manifest['unresolved'], [], 'unresolved')

    keys = [mod_sites.sort_key(site) for site in manifest['sites']]
    checker.check(keys == sorted(keys), 'sites sorted by module, then target, then kind/write/source')
    duplicate = len(keys) != len(set(key[:2] for key in keys))
    checker.check(not duplicate, 'no target written twice')

    for site in manifest['sites']:
        target = site['target']
        where = f'{site["module"]} {site["source"]} {site["write"]}'
        checker.check(site['module'] in ('main', 'sdk'), f'{where}: module')
        checker.check(site['kind'] in ('hook', 'patch'), f'{where}: kind')
        checker.check(('symbol' in target) != ('offset' in target), f'{where}: one of symbol/offset')
        if 'offset' in target:
            checker.check(isinstance(target['offset'], int) and target['offset'] % 4 == 0, f'{where}: offset aligned')
        else:
            checker.check(target['symbol'].startswith(('_Z', 'nvnBootstrapLoader')) or
                          target['symbol'] in mod_sites.Syms.__dict__, f'{where}: mangled symbol')
            checker.check(target.get('addend', 0) % 4 == 0, f'{where}: addend aligned')
        checker.check(site['write'] in ('trampoline', 'replace', 'ret', 'b', 'bl') or
                      site['write'].startswith('insn:'), f'{where}: write form')
        checker.check(site['words'] >= 1, f'{where}: words')
        checker.check(':' in site['source'], f'{where}: source path:line')
        checker.check(bool(site['when']), f'{where}: when')

    hooks = [s for s in manifest['sites'] if s['kind'] == 'hook']
    checker.check(all(s['words'] == manifest['hook_words'] for s in hooks), 'every hook writes hook_words words')


def run_tool(src, release):
    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, 'out.json')
        result = subprocess.run([sys.executable, os.path.join(HERE, 'tools', 'mod_sites.py'),
                                 '--release', release, '--src', src, '--out', out],
                                capture_output=True, text=True)
        if result.returncode != 0:
            print(result.stdout + result.stderr)
            raise RuntimeError(f'mod_sites.py failed with exit {result.returncode}')
        print('[tools/mod_sites.py] ' + result.stdout.rstrip().replace('\n', '\n[tools/mod_sites.py] '))
        with open(out) as f:
            return json.load(f)


def resolve_checks(src, manifest, checker, release):
    print('[resolver] every site resolves through syms/')
    config = mod_sites.RELEASES[release]
    syms = mod_sites.Syms(src, config['game_version_key'])
    for alias, (rhs, path) in sorted(syms.aliases.items()):
        try:
            module, symbol, addend, _ = syms.resolve(alias)
        except mod_sites.ResolveError as error:
            checker.check(False, f'{alias}: {error}')
            continue
        checker.check(True, f'{alias} -> {symbol or "offset"} {addend:#x} ({module})')
    checker.expect_equal(syms.build_id('smo', config['game_version_key']),
                         '3ca12dfaaf9c82da064d1698df79cda1', 'main build id 1.0.0')
    checker.expect_equal(mod_sites.parse_int('0x4e0'), 0x4e0, 'parse_int hex')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('--release', default=mod_sites.DEFAULT_RELEASE, choices=sorted(mod_sites.RELEASES),
                        help='SMOO-Plus release to check (default %(default)s)')
    parser.add_argument('--src', help='SMOO-Plus source tree at the release commit (runs the tool on it)')
    parser.add_argument('--json', help='manifest to check (default data/mods/smoo-plus/<release>.json)')
    args = parser.parse_args(argv)
    if args.json is None:
        args.json = os.path.join(HERE, 'data', 'mods', 'smoo-plus', f'{args.release}.json')
    checker = Checker()
    try:
        if args.src:
            check_sites(run_tool(args.src, args.release)['sites'], checker, 'tool output', args.release)
        with open(args.json) as f:
            manifest = json.load(f)
        check_manifest(manifest, checker, args.json, args.release)
        check_sites(manifest['sites'], checker, args.json, args.release)
        if args.src:
            resolve_checks(args.src, manifest, checker, args.release)
    except Exception:
        traceback.print_exc()
        checker.failures.append('exception')
    print(f'{checker.passes} checks pass, {len(checker.failures)} fail')
    for failure in checker.failures:
        print(f'  FAIL {failure}')
    return 1 if checker.failures else 0


if __name__ == '__main__':
    sys.exit(main())
