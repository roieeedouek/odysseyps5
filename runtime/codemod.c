// Code mods: the known ones, where subsdk4 goes, and the modded library's name and id (runtime/codemod.h).
#include "codemod.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "gamelib.h"
#include "gamelib_cpu.h"  // gamelib_id (the modded library's id)
#include "nxcrypto.h"     // nx_sha256 (codemod_peek: a mod's identity)
#include "paths.h"        // rt_data_root

// Known code mods, by the sha256 of the whole file (their NSO build id is all zeros, so it identifies nothing). A mod
// not listed doesn't run: its code patches are refused as before (runtime/mods.c).
static const CodeMod KNOWN[] = {
    {"SMOO-Plus 0.6.0-pre",
     {0x03, 0x06, 0x5e, 0xd4, 0x24, 0x08, 0xb9, 0xf6, 0x88, 0x55, 0x69, 0xcc, 0xef, 0x6a, 0x71, 0xae,
      0x6c, 0x4f, 0x27, 0xd8, 0x78, 0x83, 0x4f, 0x4f, 0x3b, 0xcc, 0x9b, 0xd0, 0x7c, 0xf4, 0x5e, 0xd8},
     "data/mods/smoo-plus/0.6.0-pre.json", CODEMOD_GAME_100_MAIN_BUILDID, "1.0.0", false},
    // SR-1.0.0 (tag commit 5d625adb, speedrun-clean): the same subsdk4 is in its Switch and Emulator zips
    {"SMOO-Plus SR-1.0.0",
     {0x55, 0x2e, 0x8c, 0xb3, 0x38, 0x9c, 0x04, 0xea, 0xe9, 0xdd, 0x28, 0xee, 0x47, 0x6c, 0x37, 0x76,
      0x71, 0x19, 0x96, 0x01, 0x28, 0xb2, 0x53, 0x8b, 0x80, 0x0b, 0x4b, 0x6e, 0x84, 0x89, 0x38, 0x17},
     "data/mods/smoo-plus/SR-1.0.0.json", CODEMOD_GAME_100_MAIN_BUILDID, "1.0.0", false},
    // SR-1.0.0 built from our recomp fork (branch sr-1.0.0-recomp at 380f69d: the same release plus the first-boot fix;
    // its subsdk4 is that build's own, so it is a known mod of its own). This is the release Settings > Online installs
    // by itself (CODEMOD_SMOO_* above, runtime/smoo_install.c): the only known build whose code runs on all three.
    {"SMOO-Plus SR-1.0.0 (recomp fork)",
     {0xfe, 0x0c, 0x76, 0xd5, 0xcf, 0x54, 0x26, 0x3e, 0x29, 0xf0, 0xd9, 0x61, 0xa0, 0xaf, 0xdd, 0x39,
      0x73, 0x54, 0x69, 0xfd, 0x60, 0xb2, 0x5e, 0x15, 0xb8, 0x3c, 0x0d, 0x45, 0x2d, 0x49, 0xb5, 0x9f},
     "data/mods/smoo-plus/SR-1.0.0-recomp.json", CODEMOD_GAME_100_MAIN_BUILDID, "1.0.0", true},
};

const CodeMod *codemod_known(const uint8_t sha256[32]) {
    for (size_t i = 0; i < sizeof KNOWN / sizeof KNOWN[0]; i++)
        if (!memcmp(KNOWN[i].sha256, sha256, 32)) return &KNOWN[i];
    return NULL;
}

bool codemod_runs_on(const CodeMod *cm, int os) {
    if (!cm) return false;
    // Linux maps a shared range anywhere. Windows and macOS map a module's pages twice only where the alias sits at the
    // same offset in its page(s) as its source (64 KB on Windows, at least 16 KB on macOS), which the recomp fork's
    // LibHakkun picks; the official builds' random 4 KB-aligned aliases aren't.
    return os == CODEMOD_OS_LINUX || cm->alias64k;
}

