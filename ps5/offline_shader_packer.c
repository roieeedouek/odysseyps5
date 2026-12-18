// Offline shader pack builder (Linux host tool): builds cache/shaders.pack for the PS5 port.
//
// The PS5 has no shader compiler (no shaderc), so every SPIR-V module the game would ask for must already be in
// cache/shaders.pack (runtime/nvn/vulkan/shaders.c, read-only there). This tool makes that file on a PC:
//
//   1. scans the game's RomFS image and the NSOs (as exec.c precompile_collect does) for every Maxwell program,
//   2. translates each with runtime/nvn/maxwell/translate.c - the same ShaderKeys the preparation uses (default keys,
//      data/shader-variants.bin, data/shader-fills.bin, compute with the shared-memory fit for several GPU limits) and
//      the PS5's guest-heap window (maxwell_gmem_base / size: the GLSL embeds them in its LDG/STG address math, so the
//      PS5's HEAP_BASE must be set here, not the PC's),
//   3. adds the built-in shaders (builtin_glsl.h) and any extra GLSL files (--glsl-dir: the other built-in literals the
//      driver script extracts, and cache/missed_shaders/ from a PS5 run),
//   4. compiles each unique (stage, GLSL) with glslangValidator (vulkan1.3), post-processes the SPIR-V exactly as
//      shaders.c does (spv_post.h), zstd-packs it and appends a record under the same key (spv_source_key).
//
// Streaming: each worker translates, compiles and writes one program at a time (the GLSL of 30k programs never sits in
// memory at once). The output is written to <out>.tmp and renamed at the end (--append adds to an existing pack).
//
// Build: ps5/build_shader_pack.py. Usage: offline_shader_packer --help
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zstd.h>

#include "nvn/maxwell/shader.h"
#include "romfs_read.h"
#include "nvn/vulkan/spv_post.h"
#include "nvn/vulkan/builtin_glsl.h"

extern char **environ;

// ---------------------------------------------------------------------------------------------------------------- opts
static struct {
    const char *romfs, *exefs, *out, *glslang, *tmp, *variants, *fills;
    const char *glsl_dirs[16];
    int nglsl_dirs;
    int jobs, level, limit, vk12, append, builtin, scan, verbose;
    uint32_t smem_words[8];  // GPU shared-memory limits (words) to make compute variants for
    int nsmem;
    uint64_t gmem_base, gmem_size;
    int dump_glsl;  // write each unique GLSL to <tmp>/glsl/<key>.<stage>.glsl (diagnostics)
} O = {.romfs = "extracted/romfs.bin", .exefs = "extracted/exefs", .out = "cache/shaders.pack",
       .glslang = "glslangValidator", .variants = "data/shader-variants.bin", .fills = "data/shader-fills.bin",
       .level = 15, .builtin = 1, .scan = 1,
       .smem_words = {8192, 16384}, .nsmem = 2,
       .gmem_base = 0x1240000000ull, .gmem_size = 0xD0000000ull};  // PS5: GUEST_LO 0x1000000000 + 0x240000000

