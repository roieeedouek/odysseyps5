// GLSL -> SPIR-V (shaderc), descriptor layouts from the SPIR-V itself, translated NVN programs, built-in shaders.
//
// PS5 (__PROSPERO__): the console has no shaderc, so nothing is compiled there. Every module comes from
// cache/shaders.pack, built offline on a PC (ps5/offline_shader_packer.c, ps5/build_shader_pack.py) with the same key,
// post-processing (spv_post.h) and record format as below; the pack is only ever READ on the console (no writes to its
// disk while playing). A shader the pack lacks is logged (key, stage, the GLSL's first 200 characters), its GLSL put in
// cache/missed_shaders/ for the next pack build, and vk_glsl_to_spirv returns NULL - the draw is skipped, never a crash.
#if defined(__PROSPERO__) && !defined(ODYSSEY_SHADERC)
#define SHADER_PACK_READONLY 1
#endif
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#ifndef _WIN32
#include <unistd.h>
#endif
#include <pthread.h>
#ifndef SHADER_PACK_READONLY
#include <shaderc/shaderc.h>
#endif
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "shaders.h"
#include "spv_post.h"
#include "builtin_glsl.h"

#ifdef SHADER_PACK_READONLY
static void pack_report(void);  // (below)
void vk_shaders_init(void) { pack_report(); }  // (no compiler on the console: the pack is what there is)
#else
void vk_shaders_init(void) {  // (compilers are per thread: check shaderc works at all)
    shaderc_compiler_t c = shaderc_compiler_initialize();
    if (!c) FATAL("shaderc_compiler_initialize failed\n");
    shaderc_compiler_release(c);
}

static shaderc_shader_kind kind_of(int stage) {
    return stage == STAGE_VERTEX ? shaderc_vertex_shader : stage == STAGE_FRAGMENT ? shaderc_fragment_shader : shaderc_compute_shader;
}
#endif

// SPIR-V disk cache: one file, cache/shaders.pack, so a known shader costs a read instead of a GLSL compile (the
// driver's pipeline cache only covers the step after this one). The design is Odyssey Recomp's (0.2.6,
// github.com/rwwo8/OdysseyRecomp, MIT): records {"SPK1", words, key, packed size, check} each followed by the module
// packed with zstd, appended with one write, so the preparation's processes and the game add to it at the same time; an
// index in memory (key -> where) built by reading the record headers once, and again from where it stopped when a key
// isn't in it (another process may have added it). A record that doesn't check out (a crash mid-write) ends the file's
// usable part. zstd level 9: 4.3x on our modules (level 3: 3.9x, 19: 5.5x but 18 ms a module; decoding ~0.3 ms at
// any level). Windows opens it with append-only access (the C runtime's O_APPEND seeks then writes: two processes
// could overwrite each other). Before: one file per module in cache/spirv (17,000+ files, 919 MB after a few tours) -
// still read when a key isn't in the pack, and moved into it in the background at the game's start
// (vk_shader_cache_migrate), so a player's cache stays valid.
// The key: the stage + GLSL source's hash.
uint64_t vk_spirv_source_key(const char *src, int stage) { return spv_source_key(src, stage); }

#include <zstd.h>
#include <SDL3/SDL_thread.h>
#include <SDL3/SDL_timer.h>
#ifdef _WIN32
#include <windows.h>
#endif
#define PACK_PATH "cache/shaders.pack"
#define PACK_LEVEL 3
typedef struct { uint64_t key, off; uint32_t packed, words; } PackEnt;
// Sidecar index cache/shaders.pack.idx (ps5/build_shader_pack.py writes it): header + `count` PackEnt, so the start-up scan is one
// read instead of one seek+read per record (3.7 s for 27,683 records on the PS5's UFS). Only valid for a pack of exactly pack_size.
#define PACK_IDX_MAGIC 0x494B5053u  /* "SPKI" */
typedef struct { uint32_t magic; uint32_t count; uint64_t pack_size; } PackIdxHdr;
static pthread_mutex_t pk_lock = PTHREAD_MUTEX_INITIALIZER;
static PackEnt *pk_tab;      // (open addressing, key | 1)
static uint32_t pk_cap, pk_n;
static uint64_t pk_scanned;  // (bytes of the file read into the index)
#ifdef _WIN32
static HANDLE pk_out = INVALID_HANDLE_VALUE;
#else
static int pk_out = -1;
#endif

// Small reusable pools for ZSTD contexts and read FILE handles so parallel prewarm / shader prep
// never allocate/free 60,000+ ZSTD contexts or open/close shaders.pack on every shader lookup.
#define PK_POOL_MAX 16
static pthread_mutex_t pk_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static ZSTD_CCtx *pk_cctx_pool[PK_POOL_MAX];
static int pk_cctx_n;
static ZSTD_DCtx *pk_dctx_pool[PK_POOL_MAX];
static int pk_dctx_n;
static FILE *pk_in_pool[PK_POOL_MAX];
static int pk_in_n;

