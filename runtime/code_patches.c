// Code mods: IPS / IPS32 / pchtxt patches applied to a copy of main (runtime/code_patches.h).
//
// Where they are found, in each switched-on mod: its exefs/ folder (the emulators' layout: mods/<Mod>/exefs/<build
// id>.ips or <name>.pchtxt) and Atmosphere's exefs_patches/<patch>/ folders, with their subfolders. A patch is for one
// version of the game: an IPS file is named after main's build id (all 64 hex digits, or the first 16 or more), a
// pchtxt says it in its @nsobid- line. Others are left out (a mod with patches for 1.0.0 and 1.4.1 works on both).
//
// The formats: IPS ("PATCH", 3-byte offsets, "EOF") and IPS32 ("IPS32", 4-byte offsets, "EEOF"), big-endian records
// of offset, size and bytes (size 0: a run of one byte); the offsets count from the start of the NSO file as
// Atmosphere loads it, so 0x100 (its header) before main's first byte in memory. pchtxt: lines of "<offset> <hex
// bytes>" (or a "quoted string"), in blocks after @enabled (applied) or @disabled (not), up to @stop; "@flag
// offset_shift <n>" is added to the offsets that follow, which then count as IPS offsets do. // and # start comments.
//
// The copy, exefs/main.patched: main's three segments uncompressed (the generator, tools/nso.py, and the loader read
// those as well as compressed ones), main's header otherwise as it was - its build id too, so the game is still
// known by it. Its stamp (main.patched.id): the patches' hash and main's build id; made again when either changes.
// Patches into the game code can collide with this port's own changes to it (tools/odyssey_patches.py): a patch that
// rewrites a function the port hooks may not take effect. ODYSSEY_CODE_PATCHES=0: none applied (the id says none).
#include "code_patches.h"

#include <ctype.h>
#include <dirent.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#include "codemod.h"
#include "mods.h"
#include "rt.h"

#define MODS_DIR "mods"
#define MAX_FILES 256

typedef struct { char path[1100], name[256]; } PatchFile;

// Off: ODYSSEY_CODE_PATCHES=0, or a known code mod with its own program (runtime/codemod.h: SMOO-Plus' subsdk4) that
// runs at this start - it hooks the original main at fixed places (its manifest's sites), which patches could move or
// change; its library is built from the original main, and the patches wait until it is off. (codemod_peek would be
// cheaper, but it is Windows-only.) The app's own downloaded SMOO-Plus counts as one of these too: runtime/mods.c adds
// it to the scan (Settings > Online) while Online multiplayer is on, so codemod_scan answers with it.
static bool off_by_env(void) {
    const char *e = getenv("ODYSSEY_CODE_PATCHES");
    if (e && !atoi(e)) return true;
    static int subsdk = -1;
    if (subsdk < 0) {
        codemod_scan();  // (as gamelib.c decides on the code mod's library: codemod_state()->mod)
        subsdk = codemod_state()->mod != NULL;
        if (subsdk) LOG("[code mods] a code mod with its own program is on (Online multiplayer): IPS / pchtxt patches left out\n");
    }
    return subsdk;
}

// The menu's question: left out for a code mod, not because ODYSSEY_CODE_PATCHES=0
bool code_patches_held_back(void) {
    const char *e = getenv("ODYSSEY_CODE_PATCHES");
    if (e && !atoi(e)) return false;
    return off_by_env();
}

static bool is_dir(const char *p) {
    struct stat sb;
    return stat(p, &sb) == 0 && S_ISDIR(sb.st_mode);
}

static bool ends_with(const char *s, const char *tail) {
    size_t a = strlen(s), b = strlen(tail);
    return a >= b && !strcasecmp(s + a - b, tail);
}

// a mod's patch folder: "Luigi/exefs" itself, or the exefs/ (or exefs_patches/) beside its romfs/
static bool patch_dir(const char *mod_id, char *out, size_t cap) {
    const char *s = strrchr(mod_id, '/');
    const char *last = s ? s + 1 : mod_id;
    if (!strcasecmp(last, "exefs") || !strcasecmp(last, "exefs_patches")) {
        snprintf(out, cap, MODS_DIR "/%s", mod_id);
        return is_dir(out);
    }
    char parent[1100];
    snprintf(parent, sizeof parent, MODS_DIR "%s%.*s", s ? "/" : "", s ? (int)(s - mod_id) : 0, mod_id);
    DIR *d = opendir(parent);
    if (!d) return false;
    struct dirent *e;
    bool found = false;
    while (!found && (e = readdir(d))) {
        if (strcasecmp(e->d_name, "exefs") && strcasecmp(e->d_name, "exefs_patches")) continue;
        snprintf(out, cap, "%s/%s", parent, e->d_name);
        found = is_dir(out);
    }
    closedir(d);
    return found;
}