static double now_s(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

// ------------------------------------------------------------------------------------------------------ the shared set
typedef struct { _Atomic long programs, graphics, compute, builtin, extra, translate_fail, glslang_fail, dups, written, in_bytes,
                 packed_bytes, words, existing, gmem; } Stats;
static Stats S;

static uint64_t *seen_tab;
enum { SEEN_BITS = 22, SEEN_SIZE = 1 << SEEN_BITS };
static pthread_mutex_t seen_lock = PTHREAD_MUTEX_INITIALIZER;
static bool seen_add(uint64_t k) {  // true: new
    if (!k) k = 1;
    pthread_mutex_lock(&seen_lock);
    uint32_t i = (uint32_t)(k ^ (k >> 32)) & (SEEN_SIZE - 1);
    bool fresh = true;
    while (seen_tab[i]) {
        if (seen_tab[i] == k) { fresh = false; break; }
        i = (i + 1) & (SEEN_SIZE - 1);
    }
    if (fresh) seen_tab[i] = k;
    pthread_mutex_unlock(&seen_lock);
    return fresh;
}

// -------------------------------------------------------------------------------------------------------------- output
static FILE *out_f;
static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int errs_shown;

static const char *stage_ext(int s) { return s == STAGE_VERTEX ? "vert" : s == STAGE_FRAGMENT ? "frag" : "comp"; }

static bool slurp(const char *path, uint8_t **d, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    *d = malloc((size_t)sz + 4);
    bool ok = *d && fread(*d, 1, (size_t)sz, f) == (size_t)sz;
    fclose(f);
    if (!ok) { free(*d); return false; }
    *n = (size_t)sz;
    return true;
}

typedef struct { ZSTD_CCtx *cc; char in[1100], spv[1100], log[1100]; int id; } Worker;

// Compile one GLSL source and append it to the pack. what: a name for messages.
static void emit_glsl(Worker *w, const char *glsl, int stage, const char *what) {
    uint64_t key = spv_source_key(glsl, stage);
    if (!seen_add(key)) { atomic_fetch_add(&S.dups, 1); return; }
    {   // (how many modules carry the guest heap's address: the PS5's, not the PC's 0x7240000000)
        static char needle[40];
        if (!needle[0]) snprintf(needle, sizeof needle, "0x%llxul", (unsigned long long)maxwell_gmem_base);
        if (strstr(glsl, needle)) atomic_fetch_add(&S.gmem, 1);
        if (O.gmem_base != 0x7240000000ull && strstr(glsl, "0x7240000000ul")) {
            static _Atomic int warned;
            if (!atomic_exchange(&warned, 1)) fprintf(stderr, "[packer] WARNING: a GLSL carries the PC's heap base 0x7240000000\n");
        }
    }
    if (O.dump_glsl) {
        char p[1200];
        snprintf(p, sizeof p, "%s/glsl/%016llx.%s.glsl", O.tmp, (unsigned long long)key, stage_ext(stage));
        FILE *f = fopen(p, "w");
        if (f) { fputs(glsl, f); fclose(f); }
    }
    FILE *f = fopen(w->in, "w");
    if (!f) { fprintf(stderr, "cannot write %s\n", w->in); exit(1); }
    fputs(glsl, f);
    fclose(f);
    remove(w->spv);
    pid_t pid;
    char *argv[16];
    int n = 0;
    argv[n++] = (char *)O.glslang;
    argv[n++] = "-V";
    argv[n++] = "--quiet";
    argv[n++] = "--target-env";
    argv[n++] = O.vk12 ? "vulkan1.2" : "vulkan1.3";
    argv[n++] = "-Od";  // (shaderc ran at -O0: shaders.c ODYSSEY_VK_OPT)
    argv[n++] = "-S";
    argv[n++] = (char *)stage_ext(stage);
    argv[n++] = "-e";
    argv[n++] = "main";
    argv[n++] = "-o";
    argv[n++] = w->spv;
    argv[n++] = w->in;
    argv[n] = NULL;
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, w->log, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    int rc = posix_spawnp(&pid, O.glslang, &fa, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    int status = -1;
    if (rc == 0) waitpid(pid, &status, 0);
    else { fprintf(stderr, "cannot run %s: %s\n", O.glslang, strerror(rc)); exit(1); }
    uint8_t *raw = NULL;
    size_t rn = 0;
    if (status != 0 || !slurp(w->spv, &raw, &rn) || rn < 20 || (rn & 3)) {
        atomic_fetch_add(&S.glslang_fail, 1);
        if (atomic_fetch_add(&errs_shown, 1) < 12) {
            uint8_t *lg = NULL;
            size_t ln = 0;
            slurp(w->log, &lg, &ln);
            pthread_mutex_lock(&log_lock);
            fprintf(stderr, "[packer] glslang failed (%s, %s, key %016llx):\n%.600s\n", what, stage_ext(stage),
                    (unsigned long long)key, lg ? (char *)(lg[ln] = 0, lg) : "(no log)");
            pthread_mutex_unlock(&log_lock);
            free(lg);
        }
        free(raw);
        return;
    }
    // (shaders.c vk_glsl_to_spirv_: the same steps in the same order)
    uint32_t *spv = (uint32_t *)raw;
    size_t nwords = rn / 4;
    spv = inline_trivial(spv, &nwords);
    spv = spv_slim(spv, &nwords);
    if (stage == STAGE_VERTEX) spv = no_contraction(spv, &nwords);
    if (!spirv_whole(spv, nwords)) {
        atomic_fetch_add(&S.glslang_fail, 1);
        fprintf(stderr, "[packer] post-processed module is not whole SPIR-V (%s key %016llx)\n", what, (unsigned long long)key);
        free(spv);
        return;
    }
    size_t cap = ZSTD_compressBound(nwords * 4) + 16;
    uint8_t *buf = malloc(sizeof(PackRec) + cap);
    size_t packed = (size_t)-1;
    if (buf && w->cc && !ZSTD_isError(ZSTD_CCtx_setParameter(w->cc, ZSTD_c_compressionLevel, O.level)) &&
        !ZSTD_isError(ZSTD_CCtx_setParameter(w->cc, ZSTD_c_checksumFlag, 1)))
        packed = ZSTD_compress2(w->cc, buf + sizeof(PackRec), cap, spv, nwords * 4);
    if (ZSTD_isError(packed)) { fprintf(stderr, "[packer] zstd failed\n"); free(buf); free(spv); return; }
    PackRec r = {0x314B5053, (uint32_t)nwords, key, (uint32_t)packed, 0};
    r.check = pk_check(buf + sizeof(PackRec), packed);
    memcpy(buf, &r, sizeof r);
    size_t total = sizeof(PackRec) + packed;
    pthread_mutex_lock(&out_lock);
    bool ok = fwrite(buf, 1, total, out_f) == total;
    pthread_mutex_unlock(&out_lock);
    if (!ok) { fprintf(stderr, "[packer] write failed: %s\n", strerror(errno)); exit(1); }
    atomic_fetch_add(&S.written, 1);
    atomic_fetch_add(&S.in_bytes, (long)(nwords * 4));
    atomic_fetch_add(&S.packed_bytes, (long)total);
    atomic_fetch_add(&S.words, (long)nwords);
    free(buf);
    free(spv);
}

// ------------------------------------------------------------------------------ NSO segments (runtime/loader.c)
// (loader.c itself drags in the whole runtime: its two small functions, as they are there)
static size_t lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen) {
    const uint8_t *s = src, *se = src + srclen;
    uint8_t *d = dst, *de = dst + dstlen;
    while (s < se) {
        uint8_t tok = *s++;
        size_t lit = tok >> 4;
        if (lit == 15) {
            uint8_t b;
            do { if (s == se) return 0; b = *s++; lit += b; } while (b == 255);
        }
        if (lit > (size_t)(de - d) || lit > (size_t)(se - s)) return 0;
        memcpy(d, s, lit);
        d += lit; s += lit;
        if (s >= se) break;
        if (se - s < 2) return 0;
        size_t off = s[0] | (s[1] << 8);
        s += 2;
        size_t ml = tok & 15;
        if (ml == 15) {
            uint8_t b;
            do { if (s == se) return 0; b = *s++; ml += b; } while (b == 255);
        }
        ml += 4;
        if (!off || off > (size_t)(d - dst) || ml > (size_t)(de - d)) return 0;
        uint8_t *m = d - off;
        if (off >= ml) {
            memcpy(d, m, ml);
            d += ml;
        } else if (off >= 8) {
            while (ml >= 8) {
                memcpy(d, m, 8);
                d += 8; m += 8; ml -= 8;
            }
            while (ml--) *d++ = *m++;
        } else {
            while (ml--) *d++ = *m++;
        }
    }
    return d - dst;
}

static bool nso_visit(const char *path, RomfsFileVisitor visit, void *arg) {
    uint8_t *raw = NULL;
    size_t size = 0;
    if (!slurp(path, &raw, &size)) return false;
    bool ok = size >= 0x100 && !memcmp(raw, "NSO0", 4);
    for (int i = 0; ok && i < 3; i++) {
        uint32_t offset, length, stored;
        memcpy(&offset, raw + 0x10 + 0x10 * i, sizeof offset);
        memcpy(&length, raw + 0x18 + 0x10 * i, sizeof length);
        bool compressed = (raw[0xc] & (1u << i)) != 0;
        if (!length) continue;
        stored = length;
        if (compressed) memcpy(&stored, raw + 0x60 + 4 * i, sizeof stored);
        if (offset > size || stored > size - offset || length > (512u << 20)) { ok = false; break; }
        if (compressed) {
            uint8_t *segment = malloc(length);
            ok = segment && lz4_decompress(raw + offset, stored, segment, length) == length && visit(segment, length, arg);
            free(segment);
        } else {
            ok = visit(raw + offset, length, arg);
        }
    }
    free(raw);
    return ok;
}

// ----------------------------------------------------------------------------------- game files (exec.c pc_scan_*)
typedef struct { const uint8_t *code; uint32_t size, smem; } PcStage;
typedef struct { PcStage stages[2]; uint32_t local[3]; } PcProg;

typedef struct { uint32_t magic, key_size, count, reserved; } VariantHeader;
typedef struct { uint64_t vh, fh; ShaderKey vkey, fkey; } VariantRec;
typedef struct { VariantRec prog; uint32_t fills, reserved; } FillRec;
#define VARIANT_MAGIC 0x31524156u
#define FILLS_MAGIC 0x314C4946u

static uint64_t hash_words(uint64_t h, const void *p, size_t n) {  // (exec.c: the same, the lists' hashes depend on it)
    const uint8_t *b = p;
    for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 29; }
    for (; n; n--, b++) { h = (h ^ *b) * 0x100000001B3ull; }
    return h ^ (h >> 32);
}
static uint64_t variant_code_hash(const uint8_t *code, size_t max, int stage) {
    size_t n = maxwell_code_extent(code, max, stage);
    uint64_t len = n;
    return hash_words(hash_words(0x51ADE5ull, &len, sizeof len), code, n);
}