static ZSTD_CCtx *pk_cctx_get(void) {
    pthread_mutex_lock(&pk_pool_lock);
    ZSTD_CCtx *c = pk_cctx_n > 0 ? pk_cctx_pool[--pk_cctx_n] : NULL;
    pthread_mutex_unlock(&pk_pool_lock);
    return c ? c : ZSTD_createCCtx();
}
static void pk_cctx_put(ZSTD_CCtx *c) {
    if (!c) return;
    pthread_mutex_lock(&pk_pool_lock);
    if (pk_cctx_n < PK_POOL_MAX) { pk_cctx_pool[pk_cctx_n++] = c; c = NULL; }
    pthread_mutex_unlock(&pk_pool_lock);
    if (c) ZSTD_freeCCtx(c);
}
static ZSTD_DCtx *pk_dctx_get(void) {
    pthread_mutex_lock(&pk_pool_lock);
    ZSTD_DCtx *d = pk_dctx_n > 0 ? pk_dctx_pool[--pk_dctx_n] : NULL;
    pthread_mutex_unlock(&pk_pool_lock);
    return d ? d : ZSTD_createDCtx();
}
static void pk_dctx_put(ZSTD_DCtx *d) {
    if (!d) return;
    pthread_mutex_lock(&pk_pool_lock);
    if (pk_dctx_n < PK_POOL_MAX) { pk_dctx_pool[pk_dctx_n++] = d; d = NULL; }
    pthread_mutex_unlock(&pk_pool_lock);
    if (d) ZSTD_freeDCtx(d);
}
static FILE *pk_in_get(void) {
    pthread_mutex_lock(&pk_pool_lock);
    FILE *f = pk_in_n > 0 ? pk_in_pool[--pk_in_n] : NULL;
    pthread_mutex_unlock(&pk_pool_lock);
    return f ? f : fopen(PACK_PATH, "rb");
}
static void pk_in_put(FILE *f) {
    if (!f) return;
    pthread_mutex_lock(&pk_pool_lock);
    if (pk_in_n < PK_POOL_MAX) { pk_in_pool[pk_in_n++] = f; f = NULL; }
    pthread_mutex_unlock(&pk_pool_lock);
    if (f) fclose(f);
}


static void pk_put(uint64_t key, uint64_t off, uint32_t packed, uint32_t words) {  // (pk_lock)
    if ((pk_n + 1) * 2 > pk_cap) {
        uint32_t nc = pk_cap ? pk_cap * 2 : 1 << 15;
        PackEnt *t = calloc(nc, sizeof *t);
        if (!t) return;
        for (uint32_t i = 0; i < pk_cap; i++)
            if (pk_tab[i].key) {
                uint32_t j = (uint32_t)(pk_tab[i].key * 0x9E3779B97F4A7C15ull >> 40) & (nc - 1);
                while (t[j].key) j = (j + 1) & (nc - 1);
                t[j] = pk_tab[i];
            }
        free(pk_tab);
        pk_tab = t, pk_cap = nc;
    }
    key |= 1;
    uint32_t j = (uint32_t)(key * 0x9E3779B97F4A7C15ull >> 40) & (pk_cap - 1);
    while (pk_tab[j].key && pk_tab[j].key != key) j = (j + 1) & (pk_cap - 1);
    if (!pk_tab[j].key) pk_n++;
    pk_tab[j] = (PackEnt){key, off, packed, words};
}

static PackEnt *pk_find(uint64_t key) {  // (pk_lock)
    if (!pk_cap) return NULL;
    key |= 1;
    uint32_t j = (uint32_t)(key * 0x9E3779B97F4A7C15ull >> 40) & (pk_cap - 1);
    while (pk_tab[j].key) { if (pk_tab[j].key == key) return &pk_tab[j]; j = (j + 1) & (pk_cap - 1); }
    return NULL;
}

// The whole index in one fread. False (nothing touched) when it is missing, stale (another pack size) or damaged.
static bool pk_load_idx(uint64_t size) {  // (pk_lock, empty table)
    if (pk_n || pk_cap) return false;
    FILE *f = fopen(PACK_PATH ".idx", "rb");
    if (!f) return false;
    PackIdxHdr h;
    PackEnt *e = NULL;
    bool ok = fread(&h, sizeof h, 1, f) == 1 && h.magic == PACK_IDX_MAGIC && h.pack_size == size && h.count > 0 && h.count < 4000000;
    if (ok) {
        e = malloc((size_t)h.count * sizeof *e);
        ok = e && fread(e, sizeof *e, h.count, f) == h.count;
    }
    fclose(f);
    for (uint32_t i = 0; ok && i < h.count; i++)
        ok = e[i].packed && e[i].words && e[i].off >= sizeof(PackRec) && e[i].off + e[i].packed <= size;
    PackEnt *t = NULL;
    uint32_t cap = 1 << 15;
    if (ok) {
        while (cap < h.count * 2) cap <<= 1;  // (pk_put grows at (n+1)*2 > cap: this never rehashes)
        t = calloc(cap, sizeof *t);
        ok = t != NULL;
    }
    if (!ok) { free(e); free(t); return false; }
    pk_tab = t, pk_cap = cap;
    for (uint32_t i = 0; i < h.count; i++) pk_put(e[i].key, e[i].off, e[i].packed, e[i].words);
    free(e);
    pk_scanned = size;
    return true;
}

