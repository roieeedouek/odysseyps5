// Code mods: IPS / IPS32 / pchtxt patches in a mod's exefs/ folder, as made for the Switch and its emulators
// (runtime/code_patches.c). The game code is recompiled from main on the player's PC, so they are applied to a copy of
// main (exefs/main.patched) that the game code is built from and the game loads. The patches switched on are part of
// the game code's id (gamelib_id): switching one on or off rebuilds the game code at the next start.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The switched-on code mods' patch files, hashed ("" when none): the end of gamelib_id
const char *code_patches_id(void);
// The main to build from and load: main_path ("<game>/exefs/main") itself with no patches for this game, else the
// patched copy beside it (made when missing or out of date). NULL: the patched copy couldn't be made (logged).
const char *code_patches_main(const char *main_path);
// For the menu: the patch files in a mod's exefs/ folder (mods_get(i)->id's), and of them those for this game's
// version (main's build id; -1 when main isn't loaded yet). Applied: patches written into main at this start.
void code_patches_count(const char *mod_id, int *files, int *for_this_game);
int code_patches_applied(const char *mod_id);
// The menu: they are left out because a known code mod with its own program runs at this start (not because
// ODYSSEY_CODE_PATCHES=0, which isn't a code mod's doing)
bool code_patches_held_back(void);

#ifdef __cplusplus
}
#endif