static VariantRec *g_vars;
static int g_nvars;
static FillRec *g_fills;
static int g_nfills;

static void *load_list(const char *path, uint32_t magic, size_t rec, int *n) {
    *n = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    VariantHeader h;
    uint8_t *out = NULL;
    if (fread(&h, sizeof h, 1, f) == 1 && h.magic == magic && h.key_size == sizeof(ShaderKey)) {
        int cap = 0;
        uint8_t *tmp = malloc(rec);
        while (tmp && fread(tmp, rec, 1, f) == 1) {
            if (*n == cap) { cap = cap ? cap * 2 : 64; out = realloc(out, (size_t)cap * rec); }
            memcpy(out + (size_t)(*n)++ * rec, tmp, rec);
        }
        free(tmp);
    } else {
        fprintf(stderr, "[packer] %s: not a list of this build (ShaderKey is %zu bytes here)\n", path, sizeof(ShaderKey));
    }
    fclose(f);
    return out;
}

static PcProg *pc_progs;
static int pc_n, pc_cap, pc_bnsh, pc_bahs, pc_compute, pc_files;
enum { PC_SEEN_SIZE = 1 << 20, PC_ASSET_LIMIT = 512u << 20 };
static uint64_t *pc_seen;

static uint32_t pc_le32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t pc_le64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static bool pc_span(size_t size, uint64_t off, uint64_t len) { return off <= size && len <= size - off; }

static bool pc_add(PcStage first, PcStage second, const uint32_t local[3]) {
    if (!first.size || (!second.size && !local)) return true;
    uint64_t h = hash_words(first.size, first.code, first.size);
    h = hash_words(h ^ second.size, second.code, second.size);
    if (local) h = hash_words(h, local, 3 * sizeof *local);
    h |= 1;
    uint32_t slot = (uint32_t)(h >> 32) & (PC_SEEN_SIZE - 1);
    while (pc_seen[slot] && pc_seen[slot] != h) slot = (slot + 1) & (PC_SEEN_SIZE - 1);
    if (pc_seen[slot]) return true;
    if (pc_n == pc_cap) {
        int capacity = pc_cap ? pc_cap * 2 : 4096;
        if (capacity >= PC_SEEN_SIZE) return false;
        PcProg *more = realloc(pc_progs, sizeof *pc_progs * (size_t)capacity);
        if (!more) return false;
        pc_progs = more;
        pc_cap = capacity;
    }
    uint8_t *code = malloc((size_t)first.size + second.size);
    if (!code) return false;
    memcpy(code, first.code, first.size);
    if (second.size) memcpy(code + first.size, second.code, second.size);
    PcProg *prog = &pc_progs[pc_n++];
    *prog = (PcProg){.stages = {{code, first.size, first.smem}, {code + first.size, second.size, 0}}};
    if (local) { memcpy(prog->local, local, sizeof prog->local); pc_compute++; }
    pc_seen[slot] = h;
    return true;
}

static bool pc_read_stage(const uint8_t *code, uint32_t size, const uint8_t *ctl, uint32_t ctlsz,
                          uint32_t stage, PcStage *out, uint32_t local[3]) {
    if (ctlsz < 0x704 || size < 0x80 || pc_le32(ctl) != 0x98761234) return false;
    uint32_t end = pc_le32(ctl + 0x700), smem = 0;
    if (!end || end > size) end = size;
    if (stage == 3) {
        if (ctlsz < 0x754 || pc_le32(code) == 0x12345678) return false;
        for (int i = 0; i < 3; i++) {
            local[i] = pc_le32(ctl + 0x748 + 4 * i);
            if (!local[i]) return false;
        }
        if (pc_le32(code) == 0x12345679) {
            if (end <= 0x108) return false;
            code += 0x100;
            end -= 0x100;
        }
        smem = ctlsz >= 0x758 ? pc_le32(ctl + 0x754) : 0;
    } else if (end < 0x50 || pc_le32(code) != 0x12345678 ||
               ((pc_le32(code + 0x30) >> 10) & 15) != (stage == 0 ? 1 : 5)) return false;
    if (end < 8) return false;
    *out = (PcStage){code, end, smem};
    return true;
}

static bool pc_bnsh_stage(const uint8_t *bn, size_t size, uint64_t rec, uint32_t stage,
                          PcStage *out, uint32_t local[3]) {
    if (!rec || !pc_span(size, rec, 0x20)) return false;
    uint64_t ctl = pc_le64(bn + rec + 8), code = pc_le64(bn + rec + 0x10);
    uint32_t len = pc_le32(bn + rec + 0x18), ctlsz = pc_le32(bn + rec + 0x1c);
    return pc_span(size, ctl, ctlsz) && pc_span(size, code, len) &&
           pc_read_stage(bn + code, len, bn + ctl, ctlsz, stage, out, local);
}

