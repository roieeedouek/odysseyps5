// Code mods: a mod's own code (exefs/subsdk4, a LibHakkun module) as a fourth guest module, "subsdk4", generated and
// loaded like the game's own (docs/smoo-plus.md). Only mods in a table of known ones run, each only with the game
// version it was built for, with Online multiplayer (SMOO-Plus) on, and only one at a time (runtime/mods.c decides: each
// ModInfo's code_state). The hash of the mod's file stands in for an NSO build id, which the mod's own is all zeros. main,
// subsdk0, subsdk4 and sdk: the game library's four (runtime/gamelib.h GAMELIB_MAX_MODULES).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gamelib.h"  // GAMELIB_NAME (the modded library's file name)
#include "rt.h"       // MAIN_BASE, SUBSDK0_BASE, SDK_BASE

// The one SMOO-Plus release the app installs itself (Settings > Online: runtime/smoo_install.c), from the mod's own
// GitHub release - the recomp fork's SR-1.0.0 build, the only known one whose code runs on Windows, Linux and macOS
// (alias64k, below: the KNOWN table's "SMOO-Plus SR-1.0.0 (recomp fork)"). One place says which release the app
// installs: the zip's size and SHA-256, and the SHA-256 of the subsdk4 it must hold (its folder's exefs/subsdk4), are
// checked before any of it is extracted or used.
#define CODEMOD_SMOO_RELEASE "sr-1.0.0-recomp.1"
#define CODEMOD_SMOO_NAME "SMOO-Plus SR-1.0.0 (recomp fork)"  // (the KNOWN table's name, for the settings' status row)
#define CODEMOD_SMOO_ZIP_URL                                                                                              \
    "https://github.com/mitch030504/SMOO-Plus/releases/download/" CODEMOD_SMOO_RELEASE "/SMOO-Plus-SR-1.0.0-recomp.zip"
#define CODEMOD_SMOO_ZIP_SIZE 2518514ull
#define CODEMOD_SMOO_ZIP_SHA256 "65012748f41becf4fabb6160f8eb9581e7667df3625706adc9d355a940f1c1b5"
#define CODEMOD_SMOO_SUBSDK4_SHA256 "fe0c76d5cf54263e29f0d961a0afdd39735469fd60b25e15b83c0d452d49b59f"
#define CODEMOD_SMOO_FOLDER "SMOO-Plus-SR-recomp"  // the zip's one folder: what the installed copy's folder is named

// The game version a mod needs: main's build id, first 8 bytes. (1.0.0's)
#define CODEMOD_GAME_100_MAIN_BUILDID 0x3ca12dfaaf9c82daull
typedef struct {
    const char *name;      // for the menu and the log
    uint8_t sha256[32];    // of the whole NSO file (the release's subsdk4)
    const char *manifest;  // its live sites, the generator's --sites (data/mods/: another worker makes it), "" = none yet
    uint64_t game_buildid;  // of main: CODEMOD_GAME_100_MAIN_BUILDID
    const char *game_name;  // "1.0.0"
    bool alias64k;         // its LibHakkun picks RW aliases congruent to the source modulo 64 KB (Windows needs that; macOS'
                           // 16 KB pages accept those too)
} CodeMod;

const CodeMod *codemod_known(const uint8_t sha256[32]);  // NULL: not a known code mod
// The OS codemod_runs_on (and runtime/mods.c mods_code_state) is asked about: on Linux every known mod runs (a shared
// range is mapped anywhere); on Windows and macOS only one whose LibHakkun picks an RW alias address congruent to the
// source modulo the page size the mapping needs - 64 KB (platform/windows_mem.c plat_alias: a file mapping's view starts
// on a 64 KB boundary; each macOS page is 16 KB, so a 64 KB-congruent alias is congruent there too). runtime/mods.c
// mods_code_os says which one this build asks about.
enum { CODEMOD_OS_LINUX, CODEMOD_OS_WINDOWS, CODEMOD_OS_MACOS };
// Can this known mod's code run on `os`? False for NULL.
bool codemod_runs_on(const CodeMod *cm, int os);

// Could a known, switched-on code mod load this start - asked before the guest window is reserved (Windows: the window
// has to be placeholders for the mod's RW aliases, and the reservation happens before codemod_scan). Reads files only:
// a known subsdk4 for these game files in one of the places the data root can be (a mod in mods/, or the app's own
// downloaded copy in online/SMOO-Plus-SR-recomp/, runtime/smoo_install.c), with Online multiplayer (SMOO-Plus) on.
// False: the plain window, as without a mod.
bool codemod_peek(void);

