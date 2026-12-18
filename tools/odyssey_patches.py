"""Per-instruction replacements for Super Mario Odyssey 1.0.0 (main, build ODYSSEY_MAIN_BUILD), applied by gen.py
(guest address -> function(gen, addr) returning C code).

sead heaps with their lock always on: sead::Heap::Heap only uses its CriticalSection when created with enableLock,
and Odyssey creates e.g. "StationedResourceHeap" without one: its loader threads (al::AsyncFunctorThread, e.g.
HakoniwaSequence::initSystem, WorldResourceLoader) run on the main thread's core at a lower priority, so on the
Switch they never run at the same time as it. Here every guest thread runs in parallel: an allocation now and then
failed in a consistent heap with 392 MB free (sead halt at boot). The constructor's
`csel w8, w8, w9, ne` (flags | 1 if enableLock, else flags & ~1) keeps flags | 1.
"""
import os
import struct

# Every address in this file is authored at the console's (and the PC build's) main base, 0x7000000000. gen.py lifts at
# whatever base it is given (PS5: 0x1000000000, rt.h's __PROSPERO__ layout), so the tables are rebased to gen.base when
# a module is generated (rebase_patches & co, below), and each handler gets the address as lifted. A handler that looks
# up one of its tables or compares a branch target turns that address back into the authored one (authored(gen, a)) or
# the authored target into the lifted one (lifted(gen, t)).
AUTHORED_BASE = 0x7000000000


def authored(gen, a):
    """The address a (at gen.base) as this file authors it (at AUTHORED_BASE)."""
    return a - gen.base + AUTHORED_BASE


def lifted(gen, a):
    """The authored address a (at AUTHORED_BASE) at gen.base."""
    return a - AUTHORED_BASE + gen.base


def rebase_table(table, base):
    """A {authored address: value} table keyed at base instead."""
    return {a - AUTHORED_BASE + base: v for a, v in table.items()}


def _hook_addr(h):
    """An ODYSSEY_HOOKS entry: an authored main address (0x70...), or an offset into main (below AUTHORED_BASE)."""
    a = int(h, 16)
    return a if a >= AUTHORED_BASE else AUTHORED_BASE + a

ODYSSEY_MAIN_BUILD = '3ca12dfaaf9c82da'

HEAP_LOCK_SITE = 0x7000743fa0  # sead::Heap::Heap(name, parent, start, size, direction, enableLock) + 0xe8


def _heap_lock(gen, a):
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == 0x1a891108, hex(w)  # csel w8, w8, w9, ne
    return f'c->x[8] = (uint32_t)c->x[8];  /* {a:#x}: csel w8, w8, w9, ne -> heap lock always on */'


PATCHES = {HEAP_LOCK_SITE: _heap_lock}


# Wide screen (runtime/hle/odyssey_wide.c): a value the game takes for its 16:9 screen, times odyssey_wide() (the
# window's aspect / 16:9 when the image fills a wider window, else 1) right after the instruction that produces it.
# The camera: al::CameraPoseUpdater hands its aspect (+0xc0, 16:9) to al::Projection::setProj (in s3): a wider view at
# the same height (Hor+), and culling, shadows and al::calcLayoutPosFromWorldPos (layout width = aspect x 720) follow.
# The layouts: the width al::getLayoutDisplayWidth() returns (1280) where it sizes the screen - the layouts' projection
# (al::initDrawInfoDefault: the HUD keeps its shape, centred, with room at the sides), the life gauge and Cappy's
# off-screen marker kept on the screen, the 2D effects' projection. Not where StageScene / TitleMenuScene::drawMain
# make the layouts' viewport from it: that stays the whole target.
WIDE_SITES = {  # address: (instruction word, s register to widen, the factor)
    # al::CameraPoseUpdater::init: ldp s3, s1, [x19, #0xc0]
    0x7000837914: (0x2d580663, 3, 'odyssey_wide()'),
    # al::CameraPoseUpdater::update: ldp s1, s3, [x19, #0xbc] (where a new factor takes effect)
    0x7000837a54: (0x2d578e61, 3, 'odyssey_wide_camera()'),
    # al::initDrawInfoDefault: ucvtf s0, w0 (left; x20 = the DrawInfo), ucvtf s0, w0 (right)
    0x7000a63c94: (0x1e230000, 0, 'odyssey_wide_drawinfo(c->x[20])'),
    0x7000a63cb4: (0x1e230000, 0, 'odyssey_wide()'),
    # CounterLifeCtrl::calcLayoutTransByPlayer: ucvtf s0, w0 (left limit), ucvtf s1, w0 (right limit)
    0x70001e813c: (0x1e230000, 0, 'odyssey_wide()'),
    0x70001e816c: (0x1e230001, 1, 'odyssey_wide()'),
    # HackCap::updateFrameOutLayout: ucvtf s0, w0
    0x70003fb8b0: (0x1e230000, 0, 'odyssey_wide()'),
    # alEffectSystemFunction::drawEffect2D: ucvtf s8, w0
    0x7000883064: (0x1e230008, 8, 'odyssey_wide()'),
}