static bool pc_scan_bnsh(const uint8_t *bn, size_t size) {
    if (size < 0x80) return true;
    uint32_t grsc = (uint32_t)bn[0x16] | (uint32_t)bn[0x17] << 8;
    if (!pc_span(size, grsc, 0x28) || memcmp(bn + grsc, "grsc", 4)) return true;
    uint32_t count = pc_le32(bn + grsc + 0x1c);
    uint64_t vars = pc_le64(bn + grsc + 0x20);
    if (!pc_span(size, vars, (uint64_t)count * 64)) return true;
    pc_bnsh++;
    for (uint32_t v = 0; v < count; v++) {
        uint64_t prog = pc_le64(bn + vars + (uint64_t)v * 64 + 0x10);
        if (!prog || !pc_span(size, prog, 0x38)) continue;
        uint64_t vs = pc_le64(bn + prog + 8), fs = pc_le64(bn + prog + 0x28), cs = pc_le64(bn + prog + 0x30);
        PcStage vertex, fragment, compute;
        uint32_t local[3];
        if (cs && pc_bnsh_stage(bn, size, cs, 3, &compute, local) && !pc_add(compute, (PcStage){0}, local)) return false;
        if (pc_le64(bn + prog + 0x10) || pc_le64(bn + prog + 0x18) || pc_le64(bn + prog + 0x20)) continue;
        if (pc_bnsh_stage(bn, size, vs, 0, &vertex, NULL) &&
            pc_bnsh_stage(bn, size, fs, 1, &fragment, NULL) && !pc_add(vertex, fragment, NULL)) return false;
    }
    return true;
}

static bool pc_bahs_stage(const uint8_t *ba, uint32_t region, uint32_t region_size, size_t entry,
                          uint32_t kind, PcStage *out, uint32_t local[3]) {
    uint32_t offset = pc_le32(ba + entry), ctlsz = pc_le32(ba + entry + 8);
    int64_t ctl = (int64_t)entry + (int32_t)pc_le32(ba + entry + 12);
    if (pc_le32(ba + entry + 4) || offset % 0x100 || ctlsz < 0x708 || ctlsz > 0x900 ||
        ctl < 0 || !pc_span(region, (uint64_t)ctl, ctlsz) || pc_le32(ba + ctl) != 0x98761234) return false;
    uint32_t len = pc_le32(ba + ctl + 0x704);
    return pc_span(region_size, offset, len) &&
           pc_read_stage(ba + region + offset, len, ba + ctl, ctlsz, kind, out, local);
}

static bool pc_scan_bahs(const uint8_t *ba, size_t size) {
    if (size < 0x20) return true;
    uint32_t region_size = pc_le32(ba + 0x18), region = pc_le32(ba + 0x1c);
    if (!pc_span(size, region, region_size)) return true;
    for (size_t table = 0x20; table + 0x28 <= region; table += 4) {
        size_t bytes = pc_le32(ba + table);
        uint32_t count = pc_le32(ba + table + 4), kind = pc_le32(ba + table + 12);
        PcStage first;
        uint32_t local[3];
        if (!count || bytes < 8 + (uint64_t)count * 0x20 || !pc_span(region, table, bytes + 8) ||
            (kind > 1 && kind != 3) || !pc_bahs_stage(ba, region, region_size, table + 0x18, kind, &first, local)) continue;
        size_t programs = table + bytes, pbytes = pc_le32(ba + programs);
        uint32_t nprog = pc_le32(ba + programs + 4);
        if (!nprog || pbytes < 8 + (uint64_t)nprog * 16 || !pc_span(region, programs, pbytes)) continue;

        size_t at = table + 8;
        uint32_t records = 0;
        for (; records < count && pc_span(programs, at, 0x20); records++) {
            uint32_t len = pc_le32(ba + at);
            if (len < 0x20 || !pc_span(programs, at, len)) break;
            at += len;
        }
        if (records != count || at != programs) continue;
        size_t end = programs + pbytes;
        size_t row = programs + 8;
        uint32_t prev = 0;
        uint32_t rows = 0;
        for (; rows < nprog && pc_span(end, row, 16); rows++) {
            uint32_t len = pc_le32(ba + row), base = pc_le32(ba + row + 12);
            if (len < 16 || !pc_span(end, row, len) || base < prev || base > count || (!rows && base)) break;
            prev = base;
            row += len;
        }
        if (rows != nprog || row != end) continue;

        PcStage *vs = calloc(count, sizeof *vs), *fs = calloc(count, sizeof *fs);
        bool ok = vs && fs;
        at = table + 8;
        row = programs + 8;
        uint32_t base = 0;
        for (uint32_t i = 0; ok && i < nprog; i++) {
            row += pc_le32(ba + row);
            uint32_t limit = i + 1 == nprog ? count : pc_le32(ba + row + 12);
            uint32_t nv = 0, nf = 0;
            for (; ok && base < limit; base++, at += pc_le32(ba + at)) {
                kind = pc_le32(ba + at + 4);
                PcStage stage = {0};
                if (kind == 0) {
                    pc_bahs_stage(ba, region, region_size, at + 0x10, kind, &stage, NULL);
                    vs[nv++] = stage;
                } else if (kind == 1) {
                    pc_bahs_stage(ba, region, region_size, at + 0x10, kind, &stage, NULL);
                    fs[nf++] = stage;
                } else if (kind == 3 && pc_bahs_stage(ba, region, region_size, at + 0x10, kind, &stage, local)) {
                    ok = pc_add(stage, (PcStage){0}, local);
                }
            }
            for (uint32_t v = 0; ok && v < nv && v < nf; v++)
                if (vs[v].size && fs[v].size) ok = pc_add(vs[v], fs[v], NULL);
        }
        free(vs);
        free(fs);
        pc_bahs++;
        return ok;
    }
    return true;
}

