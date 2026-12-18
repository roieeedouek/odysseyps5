// A test tool: play one of the game's big story cutscenes straight away, without a save at that point of the story.
// ODYSSEY_DEMO=<stage>[@<frame>], <stage> one of the cutscene stages DemoScene plays (DemoScene::exePlay):
//   DemoOpeningStage                the new game's opening on Bowser's airship
//   DemoCrashHomeStage              the Odyssey's crash
//   DemoCrashHomeFallStage          Mario's flashback to Peach and Bowser after the crash (#308's "slideshow" report)
//   DemoBossRaidAttackStage         the Ruined Kingdom's dragon attacking the Odyssey
//   DemoLavaWorldScenario1EndStage  the Luncheon Kingdom's first part ending
//   DemoEndingStage                 the ending
// How the game plays the Luncheon one (HakoniwaSequence::exePlayStage, after its Big Moon): the sequence's simple
// cutscene state (HakoniwaStateSimpleDemo, its stage name set once in HakoniwaSequence::init) is reached through the
// Destroy step that takes the stage scene down first. Here, from the frame asked for, the next PlayStage step does the
// same with the stage name given: setStageName, the wipe closed at once, setNerve(that Destroy step). The cutscene then
// plays in its own DemoScene, and after it the game loads the next stage as it would.
// Wrapped: the PlayStage nerve's execute (virtual, called every frame while a stage plays), for its sequence.
// Game 1.0.0 and 1.4.1. (A test script's "frame:shot:" pictures wait for the game to read the controller, which the
// ending does not do: there ODYSSEY_WINDOW_SHOT takes them.)
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../rt.h"

uint64_t renderer_present_count(void);
bool loader_main_is_v141(void);

// Offsets in main: HakoniwaSequence's PlayStage nerve and its Destroy step towards the simple cutscene, al::setNerve,
// HakoniwaStateSimpleDemo::setStageName, al::WipeHolder::startCloseEnd; in the sequence its WipeHolder and the flag
// the game sets before such a Destroy step (its HakoniwaStateSimpleDemo is at +0xe0 in both). 1.4.1's found from its
// HakoniwaSequence::init (where "DemoLavaWorldScenario1EndStage" is set) and exePlayStage (where it is started).
static const struct { uint64_t play_stage, destroy, set_nerve, set_stage_name, wipe_close_end; uint32_t wipe, flag; } k_at[2] = {
    {0x1d977d0, 0x1d97818, 0x959af4, 0x513ad4, 0x99dd10, 0x1b0, 0x100},  // 1.0.0
    {0x12d0408, 0x12d0458, 0x6c7b20, 0x4b9ff0, 0x70df40, 0x1c0, 0x110},  // 1.4.1
};
#define SEQ_SIMPLE_DEMO 0xe0

static char g_stage[64];
static uint64_t g_at, g_base;
static bool g_done;
static GuestFn g_play_stage;  // (the PlayStage nerve's execute)

static void call(Cpu *c, uint64_t fn, uint64_t a, uint64_t b) {
    Cpu g = *c;
    g.x[0] = a, g.x[1] = b;
    guest_call(&g, g_base + fn);
}

static void play_stage(Cpu *c) {  // (x0: the nerve, x1: its NerveKeeper - whose first field is the sequence)
    uint64_t keeper = c->x[1];
    g_play_stage(c);
    if (g_done || renderer_present_count() < g_at || !keeper) return;
    int v = loader_main_is_v141();
    uint64_t seq = *(uint64_t *)(uintptr_t)keeper, state = seq ? *(uint64_t *)(uintptr_t)(seq + SEQ_SIMPLE_DEMO) : 0;
    uint64_t wipe = seq ? *(uint64_t *)(uintptr_t)(seq + k_at[v].wipe) : 0;
    if (!state || !wipe) { LOG("[demo] no cutscene state in the sequence (%llx)\n", (unsigned long long)seq); g_done = true; return; }
    g_done = true;
    static const char fade[] = "FadeBlack";
    call(c, k_at[v].set_stage_name, state, (uint64_t)(uintptr_t)g_stage);
    call(c, k_at[v].wipe_close_end, wipe, (uint64_t)(uintptr_t)fade);
    *(uint8_t *)(uintptr_t)(seq + k_at[v].flag) = 1;
    call(c, k_at[v].set_nerve, seq, g_base + k_at[v].destroy);
    LOG("[demo] frame %llu: %s requested\n", (unsigned long long)renderer_present_count(), g_stage);
}

