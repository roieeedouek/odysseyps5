// RomFS mods: finding them in mods/, their files for fs.c, on / off for the menu (see mods.h).
#include "mods.h"

#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "hle.h"
#include "paths.h"  // rt_data_root (mods_codemod_scan asks the game files)
#include "settings.h"
#include "localization.h"
#include "code_patches.h"

#define MODS_DIR "mods"
#define TITLE_ID "0100000000010000"  // Super Mario Odyssey: the console / emulator layouts name a folder after it

// Found once (the first time the game opens its RomFS, or the menu asks), kept for the whole run: a mod added while
// the game runs shows up at the next start.
static ModInfo *g_mods;
static int g_nmods;
static bool g_managed;  // g_mods' last entry is the downloaded copy (not in the menu's list, mods_count)
static bool g_scanned, g_changed;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static bool is_dir(const char *p) {
    struct stat sb;
    return stat(p, &sb) == 0 && S_ISDIR(sb.st_mode);
}

// 16 hex digits: a game's folder in the console / emulator layouts
static bool title_id(const char *s) {
    int n = 0;
    for (; s[n]; n++)
        if (!isxdigit((unsigned char)s[n])) return false;
    return n == 16;
}

// "Luigi/atmosphere/contents/0100000000010000/romfs" -> "Luigi"; the loose files (romfs) -> "mods/romfs"
static void mod_name(const char *id, char *out, size_t cap) {
    out[0] = 0;
    for (const char *p = id; *p;) {
        const char *e = strchr(p, '/');
        int n = e ? (int)(e - p) : (int)strlen(p);
        char part[256];
        snprintf(part, sizeof part, "%.*s", n, p);
        if (strcasecmp(part, "romfs") && strcasecmp(part, "exefs") && strcasecmp(part, "exefs_patches") && strcasecmp(part, "atmosphere") &&
            strcasecmp(part, "contents") && !title_id(part)) {
            if (out[0]) strlcat(out, " / ", cap);
            strlcat(out, part, cap);
        }
        p += n + (e ? 1 : 0);
    }
    if (!out[0]) strlcpy(out, MODS_DIR "/romfs", cap);
}

static int count_files(const char *dir, const char *rel, ModInfo *mod) {
    DIR *d = opendir(dir);
    if (!d) return 0;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char p[1400], r[1024];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        snprintf(r, sizeof r, "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        if (is_dir(p)) n += count_files(p, r, mod);
        else {
            n++;
            int file = mod ? localization_ptbr_file(r) : -1;
            if (file >= 0) {
                mod->ptbr_paths |= 1u << file;
                if (localization_ptbr_matches(file, p)) mod->ptbr_matches |= 1u << file;
            }
        }
    }
    closedir(d);
    return n;
}

static ModInfo *add(ModInfo **v, int *n, int *cap, const char *root, const char *id) {
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 16; *v = realloc(*v, sizeof **v * *cap); }
    ModInfo *m = &(*v)[(*n)++];
    memset(m, 0, sizeof *m);
    snprintf(m->root, sizeof m->root, "%s", root);
    strlcpy(m->id, id, sizeof m->id);
    mod_name(id, m->name, sizeof m->name);
    m->on = !settings_mod_off(id);
    return m;
}

// ---- code mods: the exefs/ a mod has
enum { CODEMOD_NONE, CODEMOD_SUBSDK4, CODEMOD_OTHER };
enum { SHA_UNKNOWN, SHA_UNREADABLE, SHA_KNOWN };

// "subsdk<digit>", nothing after it: the digit (-1: not one)
static int subsdk_number(const char *name) {
    if (strncasecmp(name, "subsdk", 6) || !isdigit((unsigned char)name[6]) || name[7]) return -1;
    return name[6] - '0';
}