static bool pc_scan_asset(const uint8_t *data, size_t size, void *arg) {
    unsigned depth = *(const unsigned *)arg;
    if (size < 4) return true;
    unsigned next = depth + 1;
    if (!depth) pc_files++;
    if (!memcmp(data, "Yaz0", 4)) {
        if (depth == 8 || size < 16 || data[4] >= PC_ASSET_LIMIT >> 24) return false;
        size_t n;
        uint8_t *decoded = yaz0_decode(data, size, &n);
        if (!decoded) return false;
        bool ok = pc_scan_asset(decoded, n, &next);
        free(decoded);
        return ok;
    }
    if (!memcmp(data, "SARC", 4)) return depth < 8 && sarc_visit_files(data, size, pc_scan_asset, &next);
    if (!memcmp(data, "BAHS", 4)) return pc_scan_bahs(data, size);
    const uint8_t *end = data + size - 3;
    while (data < end) {
        data = memchr(data, 'B', (size_t)(end - data));
        if (!data) break;
        size_t remaining = (size_t)(end - data) + 3;
        if (!memcmp(data, "BNSH", 4) && !pc_scan_bnsh(data, remaining)) return false;
        if (!memcmp(data, "BAHS", 4) && !pc_scan_bahs(data, remaining)) return false;
        data++;
    }
    return true;
}

// ------------------------------------------------------------------------------------------- translation (exec.c)
// exec.c compute_smem_fit with the GPU's limit (in words) as a parameter.
static void smem_fit(char *glsl, uint32_t bytes, uint32_t most) {
    static const char decl[] = "shared uint smem[12288];";
    char *d = glsl ? strstr(glsl, decl) : NULL;
    if (!d) return;
    uint32_t words = 1;
    uint32_t need = bytes && bytes <= 12288 * 4 ? (bytes + 3) / 4 : 12288;
    if (need == 12288 && most >= 12288) return;
    while (words < need) words <<= 1;
    while (words > 1 && words > most) words >>= 1;
    char num[8];
    snprintf(num, sizeof num, "%5u", words);
    memcpy(d + 17, num, 5);
    snprintf(num, sizeof num, "%5u", words - 1);
    for (char *m = glsl; (m = strstr(m, "& 12287u")) != NULL; m += 8) memcpy(m + 2, num, 5);
}

static void do_graphics(Worker *w, const PcStage *st, const ShaderKey *vk0, const ShaderKey *fk0, const char *what) {
    ShaderKey vk = *vk0, fk = *fk0;
    ShaderInfo *vi = maxwell_translate(st[0].code, st[0].size, STAGE_VERTEX, &vk), *fi = NULL;
    if (vi && vi->msl) {
        fk.vs_out_mask = vi->out_mask;
        fi = maxwell_translate(st[1].code, st[1].size, STAGE_FRAGMENT, &fk);
    }
    if (vi && vi->msl && fi && fi->msl) {
        emit_glsl(w, vi->msl, STAGE_VERTEX, what);
        emit_glsl(w, fi->msl, STAGE_FRAGMENT, what);
        atomic_fetch_add(&S.graphics, 1);
    } else {
        atomic_fetch_add(&S.translate_fail, 1);
        const ShaderInfo *failed = !vi || !vi->msl ? vi : fi;
        if (failed && atomic_fetch_add(&errs_shown, 1) < 12)
            fprintf(stderr, "[packer] translation failed (%s): %s\n", what, failed->error);
    }
    if (vi) maxwell_free(vi);
    if (fi) maxwell_free(fi);
}

static _Atomic int next_prog;
static int prog_limit;

static void *worker_main(void *arg) {
    Worker *w = arg;
    w->cc = ZSTD_createCCtx();
    snprintf(w->in, sizeof w->in, "%s/w%d.glsl", O.tmp, w->id);
    snprintf(w->spv, sizeof w->spv, "%s/w%d.spv", O.tmp, w->id);
    snprintf(w->log, sizeof w->log, "%s/w%d.log", O.tmp, w->id);
    ShaderKey vkey, fkey;
    memset(&vkey, 0, sizeof vkey);
    memset(&fkey, 0, sizeof fkey);
    vkey.glsl = fkey.glsl = 1;
    vkey.flip_y = fkey.flip_y = false;  // (exec.c pc_worker: the game sets window origin mode 1)
    vkey.depth_minus_one = true;        // (and leaves the depth mode at 0)
    for (int i; (i = atomic_fetch_add(&next_prog, 1)) < prog_limit;) {
        const PcProg *pp = &pc_progs[i];
        const PcStage *st = pp->stages;
        atomic_fetch_add(&S.programs, 1);
        char what[48];
        if (pp->local[0]) {
            snprintf(what, sizeof what, "compute #%d", i);
            ShaderKey key = {.glsl = 1, .split_compute_x = pp->local[0] == 1536 && pp->local[1] == 1 && pp->local[2] == 1};
            ShaderInfo *cs = maxwell_translate(st[0].code, st[0].size, STAGE_COMPUTE, &key);
            if (cs && cs->msl) {
                size_t len = strlen(cs->msl);
                char *copy = malloc(len + 1);
                for (int k = 0; k < O.nsmem; k++) {  // (the GPU's shared-memory limit changes the text: one module each)
                    memcpy(copy, cs->msl, len + 1);
                    smem_fit(copy, st[0].smem, O.smem_words[k]);
                    emit_glsl(w, copy, STAGE_COMPUTE, what);
                }
                free(copy);
                atomic_fetch_add(&S.compute, 1);
            } else {
                atomic_fetch_add(&S.translate_fail, 1);
                if (atomic_fetch_add(&errs_shown, 1) < 12)
                    fprintf(stderr, "[packer] compute translation failed (%s): %s\n", what, cs ? cs->error : "?");
            }
            if (cs) maxwell_free(cs);
            continue;
        }
        snprintf(what, sizeof what, "graphics #%d", i);
        do_graphics(w, st, &vkey, &fkey, what);
        // The settings' versions (data/shader-variants.bin) and fill versions (data/shader-fills.bin) of this program
        if (g_nvars || g_nfills) {
            uint64_t vh = variant_code_hash(st[0].code, st[0].size, STAGE_VERTEX), fh = 0;
            for (int v = 0; v < g_nvars + g_nfills; v++) {
                const VariantRec *r = v < g_nvars ? &g_vars[v] : &g_fills[v - g_nvars].prog;
                if (r->vh != vh) continue;
                if (!fh) fh = variant_code_hash(st[1].code, st[1].size, STAGE_FRAGMENT);
                if (r->fh != fh) continue;
                snprintf(what, sizeof what, "%s #%d", v < g_nvars ? "variant" : "fill", i);
                do_graphics(w, st, &r->vkey, &r->fkey, what);
            }
        }
    }
    ZSTD_freeCCtx(w->cc);
    return NULL;
}

