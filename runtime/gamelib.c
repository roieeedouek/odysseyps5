// Loads the recompiled game code library (runtime/gamelib.h).
#include "gamelib.h"
#include "gamelib_codemod.h"  // GamelibCodeMods (one of a code mod's libraries: not in gamelib.h, which is GAMELIB_ID's)
#include "gamelib_cpu.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#elif !defined(__PROSPERO__)
#include <dlfcn.h>
#endif

#include "code_patches.h"
#include "codemod.h"
#include "paths.h"
#include "rt.h"

static const GameLibTables *g_tables;
static char g_error[256];

#ifdef __PROSPERO__
// PS5: the game code is linked into the eboot (no dlopen of a library built on the player's machine): its tables come
// from tools/gamelib_entry.c directly.
const GameLibTables *odyssey_static_gamelib_tables(void);
#endif

// The CPU the game code is compiled for. The Makefile's target is x86-64-v3 (AVX2, FMA, BMI2: Intel Haswell 2013+,
// AMD Excavator / Zen): on such a CPU nothing changes - the same flags, the same id. An older x86-64 CPU gets the game
// code compiled for what it has (the player's machine compiles it: runtime/gamebuild.c), and an id of its own, so
// code compiled for a newer CPU is rebuilt there rather than loaded (an illegal instruction). Without hardware FMA the
// Switch's fused multiply-adds stay exact (the C library's fma), only slower. ODYSSEY_CPU_LEVEL=v3 / avx / v2 / x64
// (tests): that level whatever the CPU has.
int gamelib_cpu_level(void) {
#ifdef __PROSPERO__
    return GAMELIB_CPU_V3;  // (PS5's Zen 2: AVX2, FMA, BMI2 - the eboot's game code is built for x86-64-v3)
#endif
    static int level = -1;
    if (level >= 0) return level;
    const char *e = getenv("ODYSSEY_CPU_LEVEL");
    if (e && *e) {
        level = !strcmp(e, "avx") ? GAMELIB_CPU_AVX : !strcmp(e, "v2") ? GAMELIB_CPU_V2 : !strcmp(e, "x64") ? GAMELIB_CPU_X64
                                                                                                               : GAMELIB_CPU_V3;
        return level;
    }
#if defined(__x86_64__)
    __builtin_cpu_init();
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && __builtin_cpu_supports("bmi2")) level = GAMELIB_CPU_V3;
    else if (__builtin_cpu_supports("avx") && __builtin_cpu_supports("sse4.2") && __builtin_cpu_supports("popcnt")) level = GAMELIB_CPU_AVX;
    else if (__builtin_cpu_supports("sse4.2") && __builtin_cpu_supports("popcnt") && __builtin_cpu_supports("ssse3")) level = GAMELIB_CPU_V2;
    else level = GAMELIB_CPU_X64;
#else
    level = GAMELIB_CPU_V3;  // (not x86: the build's own target)
#endif
    return level;
}

// The -march the game code is compiled with on this CPU; NULL: the build's own (GAMELIB_CFLAGS)
const char *gamelib_cpu_march(void) {
    switch (gamelib_cpu_level()) {
    case GAMELIB_CPU_AVX: return "sandybridge";  // (AVX, SSE4.2, POPCNT, AES, PCLMUL - no AVX2 / FMA / BMI)
    case GAMELIB_CPU_V2: return "x86-64-v2";
    case GAMELIB_CPU_X64: return "x86-64";
    default: return NULL;
    }
}

const char *gamelib_cpu_name(void) {
    switch (gamelib_cpu_level()) {
    case GAMELIB_CPU_AVX: return "AVX (no AVX2)";
    case GAMELIB_CPU_V2: return "SSE4.2 (no AVX)";
    case GAMELIB_CPU_X64: return "x86-64 baseline";
    default: return "AVX2";
    }
}

// GAMELIB_ID, with the CPU level when it isn't the build's own (-avx, -v2, -x64)
const char *gamelib_id(void) {
    static char id[96];
    if (!id[0]) {
        static const char *const suffix[] = {"", "-avx", "-v2", "-x64"};
        int l = gamelib_cpu_level();
        // (+ the switched-on code mods' patches: code_patches.h - switching one on or off rebuilds the game code)
        snprintf(id, sizeof id, "%s%s%s", GAMELIB_ID, l >= 0 && l < 4 ? suffix[l] : "", code_patches_id());
    }
    return id;
}