#ifdef _WIN32  // (codemod_peek: only the Windows window asks, runtime/platform/windows_mem.c)
// ---- the window's reservation (a code mod's pages have to be mapped twice)
// On Windows the guest window only takes a section's view where a 64 KB placeholder was reserved before anything was
// mapped there (platform/windows_mem.c plat_share), and the reservation is made in main.c's constructor - before main
// has resolved the data root (rt_paths_init) or scanned the mods (codemod_scan). So the reservation asks this cheaper
// question instead: a known code mod's subsdk4, switched on and for these game files, in one of the places the data root
// can be. It reads files only; false leaves the plain window exactly as it is without a code mod.
static bool path_is_dir(const char *p) {
    struct stat sb;
    return stat(p, &sb) == 0 && S_ISDIR(sb.st_mode);
}

static bool path_is_file(const char *p) {
    struct stat sb;
    return stat(p, &sb) == 0 && !S_ISDIR(sb.st_mode);
}

static void root_add(char roots[][1024], int *n, int max, const char *dir) {
    if (!dir || !*dir || *n >= max) return;
    for (int i = 0; i < *n; i++)
        if (!strcmp(roots[i], dir)) return;
    snprintf(roots[(*n)++], 1024, "%s", dir);
}

// Where the data root can be at this point, as rt_paths_init will pick it (runtime/paths.h): ODYSSEY_DATA_ROOT,
// RecompLauncher's folder, the working directory, the executable's folder and its parent (a build/ folder's ../), and
// the installer's choice in data-folder.txt next to the exe.
static int data_roots(char roots[][1024], int max) {
    int n = 0;
    root_add(roots, &n, max, getenv("ODYSSEY_DATA_ROOT"));
    root_add(roots, &n, max, getenv("RECOMPLAUNCHER_DATA"));
    char cwd[1024];
    if (getcwd(cwd, sizeof cwd)) root_add(roots, &n, max, cwd);
    char exe[1024];
    if (plat_exe_path(exe, sizeof exe)) {
        char *s = strrchr(exe, '/'), *b = strrchr(exe, '\\');
        if (b > s) s = b;
        if (s) *s = 0;
        root_add(roots, &n, max, exe);
        char up[1100];
        snprintf(up, sizeof up, "%s/..", exe);
        root_add(roots, &n, max, up);
        snprintf(up, sizeof up, "%s/%s", exe, DATA_FOLDER_FILE);
        FILE *f = fopen(up, "rb");
        char named[1024] = "";
        if (f) {
            if (!fgets(named, sizeof named, f)) named[0] = 0;
            fclose(f);
            named[strcspn(named, "\r\n")] = 0;
        }
        root_add(roots, &n, max, named);
    }
    return n;
}

// main's build id (the NSO's bytes 0x40..0x47, big endian: mods.c game_matches's).
static bool main_build_id(const char *root, uint64_t *id) {
    char path[1100];
    snprintf(path, sizeof path, "%s/extracted/exefs/main", root);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    uint8_t h[0x48];
    bool ok = fread(h, 1, sizeof h, f) == sizeof h && !memcmp(h, "NSO0", 4);
    fclose(f);
    if (!ok) return false;
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = v << 8 | h[0x40 + i];
    *id = v;
    return true;
}

// The mod's folder in settings.ini's mod_off: its id relative to mods/ ("<top>/romfs", the folder its romfs/ and exefs/
// are in: mods.c). Any entry under the first folder the scan found counts, for the console layouts too.
static bool mod_switched_off(const char *root, const char *top) {
    char path[1100];
    const char *env = getenv("ODYSSEY_SETTINGS");
    if (env && *env) snprintf(path, sizeof path, "%s", env);
    else snprintf(path, sizeof path, "%s/settings.ini", root);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    size_t n = strlen(top);
    bool off = false;
    char line[600];
    while (fgets(line, sizeof line, f)) {
        char key[64], val[512];
        if (sscanf(line, " %63[^= ] = %511[^\r\n]", key, val) != 2) continue;
        if (!strcmp(key, "mod_off") && !strncmp(val, top, n) && (val[n] == 0 || val[n] == '/')) off = true;
    }
    fclose(f);
    return off;
}