static void pk_scan(void) {  // (pk_lock) records added since the last look (whole ones only: a write in progress waits)
#ifdef _WIN32
    struct _stat64 st;
    if (_stat64(PACK_PATH, &st) != 0 || (uint64_t)st.st_size <= pk_scanned) return;
    uint64_t size = (uint64_t)st.st_size;
#else
    struct stat st;
    if (stat(PACK_PATH, &st) != 0 || (uint64_t)st.st_size <= pk_scanned) return;
    uint64_t size = (uint64_t)st.st_size;
#endif
    if (pk_scanned == 0 && pk_load_idx(size)) return;
    FILE *f = fopen(PACK_PATH, "rb");
    if (!f) return;
    uint64_t off = pk_scanned;
    if (fseeko(f, (off_t)off, SEEK_SET) != 0) { fclose(f); return; }
    PackRec r;
    while (off + sizeof r <= size && fread(&r, sizeof r, 1, f) == 1 &&
           r.magic == 0x314B5053 /* SPK1 */ && r.packed && r.words && off + sizeof r + r.packed <= size) {
        pk_put(r.key, off + sizeof r, r.packed, r.words);
        off += sizeof r + r.packed;
        if (fseeko(f, (off_t)r.packed, SEEK_CUR) != 0) break;
    }
    pk_scanned = off;
    fclose(f);
}

static PackEnt pk_lookup(uint64_t h) {
    pthread_mutex_lock(&pk_lock);
#ifdef SHADER_PACK_READONLY
    static bool scanned;  // (the console only reads the pack: no other process adds to it, so one scan is all of it)
    if (!scanned) { scanned = true; pk_scan(); }
    PackEnt *e = pk_find(h);
#else
    PackEnt *e = pk_find(h);
    if (!e) { pk_scan(); e = pk_find(h); }
#endif
    PackEnt ent = e ? *e : (PackEnt){0};
    pthread_mutex_unlock(&pk_lock);
    return ent;
}


static uint32_t *pack_load(uint64_t h, size_t *nwords) {
    PackEnt ent = pk_lookup(h);
    if (!ent.key) return NULL;
    size_t raw_sz = sizeof(PackRec) + (size_t)ent.packed;
    uint8_t *raw = malloc(raw_sz);
    uint32_t *d = malloc((size_t)ent.words * 4);
    FILE *f = pk_in_get();
    bool ok = f && raw && d && fseeko(f, (off_t)(ent.off - sizeof(PackRec)), SEEK_SET) == 0 &&
              fread(raw, 1, raw_sz, f) == raw_sz;
    if (f) {
        if (ok) pk_in_put(f);
        else fclose(f);  // don't pool a broken/EOF handle
    }
    if (ok) {
        PackRec r;
        memcpy(&r, raw, sizeof r);
        const uint8_t *z = raw + sizeof(PackRec);
        ok = r.check == pk_check(z, ent.packed);
        if (ok) {
            ZSTD_DCtx *dc = pk_dctx_get();
            size_t got = dc ? ZSTD_decompressDCtx(dc, d, (size_t)ent.words * 4, z, ent.packed)
                            : ZSTD_decompress(d, (size_t)ent.words * 4, z, ent.packed);
            pk_dctx_put(dc);
            ok = !ZSTD_isError(got) && got == (size_t)ent.words * 4 && spirv_whole(d, ent.words);
        }
    }
    if (!ok) {
        static int n;
        if (n++ < 10) LOG("[shader] SPIR-V %016llx in %s is damaged: not used\n", (unsigned long long)h, PACK_PATH);
        // (a damaged record: others may be damaged in ways no check here sees - the next start sets the pack aside and
        // the shaders are prepared again: device.c vk_cache_crash_guard)
        static _Atomic bool marked;
#ifdef SHADER_PACK_READONLY
        marked = true;  // (no writes to the console's disk while playing: the pack is rebuilt offline)
#endif
        if (!atomic_exchange(&marked, true)) {
            FILE *m = fopen(PACK_PATH ".damaged", "w");
            if (m) { fputs("set aside at the next start\n", m); fclose(m); }
        }
    }
    free(raw);
    if (!ok) { free(d); return NULL; }
    *nwords = ent.words;
    return d;
}

