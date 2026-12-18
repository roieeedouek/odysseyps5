// Code mods: the game code library's side of them (runtime/codemod.h, runtime/gamelib.h). In a file of its own: it is not
// one of GAMELIB_SRCS (function declarations would make every player's library a rebuild, and it needs codemod.h).
#pragma once
#include <stdbool.h>
#include <stddef.h>

#include "codemod.h"  // CODEMOD_ID_MAX
#include "gamelib.h"  // GAMELIB_MAX_MODULES (a library's modules, one of them a mod's subsdk4)

// What the loaded library has to go with (runtime/codemod.h, the code mods): a library with the module subsdk4 was built
// with a code mod, and that is the mod codemod_lib_id names - `names` says which (the mod's, or its first 8 hex digits
// when it isn't on at this start). n: the last one applies. (runtime/gamelib.c gamelib_codemods)
typedef struct {
    int n;
    char ids[2][CODEMOD_ID_MAX];    // the library's id: GAMELIB_ID, "-"<the mod's sha256>-<its manifest's hash>
    char names[2][64];              // the mod's, when one runs ("SMOO-Plus 0.6.0-pre"); else its hash's first 8 digits
} GamelibCodeMods;
void gamelib_codemods(GamelibCodeMods *out);
bool gamelib_tried(void);      // gamelib_load has been called (runtime/gamelib.c)
bool gamelib_is_modded(void);  // the loaded library has subsdk4: a code mod's, it only loads with the mod on