// Online multiplayer (SMOO-Plus) as the settings file has it, before settings_load (the reservation is made in main.c's
// constructor, and an early settings_online would read the compiled default and keep it): ODYSSEY_ONLINE as
// settings_online reads it, else settings.ini's "online"; missing: off, the default. With it off a code mod doesn't run,
// so its aliases need none of the window.
static bool online_on(const char *root) {
    const char *env = getenv("ODYSSEY_ONLINE");
    if (env && *env) return atoi(env) != 0;
    char path[1100];
    const char *file = getenv("ODYSSEY_SETTINGS");
    if (file && *file) snprintf(path, sizeof path, "%s", file);
    else snprintf(path, sizeof path, "%s/settings.ini", root);
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    bool on = false;
    char line[600];
    while (fgets(line, sizeof line, f)) {
        char key[64], val[512];
        if (sscanf(line, " %63[^= ] = %511[^\r\n]", key, val) != 2) continue;
        if (!strcmp(key, "online")) on = atoi(val) != 0;
    }
    fclose(f);
    return on;
}

// A file's sha256 (the mod's whole NSO), against the known mods, the game they were built for and this OS (codemod_runs_on:
// on Windows a mod whose aliases aren't 64 KB-congruent can't run, so its plain window is the right one).
static bool subsdk4_is_known(const char *path, uint64_t game_id) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long n = ftell(f);
    if (n <= 0 || (uint64_t)n > SUBSDK4_MAX) { fclose(f); return false; }
    uint8_t *buf = malloc((size_t)n);
    bool ok = buf && fseek(f, 0, SEEK_SET) == 0 && fread(buf, 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    if (!ok) { free(buf); return false; }
    uint8_t sha[32];
    nx_sha256(buf, (size_t)n, sha);
    free(buf);
    const CodeMod *cm = codemod_known(sha);
    return cm && cm->game_buildid == game_id && codemod_runs_on(cm, CODEMOD_OS_WINDOWS);  // (this file's code: _WIN32)
}