// ODYSSEY_TEST_FOLLOW_CAPPY=<frame> (tests, game 1.0.0): from that frame, while Cappy runs ahead of Mario at the start
// of a new game (OpeningStageStartCapManHero), Mario is put next to him whenever he is far - so the run, the talk and
// Bowser scenes after it play without a player (the cutscene slowdown reports of 2026-12-15).
static GuestFn g_cap_control;
static uint64_t g_follow_from;
static void cap_control(Cpu *c) {
    extern uint64_t odyssey_test_player_actor(void);
    uint64_t cap = c->x[0], mario = odyssey_test_player_actor(), now = renderer_present_count();
    static uint64_t last;
    static int hold;
    static float to[3];
    if (mario >= GUEST_LO && mario < GUEST_HI - 0x58 && cap >= GUEST_LO && cap < GUEST_HI - 0x58) {
        uint64_t ck = *(uint64_t *)(uintptr_t)(cap + 0x50), mk = *(uint64_t *)(uintptr_t)(mario + 0x50);
        if (ck >= GUEST_LO && ck < GUEST_HI - 0x14 && mk >= GUEST_LO && mk < GUEST_HI - 0x14) {
            float *cp = (float *)(uintptr_t)(ck + 8), *mp = (float *)(uintptr_t)(mk + 8);
            if (hold) { memcpy(mp, to, sizeof to); hold--; }
            else if (now >= g_follow_from && now - last >= 90) {
                last = now;
                float dx = mp[0] - cp[0], dz = mp[2] - cp[2], d = sqrtf(dx * dx + dz * dz);
                LOG("[follow] frame %llu cappy %.0f %.0f %.0f mario %.0f %.0f %.0f (%.0f apart)\n", (unsigned long long)now,
                    cp[0], cp[1], cp[2], mp[0], mp[1], mp[2], d);
                if (d > 450 && d > 1) {
                    to[0] = cp[0] + dx / d * 300, to[1] = cp[1] + 60, to[2] = cp[2] + dz / d * 300;
                    memcpy(mp, to, sizeof to);
                    hold = 3;
                }
            }
        }
    }
    g_cap_control(c);
}
static void follow_boot(void) {
    const char *e = getenv("ODYSSEY_TEST_FOLLOW_CAPPY");
    if (!e || loader_main_is_v141()) return;
    g_follow_from = strtoull(e, NULL, 10);
    if (!(g_cap_control = dispatch_lookup(MAIN_ADDR(0x3a8b24)))) { LOG("[follow] no OpeningStageStartCapManHero::control\n"); return; }
    hle_override(MAIN_ADDR(0x3a8b24), cap_control, "test: follow Cappy");
    LOG("[follow] armed from frame %llu\n", (unsigned long long)g_follow_from);
}

void odyssey_demo_test_boot(void) {
    follow_boot();
    const char *e = getenv("ODYSSEY_DEMO");
    if (!e || !*e) return;
    snprintf(g_stage, sizeof g_stage, "%s", e);
    char *at = strchr(g_stage, '@');
    g_at = at ? strtoull(at + 1, NULL, 10) : 0;
    if (at) *at = 0;
    int v = loader_main_is_v141();
    const Module *main = loader_module("main");
    if (!main) { LOG("[demo] not available on this game version\n"); return; }
    g_base = main->base;
    // the PlayStage nerve: an object whose first word is its vtable, whose first entry is execute
    uint64_t vt = *(uint64_t *)(uintptr_t)(g_base + k_at[v].play_stage), exec = vt ? *(uint64_t *)(uintptr_t)vt : 0;
    if (!exec || !(g_play_stage = dispatch_lookup(exec))) { LOG("[demo] PlayStage step not found\n"); return; }
    hle_override(exec, play_stage, "test: story cutscene");
    LOG("[demo] armed: %s from frame %llu\n", g_stage, (unsigned long long)g_at);
}
