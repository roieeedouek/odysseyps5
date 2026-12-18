// Entry of the game code library (runtime/gamelib.h), compiled into it with the generated code: the function
// tables, found by name when the app loads the library. Everything else in it stays hidden.
#include "gamelib.h"

// GAMELIB_MODULES (-D, from the Makefile): X(name) for each module in generated/, in load order.
#ifndef GAMELIB_MODULES
#define GAMELIB_MODULES X(main) X(sdk)
#endif

// CODEMOD_LIB_ID (-D, from the Makefile, the code mod's library only): the library's id, codemod.h codemod_lib_id's -
// the build's id (its CPU level too), the mod's sha256 and its manifest's hash - and the one its .id file holds. It
// is the id the library reports: runtime/gamelib.c gamelib_codemods splits it (the vanilla library's is GAMELIB_ID).
#ifdef CODEMOD_LIB_ID
#define GAMELIB_THIS_ID CODEMOD_LIB_ID
#else
#define GAMELIB_THIS_ID GAMELIB_ID
#endif

#define X(m) extern const uint64_t m##_fn_addrs[], m##_fn_count; extern const GuestFn m##_fn_ptrs[];
GAMELIB_MODULES
#undef X

GAMELIB_EXPORT const GameLibTables *odyssey_game_tables(void) {
#define X(m) {#m, m##_fn_addrs, m##_fn_ptrs, &m##_fn_count},
    static const GameLibModule mods[] = {GAMELIB_MODULES};
#undef X
    _Static_assert(sizeof mods / sizeof mods[0] <= GAMELIB_MAX_MODULES, "too many modules");
    static GameLibTables t = {GAMELIB_ABI, GAMELIB_THIS_ID, sizeof mods / sizeof mods[0]};
    for (uint32_t i = 0; i < t.nmodules; i++) t.modules[i] = mods[i];
    return &t;
}

#ifdef __PROSPERO__
// PS5: the game code is linked statically into the eboot (no dlopen): runtime/gamelib.c gamelib_load calls this.
const GameLibTables *odyssey_static_gamelib_tables(void);
const GameLibTables *odyssey_static_gamelib_tables(void) { return odyssey_game_tables(); }
#endif