def _wide(gen, a):
    word, reg, k = WIDE_SITES[authored(gen, a)]
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == word, f'{a:#x}: {w:#x}'
    code = ' '.join(gen.render_single(gen.lift(a), a, None, set()))
    decl = 'extern float odyssey_wide(void), odyssey_wide_camera(void), odyssey_wide_drawinfo(uint64_t);'
    return f'{code} {{ {decl} FP_SETS({reg}, VSF32({reg}) * {k}); }}  /* {a:#x}: wide screen */'


for _a in WIDE_SITES:
    PATCHES[_a] = _wide


# Draw distance (runtime/hle/odyssey_draw.c): a distance the game culls or picks detail by, times (or, for the LOD's
# camera distance, divided by) odyssey_draw_distance() right after the instruction that produces it.
DRAW_SITES = {  # address: (instruction word, s register, '*' or '/')
    # al::ClippingJudge::update: ldr s1, [x8, #0x20] - ClippingFarAreaObserver's far clipping distance, handed to
    # FrustumRadar::calcFrustumArea (its far: every actor's far clipping)
    0x7000842c24: (0xbd402101, 1, '*'),
    # al::FarDistanceDitherAnimator::update: ldr s3, [x19, #0x1c] - the distance the object fades out at
    0x7000969760: (0xbd401e63, 3, '*'),
    # al::ModelLodCtrl::update: fmul s8, s8, s0 - the camera distance (fovy-scaled) the LOD levels are picked by
    0x700094ca48: (0x1e200908, 8, '/'),
}


def _draw_distance(sites):
    def patch(gen, a):
        word, reg, op = sites[authored(gen, a)]
        w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
        assert w == word, f'{a:#x}: {w:#x}'
        code = ' '.join(gen.render_single(gen.lift(a), a, None, set()))
        return (f'{code} {{ extern float odyssey_draw_distance(void); '
                f'FP_SETS({reg}, VSF32({reg}) {op} odyssey_draw_distance()); }}  /* {a:#x}: draw distance */')
    return patch


for _a in DRAW_SITES:
    PATCHES[_a] = _draw_distance(DRAW_SITES)


# Shadow distance (runtime/hle/odyssey_draw.c odyssey_shadow_distance), times the factor at two places:
#   - al::ShadowDirector::getCurrentFar (its parameter's far x the director's scale: fmul s0, s0, s1): how far from the
#     camera models still cast shadows (its only caller is al::ModelCtrl::calcView);
#   - al::ShadowDirector::update, the far handed to al::DepthShadowDrawer::setNearFar (mov v3.16b, v8.16b): how far the
#     sun's shadow map reaches. (#135: only the first was patched; the shadows' reach didn't change.)
# The value is the register each instruction leaves the far in.
SHADOW_SITES = {0x7000a1e574: (0x1e210800, 0), 0x7000a1dfa0: (0x4ea81d03, 3)}


