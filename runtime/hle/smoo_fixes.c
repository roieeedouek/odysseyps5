// Fixes for bugs in a known code mod's own code (SMOO-Plus, runtime/codemod.c), each keyed to that release's module and
// to the exact call it guards, so the game and every other caller keep their behaviour. gen.py wraps the function named in
// tools/odyssey_patches.py (ORIGINAL_WRAPPERS_REL_BY_BUILD); the wrapper runs the lifted original and corrects only
// the answer the mod would crash on.
#include "../rt.h"

// SMOO-Plus SR-1.0.0, its loading screen (src/speedboot/SpeedbootLoad.cpp, getStageName, inlined into
// updateProgressBar and updateTextElements): it wraps GameDataFunction::getNextStageName's answer in a sead::SafeString
// and reads its first byte. The game answers NULL when the save has no next stage - a first boot with no save
// (GameDataFile::initializeData empties it) - and the read of address 0 crashed the game at the first frames of the
// loading screen (docs/smoo-plus.md). 0.6.0-pre's same function checked for NULL first.
//
// At those two calls (return addresses subsdk4 + 0x1fc70 and + 0x1fed4) a NULL becomes an empty string, which the mod
// already handles: an empty name falls through to getCurrentStageName, as 0.6.0-pre did. The mod's third caller,
// HakoniwaSequenceSpeedboot::exeLoadStage (+0x1f4f8), checks for NULL itself and picks the first world's stage, so it
// keeps getting NULL.
void smoo_sr_next_stage_name(Cpu *c, GuestFn original_function) {
    uint64_t lr = c->x[30];
    original_function(c);
    if (c->x[0]) return;
    Module *m = loader_module("subsdk4");
    if (!m || (lr != m->base + 0x1fc70 && lr != m->base + 0x1fed4)) return;
    static uint64_t empty;  // (one zero byte of guest-visible memory, made once)
    if (!empty) {
        empty = (uint64_t)(uintptr_t)hle_alloc(16);
        LOG("[codemod] SMOO-Plus SR-1.0.0: the loading screen asked for the next stage of a save with none; "
            "answering an empty name (the mod reads the answer's first byte)\n");
    }
    c->x[0] = empty;
}