// mods/ searched like mods.c does: a subsdk4 in an exefs/, at most six folders down (the console layouts are five).
static bool mods_have_subsdk4(const char *mods, const char *rel, int depth, const char *root, uint64_t game_id,
                              const char *top) {
    DIR *d = opendir(mods);
    if (!d) return false;
    bool found = false;
    struct dirent *e;
    while (!found && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char path[1400], r[1024];
        snprintf(path, sizeof path, "%s/%s", mods, e->d_name);
        snprintf(r, sizeof r, "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        if (!path_is_dir(path)) continue;
        const char *dir_top = top ? top : e->d_name;  // (the folder a mod's romfs/ and exefs/ are in)
        if (!strcasecmp(e->d_name, "exefs")) {
            char sub[1450];
            snprintf(sub, sizeof sub, "%s/subsdk4", path);
            if (path_is_file(sub) && !mod_switched_off(root, dir_top) && subsdk4_is_known(sub, game_id)) {
                found = true;
                break;
            }
        }
        if (depth < 6) found = mods_have_subsdk4(path, r, depth + 1, root, game_id, dir_top);
    }
    closedir(d);
    return found;
}

bool codemod_peek(void) {
    char roots[8][1024];
    int n = data_roots(roots, 8);
    for (int i = 0; i < n; i++) {
        if (!online_on(roots[i])) continue;  // (Online multiplayer (SMOO-Plus) off: no code mod runs, no aliases)
        uint64_t game_id;
        if (!main_build_id(roots[i], &game_id)) continue;
        char mods[1100];
        snprintf(mods, sizeof mods, "%s/mods", roots[i]);
        if (path_is_dir(mods) && mods_have_subsdk4(mods, "", 0, roots[i], game_id, NULL)) return true;
        // The app's own copy (Settings > Online's download, runtime/mods.c): a known subsdk4 in its fixed folder. Its
        // window is the same as a mods/ copy's, and when one of them runs this is which one: the scan decides, later.
        char dl[1200];
        snprintf(dl, sizeof dl, "%s/online/" CODEMOD_SMOO_FOLDER "/exefs/subsdk4", roots[i]);
        if (path_is_file(dl) && subsdk4_is_known(dl, game_id)) return true;
    }
    return false;
}
#endif  // _WIN32

// (runtime/mods.c: the mods in mods/ and which one applies; the base here, from the game files)
bool mods_codemod_scan(CodeModState *state);

// ---- where subsdk4 is
static uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

// Where subsdk4 goes, and whether a mod of `size` bytes can be there at all: the rule `make gen` and the runtime share
// (codemod.h). "is a mod of `size` bytes placeable at that base at all": its image ends at or before SDK_BASE, and every
// address of it is within B / BL (imm26, +-128 MB) of main's start and of sdk's start. False, why set: not placeable.
bool subsdk4_fits(uint64_t base, uint64_t size, char *why, size_t why_size) {
    if (!size || size > SUBSDK4_MAX) {
        snprintf(why, why_size, "a mod of %llu bytes (a mod may be %llu MB)\n", (unsigned long long)(size >> 10),
                 (unsigned long long)(SUBSDK4_MAX >> 20));
        return false;
    }
    if (base + size > SDK_BASE) {
        snprintf(why, why_size,
                 "subsdk4 at %#llx, %llu KB: its image would end at %#llx, past the sdk's base (%#llx), where the sdk has "
                 "to come after it\n",
                 (unsigned long long)base, (unsigned long long)(size >> 10), (unsigned long long)(base + size),
                 (unsigned long long)SDK_BASE);
        return false;
    }
    if (base < MAIN_BASE || base - MAIN_BASE > SUBSDK4_BRANCH_RANGE || base + size - MAIN_BASE > SUBSDK4_BRANCH_RANGE ||
        (base < SDK_BASE ? SDK_BASE - base : base - SDK_BASE) > SUBSDK4_BRANCH_RANGE) {
        snprintf(why, why_size,
                 "subsdk4 at %#llx (%llu KB) is over 128 MB from main (%#llx) or sdk (%#llx): the code's branch range is "
                 "+-128 MB\n",
                 (unsigned long long)base, (unsigned long long)(size >> 10), (unsigned long long)MAIN_BASE,
                 (unsigned long long)SDK_BASE);
        return false;
    }
    return true;
}

uint64_t subsdk4_base(uint64_t subsdk0_end, uint64_t main_end, char *why, size_t why_size) {
    // The first 2 MB boundary after subsdk0's image (after main's, without a subsdk0): the mod lies between subsdk0 and sdk
    // on the console, and LibHakkun sorts the module list by base (index 0 rtld, 1 main, the last the sdk), so it can't be
    // after the sdk. The rule, and the real images it comes from (0x7003800000 on 1.0.0): codemod.h.
    uint64_t prev = subsdk0_end ? subsdk0_end : main_end;
    if (!prev || prev < MAIN_BASE) {
        snprintf(why, why_size, "where the images before subsdk4 end isn't known (%#llx): between subsdk0 and sdk\n",
                 (unsigned long long)prev);
        return 0;
    }
    uint64_t base = align_up(prev, SUBSDK4_ALIGN);
    if (base >= SDK_BASE) {  // (no room at all before the sdk)
        snprintf(why, why_size, "subsdk4 at %#llx (the images before it end at %#llx): at or past the sdk's base (%#llx), "
                 "where the sdk has to come after it\n", (unsigned long long)base, (unsigned long long)prev,
                 (unsigned long long)SDK_BASE);
        return 0;
    }
    // (whether the mod itself fits there - its image ending at or before SDK_BASE, within branch range - is
    // subsdk4_fits's, with its own size)
    return base;
}

// ---- the loader's findings at this start
static CodeModState g_state;

const CodeModState *codemod_state(void) { return &g_state; }
CodeModState *codemod_state_writable(void) { return &g_state; }

// A file's hash, gamebuild.c's (hash2: two FNV-1a lanes with different seeds: 128 bits). What the modded library's id
// says its sites are.
void codemod_hash_file(uint64_t h[2], const char *path) {
    h[0] = 0xcbf29ce484222325ull, h[1] = 0x84222325cbf29ce4ull;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    static unsigned char buf[1 << 16];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        for (size_t i = 0; i < n; i++) {
            h[0] = (h[0] ^ buf[i]) * 0x100000001b3ull;
            h[1] = (h[1] ^ buf[i]) * 0x100000001b3ull + 0x9e37;
        }
    fclose(f);
}

bool codemod_manifest_path(const char *rel, char *out, size_t cap) {
    if (!rel || !*rel) return false;
    if (rel[0] == '/') {
        if ((size_t)snprintf(out, cap, "%s", rel) >= cap) return false;
    } else if (!rt_resource(rel, rel, out, cap) &&
               (size_t)snprintf(out, cap, "%s/%s", rt_data_root(), rel) >= cap) {
        return false;
    }
    FILE *f = fopen(out, "rb");
    if (!f) return false;
    fclose(f);
    return true;
}

// Its manifest (the generator's --sites): `at`, or "" without one (a release may have none - no sites, the code the
// vanilla library is made of too). `ok`: it was read. Not found: the hash is 0, which no library built with the manifest
// has - said here, as the mod then runs without its library ("isn't built").
static uint64_t manifest_hash(const char *at, bool *ok) {
    char path[1100] = "";
    if (ok) *ok = false;
    if (!at || !*at) return 0;
    if (!codemod_manifest_path(at, path, sizeof path)) {
        LOG("[codemod] its manifest %s isn't next to the app (nor in the data root): the mod runs without its library\n", at);
        return 0;
    }
    uint64_t h[2];
    codemod_hash_file(h, path);
    if (ok) *ok = true;
    return h[0];
}

void codemod_scan(void) {
    memset(&g_state, 0, sizeof g_state);  // (again after an in-place reboot: nothing found before)
    if (!mods_codemod_scan(&g_state) || !g_state.mod) return;
    char exefs[1024];
    snprintf(exefs, sizeof exefs, "%s/extracted/exefs", rt_data_root());  // (main.c boot: the game files in extracted/)
    // codemod_modules_end gives where main's image ends and where subsdk0's does (0: no subsdk0): subsdk4_base's inputs
    // (codemod.h)
    uint64_t main_end = 0, subsdk0_end = 0;
    static const char *const names[] = {"main", "subsdk0"};
    char why[200];
    // The base the images make (codemod.h); then the mod's own size there, the worst case it can't do (it doesn't load):
    // a base with room for a mod of any size at most is what `make gen` insists on, and a mod larger than that is the
    // one that doesn't fit, not the base.
    if (!codemod_modules_end(exefs, names, 1, 2, why, sizeof why, &main_end, &subsdk0_end))
        snprintf(g_state.why, sizeof g_state.why, "%s", why);
    else if (!(g_state.base = subsdk4_base(subsdk0_end, main_end, g_state.why, sizeof g_state.why)))
        ;  // (why set)
    else if (loader_nso_size(g_state.path) &&
             !subsdk4_fits(g_state.base, loader_nso_size(g_state.path), g_state.why, sizeof g_state.why))
        g_state.base = 0;
    // The library it goes into: its id's tail (below: the mod's sha256, the manifest's part - its hash and the HLE_FUNC
    // list's). The manifest is the generator's --sites file, hashed as gamebuild.c hashes it: a changed one is another
    // library, made again.
    g_state.manifest_hash = manifest_hash(g_state.mod->manifest, NULL);
    for (int i = 0; i < 8; i++) snprintf(g_state.sha + 2 * i, 3, "%02x", g_state.sha256[i]);
    for (int i = 0; i < 32; i++) snprintf(g_state.sha256_hex + 2 * i, 3, "%02x", g_state.sha256[i]);
    if (!g_state.base)
        LOG("[codemod] %s can't be loaded: %s", g_state.mod->name, g_state.why);
    else {
        char lib[64];
        codemod_lib_name(lib, sizeof lib, g_state.sha);
        LOG("[codemod] %s: subsdk4 at %#llx (%s ends at %#llx), its library %s\n", g_state.mod->name,
            (unsigned long long)g_state.base, subsdk0_end ? "subsdk0" : "main",
            (unsigned long long)(subsdk0_end ? subsdk0_end : main_end), lib);
    }
}

// ---- the modded library
// odyssey_game-<first 8 hex digits of the mod's sha256>.<ext> (gamelib.h's name)
bool codemod_lib_name(char *out, size_t cap, const char *fx) {
    const char *dot = strrchr(GAMELIB_NAME, '.');
    if (!dot || !fx || strlen(fx) < 8) return false;
    snprintf(out, cap, "odyssey_game-%.8s%s", fx, dot);
    return true;
}

int codemod_lib_id(char *out, size_t cap, const char *build_id, const uint8_t sha256[32], uint64_t manifest) {
    // The build's id (and its CPU level: gamelib_id), and the modded library's own tail: the mod's sha256 and the
    // manifest's part - the manifest's hash and the runtime's HLE_FUNC list's (HLE_FUNCS_HASH), both what the generator
    // gets for the modded modules beyond the build - as lowercase hex. gamebuild.c / the Makefile compile it in and
    // tools/gamelib_entry.c writes it in the library's .id file (-DCODEMOD_LIB_ID: the same string); with the mod on,
    // this is the one the game looks for.
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", sha256[i]);
    return snprintf(out, cap, "%s%s%s-%016llx", build_id, CODEMOD_ID_MARK, hex,
                    (unsigned long long)(manifest ^ (uint64_t)HLE_FUNCS_HASH));
}

// "<build id>-<64 hex digits>-<16 hex digits>", the build id this build's (gamelib_id, its CPU level too): where the tail
// after the build's id starts. Read from the end, and the build id compared with gamelib_id() - not GAMELIB_ID, which the
// Makefile defines for gamelib.c and gamebuild.c only: here it is gamelib.h's "dev", and no real library's id matched.
static bool split_id(const char *id, size_t *tail) {
    size_t n = strlen(id), m = strlen(CODEMOD_ID_MARK);
    if (n < m + 64 + 1 + 16) return false;
    const char *t = id + n - 16 - 1 - 64;  // (the sha256's 64 hex digits, "-", the manifest's 16)
    for (int i = 0; i < 64 + 1 + 16; i++)
        if (i == 64 ? t[i] != '-' : !isxdigit((unsigned char)t[i])) return false;
    size_t b = (size_t)(t - id) - m;  // (the build id's length)
    const char *gid = gamelib_id();
    if (strncmp(id + b, CODEMOD_ID_MARK, m) || strlen(gid) != b || strncmp(id, gid, b)) return false;
    *tail = b + m;
    return true;
}

bool codemod_id_matches(const char *id) {
    // With the mod on, the library's id has to be its own - the same build (its CPU level too) and manifest (another
    // manifest: its generator --sites changed, so `make gen` makes it again). With it off, any modded library is its own,
    // as its file name says: switching the mod off mustn't build it again.
    size_t tail;
    if (!split_id(id, &tail)) return false;
    if (!g_state.mod) return true;
    char want[CODEMOD_ID_MAX];
    codemod_lib_id(want, sizeof want, gamelib_id(), g_state.sha256, g_state.manifest_hash);
    return !strcmp(id, want);
}

// The mod a modded library's id is for: the first 8 hex digits of its sha256 (codemod_lib_name)
bool codemod_lib_for_id(const char *id, char sha[17]) {
    size_t tail;
    if (!split_id(id, &tail)) return false;
    memcpy(sha, id + tail, 16);
    sha[16] = 0;
    return true;
}