static void list_files(const char *dir, int depth, PatchFile *v, int *n) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && *n < MAX_FILES) {
        if (e->d_name[0] == '.') continue;
        char p[1100];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        if (is_dir(p)) {
            if (depth < 3) list_files(p, depth + 1, v, n);
        } else if (ends_with(e->d_name, ".ips") || ends_with(e->d_name, ".pchtxt")) {
            snprintf(v[*n].path, sizeof v[*n].path, "%s", p);
            snprintf(v[*n].name, sizeof v[*n].name, "%s", e->d_name);
            (*n)++;
        }
    }
    closedir(d);
}

static int file_cmp(const void *a, const void *b) { return strcmp(((const PatchFile *)a)->path, ((const PatchFile *)b)->path); }

// a mod's patch files, in a fixed order (the hash and the order they're applied in)
static int mod_files(const char *mod_id, PatchFile *v) {
    char dir[1100];
    int n = 0;
    if (patch_dir(mod_id, dir, sizeof dir)) list_files(dir, 0, v, &n);
    if (n > 1) qsort(v, (size_t)n, sizeof *v, file_cmp);
    return n;
}

static uint8_t *read_all(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = n >= 0 ? malloc((size_t)n + 1) : NULL;
    if (b && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); b = NULL; }
    fclose(f);
    if (b) b[n] = 0, *len = (size_t)n;
    return b;
}

static void fnv(uint64_t *h, const void *p, size_t n) {
    for (size_t i = 0; i < n; i++) *h = (*h ^ ((const uint8_t *)p)[i]) * 1099511628211ull;
}

const char *code_patches_id(void) {
    static char id[24];
    static bool done;
    if (done) return id;
    done = true;
    if (off_by_env()) return id;
    uint64_t h = 1469598103934665603ull;
    int used = 0;
    static PatchFile files[MAX_FILES];
    for (int i = 0; i < mods_count(); i++) {
        const ModInfo *m = mods_get(i);
        if (!m->on || !m->code) continue;
        int n = mod_files(m->id, files);
        for (int k = 0; k < n; k++) {
            size_t len = 0;
            uint8_t *b = read_all(files[k].path, &len);
            if (!b) continue;
            fnv(&h, files[k].name, strlen(files[k].name) + 1);
            fnv(&h, b, len);
            free(b);
            used++;
        }
    }
    if (used) snprintf(id, sizeof id, "-p%012llx", (unsigned long long)(h & 0xFFFFFFFFFFFFull));
    return id;
}

// ---- reading the patches

typedef struct { uint8_t *img; size_t size; int bytes, records, outside; } Target;

static void put(Target *t, uint64_t ips_off, const uint8_t *src, size_t n, int rle) {
    t->records++;
    if (ips_off < 0x100 || ips_off - 0x100 + n > t->size) { t->outside++; return; }
    uint8_t *d = t->img + (ips_off - 0x100);
    if (rle >= 0) memset(d, rle, n);
    else memcpy(d, src, n);
    t->bytes += (int)n;
}

static bool apply_ips(Target *t, const uint8_t *b, size_t len) {
    bool ips32 = len >= 5 && !memcmp(b, "IPS32", 5);
    if (!ips32 && !(len >= 5 && !memcmp(b, "PATCH", 5))) return false;
    size_t p = 5, ob = ips32 ? 4 : 3;
    for (;;) {
        if (p + ob > len) return false;
        if (ips32 ? !memcmp(b + p, "EEOF", 4) : !memcmp(b + p, "EOF", 3)) return true;
        uint64_t off = 0;
        for (size_t i = 0; i < ob; i++) off = off << 8 | b[p + i];
        p += ob;
        if (p + 2 > len) return false;
        size_t n = (size_t)b[p] << 8 | b[p + 1];
        p += 2;
        if (!n) {  // a run of one byte
            if (p + 3 > len) return false;
            n = (size_t)b[p] << 8 | b[p + 1];
            put(t, off, NULL, n, b[p + 2]);
            p += 3;
        } else {
            if (p + n > len) return false;
            put(t, off, b + p, n, -1);
            p += n;
        }
    }
}

static int hexval(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }

// the build id a pchtxt is for (its @nsobid- line), lower-case hex; "" if none
static void pchtxt_bid(const char *s, char *out, size_t cap) {
    out[0] = 0;
    const char *p = strstr(s, "@nsobid-");
    if (!p) return;
    p += 8;
    size_t k = 0;
    while (k + 1 < cap && hexval((unsigned char)*p) >= 0) out[k++] = (char)tolower((unsigned char)*p++);
    out[k] = 0;
}