// Is `id` this build's id? Also a library built from the same sources under an id made another way: {this build's
// id, the other}. Linux x86-64, 0.4.4 - 0.4.6: the id counted tools/zig_slim.sh, a script only Windows releases use
// (its change for #87 made every Steam Deck rebuild the game code, ~25 minutes, for the same library). Only while
// GAMELIB_ID is the first of a pair: any real change of the sources makes a new id and the pair no longer applies.
static bool id_same(const char *id) {
    if (!strcmp(id, gamelib_id())) return true;
    static const char *const same_as[][2] = {
        {"a1d43d90ca7ce979", "038563a1c29f433d"},
        {"3160f96268ec0856", "6e6e0ffe70f50a18"},  // ABI-identical gen.py snapshot & __restrict__ update
        {"e131fcf1394f3a11", "6e6e0ffe70f50a18"},  // ABI-identical gen.py all_labels optimization
        {"e131fcf1394f3a11", "3160f96268ec0856"},
    };
    size_t base = strlen(GAMELIB_ID);
    for (size_t i = 0; i < sizeof same_as / sizeof same_as[0]; i++) {
        size_t n = strlen(same_as[i][1]);
        if (!strcmp(GAMELIB_ID, same_as[i][0]) && !strncmp(id, same_as[i][1], n) && !strcmp(id + n, gamelib_id() + base))
            return true;  // (the same CPU level's suffix)
    }
    return false;
}

// The vanilla library's id file (<library>.id, written next to it by the build): its gamelib_id, read without loading
// it. (A code mod's library has its own: id_mod_matches.)
static bool id_matches(const char *lib) {
    char path[1100], id[128] = {0};
    snprintf(path, sizeof path, "%s.id", lib);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(id, 1, sizeof id - 1, f);
    fclose(f);
    while (n && (id[n - 1] == '\n' || id[n - 1] == '\r')) id[--n] = 0;
    return id_same(id);
}

// A code mod's library's: its id (codemod.h), with the mod on the one this start looks for - its build, its CPU level and
// its manifest's hash. With the mod off the vanilla library is the one loaded; a modded one is still its own (it is the
// code mod's build's), so gamelib_present says it is there.
static bool id_mod_matches(const char *lib) {
    char path[1100], id[CODEMOD_ID_MAX] = {0};
    snprintf(path, sizeof path, "%s.id", lib);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = fread(id, 1, sizeof id - 1, f);
    fclose(f);
    while (n && (id[n - 1] == '\n' || id[n - 1] == '\r')) id[--n] = 0;
    return codemod_id_matches(id);
}

static bool exists(const char *p) {
    FILE *f = fopen(p, "rb");
    if (f) fclose(f);
    return f != NULL;
}

// A library's file next to `dir` (the one a name was found in)
static void beside(char *out, size_t cap, const char *at, const char *name) {
    snprintf(out, cap, "%s", at);
    char *s = strrchr(out, '/'), *b = strrchr(out, '\\');
    if (b > s) s = b;
    if (s) snprintf(s + 1, cap - (size_t)(s + 1 - out), "%s", name);
    else snprintf(out, cap, "%s", name);
}

// The places to look, in order (gamelib.h). Returns how many were filled.
static int candidates(const char *game_dir, char out[3][1100]) {
    int n = 0;
    const char *env = getenv("ODYSSEY_GAME_LIB");
    if (env && *env) snprintf(out[n++], 1100, "%s", env);
    char exe_side[1024];
    if (rt_resource(GAMELIB_NAME, NULL, exe_side, sizeof exe_side) && exists(exe_side))
        snprintf(out[n++], 1100, "%s", exe_side);
    if (game_dir) snprintf(out[n++], 1100, "%s/%s", game_dir, GAMELIB_NAME);
    return n;
}

// The code mod's library next to the vanilla one (odyssey_game-<its first 8 hex digits>.<ext>, runtime/codemod.h): the one
// make gen / the setup built with the mod on, so switching the mod off keeps it and builds nothing again. With the mod on
// and no library built by that build yet (has_id false: its generator's sites changed - make gen makes it again): none.
static int modded_candidates(const char *game_dir, char out[3][1100], bool *has_id) {
    char name[64];
    const CodeModState *cm = codemod_state();
    if (has_id) *has_id = false;
    if (!cm->mod || !codemod_lib_name(name, sizeof name, cm->sha)) return 0;
    int n = 0;
    char vanilla[3][1100];
    int nv = candidates(game_dir, vanilla);
    for (int i = 0; i < nv && n < 3; i++) {
        beside(out[n], 1100, vanilla[i], name);
        if (has_id && exists(out[n]) && id_mod_matches(out[n])) *has_id = true;
        n++;
    }
    return n;
}