// A mod's exefs/: sub 4 is a code mod (a LibHakkun module); any other numbered sub-exefs is a module this doesn't
// support. main and the patches (.ips, .pchtxt, ...) aren't modules (CODEMOD_NONE: they still can't be used).
static int exefs_kind(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return CODEMOD_NONE;
    int kind = CODEMOD_NONE;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        int n = subsdk_number(e->d_name);
        char p[1400];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (n == 4 && !is_dir(p)) kind = CODEMOD_SUBSDK4;
        else if (n > 0 && !is_dir(p) && kind != CODEMOD_SUBSDK4) kind = CODEMOD_OTHER;
    }
    closedir(d);
    return kind;
}

// ---- sha256 (a code mod's identity: its NSO build id is all zeros)
typedef struct { uint32_t h[8]; uint64_t n; uint8_t buf[64]; size_t k; } Sha256;
static const uint32_t K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01,
    0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
    0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08,
    0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static void sha_block(Sha256 *s, const uint8_t *p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        uint32_t t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d, s->h[4] += e, s->h[5] += f, s->h[6] += g, s->h[7] += h;
}
static void sha_init(Sha256 *s) {
    static const uint32_t iv[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab,
                                   0x5be0cd19};
    memcpy(s->h, iv, sizeof iv);
    s->n = s->k = 0;
}
static void sha_bytes(Sha256 *s, const void *p, size_t n) {
    const uint8_t *b = p;
    s->n += n;
    for (; n; n--) {
        s->buf[s->k++] = *b++;
        if (s->k == 64) sha_block(s, s->buf), s->k = 0;
    }
}
static void sha_done(Sha256 *s, uint8_t out[32]) {
    uint64_t bits = s->n * 8;
    uint8_t pad[72] = {0x80};
    size_t n = s->k < 56 ? 56 - s->k : 120 - s->k;
    for (int i = 0; i < 8; i++) pad[n + i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_bytes(s, pad, n + 8);
    for (int i = 0; i < 8; i++)
        out[4 * i] = (uint8_t)(s->h[i] >> 24), out[4 * i + 1] = (uint8_t)(s->h[i] >> 16),
        out[4 * i + 2] = (uint8_t)(s->h[i] >> 8), out[4 * i + 3] = (uint8_t)s->h[i];
}
// The file's sha256 into sha: SHA_KNOWN, SHA_UNKNOWN (no such file) or SHA_UNREADABLE
static int sha256_file(const char *path, uint8_t sha[32]) {
    FILE *f = fopen(path, "rb");
    if (!f) return SHA_UNKNOWN;
    Sha256 s;
    sha_init(&s);
    static uint8_t buf[1 << 16];
    size_t n;
    int r = SHA_KNOWN;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) sha_bytes(&s, buf, n);
    if (ferror(f)) r = SHA_UNREADABLE;
    fclose(f);
    if (r == SHA_KNOWN) sha_done(&s, sha);
    return r;
}

// A mod's exefs/ folders: the one next to its romfs/ (mods/Luigi/romfs -> mods/Luigi/exefs) and the console layouts'
// below it (mods/Luigi/atmosphere/contents/<title id>/exefs, mods/contents/<title id>/exefs). An exefs/ mod's own
// folder (mods/Luigi/exefs) is its only one. `root` + `id` are the mod's (runtime/mods.h: the downloaded copy's too);
// n (at most 3) are put in out.
static int code_dirs(const char *root, const char *id, char out[3][1400]) {
    char p[1024];
    snprintf(p, sizeof p, "%s", id);
    size_t n = strlen(p);
    if (n > 6 && (!strcasecmp(p + n - 6, "/romfs") || !strcasecmp(p + n - 6, "/exefs"))) p[n -= 6] = 0;
    int k = 0;
    snprintf(out[k++], 1400, "%s/%s/exefs", root, p);
    snprintf(out[k++], 1400, "%s/%s/atmosphere/contents/" TITLE_ID "/exefs", root, p);
    snprintf(out[k++], 1400, "%s/%s/contents/" TITLE_ID "/exefs", root, p);
    return k;
}