// ----------------------------------------------------------------------------------------- extra: builtin + files
static const char *const BUILTINS[] = {"present.vert", "present.frag", "ui_hdr.frag", "post.vert", "smaa_edge.frag",
    "smaa_weight.frag", "smaa_blend.frag", "easu.frag", "hud_flush.frag", "hud_over.frag", "cas.frag", "fxaa.frag",
    "rcas.frag", "dlss_rcas.frag", "clear.vert", "clear.frag.none", NULL};

static void do_builtin(Worker *w) {
    char name[48];
    for (int i = 0; BUILTINS[i]; i++) {
        int stage = 0;
        const char *src = builtin_src(BUILTINS[i], &stage);
        if (!src) { fprintf(stderr, "[packer] no built-in shader %s\n", BUILTINS[i]); continue; }
        emit_glsl(w, src, stage, BUILTINS[i]);
        atomic_fetch_add(&S.builtin, 1);
    }
    for (const char *kinds = "fiu"; *kinds; kinds++)
        for (int i = 0; i < 8; i++) {
            snprintf(name, sizeof name, "clear.frag.%c%d", *kinds, i);
            int stage = 0;
            const char *src = builtin_src(name, &stage);
            if (!src) { fprintf(stderr, "[packer] no built-in shader %s\n", name); continue; }
            emit_glsl(w, src, stage, name);
            atomic_fetch_add(&S.builtin, 1);
        }
}

// <anything>.<vert|frag|comp>.glsl is that stage's GLSL; a bare <key>.glsl (ODYSSEY_DUMP_GLSL, cache/missed_shaders)
// takes its stage from the source (compute: local_size_*, vertex: gl_Position written, fragment otherwise)
static int infer_stage(const char *name, const char *src) {
    size_t n = strlen(name);
    if (n > 10 && !strcmp(name + n - 10, ".vert.glsl")) return STAGE_VERTEX;
    if (n > 10 && !strcmp(name + n - 10, ".frag.glsl")) return STAGE_FRAGMENT;
    if (n > 10 && !strcmp(name + n - 10, ".comp.glsl")) return STAGE_COMPUTE;
    if (strstr(src, "local_size_")) return STAGE_COMPUTE;
    if (strstr(src, "gl_Position") && !strstr(src, "gl_FragCoord") && !strstr(src, "gl_FragDepth") && !strstr(src, "out vec4 c0")) return STAGE_VERTEX;
    return STAGE_FRAGMENT;
}

static void do_glsl_dir(Worker *w, const char *dir) {
    DIR *d = opendir(dir);
    if (!d) { fprintf(stderr, "[packer] cannot read %s\n", dir); return; }
    int n = 0;
    for (struct dirent *e; (e = readdir(d));) {
        size_t l = strlen(e->d_name);
        if (l < 6 || strcmp(e->d_name + l - 5, ".glsl")) continue;
        char path[1400];
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        uint8_t *src;
        size_t sn;
        if (!slurp(path, &src, &sn)) continue;
        src[sn] = 0;
        emit_glsl(w, (const char *)src, infer_stage(e->d_name, (const char *)src), e->d_name);
        free(src);
        n++;
        atomic_fetch_add(&S.extra, 1);
    }
    closedir(d);
    fprintf(stderr, "[packer] %s: %d GLSL files\n", dir, n);
}

// ------------------------------------------------------------------------------------------------------------- main
static void usage(void) {
    fprintf(stderr,
        "offline_shader_packer: builds the PS5's cache/shaders.pack on a PC\n"
        "  --romfs FILE      RomFS image (extracted/romfs.bin)       --exefs DIR   NSO folder (extracted/exefs)\n"
        "  --out FILE        pack to write (cache/shaders.pack)      --append      add to FILE instead of replacing it\n"
        "  --variants FILE   data/shader-variants.bin                --fills FILE  data/shader-fills.bin\n"
        "  --glsl-dir DIR    also pack every *.glsl in DIR (repeatable; <name>.<vert|frag|comp>.glsl or <key>.glsl)\n"
        "  --glslang PATH    glslangValidator                        --tmp DIR     scratch folder (default /dev/shm or /tmp)\n"
        "  --jobs N          parallel workers (default: cores)       --level N     zstd level (default 15)\n"
        "  --vk12            target Vulkan 1.2 (SPIR-V 1.5) instead of 1.3\n"
        "  --smem LIST       compute shared-memory limits in bytes, comma separated (default 32768,65536)\n"
        "  --heap-base HEX   guest heap base in the GLSL (default 0x1240000000: the PS5's HEAP_BASE)\n"
        "  --heap-size HEX   (default 0xD0000000)\n"
        "  --limit N         only the first N game programs (testing)\n"
        "  --no-scan         skip the game files (only built-ins and --glsl-dir)   --no-builtin\n"
        "  --dump-glsl       keep each unique GLSL in <tmp>/glsl/\n"
        "  --verify FILE     check a pack as the game reads it (every record's checksum, zstd frame, whole SPIR-V); exit\n"
        "  --extract DIR     with --verify: write every Nth module (--every N, default 50) as DIR/<key>.spv for spirv-val\n");
}