def _shadow_distance(sites):
    def patch(gen, a):
        w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
        want, reg = sites[authored(gen, a)]
        assert w == want, f'{a:#x}: {w:#x}'
        code = ' '.join(gen.render_single(gen.lift(a), a, None, set()))
        if reg == 3:  # (the shadow map's far: the runtime scales it, and can log it with the cascades' splits in s0-s2)
            return (f'{code} {{ extern void odyssey_shadow_far(Cpu *); odyssey_shadow_far(c); }}  '
                    f'/* {a:#x}: shadow distance (the far of the shadow map) */')
        return (f'{code} {{ extern float odyssey_shadow_distance(void); '
                f'FP_SETS({reg}, VSF32({reg}) * odyssey_shadow_distance()); }}  /* {a:#x}: shadow distance */')
    return patch


for _a in SHADOW_SITES:
    PATCHES[_a] = _shadow_distance(SHADOW_SITES)


# Field of view (runtime/hle/odyssey_draw.c odyssey_fov): al::CameraPoseUpdater::update turns the camera's vertical
# field of view into radians (fmul s2, s1, s2) for al::Projection::setProj - the scene's projection, every camera.
FOV_SITES = {0x7000837a50: 0x1e220822}


def _fov(sites):
    def patch(gen, a):
        w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
        assert w == sites[authored(gen, a)], f'{a:#x}: {w:#x}'
        code = ' '.join(gen.render_single(gen.lift(a), a, None, set()))
        return (f'{code} {{ extern float odyssey_fov(float); FP_SETS(2, odyssey_fov(VSF32(2))); }}  '
                f'/* {a:#x}: field of view */')
    return patch


for _a in FOV_SITES:
    PATCHES[_a] = _fov(FOV_SITES)


# Debug hooks (make gen with ODYSSEY_HOOKS=<addr>[,<addr>...], hex): each listed instruction first calls the runtime's
# odyssey_debug_hook(c, addr) (runtime/hle/odyssey_debug.c, ODYSSEY_HOOK_LOG says what it logs), then runs as usual.
# Only instructions that fall through or return (no branches).
def _debug_hook(gen, a):
    ins = gen.lift(a)
    assert ins.kind in ('op', 'asm', 'trap', 'ret'), f'{a:#x}: no hook on a {ins.kind}'
    code = ' '.join(gen.render_single(ins, a, None, set()))
    return f'{{ extern void odyssey_debug_hook(Cpu *, uint64_t); odyssey_debug_hook(c, {a:#x}ull); }} {code}'


# ModelKeeper::calc is called directly from the lifted game, bypassing dispatch overrides.
# Observe the models updated on the simulation tick so the extra draw can sample their skeletal clips.
PATCHES[0x700094c428] = _debug_hook
# StageScene::drawMain, just after copying the live LookAtCamera to its stack.
PATCHES[0x70004ccbc8] = _debug_hook


def _particle_tick(target_authored):
    def patch(gen, a):
        # Both System::Draw and BatchCalculationComputeShaderEmitter can advance GPU particles.
        # Keep their draw and buffer handling intact while reusing particle positions on extra draws.
        target = lifted(gen, target_authored)
        ins = gen.lift(a)
        assert ins.kind == 'bl' and ins.target == target, f'{a:#x}: unexpected particle update call'
        code = ' '.join(gen.render_single(ins, a, None, set()))
        return (f'{{ extern _Bool odyssey_skip_extra_particle_update(void); extern void f_{target:x}(Cpu *); '
                f'if (!odyssey_skip_extra_particle_update()) {{ {code} }} }}')
    return patch


_particle_compute_tick = _particle_tick(0x7000b45ae8)
PATCHES[0x7000b398d0] = _particle_compute_tick
PATCHES[0x7000b39d2c] = _particle_compute_tick


for _h in filter(None, os.environ.get('ODYSSEY_HOOKS', '').replace(' ', '').split(',')):
    PATCHES[_hook_addr(_h)] = _debug_hook