// A file of one of those folders ("subsdk4"), the first that has it: true, out = its host path
static bool code_file(const char *root, const char *id, const char *file, char *out, size_t cap) {
    char dirs[3][1400];
    int n = code_dirs(root, id, dirs);
    struct stat sb;
    for (int i = 0; i < n; i++) {
        snprintf(out, cap, "%s/%s", dirs[i], file);
        if (stat(out, &sb) == 0 && !S_ISDIR(sb.st_mode)) return true;
    }
    out[0] = 0;
    return false;
}

// The game version a mod's code is built for: main's build id (a code mod is all zeros there)
static bool game_matches(const CodeMod *cm) {
    char h[0x48] = {0};
    const Module *main = loader_module("main");  // (loading: the first file; NULL: ask the file)
    if (main) {
        uint64_t id = 0;
        for (int i = 0; i < 8; i++) id = id << 8 | main->build_id[i];
        return id == cm->game_buildid;
    }
    char path[1024];
    snprintf(path, sizeof path, "%s/extracted/exefs/main", rt_data_root());  // (main.c boot: the game files in extracted/)
    FILE *f = fopen(path, "rb");
    if (!f || fread(h, 1, sizeof h, f) != sizeof h) {
        if (f) fclose(f);
        return false;
    }
    fclose(f);
    if (memcmp(h, "NSO0", 4)) return false;
    uint64_t id = 0;
    for (int i = 0; i < 8; i++) id = id << 8 | (uint8_t)h[0x40 + i];
    return id == cm->game_buildid;
}

// A known code mod's state on this OS (code_state's rule, apart from the files): ACTIVE when the mod runs here, else
// NEEDS_GAME (another game version), NEEDS_OS (this OS can't map its code: Windows and macOS without page-congruent
// aliases) or NEEDS_ONLINE (Online multiplayer (SMOO-Plus) off: a code mod is for online play). `os`: the OS asked
// (CODEMOD_OS_*); `online`: the setting's answer.
int mods_code_state(bool game_matches, const CodeMod *cm, int os, bool online) {
    if (!game_matches) return MOD_CODE_NEEDS_GAME;
    if (!codemod_runs_on(cm, os)) return MOD_CODE_NEEDS_OS;
    return online ? MOD_CODE_ACTIVE : MOD_CODE_NEEDS_ONLINE;
}

// This build's OS, for a code mod's rule (codemod_runs_on) and the words the log and the Mods tab use: Windows and macOS
// map a module's pages twice only where the alias has the same offset in its page(s) as its source, so only the recomp
// fork's build runs there (runtime/codemod.h).
int mods_code_os(void) {
#if defined(_WIN32)
    return CODEMOD_OS_WINDOWS;
#elif defined(__APPLE__)
    return CODEMOD_OS_MACOS;
#else
    return CODEMOD_OS_LINUX;
#endif
}