static uint32_t *legacy_load(uint64_t h, size_t *nwords) {  // (cache/spirv: one file per module, before the pack)
    char path[64];
    snprintf(path, sizeof path, "cache/spirv/%016llx.spv", (unsigned long long)h);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint32_t *d = n > 20 && n % 4 == 0 ? malloc((size_t)n) : NULL;
    if (d && fread(d, 1, (size_t)n, f) != (size_t)n) { free(d); d = NULL; }
    fclose(f);
    if (d && !spirv_whole(d, (size_t)n / 4)) { free(d); d = NULL; }
    if (d) *nwords = (size_t)n / 4;
    return d;
}

static uint32_t *cache_load(uint64_t h, size_t *nwords) {
    uint32_t *d = pack_load(h, nwords);
    if (!d) d = legacy_load(h, nwords);
    if (!d) d = pack_load(h, nwords);  // (moved into the pack meanwhile: vk_shader_cache_migrate stores, then deletes)
    return d;
}

bool vk_spirv_cache_available(void) {
    struct stat st;
    if (stat(PACK_PATH, &st) == 0 && st.st_size > (long long)sizeof(PackRec)) return true;
    DIR *dir = opendir("cache/spirv");
    if (!dir) return false;
    bool found = false;
    for (int i = 0; i < 64 && !found; i++) {
        const struct dirent *entry = readdir(dir);
        if (!entry) break;
        found = strlen(entry->d_name) == 20 && !strcmp(entry->d_name + 16, ".spv");
    }
    closedir(dir);
    return found;
}