// The library file whole: its headers, and every section's data inside the file (#152: a damaged odyssey_game.dll -
// "can't load ... (error 193)", not a valid program - had a matching .id, so setup wasn't run and the game stopped at
// every start). Damaged: as not built - setup builds it again.
static bool lib_file_ok(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t h[4096];
    size_t n = fread(h, 1, sizeof h, f);
    fseek(f, 0, SEEK_END);
    long long size = ftell(f);
    fclose(f);
    bool ok = false;
#ifdef _WIN32
    if (n >= 0x40 && h[0] == 'M' && h[1] == 'Z') {
        uint32_t pe = h[0x3c] | h[0x3d] << 8 | h[0x3e] << 16 | (uint32_t)h[0x3f] << 24;
        if (pe + 24 <= n && !memcmp(h + pe, "PE\0\0", 4) && (h[pe + 4] | h[pe + 5] << 8) == 0x8664) {
            unsigned nsec = h[pe + 6] | h[pe + 7] << 8, opt = h[pe + 20] | h[pe + 21] << 8;
            size_t sec = pe + 24 + opt;
            ok = nsec > 0 && sec + 40 * (size_t)nsec <= n;
            for (unsigned i = 0; ok && i < nsec; i++) {
                const uint8_t *e = h + sec + 40 * i;
                uint32_t raw_size = e[16] | e[17] << 8 | e[18] << 16 | (uint32_t)e[19] << 24;
                uint32_t raw_ptr = e[20] | e[21] << 8 | e[22] << 16 | (uint32_t)e[23] << 24;
                if ((long long)raw_ptr + raw_size > size) ok = false;
            }
        }
    }
#else
    if (n >= 64 && !memcmp(h, "\x7f" "ELF", 4) && h[4] == 2) {  // (64-bit, little-endian on every target)
        uint64_t shoff = 0;
        memcpy(&shoff, h + 0x28, 8);
        uint16_t shentsize = h[0x3a] | h[0x3b] << 8, shnum = h[0x3c] | h[0x3d] << 8;
        ok = shoff && (long long)(shoff + (uint64_t)shentsize * shnum) <= size;
    }
#if defined(__APPLE__)
    if (n >= 32) {  // Mach-O 64 (zig cc on macOS): magic, ncmds at 16, sizeofcmds at 20
        uint32_t magic, ncmds, sizeofcmds;
        memcpy(&magic, h, 4); memcpy(&ncmds, h + 16, 4); memcpy(&sizeofcmds, h + 20, 4);
        ok = magic == 0xfeedfacfu && ncmds > 0 && 32 + (long long)sizeofcmds <= size;
    }
#endif
#endif
    if (!ok) LOG("[gamelib] %s is damaged (%lld bytes): built again\n", path, size);
    return ok;
}

bool gamelib_present(const char *game_dir) {
#ifdef __PROSPERO__
    (void)game_dir;
    return true;  // (linked in: always there)
#endif
    if (g_tables) return true;
    char c[3][1100];
    bool modded = modded_candidates(game_dir, c, NULL) > 0;  // (a code mod on: its library, built with it; gamelib_load)
    int n = modded ? modded_candidates(game_dir, c, NULL) : candidates(game_dir, c);
    for (int i = 0; i < n; i++)
        if (exists(c[i]) && (modded ? id_mod_matches(c[i]) : id_matches(c[i])) && lib_file_ok(c[i])) return true;
    // (Without a code mod, only the vanilla library counts: it is the one gamelib_load loads then. A code mod's
    // library counted here too before 1.2.2, so a vanilla library out of date - an IPS / pchtxt code mod switched on
    // or off, code_patches.h - looked built, the setup didn't run, and the start stopped at "hasn't been built".
    // A code mod's build always makes the vanilla library as well, so a library this build has is still found.)
    return false;
}

#ifndef __PROSPERO__
static const GameLibTables *open_lib(const char *path, bool modded) {
#ifdef _WIN32
    HMODULE h = LoadLibraryA(path);
    if (!h) { snprintf(g_error, sizeof g_error, "can't load %s (error %lu)", path, GetLastError()); return NULL; }
    GameLibEntry entry = (GameLibEntry)(void *)GetProcAddress(h, GAMELIB_ENTRY);
#else
    void *h = dlopen(path, RTLD_LAZY | RTLD_LOCAL);
    if (!h) { snprintf(g_error, sizeof g_error, "%s", dlerror()); return NULL; }
    GameLibEntry entry = (GameLibEntry)dlsym(h, GAMELIB_ENTRY);
#endif
    if (!entry) { snprintf(g_error, sizeof g_error, "%s: not game code", path); return NULL; }
    const GameLibTables *t = entry();
    if (!t || t->abi != GAMELIB_ABI || !t->id || !(id_same(t->id) || (modded ? id_mod_matches(path) : codemod_id_matches(t->id)))) {
        snprintf(g_error, sizeof g_error, "%s was built for another version", path);
        return NULL;  // (left loaded: nothing of it runs)
    }
    return t;
}
#endif