// A mod's code: CODEMOD_NONE, or why it can't run - MOD_CODE_UNKNOWN (not a known code mod), MOD_CODE_OTHER (not a
// subsdk4), MOD_CODE_NEEDS_GAME (a known one, for another game version), MOD_CODE_NEEDS_OS (a known one, for this game,
// whose code this OS can't map) or MOD_CODE_NEEDS_ONLINE (a known one, with Online multiplayer (SMOO-Plus) off);
// MOD_CODE_ACTIVE: it can run. Its subsdk4 is hashed once here (`known` says which ones this build runs: runtime/codemod.c's
// codemod_known; the test's, its own) and the hash kept (m->code_sha256: mods_codemod_scan reads it, no second read of the
// file).
static int code_state(ModInfo *m, const CodeMod *(*known)(const uint8_t sha256[32])) {
    m->code_state = MOD_CODE_NONE;
    if (!m->code) return MOD_CODE_NONE;
    char dirs[3][1400], path[1600];
    int n = code_dirs(m->root, m->id, dirs), kind = CODEMOD_NONE;
    for (int i = 0; i < n && kind == CODEMOD_NONE; i++) kind = exefs_kind(dirs[i]);  // (its own exefs/ first)
    if (kind == CODEMOD_OTHER) {
        m->code_state = MOD_CODE_OTHER;
        return MOD_CODE_OTHER;
    }
    // (main, patches: as before)
    if (kind != CODEMOD_SUBSDK4 || !code_file(m->root, m->id, "subsdk4", path, sizeof path)) return MOD_CODE_NONE;
    if (sha256_file(path, m->code_sha256) != SHA_KNOWN) {
        m->code_state = MOD_CODE_UNKNOWN;
        return MOD_CODE_UNKNOWN;
    }
    const CodeMod *cm = known(m->code_sha256);
    if (!cm) {
        m->code_state = MOD_CODE_UNKNOWN;
        return MOD_CODE_UNKNOWN;
    }
    snprintf(m->code_name, sizeof m->code_name, "%s", cm->name);
    snprintf(m->code_game, sizeof m->code_game, "%s", cm->game_name);
    m->code_state = mods_code_state(game_matches(cm), cm, mods_code_os(), settings_online());
    return m->code_state;
}

// ---- the app's own copy of SMOO-Plus (Settings > Online's download, runtime/smoo_install.c)
// The folder it is kept in, under a data root: <root>/online. Not mods/: that folder is the player's (the Mods tab lists
// it and its "Open mods folder" opens it), while this copy is the app's - its presence is the "installed" state (no
// settings.ini key to get out of step with the files), turning the switch off keeps it for the next start, and a copy
// the player put in mods/ stays theirs to switch, with theirs winning.
bool mods_online_dir(const char *data_root, char *out, size_t cap) {
    if (!data_root || !*data_root) return false;
    return (size_t)snprintf(out, cap, "%s/online", data_root) < cap;
}

bool mods_download_root(char *out, size_t cap) { return mods_online_dir(rt_data_root(), out, cap); }

// The downloaded copy's exefs/subsdk4 - what makes it installed (the installer publishes only a checked copy) - and its
// ModInfo, filled as scan_once would for a mod in mods/. Its id ends in /romfs, as a mod's does: mods_files walks its
// romfs/ and code_dirs strips the last part for its exefs/. code_state hashes the file once here (a known release:
// ACTIVE with Online multiplayer on and 1.0.0's game files).
bool mods_download_info(ModInfo *out) {
    char root[1024], sub[1500], dir[1500];
    if (!out || !mods_download_root(root, sizeof root)) return false;
    snprintf(sub, sizeof sub, "%s/%s/exefs/subsdk4", root, CODEMOD_SMOO_FOLDER);
    struct stat sb;
    if (stat(sub, &sb) != 0 || S_ISDIR(sb.st_mode)) return false;
    memset(out, 0, sizeof *out);
    snprintf(out->id, sizeof out->id, "%s/romfs", CODEMOD_SMOO_FOLDER);
    mod_name(out->id, out->name, sizeof out->name);
    snprintf(out->root, sizeof out->root, "%s", root);
    out->managed = true;
    out->on = true;
    out->code = true;
    snprintf(dir, sizeof dir, "%s/%s/romfs", root, CODEMOD_SMOO_FOLDER);
    out->romfs = is_dir(dir);
    if (out->romfs) out->files = count_files(dir, "", out);
    code_state(out, codemod_known);
    return true;
}

// What a mod is called in the log and the menu: mods/<id>, or the downloaded copy's online/<id>
static const char *mod_where(const ModInfo *m, char *buf, size_t cap) {
    snprintf(buf, cap, "%s/%s", m->managed ? "online" : MODS_DIR, m->id);
    return buf;
}