# Super Mario Odyssey 1.4.1 (main build b424be150a8e7d78): each 1.0.0 site above at its place in 1.4.1's main, found by
# tools/port141.py (the same instruction word in the matched function) and read by eye with tools/dis141.py.
ODYSSEY_141_BUILD = 'b424be150a8e7d78'
SITES_141 = {
    HEAP_LOCK_SITE: 0x7000954ea4,   # sead::Heap::Heap + 0xe4: csel w8, w8, w9, ne (same word)
    0x7000837914: 0x70005adf40,     # al::CameraPoseUpdater::init: ldp s3, s1 (same word)
    0x7000837a54: 0x70005ae094,     # al::CameraPoseUpdater::update: ldp s1, s3 (same word)
    0x7000a63c94: 0x70006330d4,     # al::initDrawInfoDefault: ucvtf after the layout width (now width(0))
    0x7000a63cb4: 0x70006330fc,     # ... the second width
    0x70001e813c: 0x70001ca548,     # CounterLifeCtrl::calcLayoutTransByPlayer: ucvtf s0 after the width
    0x70001e816c: 0x70001ca57c,     # ... ucvtf s1 (same word)
    0x70003fb8b0: 0x70003a1008,     # HackCap::updateFrameOutLayout: ucvtf s0 after the width
    0x7000883064: 0x70005fcdc4,     # alEffectSystemFunction::drawEffect2D: ucvtf s8 after the width
    0x700094c428: 0x70006b9ec0,     # al::ModelKeeper::calc's entry (debug hook)
    0x70004ccbc8: 0x7000473354,     # StageScene::drawMain, after the camera copy (debug hook)
    0x7000b398d0: 0x700091e0ac,     # nn::vfx::System::DrawEmitter: bl CalculateComputeShader
    0x7000b39d2c: 0x700091e2a4,     # nn::vfx::System::BatchCalculationComputeShaderEmitter: bl CalculateComputeShader
    0x7000842c24: 0x70005ba67c,     # al::ClippingJudge::update: ldr s1, [x8, #0x20] (same word)
    0x7000969760: 0x70006d8f88,     # al::FarDistanceDitherAnimator::update: ldr s3, [x19, #0x1c] (same word)
    0x700094ca48: 0x70006bad48,     # al::ModelLodCtrl::update: fmul s8, s8, s0 (same word; 1.4.1's fovy part differs)
}
CALC_COMPUTE_SHADER_141 = 0x700092c020  # nn::vfx::detail::EmitterCalculator::CalculateComputeShader (1.0.0: 0x7000b45ae8)

# The 1.4.1 table: the same replacements at the 1.4.1 sites. The wide-screen sites keep their instruction words; in
# 1.4.1's al::initDrawInfoDefault the DrawInfo is in x19 (1.0.0: x20).
WIDE_SITES_141 = {SITES_141[a]: v for a, v in WIDE_SITES.items()}
WIDE_SITES_141[SITES_141[0x7000a63c94]] = (0x1e230000, 0, 'odyssey_wide_drawinfo(c->x[19])')


def _wide_141(gen, a):
    word, reg, k = WIDE_SITES_141[authored(gen, a)]
    w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
    assert w == word, f'{a:#x}: {w:#x}'
    code = ' '.join(gen.render_single(gen.lift(a), a, None, set()))
    decl = 'extern float odyssey_wide(void), odyssey_wide_camera(void), odyssey_wide_drawinfo(uint64_t);'
    return f'{code} {{ {decl} FP_SETS({reg}, VSF32({reg}) * {k}); }}  /* {a:#x}: wide screen (1.4.1) */'


PATCHES_141 = {SITES_141[HEAP_LOCK_SITE]: _heap_lock}
for _a in WIDE_SITES_141:
    PATCHES_141[_a] = _wide_141
SHADOW_SITES_141 = {0x700079e6a4: (0x1e210800, 0),  # al::ShadowDirector::getCurrentFar: fmul s0, s0, s1 (the same code)
                    0x700079e190: (0x4ea81d03, 3)}  # al::ShadowDirector::update: the far for setNearFar
for _a in SHADOW_SITES_141:
    PATCHES_141[_a] = _shadow_distance(SHADOW_SITES_141)