// ---- where subsdk4 is in memory
// On the console it lies between subsdk0 and sdk: rtld loads main, subsdk0, subsdk4, sdk, and LibHakkun sorts the module
// list by base, where index 0 is rtld, 1 is main and the last is the sdk - so the mod has to be before the sdk, not after
// it. The bases are rt.h's (MAIN_BASE, SUBSDK0_BASE, SDK_BASE), as `make gen` generates at; the mod's is the first 2 MB
// boundary after the end of subsdk0's image (after main's if there is no subsdk0): 0x7003800000 on 1.0.0, whose images
// are main 0x7000000000-0x70025a8000, subsdk0 0x7003000000-0x70036bb000 and sdk 0x7004000000-0x7004a11000. The mod's
// image has to end at or before SDK_BASE: past it, the sdk would start again after the mod's end, and the mod doesn't get
// its index. LibHakkun writes B / BL (imm26, +-128 MB) from the game's code (main and sdk) into the mod and back, so the
// mod also has to be within 128 MB of main's start and of sdk's end.
// Loader, codemod_scan, tools/codemod_base.py (the Makefile's `make gen CODEMOD=`) and the runtime all use this one
// rule; the loader checks the image's size and place again for the files it really loaded.
#define SUBSDK4_ALIGN 0x200000ull
#define SUBSDK4_BRANCH_RANGE 0x8000000ull  // B / BL imm26: +-128 MB
#define SUBSDK4_MAX 0x2000000ull           // the largest a mod may be: subsdk4_fits's, and what codemod.h's base's rule allows for
// The first 2 MB boundary after subsdk0's image (after main's, without a subsdk0). 0 (why set): the base's worst case, a mod
// of SUBSDK4_MAX bytes, wouldn't end at or before SDK_BASE. subsdk0_end: where subsdk0's image ends (0: there is none);
// main_end: where main's does. Whether a mod of a given size fits there at all is subsdk4_fits (the loader: with the mod's
// own size).
uint64_t subsdk4_base(uint64_t subsdk0_end, uint64_t main_end, char *why, size_t why_size);
// A mod of `size` bytes at `base`: its image ends at or before SDK_BASE, and every address of it is within B / BL
// (imm26, +-128 MB) of main's start and of sdk's start. False, why set: it can't be loaded there (the game runs without
// it). The loader checks the mod's own size with it; `make gen` (tools/codemod_base.py) refuses a base where no mod could.
bool subsdk4_fits(uint64_t base, uint64_t size, char *why, size_t why_size);
// Where main's image and subsdk0's end (0: there is no subsdk0), as load_nso sizes their files: subsdk4_base's inputs, and
// where subsdk4's place goes from (subsdk0's end, or main's without one). The last of the two, or 0 (why set: one of them
// is missing). `main_end`/`subsdk0_end` not asked for (NULL) isn't read. Out of exefs/names[i] (`optional`, bit i:
// names[i] may be absent; runtime/codemod_modules.c).
uint64_t codemod_modules_end(const char *exefs, const char *const *names, const unsigned optional, int n, char *why,
                             size_t why_size, uint64_t *main_end, uint64_t *subsdk0_end);

// ---- the loader's findings at this start (loader_load from runtime/mods.c)
typedef struct {
    const CodeMod *mod;  // NULL: no code mod
    bool downloaded;     // its code is the app's own copy (Settings > Online's download), not a mod in mods/
    char path[1024];
    uint64_t base;
    char why[256];        // mod set, base 0: why it can't be loaded
    uint8_t sha256[32];
    char sha[17];           // the first 8 bytes of its sha256 as hex (the modded library's file name)
    char sha256_hex[65];    // all of it (the library's id)
    uint64_t manifest_hash;  // its manifest's (the sites), 0 with none yet (codemod_lib_id folds in HLE_FUNCS_HASH)
} CodeModState;
const CodeModState *codemod_state(void);
// One snapshot at this start (main.c: before the setup or gamelib_load and loader_load, whose answers for a reboot depend
// on it)
void codemod_scan(void);
// A code mod is on and the loaded library is the plain game code (main.c boot): nothing of the mod runs this start - no
// subsdk4 (loader_load, which scans again, reads this), the vanilla library. Same as no code mod anywhere after it.
void codemod_off(void);
// Its state, to change: codemod_off's (runtime/codemod.c)
CodeModState *codemod_state_writable(void);

