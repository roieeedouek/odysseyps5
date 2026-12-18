// NSO loading, relocation, and symbol resolution.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "codemod.h"
#include "codemod_sites.h"  // (a code mod's entry sites: an import it hooks goes through its site)
#include "rt.h"
#include "code_patches.h"
#include "romfs_read.h"
#include "odyssey_v141.h"

Module g_modules[5];
int g_nmodules;
Game g_game;

// main's build id (NSO header +0x40, first 8 bytes) -> the game
// dev: a version that doesn't run yet - only with ODYSSEY_DEV_VERSIONS=1 (players get the setup's and the start's "only
// 1.0.0" instead of a crash)
static const struct { Game game; const char *name; uint8_t id[8]; bool dev; } KNOWN_GAMES[] = {
    {GAME_ODYSSEY, "Super Mario Odyssey v1.0.0", {0x3c, 0xa1, 0x2d, 0xfa, 0xaf, 0x9c, 0x82, 0xda}, false},
    {GAME_ODYSSEY, "Super Mario Odyssey v1.4.1", {0xb4, 0x24, 0xbe, 0x15, 0x0a, 0x8e, 0x7d, 0x78}, false},
};
static bool known(unsigned i) { return !KNOWN_GAMES[i].dev || getenv("ODYSSEY_DEV_VERSIONS"); }

enum { DT_NULL = 0, DT_PLTRELSZ = 2, DT_HASH = 4, DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7, DT_RELASZ = 8,
       DT_JMPREL = 23, DT_INIT_ARRAY = 25, DT_FINI_ARRAY = 26, DT_INIT_ARRAYSZ = 27, DT_FINI_ARRAYSZ = 28 };
enum { R_ABS64 = 257, R_GLOB_DAT = 1025, R_JUMP_SLOT = 1026, R_RELATIVE = 1027 };

typedef struct { uint32_t name; uint8_t info, other; uint16_t shndx; uint64_t value, size; } Elf64Sym;
typedef struct { uint64_t off, info; int64_t addend; } Elf64Rela;

size_t rt_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen);  // (also code_patches.c)
static size_t lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen) { return rt_lz4_decompress(src, srclen, dst, dstlen); }
size_t rt_lz4_decompress(const uint8_t *src, size_t srclen, uint8_t *dst, size_t dstlen) {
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

static uint8_t *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    long size = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    uint8_t *p = size > 0 && fseek(f, 0, SEEK_SET) == 0 ? malloc((size_t)size) : NULL;
    if (p && fread(p, 1, (size_t)size, f) != (size_t)size) { free(p); p = NULL; }
    fclose(f);
    if (p) *len = (size_t)size;
    return p;
}

// The bytes load_nso makes of an NSO: as long as its size, from its header (0: not an NSO, or unreadable)
static uint64_t nso_size(const char *path) {
    uint8_t h[0x40];
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(h, 1, sizeof h, f);
    fclose(f);
    if (n < sizeof h || memcmp(h, "NSO0", 4)) return 0;
    uint32_t mem_off, size, bss;
    memcpy(&mem_off, h + 0x14 + 0x10 * 2, 4);  // (the data segment's header: file offset, memory offset, size)
    memcpy(&size, h + 0x18 + 0x10 * 2, 4);
    memcpy(&bss, h + 0x3C, 4);
    return ((uint64_t)mem_off + size + bss + 0x3FFF) & ~0x3FFFull;  // (load_nso's, to the byte)
}
uint64_t loader_nso_size(const char *path) { return nso_size(path); }