FOV_SITES_141 = {0x70005ae090: 0x1e220822}  # al::CameraPoseUpdater::update (the same code)
for _a in FOV_SITES_141:
    PATCHES_141[_a] = _fov(FOV_SITES_141)
DRAW_SITES_141 = {SITES_141[a]: v for a, v in DRAW_SITES.items()}
for _a in DRAW_SITES_141:
    PATCHES_141[_a] = _draw_distance(DRAW_SITES_141)
PATCHES_141[SITES_141[0x700094c428]] = _debug_hook
PATCHES_141[SITES_141[0x70004ccbc8]] = _debug_hook
PATCHES_141[SITES_141[0x7000b398d0]] = _particle_tick(CALC_COMPUTE_SHADER_141)
PATCHES_141[SITES_141[0x7000b39d2c]] = _particle_tick(CALC_COMPUTE_SHADER_141)
for _h in filter(None, os.environ.get('ODYSSEY_HOOKS', '').replace(' ', '').split(',')):
    PATCHES_141[_hook_addr(_h)] = _debug_hook

# Functions replaced by the runtime (runtime/hle/hle_symbols.txt) that 1.4.1's main has no names for: address -> name
HLE_141 = {
    0x700097bfa0: '_ZN4sead6system4HaltEv',
    0x70004dba00: '_ZN14GameDataHolder44readFromSaveDataBufferCommonFileOnlyLanguageEv',  # (code shape: odyssey_language.c)
    # the mouse camera without a stick's limit (runtime/hle/input.c); 1.4.1 had none, so the mouse was the right stick
    # there, capped at full tilt (#11). ProjectCameraInput's vtable slot 0, a branch to calcCameraMoveInput (0x70005172b0)
    0x70000c1310: '_ZNK18ProjectCameraInput14calcInputStickEPN4sead7Vector2IfEE',
}

# main's build -> its patches (gen.py; other modules and builds are lifted unpatched)
PATCHES_BY_BUILD = {ODYSSEY_MAIN_BUILD: PATCHES, ODYSSEY_141_BUILD: PATCHES_141}
HLE_BY_BUILD = {ODYSSEY_141_BUILD: HLE_141}

# These functions also have direct compiled callers. Retain their complete
# generated bodies and pass the original to a narrow runtime wrapper.
ORIGINAL_WRAPPERS_BY_BUILD = {
    ODYSSEY_MAIN_BUILD: {
        0x7000aeee10: 'odyssey_coop_find_glyph',
        0x70001ee25c: 'odyssey_coop_set_tutorial',
        0x70008b3820: 'odyssey_coop_set_pane',
    },
    ODYSSEY_141_BUILD: {
        0x70008e2b6c: 'odyssey_coop_find_glyph',
        0x70001cd6e0: 'odyssey_coop_set_tutorial',
        0x70006314e0: 'odyssey_coop_set_pane',
    },
}

# A code mod's module, by its offset from the module's base (the base is chosen at load: runtime/codemod.c subsdk4_base,
# gen.py's base argument). The key is the module file's sha256 prefix, as gen.py computes it from the NSO it reads
# ('sha256:552e8cb3' = SMOO-Plus SR-1.0.0's official subsdk4): these clang modules have no build id, and the embedded SDK
# version they carry ('sdk910d1' there) is not unique to one binary. Our fork's build (sha256 fe0c76d5...) has the fix in
# its source, so it has no entry here.
ORIGINAL_WRAPPERS_REL_BY_BUILD = {
    # SR-1.0.0's import stub for GameDataFunction::getNextStageName: its loading screen (SpeedbootLoad) reads the first
    # byte of the answer, which is NULL on a save with no next stage (a first boot): runtime/hle/smoo_fixes.c
    'sha256:552e8cb3': {
        0x8cdc0: 'smoo_sr_next_stage_name',
    },
}

def _coop_camera(gen, addr):
    return ('void odyssey_coop_near_zero(Cpu *); '
            f'c->x[30] = 0x{addr + 4:x}ull; odyssey_coop_near_zero(c);')