static bool apply_pchtxt(Target *t, char *s) {
    bool on = false;  // (lines before the first @enabled: not applied)
    int64_t shift = 0;
    for (char *line = strtok(s, "\r\n"); line; line = strtok(NULL, "\r\n")) {
        while (*line == ' ' || *line == '\t') line++;
        if (!*line || line[0] == '#' || (line[0] == '/' && line[1] == '/')) continue;
        if (line[0] == '@') {
            if (!strncasecmp(line, "@enabled", 8)) on = true;
            else if (!strncasecmp(line, "@disabled", 9)) on = false;
            else if (!strncasecmp(line, "@stop", 5)) break;
            else if (!strncasecmp(line, "@flag offset_shift", 18)) shift = strtoll(line + 18, NULL, 0);
            continue;
        }
        if (!on) continue;
        char *end;
        uint64_t off = strtoull(line, &end, 16);
        if (end == line) continue;
        while (*end == ' ' || *end == '\t') end++;
        uint8_t buf[4096];
        size_t n = 0;
        if (*end == '"') {  // a string, with \n \t \\ \" and \0
            for (char *c = end + 1; *c && *c != '"' && n < sizeof buf; c++) {
                if (*c == '\\' && c[1]) {
                    c++;
                    buf[n++] = *c == 'n' ? '\n' : *c == 't' ? '\t' : *c == '0' ? 0 : (uint8_t)*c;
                } else buf[n++] = (uint8_t)*c;
            }
        } else {
            for (char *c = end; *c && n < sizeof buf;) {
                if (*c == ' ' || *c == '\t') { c++; continue; }
                if ((c[0] == '/' && c[1] == '/') || *c == '#') break;
                int hi = hexval((unsigned char)c[0]), lo = hexval((unsigned char)c[1]);
                if (hi < 0 || lo < 0) break;
                buf[n++] = (uint8_t)(hi << 4 | lo);
                c += 2;
            }
        }
        if (n) put(t, off + (uint64_t)shift, buf, n, -1);
    }
    return true;
}

// is a patch for main with this build id (64 hex digits)? IPS: its name; pchtxt: its @nsobid- line, else its name
static bool for_main(const PatchFile *f, const char *text, const char *bid) {
    char want[80] = "";
    if (text) pchtxt_bid(text, want, sizeof want);
    if (!want[0]) {
        size_t k = 0;
        for (const char *c = f->name; hexval((unsigned char)*c) >= 0 && k + 1 < sizeof want; c++) want[k++] = (char)tolower((unsigned char)*c);
        want[k] = 0;
        if (f->name[k] != '.') return false;  // (not named after a build id)
    }
    size_t n = strlen(want);
    while (n > 16 && want[n - 1] == '0' && bid[n - 1] == '0') n--;  // (trailing zeros: the build id is shorter)
    return n >= 16 && !strncmp(want, bid, n);
}

static void bid_hex(const uint8_t *raw, char out[65]) {
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", raw[0x40 + i]);
}

// the build id of the main last loaded (for the menu's counts): "" before
static char g_bid[65];
typedef struct { char id[512]; int applied; } Applied;
static Applied g_applied[64];
static int g_napplied;

void code_patches_count(const char *mod_id, int *files, int *for_this_game) {
    static PatchFile v[MAX_FILES];
    int n = mod_files(mod_id, v), mine = 0;
    for (int k = 0; k < n && g_bid[0]; k++) {
        char *text = NULL;
        size_t len;
        if (ends_with(v[k].name, ".pchtxt")) text = (char *)read_all(v[k].path, &len);
        mine += for_main(&v[k], text, g_bid);
        free(text);
    }
    *files = n;
    *for_this_game = g_bid[0] ? mine : -1;
}

int code_patches_applied(const char *mod_id) {
    for (int i = 0; i < g_napplied; i++)
        if (!strcmp(g_applied[i].id, mod_id)) return g_applied[i].applied;
    return 0;
}

static bool write_nso(const char *path, const uint8_t *raw, const uint8_t *img, const uint32_t seg[3][3]) {
    char tmp[1200];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return false;
    uint8_t h[0x100];
    memcpy(h, raw, sizeof h);
    uint32_t flags = 0, off = 0x100;  // (uncompressed, no hash check)
    memcpy(h + 0xC, &flags, 4);
    for (int i = 0; i < 3; i++) {
        memcpy(h + 0x10 + i * 0x10, &off, 4);           // file offset
        memcpy(h + 0x60 + i * 4, &seg[i][2], 4);        // its size in the file: as in memory
        off += seg[i][2];
    }
    bool ok = fwrite(h, 1, sizeof h, f) == sizeof h;
    for (int i = 0; i < 3 && ok; i++) ok = fwrite(img + seg[i][1], 1, seg[i][2], f) == seg[i][2];
    if (fclose(f)) ok = false;
    remove(path);
    if (ok && rename(tmp, path)) ok = false;
    if (!ok) remove(tmp);
    return ok;
}