// The romfs/ and exefs/ folders under mods/ (the console layout's are 5 levels down)
static void scan(const char *rel, int depth, ModInfo **v, int *n, int *cap) {
    char dirp[1100];
    snprintf(dirp, sizeof dirp, MODS_DIR "/%s", rel);
    DIR *d = opendir(dirp);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;  // (., .., hidden folders)
        char r2[512], h2[1100];
        snprintf(r2, sizeof r2, "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        snprintf(h2, sizeof h2, MODS_DIR "/%s", r2);
        if (!is_dir(h2)) continue;
        if (title_id(e->d_name) && strcasecmp(e->d_name, TITLE_ID)) continue;  // another game's
        if (!strcasecmp(e->d_name, "romfs")) {
            ModInfo *m = add(v, n, cap, MODS_DIR, r2);
            m->romfs = true;
            m->files = count_files(h2, "", m);
        } else if (!strcasecmp(e->d_name, "exefs") || !strcasecmp(e->d_name, "exefs_patches")) {  // (code_patches.c)
            if (count_files(h2, "", NULL)) add(v, n, cap, MODS_DIR, r2)->code = true;  // (merged into its romfs/ mod below)
        } else if (depth < 6) {
            scan(r2, depth + 1, v, n, cap);
        }
    }
    closedir(d);
}

// the folder both a mod's romfs/ and exefs/ are in: "Luigi/romfs" -> "Luigi"
static bool same_parent(const char *a, const char *b) {
    const char *sa = strrchr(a, '/'), *sb = strrchr(b, '/');
    size_t la = sa ? (size_t)(sa - a) : 0, lb = sb ? (size_t)(sb - b) : 0;
    return la == lb && !strncasecmp(a, b, la);
}

static int mod_cmp(const void *a, const void *b) {
    const ModInfo *x = a, *y = b;
    int c = strcasecmp(x->name, y->name);
    return c ? c : strcasecmp(x->id, y->id);
}

// One code mod at a time: the ones that would run are the ACTIVE ones that are on (its state alone: scan_once's rule,
// mods_codemod_scan) - and with more than one, none does, and the log says which (and why).
static void single_mod_rule(ModInfo *v, int n) {
    int on = 0;
    for (int i = 0; i < n; i++) on += v[i].code_state == MOD_CODE_ACTIVE && v[i].on;
    if (on <= 1) return;
    for (int i = 0; i < n; i++)
        if (v[i].code_state == MOD_CODE_ACTIVE) v[i].code_blocked = true;
    LOG("[mods] %d code mods are on and only one can run: none of them will", on);
    for (int i = 0; i < n; i++)
        if (v[i].code_state == MOD_CODE_ACTIVE && v[i].on) LOG(", %s", v[i].name);
    LOG("\n");
}