// ---- the loader's host-provided data symbols (runtime/loader_hostdata.c, runtime/loader.c resolve)
// A module's reference to one of these gets this guest address, before every module's own definition (on the console
// rtld's own exported definition preempts all of them: LibHakkun defines nn::ro::detail::g_pAutoLoadList and rtld's is
// the one the mod binds), and before any host stub. `name` is the guest symbol as the mod imports it (ELF-mangled, as in
// its dynsym); `addr` a module's data in this boot, or HLE_HEAP (the runtime makes the object there). Read while
// loader_load relocates: an entry registered before that preempts every module's definition, and rtld.c's - registered
// after it, at the mod's own g_pAutoLoadList - is where the references point already. "" (or
// loader_set_host_data(NULL, 0)): the entry again is none. False: the name is another one's entry (a second entry for a
// name is a mistake).
bool loader_set_host_data(const char *name, uint64_t addr);
uint64_t loader_host_data(const char *name);  // the address registered for it this boot, 0: none
// A new boot: no registrations (an entry's address is the guest memory of the boot that made it). main.c's teardown runs
// it through its RT_ON_RESET hook; tests call it the same way.
void loader_host_data_reset(void);

// ---- the modded game code library: its file name and id (runtime/gamelib.c)
// Vanilla: odyssey_game.<ext> (GAMELIB_NAME). With the code mod: odyssey_game-<first 8 hex digits of its sha256>.<ext>,
// next to it, so switching the mod on and off loads the one built and doesn't rebuild either. Its id (its .id file) adds
// the mod's sha256 and the manifest's part to the build's (gamelib_id): the manifest is the generator's --sites file and
// the runtime's HLE_FUNC names a code mod's sdk takes (HLE_FUNCS_HASH below) - what the generator gets for the modded
// modules beyond the build - so a changed manifest or list is another library (`make gen` builds it again, and only it).
// The vanilla library keeps its id and its file.
// One id everywhere: codemod_lib_id makes it, and the Makefile's -DCODEMOD_LIB_ID (tools/gamelib_entry.c) is the one it
// would make (its -DGAMELIB_ID is this build's gamelib_id, its sha256 and manifest part the same hex). Buffers for it:
// CODEMOD_ID_MAX bytes: "<build id>-<64 hex digits>-<16 hex digits>".
#define CODEMOD_ID_MARK "-"
#define CODEMOD_ID_TAIL (64 + 16 + 1 + 1)  // "-"<64 hex><"-"><16 hex>
#define CODEMOD_ID_MAX 300                 // (a build id, and the tail: several times over)
// The runtime's HLE_FUNC names a code mod's sdk takes (tools/hle_funcs.py's mod_call_names), hashed by that script
// (`python3 tools/hle_funcs.py --hash runtime`: sha256 of the sorted names, one per line; 16 hex digits) and compiled
// in by the Makefile (-DHLE_FUNCS_HASH=0x...ull): codemod_lib_id folds it (xor) into the id's 16-hex manifest part. A
// runtime that adds or removes one of those names generates the sdk's bodies from another list, so players' existing
// modded library was built for it and isn't loaded (the generator's --hle-funcs, gamelib-src/hle_funcs.txt). 0: a
// compiler that wasn't given it (a test's own; the Makefile always passes it).
#ifndef HLE_FUNCS_HASH
#define HLE_FUNCS_HASH 0x0000000000000000ull
#endif
// <build id>"-"<sha256 as hex>"-"<manifest's hash xor HLE_FUNCS_HASH, 16 hex>: a code mod's library's id. Returns its
// length.
int codemod_lib_id(char *out, size_t cap, const char *build_id, const uint8_t sha256[32], uint64_t manifest);
bool codemod_lib_name(char *out, size_t cap, const char *fx);  // odyssey_game-<fx>.<ext>
// gamebuild.c's hash of a file (hash2), into h[2] (the seed for nothing)
void codemod_hash_file(uint64_t h[2], const char *path);
// Where a code mod's manifest (`rel`, data/mods/...: the generator's --sites) is: next to the app, or the checkout's for
// a developer build (rt_resource), then the data root's; an absolute one is itself. False: it isn't there. The build
// (gamebuild.c: the generator's --sites) and the library's id (manifest_hash) both look it up with this, so the file the
// build reads is the one whose hash the game computes.
bool codemod_manifest_path(const char *rel, char *out, size_t cap);
// A code mod's library's id: the build's id, "-", 64 hex digits (the mod's sha256), "-", 16 (the manifest's hash and
// the HLE_FUNC list's, HLE_FUNCS_HASH, folded together). With a code mod on, id_matches also says it is that mod's, for
// this build's generator sites and HLE_FUNC list; without one, any modded id is its own (it was built: switching the mod
// off mustn't build it again). False: not a modded id at all.
bool codemod_id_matches(const char *id);
bool codemod_lib_for_id(const char *id, char sha[17]);  // its mod's first 8 hex digits