bool nso_visit_segments(const char *path, RomfsFileVisitor visit, void *arg) {
    size_t size;
    uint8_t *raw = read_file(path, &size);
    if (!raw) return false;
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

// A code mod's rtld image (rtld.c): loaded as data, never run, and not one of g_modules (dispatch_init needs game code for
// each of those). One, the boot's.
static struct { const char *name, *path; uint64_t base; } g_extra_module;

void loader_add_module(const char *name, const char *path, uint64_t base) {
    g_extra_module.name = name;
    g_extra_module.path = path;
    g_extra_module.base = base;
}

// A code mod's rtld image (rt.h RTLD_BASE): loaded as data, never run, and not one of g_modules (dispatch_init needs game
// code for each of those). One, the boot's.
typedef struct {
    bool loaded;
    uint64_t base, size, text_off, text_size, ro_off, ro_size, data_off, data_size;
} LoadedImage;
static LoadedImage g_rtld;
bool loader_rtld_image(uint64_t *base, uint64_t *size, uint64_t *text_off, uint64_t *text_size, uint64_t *ro_off,
                       uint64_t *ro_size, uint64_t *data_off, uint64_t *data_size) {
    if (!g_rtld.loaded) return false;
    *base = g_rtld.base, *size = g_rtld.size, *text_off = g_rtld.text_off, *text_size = g_rtld.text_size;
    *ro_off = g_rtld.ro_off, *ro_size = g_rtld.ro_size, *data_off = g_rtld.data_off, *data_size = g_rtld.data_size;
    return true;
}
static void load_nso_image(Module *m, const char *path, uint64_t base, bool codemod_pages);

static void load_nso(Module *m, const char *path, uint64_t base) {
    load_nso_image(m, path, base, m->codemod);
}

static void load_nso_image(Module *m, const char *path, uint64_t base, bool codemod_pages) {
    size_t len;
    uint8_t *raw = read_file(path, &len);
    if (!raw || memcmp(raw, "NSO0", 4)) FATAL("cannot load %s\n", path);
    uint32_t flags = *(uint32_t *)(raw + 0xC);
    uint32_t seg[3][3];  // file_off, mem_off, size
    for (int i = 0; i < 3; i++) memcpy(seg[i], raw + 0x10 + i * 0x10, 12);
    uint32_t bss = *(uint32_t *)(raw + 0x3C);
    uint64_t size = (seg[2][1] + seg[2][2] + bss + 0x3FFF) & ~0x3FFFull;
    // Inside the guest window: zero-filled, read/write. Before any byte of the image is written there - on the PS5 the
    // window is backed lazily, in 64 KiB units of direct memory, and the segments below are copied into it
    // (plat_commit is a no-op where the whole window is backed from the start). The file itself is read into a malloc'd
    // buffer (read_file), never straight into the window, so no kernel read() meets an unbacked page here.
    plat_commit(base, size);
    // A code mod (rtld.c): the image is shared memory, so LibHakkun's RW aliases (svc 0x74) are the same pages
    (void)codemod_pages;
    if (rtld_on() && !plat_share(base, size)) FATAL("%s: its pages can't be shared for the code mod's aliases\n", path);
    for (int i = 0; i < 3; i++) {
        uint32_t csize = *(uint32_t *)(raw + 0x60 + i * 4);
        uint8_t *dst = (uint8_t *)base + seg[i][1];
        if (flags & (1 << i)) {
            size_t got = lz4_decompress(raw + seg[i][0], csize, dst, seg[i][2]);
            if (got != seg[i][2]) FATAL("lz4 %s seg %d: %zu != %u\n", path, i, got, seg[i][2]);
        } else {
            memcpy(dst, raw + seg[i][0], seg[i][2]);
        }
    }
    memcpy(m->build_id, raw + 0x40, sizeof m->build_id);
    free(raw);
    m->base = base;
    m->size = size;
    m->text_off = seg[0][1]; m->text_size = seg[0][2];
    m->ro_off = seg[1][1];   m->ro_size = seg[1][2];
    m->data_off = seg[2][1]; m->data_size = seg[2][2] + bss;

    uint32_t mod0 = *(uint32_t *)(base + 4);
    uint64_t mod = base + mod0;
    m->dynamic = mod + *(int32_t *)(mod + 4);
    m->nsyms = 0;  // (a module with no DT_HASH, e.g. a code mod: no exported symbols)
    for (uint64_t *d = (uint64_t *)m->dynamic; d[0] != DT_NULL; d += 2) {
        switch (d[0]) {
        case DT_SYMTAB: m->symtab = base + d[1]; break;
        case DT_STRTAB: m->strtab = base + d[1]; break;
        case DT_HASH: m->nsyms = *(uint32_t *)(base + d[1] + 4); break;
        case 12: m->init = base + d[1]; break;  // DT_INIT
        case 13: m->fini = base + d[1]; break;  // DT_FINI
        case DT_INIT_ARRAY: m->init_array = base + d[1]; break;
        case DT_INIT_ARRAYSZ: m->init_array_sz = d[1]; break;
        case DT_FINI_ARRAY: m->fini_array = base + d[1]; break;
        case DT_FINI_ARRAYSZ: m->fini_array_sz = d[1]; break;
        }
    }
    LOG("loaded %-7s at %llx size %llx syms %llu\n", m->name, base, size, m->nsyms);
}

// rtld (a code mod's, rt.h RTLD_BASE): its image as data - no relocations (it resolves its own symbols; it is not run),
// no g_modules entry. Its pages are outside the window, so it is committed as host memory there.
static Module g_rtld_module;  // (rtld.c's list holds it; not one of g_modules: it has no game code)
Module *loader_rtld_module(void) { return g_rtld.loaded ? &g_rtld_module : NULL; }
static void load_rtld(const char *path, uint64_t base) {
    Module m;
    memset(&m, 0, sizeof m);
    m.name = "rtld";
    uint64_t size = nso_size(path);
    if (!size || !base) return;  // (no rtld slot below the game this boot - macOS, rt.h RTLD_BASE: rtld.c's why)
    if (base + size > GUEST_LO) {
        LOG("[rtld] %s: its slot %#llx+%#llx is past the window's start\n", path, (unsigned long long)base,
            (unsigned long long)size);
        return;
    }
    // (the rtld slot is in the host reservation, below the guest's view: load_nso_image shares and fills it)
    load_nso_image(&m, path, base, false);
    m.base = base;
    free((void *)m.file);
    m.file = NULL;
    g_rtld_module = m;
    g_rtld = (LoadedImage){true, base, size, m.text_off, m.text_size, m.ro_off, m.ro_size, m.data_off, m.data_size};
}

static uint64_t module_base(const char *name) {
    if (!strcmp(name, "main")) return MAIN_BASE;
    if (!strcmp(name, "subsdk0")) return SUBSDK0_BASE;
    if (!strcmp(name, "sdk")) return SDK_BASE;
    return 0;
}

uint64_t loader_peek_base(const char *name) { return module_base(name); }

// The game behind an NSO file, from its header alone (before anything is loaded): GAME_OTHER if unknown or unreadable.
Game loader_peek_game(const char *nso_path) {
    uint8_t h[0x48];
    FILE *f = fopen(nso_path, "rb");
    if (!f) return GAME_OTHER;
    size_t n = fread(h, 1, sizeof h, f);
    fclose(f);
    if (n != sizeof h || memcmp(h, "NSO0", 4)) return GAME_OTHER;
    for (unsigned i = 0; i < sizeof KNOWN_GAMES / sizeof KNOWN_GAMES[0]; i++)
        if (!memcmp(h + 0x40, KNOWN_GAMES[i].id, sizeof KNOWN_GAMES[i].id) && known(i)) return KNOWN_GAMES[i].game;
    return GAME_OTHER;
}

static Game detect_game(const Module *main) {
    for (unsigned i = 0; i < sizeof KNOWN_GAMES / sizeof KNOWN_GAMES[0]; i++)
        if (!memcmp(main->build_id, KNOWN_GAMES[i].id, sizeof main->build_id) && known(i)) {
            LOG("game: %s\n", KNOWN_GAMES[i].name);
            return KNOWN_GAMES[i].game;
        }
    const uint8_t *b = main->build_id;
    LOG("game: unknown (main build id %02x%02x%02x%02x%02x%02x%02x%02x)\n", b[0], b[1], b[2], b[3], b[4], b[5], b[6],
        b[7]);
    return GAME_OTHER;
}

static Elf64Sym *sym(Module *m, uint64_t i) { return (Elf64Sym *)m->symtab + i; }
static const char *symname(Module *m, Elf64Sym *s) { return (const char *)(m->strtab + s->name); }

// Name -> address of every symbol the loaded modules define; the first module (in lookup order) defining a name wins,
// as in the search below. Odyssey's modules define 120k names: searching them one by one for each relocation took
// minutes. Built by loader_load once all modules are in; the names point into the modules' string tables.
typedef struct { const char *name; uint64_t addr; } SymSlot;
static SymSlot *g_symindex;
static uint64_t g_symmask;

static uint64_t name_hash(const char *s) {  // FNV-1a
    uint64_t h = 0xcbf29ce484222325ull;
    while (*s) h = (h ^ (uint8_t)*s++) * 0x100000001b3ull;
    return h;
}

static void build_symbol_index(void) {
    uint64_t n = 0, cap = 1;
    for (int mi = 0; mi < g_nmodules; mi++) n += g_modules[mi].nsyms;
    while (cap < 2 * n) cap <<= 1;
    g_symindex = calloc(cap, sizeof *g_symindex);
    if (!g_symindex) return;  // (the search below still works)
    g_symmask = cap - 1;
    for (int mi = 0; mi < g_nmodules; mi++) {
        Module *m = &g_modules[mi];
        for (uint64_t i = 1; i < m->nsyms; i++) {
            Elf64Sym *s = sym(m, i);
            if (!s->shndx) continue;
            const char *nm = symname(m, s);
            uint64_t h = name_hash(nm) & g_symmask;
            while (g_symindex[h].name && strcmp(g_symindex[h].name, nm)) h = (h + 1) & g_symmask;
            if (!g_symindex[h].name) g_symindex[h] = (SymSlot){nm, m->base + s->value};
        }
    }
}

bool loader_main_is_v141(void) {
    static const uint8_t v141[8] = {0xb4, 0x24, 0xbe, 0x15, 0x0a, 0x8e, 0x7d, 0x78};
    const Module *main = loader_module("main");
    return main && !memcmp(main->build_id, v141, sizeof v141);
}

// 1.4.1's main has no symbols for the game's own functions: the matched addresses (runtime/odyssey_v141.h)
static uint64_t v141_symbol(const char *name) {
    if (!loader_main_is_v141()) return 0;
    for (size_t i = 0; i < sizeof ODYSSEY_V141_SYMS / sizeof ODYSSEY_V141_SYMS[0]; i++)
        if (!strcmp(ODYSSEY_V141_SYMS[i].name, name)) return ODYSSEY_V141_SYMS[i].addr;
    return 0;
}

uint64_t loader_find_symbol(const char *name) {
    if (g_symindex) {
        for (uint64_t h = name_hash(name) & g_symmask; g_symindex[h].name; h = (h + 1) & g_symmask)
            if (!strcmp(g_symindex[h].name, name)) return g_symindex[h].addr;
        return v141_symbol(name);
    }
    for (int mi = 0; mi < g_nmodules; mi++) {
        Module *m = &g_modules[mi];
        for (uint64_t i = 1; i < m->nsyms; i++) {
            Elf64Sym *s = sym(m, i);
            if (s->shndx && !strcmp(symname(m, s), name)) return m->base + s->value;
        }
    }
    return v141_symbol(name);
}

const char *loader_symbol_at(uint64_t addr, uint64_t *offset) {
    const char *best = NULL;
    uint64_t best_addr = 0;
    for (int mi = 0; mi < g_nmodules; mi++) {
        Module *m = &g_modules[mi];
        if (addr < m->base || addr >= m->base + m->size) continue;
        for (uint64_t i = 1; i < m->nsyms; i++) {
            Elf64Sym *s = sym(m, i);
            uint64_t a = m->base + s->value;
            if (s->shndx && (s->info & 0xF) == 2 && a <= addr && a > best_addr) {
                best = symname(m, s);
                best_addr = a;
            }
        }
    }
    if (offset) *offset = addr - best_addr;
    return best;
}

// A loaded module's data of this boot (its .data and bss: what a host-provided data symbol's address may be)
static bool in_guest_data(uint64_t a) {
    for (int i = 0; i < g_nmodules; i++) {
        const Module *m = &g_modules[i];
        if (a >= m->base + m->data_off && a < m->base + m->size) return true;
    }
    return false;
}

// Host-provided DATA symbols: a module that imports one of these as an object gets this guest address instead of a host
// stub (a stub's address is code: a data import read through it reads host memory). The table and its reboot reset are
// runtime/loader_hostdata.c (codemod.h loader_set_host_data); runtime/rtld.c's nn::ro::detail::g_pAutoLoadList is the
// entry.
//
// On the console rtld's own exported definition preempts the modules': LibHakkun defines g_pAutoLoadList and exports it, and
// rtld is first in lookup order, so the mod's GOT points at rtld's list. That is why an entry is checked in resolve()
// BEFORE the modules' own symbols: a host-provided data symbol preempts every module's definition, for every module's
// references (the mod's own included), and is never a host stub instead.
//
// An address in a module of this boot is that module's storage (what fills it, a module's init, runs after the mod's
// relocation: main.c's order); nothing runs a FATAL for a wrong one (the player gets the game without the mod, loader_load).
static bool host_data_at(const char *name, uint64_t *out) {
    uint64_t a = loader_host_data(name);
    if (!a) return false;
    // the runtime's own object (hle_alloc'd by whoever registered it: it fills it) or a loaded module's data
    if (!(a >= HLE_HEAP && a < HLE_HEAP + HLE_HEAP_SIZE) && !in_guest_data(a)) {
        LOG("[codemod] the runtime data symbol %s is at %#llx: not in a loaded module's data or the HLE heap\n", name,
            (unsigned long long)a);
        return false;
    }
    *out = a;
    return true;
}

// (tests) The address a name in the runtime's table resolves to, 0: none (tests/codemod_test.c's)
uint64_t loader_test_host_data(const char *name) {
    uint64_t a = 0;
    return host_data_at(name, &a) ? a : 0;
}


// A code mod's imports, each once (relocate passes both relocation tables): name, where it came from, the guest address.
static void log_import(const Module *m, const char *name, bool object, const char *from, uint64_t addr) {
    LOG("[codemod] %s import %s%s from the %s: %#llx\n", m->name, object ? "data " : "", name, from, (unsigned long long)addr);
}

static uint64_t resolve(Module *m, uint32_t symidx) {
    Elf64Sym *s = sym(m, symidx);
    const char *name = symname(m, s);
    // A host-provided data symbol first: on the console rtld's own exported definition of g_pAutoLoadList preempts the
    // mod's, rtld being first in lookup order (the comment above host_data_at). Before every module's definition, for
    // every module's references, the mod's own included; never a host stub.
    // (defined in this module or not: LibHakkun's own definition is exactly the one to preempt. The object's address;
    // relocate() adds the entry's addend.)
    {
        uint64_t a;
        if (host_data_at(name, &a)) {
            if (m->codemod || in_guest_data(a)) log_import(m, name, true, "runtime", a);
            return a;
        }
    }
    if (s->shndx) {
        // A code mod this boot: rtld's own lookup - a global symbol is the first loaded module's that defines it (main
        // before the sdk), as on the console. The sdk's sized operator delete goes through its PLT to operator delete,
        // which is main's there (the game's heap) and the sdk's own here otherwise - a mod that allocates with main's new
        // and frees with that delete then frees on the wrong heap. Without a code mod: the module's own, as before.
        if (rtld_on() && (s->info >> 4) != 0) {  // (not STB_LOCAL)
            uint64_t a = loader_find_symbol(name);
            if (a) return a;
        }
        return m->base + s->value;
    }
    bool object = (s->info & 0xF) == 1;
    HostFn impl = hle_lookup_impl(name);
    if (impl) {
        // (a code mod's entry site there - the mod hooks the SDK's own function: the import goes through the site's live
        // check, whose original body is this host implementation (tools/gen.py). Without a code mod: no sites, as before.)
        uint64_t real = codemod_site_count() ? loader_find_symbol(name) : 0;
        if (real && codemod_site_original(real)) return real;
        uint64_t a = hle_register(name, impl);  // host implementation wins over the guest SDK's
        return a;
    }
    uint64_t a = loader_find_symbol(name);
    if (a) {
        return a;
    }
    if ((s->info >> 4) == 2) return 0;  // weak undefined
    if (object) {                        // an object: a host stub would be read as data
        if (m->codemod) LOG("[codemod] %s: no definition of the data import %s (left 0)\n", m->name, name);
        return 0;
    }
    a = hle_register(name, NULL);
    if (m->codemod) log_import(m, name, object, "host stub", a);
    return a;
}

static void relocate(Module *m) {
    uint64_t rela = 0, relasz = 0, jmprel = 0, pltsz = 0;
    for (uint64_t *d = (uint64_t *)m->dynamic; d[0] != DT_NULL; d += 2) {
        if (d[0] == DT_RELA) rela = m->base + d[1];
        if (d[0] == DT_RELASZ) relasz = d[1];
        if (d[0] == DT_JMPREL) jmprel = m->base + d[1];
        if (d[0] == DT_PLTRELSZ) pltsz = d[1];
    }
    int unresolved = 0;
    for (int pass = 0; pass < 2; pass++) {
        Elf64Rela *r = (Elf64Rela *)(pass ? jmprel : rela);
        uint64_t n = (pass ? pltsz : relasz) / sizeof(Elf64Rela);
        for (uint64_t i = 0; i < n; i++) {
            uint64_t *where = (uint64_t *)(m->base + r[i].off);
            uint32_t type = (uint32_t)r[i].info, si = r[i].info >> 32;
            switch (type) {
            case R_RELATIVE: *where = m->base + r[i].addend; break;
            case R_ABS64:
            case R_GLOB_DAT:
            case R_JUMP_SLOT: {
                uint64_t s = resolve(m, si);
                *where = s ? s + r[i].addend : 0;
                if (s >= HLE_BASE && s < HLE_BASE + HLE_SIZE) unresolved++;
                break;
            }
            default: FATAL("%s: reloc type %u\n", m->name, type);
            }
        }
    }
    LOG("relocated %-5s (%d imports bound to host stubs)\n", m->name, unresolved);  // (a code mod's: each one, below)
    if (!m->codemod) return;
    // A code mod's imports that can't run: the ones bound to a host stub (no implementation: dispatch's UNIMPLEMENTED,
    // which returns 0) and the undefined ones left 0. Some are expected (the mod only calls them on paths it may not
    // take), so this is not fatal - but it is one loud line per import and a count, not the mod's own 30 stub-laden
    // entries in the log alone.
    int stubs = 0, zeros = 0;
    for (int pass = 0; pass < 2; pass++) {
        Elf64Rela *r = (Elf64Rela *)(pass ? jmprel : rela);
        uint64_t n = (pass ? pltsz : relasz) / sizeof(Elf64Rela);
        for (uint64_t i = 0; i < n; i++) {
            uint32_t type = (uint32_t)r[i].info;
            if (type != R_ABS64 && type != R_GLOB_DAT && type != R_JUMP_SLOT) continue;
            Elf64Sym *s = sym(m, r[i].info >> 32);
            const char *name = symname(m, s);
            uint64_t a = *(uint64_t *)(uintptr_t)(m->base + r[i].off);
            a -= r[i].addend;
            if (a >= HLE_BASE && a < HLE_BASE + HLE_SIZE) {
                // (a stub, unless the runtime has the implementation: hle_register gives one address per name, and a stub
                // and an implementation are the same entry - never both, for the same name)
                LOG("[codemod] %s: the import %s%s is a host stub (no implementation: it returns 0)\n", m->name,
                    (s->info & 0xF) == 1 ? "data " : "", name);
                stubs++;
            } else if (!a && !s->shndx) {
                LOG("[codemod] %s: the import %s%s isn't defined here (left 0)\n", m->name, (s->info & 0xF) == 1 ? "data " : "",
                    name);
                zeros++;
            }
        }
    }
    if (stubs || zeros)
        LOG("[codemod] %s: %d of its imports are host stubs with no implementation and %d are left 0 (it may not run)\n",
            m->name, stubs, zeros);
}

void loader_load(const char *exefs) {
    char path[1024];
    free(g_symindex);  // (a reboot: its names were in the wiped modules)
    g_symindex = NULL;
    // (which code mod runs: main.c's boot scanned for it before choosing the library, and may have turned it off -
    // codemod_off, the library being the vanilla one; scanning again here would undo that)
    const CodeModState *cm = codemod_state();
    bool subsdk4 = cm->mod && cm->base;
    // in rtld's load (and symbol lookup) order: main, subsdk0, subsdk4 (a code mod), sdk; the bases are the ones
    // `make gen` used (Makefile)
    static const struct { const char *name; uint64_t base; bool optional; } mods[] = {
        {"main", MAIN_BASE, false}, {"subsdk0", SUBSDK0_BASE, true}, {"sdk", SDK_BASE, false}};
    // A code mod is a module as rtld has them, between subsdk0 and sdk (LibHakkun sorts them by base: index 0 rtld, 1
    // main, the last sdk; codemod.h). Its build id is all zeros, so what it is comes from its file (the mod's hash); its
    // name says where it is.
    struct { const char *name, *file; uint64_t base; bool optional, codemod; } order[4];
    int n = 0;
    for (unsigned i = 0; i < sizeof mods / sizeof mods[0]; i++) {
        if (subsdk4 && i == 2) order[n++] = (typeof(order[0])){"subsdk4", cm->path, cm->base, false, true};
        order[n++] = (typeof(order[0])){mods[i].name, NULL, mods[i].base, mods[i].optional, false};
    }
    // The mod's own size, where codemod.h's rule put it (codemod_scan checked its worst case): its image has to end at or
    // before SDK_BASE (the sdk starts after it, and is the module list's last), be at most SUBSDK4_MAX bytes, and be
    // within B / BL reach (+-128 MB) of main and of sdk. A mod that doesn't fit doesn't load: the game runs without it,
    // never a FATAL (the player can't do anything about it).
    if (subsdk4) {
        char why[400] = "";
        uint64_t mod_size = loader_nso_size(cm->path);
        if (!subsdk4_fits(cm->base, mod_size, why, sizeof why)) {
            LOG("[codemod] %s can't be loaded: subsdk4 at %#llx, %llu KB: %s", cm->mod->name, (unsigned long long)cm->base,
                (unsigned long long)(mod_size >> 10), why);
            subsdk4 = false;
        }
    }
    if (!subsdk4 && cm->mod && cm->why[0]) LOG("[codemod] %s can't be loaded: %s", cm->mod->name, cm->why);
    // rtld, for a code mod's module list (rtld.c: a data image below the window, at the list's index 0): before the game's.
    g_extra_module.name = g_extra_module.path = NULL;
    rtld_prepare(exefs, subsdk4);
    if (subsdk4) loader_add_module("rtld", rtld_image_path(), RTLD_BASE);
    g_rtld.loaded = false;  // (none loaded this boot)
    if (g_extra_module.name && g_extra_module.path) {
        FILE *f = fopen(g_extra_module.path, "rb");
        if (f) {
            fclose(f);
            load_rtld(g_extra_module.path, g_extra_module.base);
        } else {
            LOG("[rtld] %s: missing\n", g_extra_module.path);
        }
        g_extra_module.name = g_extra_module.path = NULL;
    }
    for (int i = 0; i < n; i++) {
        if (order[i].codemod && !subsdk4) continue;  // (one that doesn't fit: left out, above)
        Module *m = &g_modules[g_nmodules];  // (first: its file, and the code mod's own pages of its image, before it loads)
        m->name = order[i].name;             // (nothing else: the last boot's flags aren't this one's)
        m->codemod = order[i].codemod;
        if (order[i].file) snprintf(path, sizeof path, "%s", order[i].file);
        else snprintf(path, sizeof path, "%s/%s", exefs, order[i].name);
        FILE *f = fopen(path, "rb");
        if (f) fclose(f);
        else if (order[i].optional) continue;
        if (!strcmp(order[i].name, "main")) {  // (with the switched-on IPS / pchtxt patches: the game code was built from the same)
            const char *p = code_patches_main(path);
            if (!p) FATAL("a code mod's patched copy of main couldn't be made (see the [code mods] lines above)\n");
            snprintf(path, sizeof path, "%s", p);
        }
        g_nmodules++;
        free((void *)m->file), m->file = strdup(path);  // (after a reboot: the last one's)
        load_nso(m, path, order[i].base);
    }
    g_game = detect_game(&g_modules[0]);
    build_symbol_index();
    for (int i = 0; i < g_nmodules; i++) relocate(&g_modules[i]);
    // The mod's g_pAutoLoadList, after the relocation that bound its references (rtld.c): the list, before any of it runs.
    if (!rtld_register_host_data()) rtld_reset();
}