static void scan_once(void) {
    pthread_mutex_lock(&g_lock);
    if (!g_scanned) {
        g_scanned = true;
        settings_load();  // (which mods are switched off; loads only once)
        ModInfo *v = NULL;
        int n = 0, cap = 0;
        scan("", 0, &v, &n, &cap);
        // a mod with both: one entry (its romfs/), marked as having code patches too
        for (int i = 0; i < n; i++) {
            if (v[i].romfs || !v[i].code) continue;  // (an exefs/ entry)
            for (int j = 0; j < n; j++) {
                if (!v[j].romfs || !same_parent(v[i].id, v[j].id)) continue;
                v[j].code = true;
                memmove(v + i, v + i + 1, sizeof *v * (n - i - 1));
                n--, i--;
                break;
            }
        }
        // one code mod at a time: two on, and neither runs (the menu says why, code_blocked). Each subsdk4 is hashed once
        // here (code_state), and mods_codemod_scan reads that hash: no second read of the file.
        for (int i = 0; i < n; i++) if (v[i].code) code_state(&v[i], codemod_known);
        // The app's own copy (Settings > Online's download): a switched-on code mod of its own while Online multiplayer
        // is on - unless the player's own copy in mods/ is on and runs, which wins (never two code mods). Off: it isn't
        // in the list at all, so the scan is exactly the vanilla one. (settings_online: this run's, read once.)
        bool downloaded = false;
        if (settings_online()) {
            ModInfo dl;
            if (mods_download_info(&dl)) {
                int own = 0;
                for (int i = 0; i < n; i++) own += v[i].on && v[i].code_state == MOD_CODE_ACTIVE;
                if (!own) {
                    if (n == cap) { cap = cap ? cap * 2 : 16; v = realloc(v, sizeof *v * cap); }
                    v[n++] = dl;
                    downloaded = true;
                }
            }
        }
        single_mod_rule(v, n);
        if (n > 1) qsort(v, n, sizeof *v, mod_cmp);
        // (the downloaded copy last: the player's own mods' files win over its, and mods_count - the menu's list - stops
        // before it, as it isn't a mod the player put in mods/)
        if (downloaded)
            for (int i = 0; i < n; i++)
                if (v[i].managed) {
                    ModInfo m = v[i];
                    memmove(v + i, v + i + 1, sizeof *v * (size_t)(n - i - 1));
                    v[n - 1] = m;
                    break;
                }
        g_mods = v, g_nmods = n, g_managed = downloaded;
        for (int i = 0; i < n; i++) {
            int pf = 0, mine;
            if (v[i].code && !v[i].managed) code_patches_count(v[i].id, &pf, &mine);  // (the download holds no patches)
            static char patches[96];
            snprintf(patches, sizeof patches, " (%d IPS / pchtxt patch file%s)", pf, pf == 1 ? "" : "s");
            const char *state = "";
            if (!v[i].romfs) state = pf ? patches : " - code patches only, can't be used";
            else if (v[i].code_state == MOD_CODE_NEEDS_GAME) {
                static char why[96];  // (one line at a time: LOG below prints it before the next mod's)
                snprintf(why, sizeof why, " (its code mod is for game %s, and these game files aren't)", v[i].code_game);
                state = why;
            }
            else if (v[i].code_state == MOD_CODE_NEEDS_OS) {
                // (the same words on Windows and macOS: both map a module's pages twice only where the alias has the same
                // offset in its page(s) as its source)
                static char why_os[160];
                snprintf(why_os, sizeof why_os, " (its code mod can't run on %s: this build of it maps memory in a way only "
                          "Linux supports - use the recomp fork's build)",
                          mods_code_os() == CODEMOD_OS_WINDOWS ? "Windows" : "macOS");
                state = why_os;
            }
            else if (v[i].code_state == MOD_CODE_NEEDS_ONLINE)
                state = " (its code mod needs Online multiplayer (SMOO-Plus) on - Settings > Online)";
            else if (v[i].code_state == MOD_CODE_UNKNOWN) state = " (its code mod isn't one this version knows: can't be used)";
            else if (v[i].code_state == MOD_CODE_OTHER) state = " (its code mod isn't a subsdk4: can't be used)";
            else if (v[i].code_blocked) state = " (another code mod is on: only one can run)";
            else if (v[i].code_state == MOD_CODE_ACTIVE) state = v[i].on ? " (its code mod runs)" : " (its code mod is off)";
            else if (v[i].code) state = pf ? patches : " (its code patches can't be used)";
            char where[1300];
            LOG("[mods] %s (%s): %s, %d files%s%s%s\n", v[i].name, mod_where(&v[i], where, sizeof where),
                v[i].on ? "on" : "off", v[i].files, v[i].code_name[0] ? ", code mod " : "", v[i].code_name, state);
        }
    }
    pthread_mutex_unlock(&g_lock);
}