extern size_t rt_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen);

const char *code_patches_main(const char *main_path) {
    static char out[1100];
    snprintf(out, sizeof out, "%s", main_path);
    size_t len = 0;
    uint8_t *raw = read_all(main_path, &len);
    if (!raw || len < 0x100 || memcmp(raw, "NSO0", 4)) { free(raw); return out; }  // (the loader says what's wrong)
    bid_hex(raw, g_bid);
    g_napplied = 0;
    const char *id = code_patches_id();
    if (!id[0]) { free(raw); return out; }
    char patched[1100], stamp_path[1100], stamp[160];
    snprintf(patched, sizeof patched, "%s.patched", main_path);
    snprintf(stamp_path, sizeof stamp_path, "%s.patched.id", main_path);
    snprintf(stamp, sizeof stamp, "%s %s", id, g_bid);

    uint32_t flags, seg[3][3];
    memcpy(&flags, raw + 0xC, 4);
    for (int i = 0; i < 3; i++) memcpy(seg[i], raw + 0x10 + i * 0x10, 12);
    size_t size = (size_t)seg[2][1] + seg[2][2];
    uint8_t *img = calloc(1, size);
    bool ok = img != NULL;
    for (int i = 0; i < 3 && ok; i++) {
        uint32_t csize;
        memcpy(&csize, raw + 0x60 + i * 4, 4);
        if ((size_t)seg[i][0] + ((flags >> i) & 1 ? csize : seg[i][2]) > len || (size_t)seg[i][1] + seg[i][2] > size) ok = false;
        else if ((flags >> i) & 1) ok = rt_lz4_decompress(raw + seg[i][0], csize, img + seg[i][1], seg[i][2]) == seg[i][2];
        else memcpy(img + seg[i][1], raw + seg[i][0], seg[i][2]);
    }
    if (!ok) { LOG("[code mods] main couldn't be read: no patches\n"); free(img); free(raw); return NULL; }

    static PatchFile files[MAX_FILES];
    int total = 0;
    for (int i = 0; i < mods_count(); i++) {
        const ModInfo *m = mods_get(i);
        if (!m->on || !m->code) continue;
        int n = mod_files(m->id, files), applied = 0;
        for (int k = 0; k < n; k++) {
            size_t flen = 0;
            uint8_t *b = read_all(files[k].path, &flen);
            if (!b) continue;
            bool txt = ends_with(files[k].name, ".pchtxt");
            if (!for_main(&files[k], txt ? (const char *)b : NULL, g_bid)) {
                LOG("[code mods] %s: %s is for another version of the game - left out\n", m->name, files[k].name);
                free(b);
                continue;
            }
            Target t = {img, size, 0, 0, 0};
            bool good = txt ? apply_pchtxt(&t, (char *)b) : apply_ips(&t, b, flen);
            LOG("[code mods] %s: %s %s - %d bytes in %d places%s\n", m->name, files[k].name, good ? "applied" : "damaged, applied up to the damage",
                t.bytes, t.records - t.outside, t.outside ? ", some outside main (left out)" : "");
            applied += t.bytes > 0;
            free(b);
        }
        if (g_napplied < 64) {
            snprintf(g_applied[g_napplied].id, sizeof g_applied[g_napplied].id, "%s", m->id);
            g_applied[g_napplied++].applied = applied;
        }
        total += applied;
    }
    if (!total) { free(img); free(raw); return out; }

    char have[160] = "";
    FILE *sf = fopen(stamp_path, "rb");
    if (sf) {
        if (!fgets(have, sizeof have, sf)) have[0] = 0;
        fclose(sf);
        have[strcspn(have, "\r\n")] = 0;
    }
    struct stat sb;
    if (strcmp(have, stamp) || stat(patched, &sb)) {
        remove(stamp_path);
        if (!write_nso(patched, raw, img, seg) || !(sf = fopen(stamp_path, "wb")) || fprintf(sf, "%s\n", stamp) < 0) {
            if (sf) fclose(sf);
            LOG("[code mods] the patched main couldn't be saved (%s)\n", patched);
            free(img);
            free(raw);
            return NULL;
        }
        fclose(sf);
        LOG("[code mods] patched main saved: %s\n", patched);
    }
    free(img);
    free(raw);
    snprintf(out, sizeof out, "%s", patched);
    return out;
}