bool gamelib_tried(void) {
    static bool tried;
    if (tried) return true;
    tried = true;
    return false;
}

bool gamelib_load(const char *game_dir, char *why, size_t why_size) {
#ifdef __PROSPERO__
    (void)game_dir;
    if (!gamelib_tried()) {
        const GameLibTables *t = odyssey_static_gamelib_tables();
        if (!t || t->abi != GAMELIB_ABI || !t->id) {
            snprintf(g_error, sizeof g_error, "the linked game code's tables are not this runtime's (ABI %u, want %u)",
                     t ? t->abi : 0u, (unsigned)GAMELIB_ABI);
        } else {
            g_tables = t;
            char mods[160] = "";
            for (uint32_t k = 0; k < g_tables->nmodules; k++)
                snprintf(mods + strlen(mods), sizeof mods - strlen(mods), "%s%s %llu", k ? ", " : "",
                         g_tables->modules[k].name, (unsigned long long)*g_tables->modules[k].count);
            LOG("[gamelib] linked in (id %s; functions: %s)\n", g_tables->id, mods);
        }
    }
#else
    if (!gamelib_tried()) {
        snprintf(g_error, sizeof g_error, "the game code hasn't been built yet: `make gen`, then `make` (README.md)");
        char c[3][1100];
        // a code mod on (runtime/codemod.h): its library (the vanilla one is always there too, for the mod off); without
        // one: the vanilla one, as before
        bool has_id = false;
        bool modded = modded_candidates(game_dir, c, &has_id) > 0 && has_id;  // (none built by this build: not loaded)
        int n = modded ? modded_candidates(game_dir, c, NULL) : candidates(game_dir, c);
        const char *env = getenv("ODYSSEY_GAME_LIB");
        for (int i = 0; i < n && !g_tables; i++) {
            if (!exists(c[i])) continue;
            bool given = !modded && i == 0 && env && *env;  // ODYSSEY_GAME_LIB: loaded as given, the library's own id decides
            if (!given && !(modded ? id_mod_matches(c[i]) : id_matches(c[i]))) {
                snprintf(g_error, sizeof g_error, "%s was built for another version", c[i]);
                continue;
            }
            g_tables = open_lib(c[i], modded);
            if (g_tables) {
                char mods[160] = "";
                for (uint32_t k = 0; k < g_tables->nmodules; k++)
                    snprintf(mods + strlen(mods), sizeof mods - strlen(mods), "%s%s %llu", k ? ", " : "",
                             g_tables->modules[k].name, (unsigned long long)*g_tables->modules[k].count);
                LOG("[gamelib] %s (id %s; functions: %s)\n", c[i], g_tables->id, mods);
            }
        }
    }
#endif
    if (!g_tables && why) snprintf(why, why_size, "%s", g_error);
    return g_tables != NULL;
}

const GameLibTables *gamelib_tables(void) { return g_tables; }

bool gamelib_is_modded(void) {
    const GameLibTables *g = gamelib_tables();
    for (uint32_t i = 0; g && i < g->nmodules; i++)
        if (!strcmp(g->modules[i].name, "subsdk4")) return true;
    return false;
}

void gamelib_codemods(GamelibCodeMods *out) {
    memset(out, 0, sizeof *out);
    const GameLibTables *g = gamelib_tables();
    if (!g || !g->id || !gamelib_is_modded()) return;
    // GAMELIB_ID, "-", the mod's sha256, "-", its manifest's hash: what the library needs. With that mod on, it is the
    // mod's (codemod_id_matches: this start's); without one, the library's name says the mod - which has to be there
    (void)codemod_id_matches(g->id);
    const char *t = strstr(g->id, CODEMOD_ID_MARK);
    size_t n = strlen(GAMELIB_ID) + 1;
    if (!t || strlen(g->id) < n + 64 + 17) return;
    snprintf(out->ids[0], sizeof out->ids[0], "%s", g->id + n - 1);  // ("-<sha256>-<manifest>")
    const CodeModState *cm = codemod_state();
    if (cm->mod) snprintf(out->names[0], sizeof out->names[0], "%s", cm->mod->name);
    else {
        char sha[17];
        if (codemod_lib_for_id(g->id, sha)) snprintf(out->names[0], sizeof out->names[0], "%.8s", sha);
    }
    out->n = 1;
}