_Atomic bool vk_spirv_cache_failed;  // a SPIR-V couldn't be written: what is stored can't be counted on (exec.c modules)
static void cache_store_at(uint64_t h, const uint32_t *spv, size_t nwords, int level) {
#ifdef SHADER_PACK_READONLY
    (void)h, (void)spv, (void)nwords, (void)level;  // (read-only: the console never writes the pack)
    return;
#endif
    size_t cap = ZSTD_compressBound(nwords * 4) + 16;  // (+ the frame checksum)
    uint8_t *buf = malloc(sizeof(PackRec) + cap);
    if (!buf) { vk_spirv_cache_failed = true; return; }
    // (with the frame's checksum: a damaged record is then refused by ZSTD_decompress itself)
    ZSTD_CCtx *cc = pk_cctx_get();
    size_t packed = cc && !ZSTD_isError(ZSTD_CCtx_setParameter(cc, ZSTD_c_compressionLevel, level)) &&
                    !ZSTD_isError(ZSTD_CCtx_setParameter(cc, ZSTD_c_checksumFlag, 1))
                    ? ZSTD_compress2(cc, buf + sizeof(PackRec), cap, spv, nwords * 4) : (size_t)-1;
    pk_cctx_put(cc);
    if (ZSTD_isError(packed)) { free(buf); vk_spirv_cache_failed = true; return; }
    PackRec r = {0x314B5053, (uint32_t)nwords, h, (uint32_t)packed, 0};
    r.check = pk_check(buf + sizeof(PackRec), packed);
    memcpy(buf, &r, sizeof r);
    size_t total = sizeof(PackRec) + packed;
    bool ok = false;
    pthread_mutex_lock(&pk_lock);
#ifdef _WIN32
    if (pk_out == INVALID_HANDLE_VALUE) {
        CreateDirectoryA("cache", NULL);
        // FILE_APPEND_DATA without FILE_WRITE_DATA: every write goes to the end, atomically between processes
        pk_out = CreateFileA(PACK_PATH, FILE_APPEND_DATA | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    }
    DWORD wrote = 0;
    if (pk_out != INVALID_HANDLE_VALUE) ok = WriteFile(pk_out, buf, (DWORD)total, &wrote, NULL) && wrote == total;
#else
    if (pk_out < 0) { mkdir("cache", 0755); pk_out = open(PACK_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644); }
    if (pk_out >= 0) ok = write(pk_out, buf, total) == (ssize_t)total;
#endif
    pthread_mutex_unlock(&pk_lock);
    free(buf);  // (the index learns it at its next scan: its offset is the file's)
    if (!ok) vk_spirv_cache_failed = true;
}
static void cache_store(uint64_t h, const uint32_t *spv, size_t nwords) { cache_store_at(h, spv, nwords, PACK_LEVEL); }

// (game process, once, in the background) the modules of cache/spirv moved into the pack, the folder removed: a cache
// from before the pack stays valid and shrinks ~4x. A module is in the pack before its file goes (cache_load).
// (low priority, a pause between files and zstd level 3 - 3.9x instead of 4.3x for a third of the CPU time: on a Steam
// Deck the move at full speed beside the game cost frames of 26-51 ms)
static void *migrate_thread(void *a) {
    (void)a;
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
    DIR *dir = opendir("cache/spirv");
    if (!dir) return NULL;
    unsigned moved = 0;
    uint64_t t0 = plat_now_ns();
    const struct dirent *e;
    while ((e = readdir(dir))) {
        if (strlen(e->d_name) != 20 || strcmp(e->d_name + 16, ".spv")) continue;
        unsigned long long key = strtoull(e->d_name, NULL, 16);
        char path[64];
        snprintf(path, sizeof path, "cache/spirv/%s", e->d_name);
        if (!pk_lookup(key).key) {
            size_t n;
            uint32_t *d = legacy_load(key, &n);
            if (!d) continue;
            cache_store_at(key, d, n, 3);
            free(d);
            SDL_Delay(2);
            if (vk_spirv_cache_failed || !pk_lookup(key).key) break;  // (couldn't write: the files stay)
            moved++;
        }
        remove(path);
    }
    closedir(dir);
    rmdir("cache/spirv");
    LOG("[shader] %u SPIR-V modules moved into %s in %.1f s\n", moved, PACK_PATH, (plat_now_ns() - t0) / 1e9);
    return NULL;
}
void vk_shader_cache_migrate(void) {
    static bool started;
    struct stat st;
#ifdef SHADER_PACK_READONLY
    (void)started, (void)st;
    return;  // (read-only pack: nothing is moved into it, nothing deleted)
#endif
    if (started || stat("cache/spirv", &st) != 0 || getenv("ODYSSEY_NO_PACK_MIGRATE")) return;
    started = true;
    pthread_t t;
    if (pthread_create(&t, NULL, migrate_thread, NULL) == 0) pthread_detach(t);
}


// SPIR-V words of src, or NULL (error logged with the source). *nwords set on success. Thread-safe: one shaderc
// compiler per thread (a shared one behind a lock serialised all the pipeline workers).
// No spirv-opt by default: it rewrote the depth pre-pass and colour-pass vertex shaders differently enough that
// their depths stopped matching (EQUAL test: black holes in foliage), and it was most of the compile time; the
// driver optimises anyway. ODYSSEY_VK_OPT=1 turns it back on (experiments).
#ifdef SHADER_PACK_READONLY
// vk_shaders_init: what the console has to work with. A pack that isn't there (or is empty) is the loudest message the
// console's log has: every shader the game asks for will be skipped.
static void pack_report(void) {
    uint64_t t0 = plat_now_ns();
    pthread_mutex_lock(&pk_lock);
    pk_scan();
    uint32_t n = pk_n;
    uint64_t bytes = pk_scanned;
    pthread_mutex_unlock(&pk_lock);
    struct stat st;
    bool have = stat(PACK_PATH, &st) == 0;
    char cwd[512] = "?";
    if (!getcwd(cwd, sizeof cwd)) strcpy(cwd, "?");
    if (!have || !n)
        LOG("[shader] !!! %s/%s is %s: this console has no shader compiler, every shader the game draws with is skipped. "
            "Build it on a PC (ps5/build_shader_pack.py) and copy it to <data root>/cache/shaders.pack\n", cwd, PACK_PATH,
            have ? "empty or damaged" : "missing");
    else
        LOG("[shader] %s/%s: %u precompiled SPIR-V modules indexed (%llu of %llu MB used, %.0f ms), read-only; "
            "no shader compiler on this console\n", cwd, PACK_PATH, n, (unsigned long long)(bytes >> 20),
            (unsigned long long)((uint64_t)st.st_size >> 20), (plat_now_ns() - t0) / 1e6);
}

// A module the pack lacks. Logged (the first ones in full: key, stage, 200 characters of the source), the GLSL kept in
// cache/missed_shaders/<key>.<vert|frag|comp>.glsl for ps5/build_shader_pack.py --missed (once each, at most
// MISSED_MAX files; ODYSSEY_NO_MISSED_DUMP=1: none - the only write the console's shader path ever makes).
static uint32_t *shader_missing(uint64_t h, const char *src, int stage, const char *name) {
    enum { MISSED_MAX = 4096 };
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static uint64_t seen[MISSED_MAX];
    static int nseen;
    static int dump = -1;
    if (dump < 0) dump = !getenv("ODYSSEY_NO_MISSED_DUMP");
    const char *ext = stage == STAGE_VERTEX ? "vert" : stage == STAGE_FRAGMENT ? "frag" : "comp";
    pthread_mutex_lock(&lock);
    bool again = false;
    for (int i = 0; i < nseen && !again; i++) again = seen[i] == h;
    int count = nseen;
    if (!again && nseen < MISSED_MAX) seen[nseen++] = h;
    pthread_mutex_unlock(&lock);
    if (again) return NULL;  // (skipped again: already told)
    if (count < 64 || count % 256 == 0) {
        char head[208];
        size_t k = 0;
        for (; src[k] && k < 200; k++) head[k] = src[k] == '\n' ? ' ' : src[k];
        head[k] = 0;
        LOG("[shader] MISSING from shaders.pack #%d: key %016llx stage %s (%s), %zu bytes of GLSL: %s%s\n", count + 1,
            (unsigned long long)h, ext, name ? name : "?", strlen(src), head, src[k] ? "..." : "");
    }
    if (dump && count < MISSED_MAX) {
        char path[96];
        snprintf(path, sizeof path, "cache/missed_shaders/%016llx.%s.glsl", (unsigned long long)h, ext);
        struct stat st;
        if (stat(path, &st) != 0) {
            mkdir("cache", 0755);
            mkdir("cache/missed_shaders", 0755);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(src, 1, strlen(src), f); fclose(f); }
        }
    }
    return NULL;
}
#endif
static uint32_t *vk_glsl_to_spirv_(const char *src, int stage, const char *name, size_t *nwords);
uint32_t *vk_glsl_to_spirv(const char *src, int stage, const char *name, size_t *nwords) {
    // ODYSSEY_SHADER_SALT=<n> (tests): every graphics shader gets a never-taken branch with n in it, so neither the
    // SPIR-V cache nor the driver's own cache knows it - each first use compiles as on a fresh install
    static int salt = -1;
#ifdef SHADER_PACK_READONLY
    salt = 0;  // (a salted source is in no pack)
#endif
    if (salt < 0) salt = getenv("ODYSSEY_SHADER_SALT") ? atoi(getenv("ODYSSEY_SHADER_SALT")) : 0;
    char *salted = NULL;
    if (salt && stage != STAGE_COMPUTE) {
        const char *end = strrchr(src, '}');
        size_t n = strlen(src);
        salted = malloc(n + 128);
        if (end) {
            size_t k = (size_t)(end - src);
            memcpy(salted, src, k);
            k += (size_t)sprintf(salted + k, stage == STAGE_VERTEX ? "  if (gl_VertexIndex == -%d) gl_Position = vec4(0.0);\n"
                                                                   : "  if (gl_FragCoord.x < -%d.0) discard;\n", salt);
            strcpy(salted + k, end);
            src = salted;
        }
    }
    uint32_t *r = vk_glsl_to_spirv_(src, stage, name, nwords);
    free(salted);
    return r;
}