static int key_cmp(const void *a, const void *b) { uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b; return x < y ? -1 : x > y; }
// --verify: what shaders.c pk_scan / cache_load check
static int verify_pack(const char *path, const char *extract, int every) {
    FILE *f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "cannot open %s\n", path); return 1; }
    long n = 0, bad = 0, dupkeys = 0;
    unsigned long long raw = 0, packed = 0;
    uint64_t *keys = malloc(sizeof(uint64_t) * (1 << 22));
    long nkeys = 0;
    PackRec r;
    ZSTD_DCtx *dc = ZSTD_createDCtx();
    while (fread(&r, sizeof r, 1, f) == 1) {
        if (r.magic != 0x314B5053 || !r.packed || r.packed > (64u << 20) || !r.words || r.words > (64u << 20)) { fprintf(stderr, "bad header at record %ld\n", n); bad++; break; }
        uint8_t *z = malloc(r.packed);
        uint32_t *d = malloc((size_t)r.words * 4);
        bool ok = z && d && fread(z, 1, r.packed, f) == r.packed && pk_check(z, r.packed) == r.check;
        if (ok) {
            size_t got = ZSTD_decompressDCtx(dc, d, (size_t)r.words * 4, z, r.packed);
            ok = !ZSTD_isError(got) && got == (size_t)r.words * 4 && spirv_whole(d, r.words);
        }
        if (!ok) { bad++; fprintf(stderr, "record %ld (key %016llx) is damaged\n", n, (unsigned long long)r.key); }
        else {
            raw += (unsigned long long)r.words * 4;
            if (nkeys < (1 << 22)) keys[nkeys++] = r.key;
            if (extract && every > 0 && n % every == 0) {
                char p[1200];
                snprintf(p, sizeof p, "%s/%016llx.spv", extract, (unsigned long long)r.key);
                FILE *o = fopen(p, "wb");
                if (o) { fwrite(d, 4, r.words, o); fclose(o); }
            }
        }
        packed += sizeof r + r.packed;
        free(z); free(d);
        n++;
    }
    qsort(keys, (size_t)nkeys, sizeof *keys, key_cmp);
    for (long i = 1; i < nkeys; i++) dupkeys += keys[i] == keys[i - 1];
    fprintf(stderr, "[verify] %s: %ld modules, %ld damaged, %ld repeated keys, %.1f MB raw, %.1f MB in the file\n", path, n, bad,
            dupkeys, (double)raw / 1e6, (double)packed / 1e6);
    fclose(f);
    return bad ? 1 : 0;
}

