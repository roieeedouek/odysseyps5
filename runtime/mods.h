// RomFS mods: folders in mods/ (in the data root) with game files that replace the game's own or add new ones, as mods
// are shipped for the Switch emulators - each in its own folder with a romfs/ inside: mods/Luigi/romfs/ObjectData/...
// Also found: the loose files of the first builds (mods/romfs/) and the console / emulator layouts
// (mods/Luigi/atmosphere/contents/0100000000010000/romfs/, mods/contents/0100000000010000/Luigi/romfs/).
// runtime/services/fs.c serves their files in place of the game's; the menu's Mods tab switches them on and off
// (settings.ini, applies the next time the game starts).
// Code mods (a mod's own code in exefs/subsdk4) run only when they are known (runtime/codemod.h), the game is the
// version they need, this OS can map their code and Online multiplayer (SMOO-Plus) is on (settings.online): then it is a
// fourth module, as rtld loads one (runtime/loader.c). Any other exefs/ can't apply: the game code is recompiled from the
// original - such mods are listed, greyed out.
//
// The app's own copy of SMOO-Plus (Settings > Online's download, runtime/smoo_install.c) is a mod entry of the same kind,
// from <data root>/online/ instead of mods/ (mods_download_info): the scan treats it as a switched-on mod while Online
// multiplayer (SMOO-Plus) is on, and a known copy the player has in mods/, on, wins over it. It is not in the Mods tab's
// list (mods_count stops before it) - the player didn't put it there.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "codemod.h"

enum { MOD_CODE_NONE, MOD_CODE_ACTIVE, MOD_CODE_NEEDS_GAME, MOD_CODE_NEEDS_OS, MOD_CODE_NEEDS_ONLINE, MOD_CODE_UNKNOWN,
       MOD_CODE_OTHER };
// MOD_CODE_NEEDS_GAME: a known code mod, for game 1.0.0 - the only one any is made for; another game's files: the menu's
// "needs game 1.0.0", and its code can't run (the game code stays the vanilla library's)
// MOD_CODE_NEEDS_OS: a known code mod for these game files, whose code can't run on this OS (Windows and macOS: the
// official builds' RW aliases aren't page-congruent; codemod_runs_on): as NEEDS_GAME, its code can't run (the menu and
// the log say why, in this OS's words)
// MOD_CODE_NEEDS_ONLINE: a known code mod for these game files, with Online multiplayer (SMOO-Plus) off (settings.online,
// settings_online): a code mod is for online play, so off the app is the vanilla one - as NEEDS_GAME, its code can't run
// (and its romfs/ files still apply, as with every code mod that can't run)
// MOD_CODE_UNKNOWN: a code patch that isn't a known code mod: it can't be used (the log and the menu say so, as before)
// MOD_CODE_OTHER: subsdk2, subsdk3, ... - only subsdk4 (LibHakkun) is supported

typedef struct {
    char id[512];    // its romfs/ (or exefs/) folder relative to its root: the key in settings.ini
    char name[256];  // for the menu: the folders on the way, without the layouts' own (atmosphere, contents, title id)
    char root[1024]; // the folder it is in: "mods", or the downloaded copy's (mods_download_root)
    bool managed;    // the app's own downloaded copy (Settings > Online), not a folder the player put in mods/
    bool on;         // not switched off in the menu
    bool romfs;      // has game files (no: only code patches)
    bool code;       // has code (exefs/): a module, or patches that can't be used (code_state)
    bool applied;    // served at this start (its counts below are this start's)
    int files;       // files in its romfs/
    int code_state;  // its exefs/ (MOD_CODE_*)
    int code_blocked;  // a code mod that is known but can't run: another code mod is on too
    char code_name[64];  // a known code mod's name ("SMOO-Plus 0.6.0-pre"), "" if none
    char code_game[16];  // the game version a known code mod is for ("1.0.0"), "" if none
    uint8_t code_sha256[32];  // its exefs/subsdk4's sha256, hashed once at the scan (what code_state matched)
    // of them: replacing a game file / new / also in a mod before it in the list (that one's is used) / in a folder
    // the game doesn't have (left out)
    int replaced, added, shadowed, skipped;
    unsigned ptbr_paths, ptbr_matches;  // Caminhos conhecidos e hashes reconhecidos, um bit por arquivo.
} ModInfo;

// One file of a switched-on mod (runtime/services/fs.c): its path in the RomFS and on the host
typedef struct { char *rel, *host; uint64_t size; int mod; bool used; } ModFile;
enum { MOD_REPLACED, MOD_ADDED, MOD_SKIPPED };

#ifdef __cplusplus
extern "C" {
#endif
// code_state's rule apart from the files: ACTIVE when the game matches, the mod's code runs on this OS (codemod_runs_on)
// and Online multiplayer (SMOO-Plus) is on, else NEEDS_GAME / NEEDS_OS / NEEDS_ONLINE. `os`: the OS to ask about
// (CODEMOD_OS_*: runtime/codemod.h; the test asks all three); `online`: the setting (the test asks both).
int mods_code_state(bool game_matches, const CodeMod *cm, int os, bool online);
// This build's OS (CODEMOD_OS_*): what code_state asks about, and the words the log and the Mods tab use for it (Windows
// and macOS: a code mod runs only with page-congruent aliases - the recomp fork's build).
int mods_code_os(void);
int mods_count(void);  // the mods in mods/, in priority order (their names, alphabetical): the downloaded copy isn't one
const ModInfo *mods_get(int i);
// The app's own copy of SMOO-Plus (Settings > Online's download, runtime/smoo_install.c): the folder it is kept in,
// <data root>/online (one rule for the installer and the scan), and that copy as a mod entry when it is installed -
// false when its exefs/subsdk4 isn't there. code_state is the code mods' rule for it (settings_online: this run's
// Online multiplayer switch), as for a mod in mods/. Reads files only.
bool mods_online_dir(const char *data_root, char *out, size_t cap);
bool mods_download_root(char *out, size_t cap);  // the same for this run's data root (rt_data_root)
bool mods_download_info(ModInfo *out);
// The player's own copy that runs at this start - a known code mod in mods/, on and ACTIVE - or NULL. It wins over the
// downloaded copy (Settings > Online's status row says which one is used).
const ModInfo *mods_own_code_mod(void);
void mods_set_on(int i, bool on);  // menu: saved in settings.ini, applies the next time the game starts
bool mods_changed(void);           // switched on or off since the game started
int mods_applied(void);            // mods in use at this start (the crash notice mentions them)
bool mods_dir_url(char *out, size_t cap);  // file:// URL of mods/ (made if missing): the menu's "Open mods folder"
// fs.c: the switched-on mods' files, sorted by path (case-insensitive), one per path - from the first mod in the list
// that has it. mods_find looks one up; mods_tally counts what became of it (MOD_*) for the menu.
int mods_files(ModFile **out);
ModFile *mods_find(ModFile *v, int n, const char *rel);
void mods_tally(int mod, int what);
void mods_files_free(ModFile *v, int n);
// loader.c (runtime/codemod.c codemod_scan): the one code mod that runs at this start, if any: fills state->mod,
// state->path, state->sha256, state->sha and, for why it can't be loaded, state->why. false: no code mod.
bool mods_codemod_scan(CodeModState *state);
#ifdef __cplusplus
}
#endif