__thread uint64_t vk_spirv_last_key;
uint32_t *vk_spirv_by_key(uint64_t key, size_t *nwords) { return cache_load(key, nwords); }
bool vk_spirv_has_key(uint64_t key) {
    if (pk_lookup(key).key) return true;
    char path[64];
    snprintf(path, sizeof path, "cache/spirv/%016llx.spv", (unsigned long long)key);
    struct stat st;
    return (stat(path, &st) == 0 && st.st_size > 20 && st.st_size % 4 == 0) || pk_lookup(key).key;
}

static uint32_t *vk_glsl_to_spirv_(const char *src, int stage, const char *name, size_t *nwords) {
    uint64_t h = vk_spirv_source_key(src, stage);
    vk_spirv_last_key = h;
    static int nocache = -1;
#ifdef SHADER_PACK_READONLY
    nocache = 0;  // (the pack is all there is on the console)
#endif
    if (nocache < 0) nocache = getenv("ODYSSEY_VK_NO_SPIRV_CACHE") != NULL;
    uint32_t *out = nocache ? NULL : cache_load(h, nwords);
    if (out) return out;
#ifdef SHADER_PACK_READONLY
    return shader_missing(h, src, stage, name);
#else
    {   // ODYSSEY_DUMP_GLSL=<folder> (diagnostics): each source compiled here (not from the cache) as <key>.glsl
        static const char *dump = (const char *)1;
        if (dump == (const char *)1) dump = getenv("ODYSSEY_DUMP_GLSL");
        if (dump) {
            char path[1024];
            snprintf(path, sizeof path, "%s/%016llx.glsl", dump, (unsigned long long)h);
            FILE *df = fopen(path, "w");
            if (df) { fputs(src, df); fclose(df); }
        }
    }
    static __thread shaderc_compiler_t comp;
    if (!comp) comp = shaderc_compiler_initialize();
    shaderc_compile_options_t o = shaderc_compile_options_initialize();
    shaderc_compile_options_set_target_env(o, shaderc_target_env_vulkan,
                                           g_vk.vk13 ? shaderc_env_version_vulkan_1_3 : shaderc_env_version_vulkan_1_2);
    // -O0 in the offline preparation too. Measured with -O there (780M, 1.4.1, 2026-12-13): 55 minutes instead of 5 and
    // 127 GB of memory for the first 31 programs; then the main scene pass took 13 ms instead of 4.5, 35 ms at a
    // kingdom's arrival, where 2 of 6 runs lost the GPU - and no pass got faster
    static int opt = -1;
    if (opt < 0) { const char *e = getenv("ODYSSEY_VK_OPT"); opt = e && atoi(e) != 0; }
    shaderc_compile_options_set_optimization_level(o, opt ? shaderc_optimization_level_performance
                                                          : shaderc_optimization_level_zero);
    shaderc_compilation_result_t r = shaderc_compile_into_spv(comp, src, strlen(src), kind_of(stage), name, "main", o);
    shaderc_compile_options_release(o);
    if (shaderc_result_get_compilation_status(r) != shaderc_compilation_status_success) {
        static int nlog;
        if (nlog++ < 20) LOG("[shader] %s: GLSL compile failed:\n%s\n%s\n", name, shaderc_result_get_error_message(r), src);
    } else {
        size_t n = shaderc_result_get_length(r);
        out = malloc(n);
        memcpy(out, shaderc_result_get_bytes(r), n);
        *nwords = n / 4;
        out = inline_trivial(out, nwords);
        if (!getenv("ODYSSEY_SPV_SLIM") || atoi(getenv("ODYSSEY_SPV_SLIM"))) out = spv_slim(out, nwords);
        if (stage == STAGE_VERTEX) out = no_contraction(out, nwords);
        if (!nocache) cache_store(h, out, *nwords);
    }
    shaderc_result_release(r);
    return out;
#endif
}