// The one code mod that runs at this start (runtime/codemod.h): its folder, the file, its hash and its name. The ones
// that count are the code mods that run or would (ACTIVE, NEEDS_GAME, NEEDS_OS, NEEDS_ONLINE; on) - scan_once has marked
// all of them code_blocked when more than one is on, and then none runs. The file was hashed once (scan_once: pick->sha256).
bool mods_codemod_scan(CodeModState *state) {
    scan_once();
    memset(state, 0, sizeof *state);
    const ModInfo *pick = NULL;
    int on = 0;
    for (int i = 0; i < g_nmods; i++) {
        if (!g_mods[i].on || g_mods[i].code_blocked) continue;
        if (g_mods[i].code_state == MOD_CODE_ACTIVE) on++;
        else if (g_mods[i].code_state == MOD_CODE_NEEDS_GAME) {
            on++;
            LOG("[mods] %s is on, and its code mod is for game %s (these game files aren't): the game code stays the "
                "vanilla library's\n", g_mods[i].name, g_mods[i].code_game);
        }
        else if (g_mods[i].code_state == MOD_CODE_NEEDS_OS) {
            on++;
            LOG("[mods] %s is on, and its code mod can't run on %s (its memory mapping needs Linux; the recomp fork's "
                "build of the same release can): the game code stays the vanilla library's\n", g_mods[i].name,
                mods_code_os() == CODEMOD_OS_WINDOWS ? "Windows" : "macOS");
        }
        else if (g_mods[i].code_state == MOD_CODE_NEEDS_ONLINE) {
            on++;
            LOG("[mods] %s is on, and its code mod needs Online multiplayer (SMOO-Plus) on (Settings > Online): the game "
                "code stays the vanilla library's\n", g_mods[i].name);
        }
    }
    if (on > 1) {  // (not with the other one on: one at a time, and only one runs; single_mod_rule says which)
        LOG("[mods] %d code mods are on and only one can run: none of them will\n", on);
        return false;
    }
    for (int i = 0; i < g_nmods && !pick; i++)
        if (g_mods[i].on && !g_mods[i].code_blocked && g_mods[i].code_state == MOD_CODE_ACTIVE) pick = &g_mods[i];
    if (on != 1 || !pick) return false;
    char path[1600];
    if (!code_file(pick->root, pick->id, "subsdk4", path, sizeof path)) return false;
    memcpy(state->sha256, pick->code_sha256, sizeof state->sha256);
    const CodeMod *cm = codemod_known(state->sha256);
    if (!cm) return false;
    state->mod = cm;
    state->downloaded = pick->managed;
    snprintf(state->path, sizeof state->path, "%s", path);
    for (int i = 0; i < 8; i++) snprintf(state->sha + 2 * i, 3, "%02x", state->sha256[i]);
    char where[1300];
    LOG("[mods] code mod %s: %s, %s (%s)\n", cm->name, mod_where(pick, where, sizeof where), path, state->sha);
    return true;
}

int mods_count(void) {
    scan_once();
    return g_nmods - (g_managed ? 1 : 0);  // (the downloaded copy is last and not one of the player's mods)
}

const ModInfo *mods_get(int i) {
    return i >= 0 && i < mods_count() ? &g_mods[i] : NULL;
}

const ModInfo *mods_own_code_mod(void) {
    scan_once();
    for (int i = 0; i < g_nmods; i++)
        if (!g_mods[i].managed && g_mods[i].on && g_mods[i].code_state == MOD_CODE_ACTIVE) return &g_mods[i];
    return NULL;
}

void mods_set_on(int i, bool on) {
    if (i < 0 || i >= mods_count() || g_mods[i].on == on) return;
    g_mods[i].on = on;
    g_changed = true;
    settings_set_mod_off(g_mods[i].id, !on);
    settings_save();
}

bool mods_changed(void) { return g_changed; }

int mods_applied(void) {
    int n = 0;
    for (int i = 0; i < g_nmods; i++) n += g_mods[i].applied;  // (no lock: also called from the crash notice)
    return n;
}