PATCHES[0x700044dfb8] = _coop_camera
PATCHES_141[0x70003f0cd4] = _coop_camera


# Sherm, the tank capture (TankStateHack::updateCamera), resets its camera's gyro aim
# (alCameraPoserFunction::resetGyro) when a flag of its asks: the camera's view (CameraPoser +0xa8, 1.4.1 +0xb0) is
# read without a check, and a camera without its view crashed reading address 0 - a player entering a pipe in the
# rainy Metro Kingdom with a Sherm nearby (#138, game 1.4.1). The three calls are skipped while the view is missing;
# the reset then happens at the next update that has it.
def _tank_reset_gyro(target_authored, view_off):
    def patch(gen, a):
        target = lifted(gen, target_authored)
        ins = gen.lift(a)
        assert ins.kind == 'bl' and ins.target == target, f'{a:#x}: unexpected resetGyro call'
        code = ' '.join(gen.render_single(ins, a, None, set()))
        return (f'{{ extern void f_{target:x}(Cpu *); uint64_t poser = c->x[0]; '
                f'if (poser && *(const uint64_t *)(uintptr_t)(poser + {view_off:#x})) '
                f'{{ {code} }} }}  /* {a:#x}: resetGyro only with a camera view (#138) */')
    return patch


for _a in (0x700018c3c8, 0x700018c5ac, 0x700018c6c8):
    PATCHES[_a] = _tank_reset_gyro(0x7000835b20, 0xa8)
for _a in (0x7000170b04, 0x7000170bb4, 0x7000170cd0):
    PATCHES_141[_a] = _tank_reset_gyro(0x70005abe10, 0xb0)


# Sherm's aim speed (#165; Controls > "Sherm aim" sliders, runtime/hle/input.c odyssey_sherm_aim). Its updateCamera
# normalizes the right stick (any tilt is full speed in that direction) and builds an aim velocity per axis, +0xdc
# horizontal and +0xe0 vertical, that grows by a fixed step each update up to a top speed - different steps and tops for
# the two axes - and then adds it to the aim angles (+0xd0, +0xd4): `ldp s2, s3, [x19, #0xd0]; fadd s0, s0, s3
# (vertical); fadd s1, s1, s2 (horizontal)`. The velocity is scaled there, before each add: speed and build-up both
# follow the slider, each axis its own; 100% is the game's own.
def _sherm_aim(word, reg, axis):
    def patch(gen, a):
        w = struct.unpack_from('<I', gen.nso.image, a - gen.base)[0]
        assert w == word, f'{a:#x}: {w:#x}'
        code = ' '.join(gen.render_single(gen.lift(a), a, None, set()))
        return (f'{{ extern float odyssey_sherm_aim(int); FP_SETS({reg}, VSF32({reg}) * odyssey_sherm_aim({axis})); }} '
                f'{code}  /* {a:#x}: Sherm aim speed (#165) */')
    return patch


PATCHES[0x700018c554] = _sherm_aim(0x1e232800, 0, 1)      # fadd s0, s0, s3: vertical
PATCHES[0x700018c558] = _sherm_aim(0x1e222821, 1, 0)      # fadd s1, s1, s2: horizontal
PATCHES_141[0x7000170dd8] = _sherm_aim(0x1e232800, 0, 1)
PATCHES_141[0x7000170ddc] = _sherm_aim(0x1e222821, 1, 0)


# ---- the tables at a module's base (gen.py Module: its base, the module's build)
def rebase_patches(build, base):
    """main's patches for this build at base: {lifted address: handler(gen, lifted address)}."""
    return rebase_table(PATCHES_BY_BUILD.get(build, {}), base)


def rebase_hle(build, base):
    """HLE_BY_BUILD's replacements by address for this build, at base."""
    return rebase_table(HLE_BY_BUILD.get(build, {}), base)


def rebase_original_wrappers(build, base):
    """ORIGINAL_WRAPPERS_BY_BUILD's entries for this build, at base (the _REL_ table is by offset already)."""
    return rebase_table(ORIGINAL_WRAPPERS_BY_BUILD.get(build, {}), base)