int main(int argc, char **argv) {
    setvbuf(stderr, NULL, _IOLBF, 0);
    {
        const char *vf = NULL, *ex = NULL;
        int every = 50;
        for (int i = 1; i + 1 < argc; i++) {
            if (!strcmp(argv[i], "--verify")) vf = argv[i + 1];
            if (!strcmp(argv[i], "--extract")) ex = argv[i + 1];
            if (!strcmp(argv[i], "--every")) every = atoi(argv[i + 1]);
        }
        if (vf) return verify_pack(vf, ex, every);
    }
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    O.jobs = ncpu > 0 ? (int)ncpu : 4;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        #define ARG(name) (!strcmp(a, name) && i + 1 < argc)
        if (ARG("--romfs")) O.romfs = argv[++i];
        else if (ARG("--exefs")) O.exefs = argv[++i];
        else if (ARG("--out")) O.out = argv[++i];
        else if (ARG("--variants")) O.variants = argv[++i];
        else if (ARG("--fills")) O.fills = argv[++i];
        else if (ARG("--glslang")) O.glslang = argv[++i];
        else if (ARG("--tmp")) O.tmp = argv[++i];
        else if (ARG("--jobs")) O.jobs = atoi(argv[++i]);
        else if (ARG("--level")) O.level = atoi(argv[++i]);
        else if (ARG("--limit")) O.limit = atoi(argv[++i]);
        else if (ARG("--heap-base")) O.gmem_base = strtoull(argv[++i], NULL, 16);
        else if (ARG("--heap-size")) O.gmem_size = strtoull(argv[++i], NULL, 16);
        else if (ARG("--glsl-dir")) { if (O.nglsl_dirs < 16) O.glsl_dirs[O.nglsl_dirs++] = argv[++i]; }
        else if (ARG("--smem")) {
            O.nsmem = 0;
            for (char *s = strtok(argv[++i], ","); s && O.nsmem < 8; s = strtok(NULL, ",")) O.smem_words[O.nsmem++] = (uint32_t)atoi(s) / 4;
        }
        else if (ARG("--verify") || ARG("--extract") || ARG("--every")) i++;
        else if (!strcmp(a, "--vk12")) O.vk12 = 1;
        else if (!strcmp(a, "--append")) O.append = 1;
        else if (!strcmp(a, "--no-scan")) O.scan = 0;
        else if (!strcmp(a, "--no-builtin")) O.builtin = 0;
        else if (!strcmp(a, "--dump-glsl")) O.dump_glsl = 1;
        else { usage(); return !strcmp(a, "--help") || !strcmp(a, "-h") ? 0 : 2; }
    }
    if (O.jobs < 1) O.jobs = 1;
    double t0 = now_s();
    char tmpdir[1024];
    {
        const char *base = O.tmp ? O.tmp : (access("/dev/shm", W_OK) == 0 ? "/dev/shm" : "/tmp");
        snprintf(tmpdir, sizeof tmpdir, "%s/odyssey-pack-%d", base, (int)getpid());
        mkdir(tmpdir, 0755);
        O.tmp = tmpdir;
        if (O.dump_glsl) { char p[1100]; snprintf(p, sizeof p, "%s/glsl", tmpdir); mkdir(p, 0755); }
    }
    seen_tab = calloc(SEEN_SIZE, sizeof *seen_tab);
    pc_seen = calloc(PC_SEEN_SIZE, sizeof *pc_seen);
    if (!seen_tab || !pc_seen) return 1;

    // the output: <out>.tmp (replaced at the end), or the pack itself when appending
    char outtmp[1100];
    {
        char dir[1100];
        snprintf(dir, sizeof dir, "%s", O.out);
        char *sl = strrchr(dir, '/');
        if (sl) { *sl = 0; mkdir(dir, 0755); }
    }
    if (O.append) {
        // (keys already in the pack are not made again)
        FILE *f = fopen(O.out, "rb");
        long n = 0;
        if (f) {
            PackRec r;
            while (fread(&r, sizeof r, 1, f) == 1 && r.magic == 0x314B5053) {
                if (fseek(f, (long)r.packed, SEEK_CUR)) break;
                seen_add(r.key);
                n++;
            }
            fclose(f);
        }
        atomic_store(&S.existing, n);
        fprintf(stderr, "[packer] appending to %s (%ld modules in it)\n", O.out, n);
        out_f = fopen(O.out, "ab");
    } else {
        snprintf(outtmp, sizeof outtmp, "%s.tmp", O.out);
        out_f = fopen(outtmp, "wb");
    }
    if (!out_f) { fprintf(stderr, "cannot write %s: %s\n", O.append ? O.out : outtmp, strerror(errno)); return 1; }
    setvbuf(out_f, NULL, _IOFBF, 1 << 20);

    maxwell_gmem_base = O.gmem_base;
    maxwell_gmem_size = O.gmem_size;
    fprintf(stderr, "[packer] guest heap in the GLSL: base 0x%llx size 0x%llx; %s; glslang %s; %d workers; zstd %d\n",
            (unsigned long long)maxwell_gmem_base, (unsigned long long)maxwell_gmem_size,
            O.vk12 ? "Vulkan 1.2" : "Vulkan 1.3", O.glslang, O.jobs, O.level);

    // 1. the game's programs
    if (O.scan) {
        g_vars = load_list(O.variants, VARIANT_MAGIC, sizeof(VariantRec), &g_nvars);
        g_fills = load_list(O.fills, FILLS_MAGIC, sizeof(FillRec), &g_nfills);
        for (int i = 0; i < g_nfills; i++) g_fills[i].fills &= 0xDu;
        fprintf(stderr, "[packer] %d settings' variants, %d fill-mode programs listed\n", g_nvars, g_nfills);
        unsigned depth = 0;
        bool ok = romfs_visit_files(O.romfs, pc_scan_asset, &depth);
        if (!ok) fprintf(stderr, "[packer] WARNING: scanning %s did not finish (missing or broken?)\n", O.romfs);
        static const char *const modules[] = {"rtld", "main", "sdk", "subsdk0"};
        for (size_t i = 0; i < sizeof modules / sizeof *modules; i++) {
            char path[1100];
            snprintf(path, sizeof path, "%s/%s", O.exefs, modules[i]);
            if (access(path, R_OK) == 0 && !nso_visit(path, pc_scan_asset, &depth))
                fprintf(stderr, "[packer] WARNING: scanning %s did not finish\n", path);
        }
        fprintf(stderr, "[packer] %d graphics and %d compute programs from %d BNSH and %d BAHS archives in %d files (%.1f s)\n",
                pc_n - pc_compute, pc_compute, pc_bnsh, pc_bahs, pc_files, now_s() - t0);
        if (!pc_n) fprintf(stderr, "[packer] WARNING: no programs found - is %s the game's RomFS image?\n", O.romfs);
    }
    prog_limit = O.limit > 0 && O.limit < pc_n ? O.limit : pc_n;

    // 2. translate + compile + pack, in parallel
    Worker *ws = calloc((size_t)O.jobs + 1, sizeof *ws);
    pthread_t *th = calloc((size_t)O.jobs, sizeof *th);
    for (int i = 0; i < O.jobs; i++) { ws[i].id = i; pthread_create(&th[i], NULL, worker_main, &ws[i]); }
    for (int last = -1; ; ) {
        struct timespec ts = {1, 0};
        nanosleep(&ts, NULL);
        int done = atomic_load(&next_prog);
        if (done >= prog_limit) break;
        if (done / 500 != last) {
            last = done / 500;
            double el = now_s() - t0;
            fprintf(stderr, "[packer] %d/%d programs, %ld modules (%.1f MB packed), %ld dups, %ld fail, %.0f s\n", done, prog_limit,
                    (long)S.written, (double)S.packed_bytes / 1e6, (long)S.dups, (long)(S.glslang_fail + S.translate_fail), el);
        }
    }
    for (int i = 0; i < O.jobs; i++) pthread_join(th[i], NULL);

    // 3. built-ins and extra GLSL (main thread, its own worker slot)
    Worker *w0 = &ws[O.jobs];
    w0->id = O.jobs;
    w0->cc = ZSTD_createCCtx();
    snprintf(w0->in, sizeof w0->in, "%s/x.glsl", O.tmp);
    snprintf(w0->spv, sizeof w0->spv, "%s/x.spv", O.tmp);
    snprintf(w0->log, sizeof w0->log, "%s/x.log", O.tmp);
    if (O.builtin) do_builtin(w0);
    for (int i = 0; i < O.nglsl_dirs; i++) do_glsl_dir(w0, O.glsl_dirs[i]);
    ZSTD_freeCCtx(w0->cc);

    if (fclose(out_f) != 0) { fprintf(stderr, "write error on the pack: %s\n", strerror(errno)); return 1; }
    if (!O.append) {
        if (rename(outtmp, O.out) != 0) { fprintf(stderr, "cannot rename %s: %s\n", outtmp, strerror(errno)); return 1; }
    }
    struct stat st;
    long long size = stat(O.out, &st) == 0 ? (long long)st.st_size : -1;
    fprintf(stderr,
        "\n[packer] DONE in %.1f s\n"
        "  game programs scanned : %ld (%d graphics + %d compute found)\n"
        "  graphics translations : %ld (default + settings variants + fill versions)\n"
        "  compute shaders       : %ld (x%d shared-memory limits)\n"
        "  built-in shaders      : %ld, extra GLSL files: %ld\n"
        "  modules with the heap base 0x%llx in their GLSL: %ld\n"
        "  translation failures  : %ld, glslang failures: %ld\n"
        "  duplicate sources     : %ld (same stage+GLSL: one module)\n"
        "  SPIR-V modules written: %ld (%.1f MB raw -> %.1f MB packed, zstd %d)\n"
        "  pack file             : %s, %lld bytes (%.1f MB)\n",
        now_s() - t0, (long)S.programs, pc_n - pc_compute, pc_compute, (long)S.graphics, (long)S.compute, O.nsmem,
        (long)S.builtin, (long)S.extra, (unsigned long long)O.gmem_base, (long)S.gmem, (long)S.translate_fail, (long)S.glslang_fail, (long)S.dups, (long)S.written,
        (double)S.in_bytes / 1e6, (double)S.packed_bytes / 1e6, O.level, O.out, size, (double)size / 1e6);
    // scratch
    {
        char cmd[1200];
        snprintf(cmd, sizeof cmd, "rm -rf '%s'", tmpdir);
        if (!O.dump_glsl && system(cmd)) {}
    }
    return S.glslang_fail || S.translate_fail ? 3 : 0;
}