bool mods_dir_url(char *out, size_t cap) {
    mkdir(MODS_DIR, 0755);
    char cwd[1024];
    if (!getcwd(cwd, sizeof cwd)) return false;
    // file:///C:/Games/Power%20Moon%20Recomp/mods (Windows) or file:///home/me/.local/share/power-moon-recomp/mods
    size_t k = (size_t)snprintf(out, cap, "file://%s", cwd[0] == '/' ? "" : "/");
    for (const char *p = cwd; *p && k + 4 < cap; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\\') out[k++] = '/';
        else if (c <= ' ' || c == '%' || c == '#' || c == '?' || c >= 0x80) k += (size_t)snprintf(out + k, cap - k, "%%%02X", c);
        else out[k++] = (char)c;
    }
    out[k] = 0;
    return strlcat(out, "/" MODS_DIR, cap) < cap;
}

// ---- the files of the switched-on mods, for fs.c

static void walk(int mod, const char *root, const char *rel, ModFile **v, int *n, int *cap) {
    char dirp[1800];
    snprintf(dirp, sizeof dirp, "%s%s%s", root, rel[0] ? "/" : "", rel);
    DIR *d = opendir(dirp);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        char r2[1024], h2[1800];
        snprintf(r2, sizeof r2, "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        snprintf(h2, sizeof h2, "%s/%s", root, r2);
        struct stat sb;
        if (stat(h2, &sb)) continue;
        if (S_ISDIR(sb.st_mode)) { walk(mod, root, r2, v, n, cap); continue; }
        if (*n == *cap) { *cap = *cap ? *cap * 2 : 256; *v = realloc(*v, sizeof **v * *cap); }
        (*v)[(*n)++] = (ModFile){strdup(r2), strdup(h2), (uint64_t)sb.st_size, mod, false};
    }
    closedir(d);
}

// (case-insensitive: a mod made on Windows may spell a folder differently from the game)
static int file_cmp(const void *a, const void *b) {
    const ModFile *x = a, *y = b;
    int c = strcasecmp(x->rel, y->rel);
    return c ? c : x->mod - y->mod;
}

int mods_files(ModFile **out) {
    scan_once();
    ModFile *v = NULL;
    int n = 0, cap = 0;
    for (int i = 0; i < g_nmods; i++) {
        ModInfo *m = &g_mods[i];
        m->replaced = m->added = m->shadowed = m->skipped = 0;
        m->applied = m->on && m->romfs;
        if (!m->applied) continue;
        char root[1400];
        snprintf(root, sizeof root, "%s/%s", m->root, m->id);
        walk(i, root, "", &v, &n, &cap);
    }
    if (n > 1) qsort(v, n, sizeof *v, file_cmp);
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (k && !strcasecmp(v[k - 1].rel, v[i].rel)) {  // also in a mod before it in the list: that one's is used
            g_mods[v[i].mod].shadowed++;
            free(v[i].rel), free(v[i].host);
            continue;
        }
        v[k++] = v[i];
    }
    for (int i = 0; i < g_nmods; i++)
        if (g_mods[i].shadowed)
            LOG("[mods] %s: %d of its files are also in a mod before it in the list (those are used)\n", g_mods[i].name,
                g_mods[i].shadowed);
    *out = v;
    return k;
}

ModFile *mods_find(ModFile *v, int n, const char *rel) {
    ModFile key = {.rel = (char *)rel, .mod = -1};  // (mod -1: before any entry of that path)
    int lo = 0, hi = n;
    while (lo < hi) {  // the first entry not before the key
        int mid = (lo + hi) / 2;
        if (file_cmp(&v[mid], &key) < 0) lo = mid + 1;
        else hi = mid;
    }
    return lo < n && !strcasecmp(v[lo].rel, rel) ? &v[lo] : NULL;
}

void mods_tally(int mod, int what) {
    if (mod < 0 || mod >= g_nmods) return;
    ModInfo *m = &g_mods[mod];
    if (what == MOD_REPLACED) m->replaced++;
    else if (what == MOD_ADDED) m->added++;
    else m->skipped++;
}

void mods_files_free(ModFile *v, int n) {
    for (int i = 0; i < n; i++) free(v[i].rel), free(v[i].host);
    free(v);
}