VkShaderModule vk_module(const uint32_t *spv, size_t nwords) {
    VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = nwords * 4, .pCode = spv};
    VkShaderModule m;
    return vkCreateShaderModule(g_vk.dev, &ci, NULL, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}

VkShaderModule vk_compile_glsl(const char *src, int stage, const char *name) {
    size_t n;
    uint32_t *spv = vk_glsl_to_spirv(src, stage, name, &n);
    if (!spv) return VK_NULL_HANDLE;
    VkShaderModule m = vk_module(spv, n);
    free(spv);
    return m;
}

// ================================================================== reflection
// Just enough SPIR-V parsing to list the descriptor bindings a module declares (set, binding, type).
enum { OP_TYPE_IMAGE = 25, OP_TYPE_SAMPLER = 26, OP_TYPE_SAMPLED_IMAGE = 27, OP_TYPE_ARRAY = 28, OP_TYPE_RUNTIME_ARRAY = 29,
       OP_TYPE_STRUCT = 30, OP_TYPE_POINTER = 32, OP_VARIABLE = 59, OP_DECORATE = 71 };
enum { DEC_BLOCK = 2, DEC_BUFFER_BLOCK = 3, DEC_BINDING = 33, DEC_SET = 34 };
enum { SC_UNIFORM_CONSTANT = 0, SC_UNIFORM = 2, SC_STORAGE_BUFFER = 12 };

int vk_reflect(const uint32_t *spv, size_t n, VkBindingInfo *out, int max) {
    if (n < 5 || spv[0] != 0x07230203) return 0;
    uint32_t bound = spv[3];
    int32_t *binding = malloc(bound * sizeof *binding), *set = malloc(bound * sizeof *set);
    uint8_t *flags = calloc(bound, 1);    // 1 Block, 2 BufferBlock
    uint32_t *op = calloc(bound, sizeof *op), *ref = calloc(bound, sizeof *ref), *sc = calloc(bound, sizeof *sc);
    for (uint32_t i = 0; i < bound; i++) binding[i] = set[i] = -1;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, o = spv[i] & 0xFFFF;
        if (!wc) break;
        const uint32_t *w = spv + i;
        if (o == OP_DECORATE && wc >= 3 && w[1] < bound) {
            if (w[2] == DEC_BINDING && wc >= 4) binding[w[1]] = (int32_t)w[3];
            else if (w[2] == DEC_SET && wc >= 4) set[w[1]] = (int32_t)w[3];
            else if (w[2] == DEC_BLOCK) flags[w[1]] |= 1;
            else if (w[2] == DEC_BUFFER_BLOCK) flags[w[1]] |= 2;
        } else if ((o == OP_TYPE_IMAGE || o == OP_TYPE_SAMPLER || o == OP_TYPE_SAMPLED_IMAGE || o == OP_TYPE_STRUCT) && wc >= 2 && w[1] < bound) {
            op[w[1]] = o;
            if (o == OP_TYPE_IMAGE && wc >= 9) ref[w[1]] = w[7];  // Sampled = 2 denotes a storage image.
        } else if ((o == OP_TYPE_ARRAY || o == OP_TYPE_RUNTIME_ARRAY) && wc >= 3 && w[1] < bound) {
            op[w[1]] = o;
            ref[w[1]] = w[2];
        } else if (o == OP_TYPE_POINTER && wc >= 4 && w[1] < bound) {
            op[w[1]] = o;
            sc[w[1]] = w[2];
            ref[w[1]] = w[3];
        } else if (o == OP_VARIABLE && wc >= 4 && w[2] < bound && w[1] < bound) {
            op[w[2]] = o;
            ref[w[2]] = w[1];  // pointer type
            sc[w[2]] = w[3];
        }
        i += wc;
    }
    int cnt = 0;
    for (uint32_t id = 0; id < bound && cnt < max; id++) {
        if (op[id] != OP_VARIABLE || binding[id] < 0) continue;
        uint32_t t = ref[ref[id]];  // pointee
        while (t < bound && (op[t] == OP_TYPE_ARRAY || op[t] == OP_TYPE_RUNTIME_ARRAY)) t = ref[t];
        VkDescriptorType dt;
        if (t >= bound) continue;
        if (op[t] == OP_TYPE_SAMPLED_IMAGE) dt = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        else if (op[t] == OP_TYPE_IMAGE) dt = ref[t] == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        else if (op[t] == OP_TYPE_SAMPLER) dt = VK_DESCRIPTOR_TYPE_SAMPLER;
        else if (op[t] == OP_TYPE_STRUCT && (sc[id] == SC_STORAGE_BUFFER || (flags[t] & 2))) dt = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        else if (op[t] == OP_TYPE_STRUCT && sc[id] == SC_UNIFORM) dt = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        else continue;
        out[cnt++] = (VkBindingInfo){(uint32_t)(set[id] < 0 ? 0 : set[id]), (uint32_t)binding[id], dt};
    }
    free(binding); free(set); free(flags); free(op); free(ref); free(sc);
    return cnt;
}

VkDescriptorSetLayout vk_set_layout(const VkBindingInfo *b, int n, uint32_t set, VkShaderStageFlags stages) {
    VkDescriptorSetLayoutBinding lb[96];
    uint32_t k = 0;
    for (int i = 0; i < n && k < 96; i++)
        if (b[i].set == set) lb[k++] = (VkDescriptorSetLayoutBinding){b[i].binding, b[i].type, 1, stages, NULL};
    VkDescriptorSetLayoutCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = k, .pBindings = lb};
    VkDescriptorSetLayout l;
    VK_CHECK(vkCreateDescriptorSetLayout(g_vk.dev, &ci, NULL, &l));
    return l;
}

// ================================================================== built-in shaders (builtin_glsl.h: builtin_src)

VkShaderModule vk_builtin_shader(const char *name) {
    static struct { char name[32]; VkShaderModule m; } cache[64];
    static int n;
    for (int i = 0; i < n; i++) if (!strcmp(cache[i].name, name)) return cache[i].m;
    int stage = 0;
    const char *src = builtin_src(name, &stage);
    if (!src) FATAL("no built-in shader %s\n", name);
    VkShaderModule m = vk_compile_glsl(src, stage, name);
    if (!m) FATAL("built-in shader %s failed to compile\n", name);
    if (n < 64) { snprintf(cache[n].name, sizeof cache[n].name, "%s", name); cache[n++].m = m; }
    return m;
}

// The release's pipeline seed ships zstd-compressed (pipeline-seed.bin.zst: 5.9 MB of recipes, 70 KB packed - the
// repository refuses files over 5 MB). Unpacked into cache/graphics-pipelines.bin before a full preparation (device.c prep_seed),
// and by `SuperOdysseyRecomp --unpack-seed <out>` for tools/release.sh's seed check.
bool vk_seed_unpack(const char *src, const char *dst) {
    FILE *f = fopen(src, "rb");
    if (!f) return false;
    fseeko(f, 0, SEEK_END);
    long long n = ftello(f);
    fseeko(f, 0, SEEK_SET);
    void *z = n > 0 && n < (64ll << 20) ? malloc((size_t)n) : NULL;
    bool ok = z && fread(z, 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    unsigned long long size = ok ? ZSTD_getFrameContentSize(z, (size_t)n) : 0;
    ok = ok && size != ZSTD_CONTENTSIZE_UNKNOWN && size != ZSTD_CONTENTSIZE_ERROR && size < (256ull << 20);
    void *d = ok ? malloc((size_t)size) : NULL;
    if (d) {
        size_t got = ZSTD_decompress(d, (size_t)size, z, (size_t)n);
        ok = !ZSTD_isError(got) && got == size;
    } else ok = false;
    free(z);
    if (ok) {
        char tmp[1100];
        snprintf(tmp, sizeof tmp, "%s.tmp", dst);
        FILE *o = fopen(tmp, "wb");
        ok = o && fwrite(d, 1, (size_t)size, o) == (size_t)size;
        if (o) ok = fclose(o) == 0 && ok;
        if (ok) remove(dst);  // (Windows: rename doesn't replace)
        ok = ok && rename(tmp, dst) == 0;
        if (!ok) remove(tmp);
    }
    free(d);
    return ok;
}
