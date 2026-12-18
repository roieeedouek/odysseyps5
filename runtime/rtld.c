// rtld's side of a code mod (docs/smoo-plus.md; runtime/codemod.h). A code mod is a LibHakkun module: its
// DT_INIT is LibHakkun's __module_entry__, which begins with ro::RoUtil::initModuleList - it walks rtld's module list
// (nn::ro::detail::g_pAutoLoadList: every module's RoModule node on a circular doubly linked list whose sentinel is the list
// object itself), sorts it by base (index 0 rtld, 1 main, the last sdk) and finds its own modules through its node's hash
// tables (GetSymbolByName: DT_HASH or DT_GNU_HASH, dynsym, strtab). On the console rtld builds all that as it loads the
// modules; this runtime doesn't run rtld, so when a code mod is loaded this file is rtld:
//   - the game's own rtld image (exefs/rtld) loaded as data below main, at the list's index 0 (rtld_prepare);
//   - its RW aliases (LibHakkun maps one of every module's .text and .rodata, svcMapProcessMemory: kernel.c) and the
//     nodes it finds through them, filled as rtld's RoModule::Initialize does (rtld_build, after the modules' relocation
//     and before the mod's DT_INIT).
// LibHakkun's sources are the reference: hk/ro/RoUtil.cpp and hk/init/module.cpp (the list and the sort), rtld/RoModule.h
// (the node's layout) and src/rtld/RoModule.cpp (Initialize), hk/ro/RoModule.cpp (findRanges, findBuildId, mapRw).
//
// Nothing here runs without a code mod: vanilla loads no rtld image, lists no pages and builds no list.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "codemod.h"
#include "hle.h"
#include "kernel.h"  // kernel_query_type (where the alias goes)
#include "rt.h"

// Where the game's rtld image goes with a code mod: below main, in a slot of its own (rt.h RTLD_BASE, RTLD_SIZE), so it
// sorts first (LibHakkun's index 0) and main stays index 1. rtld is a 7 KB NSO on 1.0.0 and 1.4.1.
#ifndef __APPLE__
_Static_assert(RTLD_BASE + RTLD_SIZE <= MAIN_BASE, "rtld's slot is below main's");
#endif
// (macOS: RTLD_BASE is where platform/macos.c's scan found a free 16 MB below the game - 0 when there was none, and then
// the code mod doesn't run this boot. Checked at the boot, rtld_build, as the constant is on Linux and Windows.)

// ---- the node rtld has for a module (nn::ro::detail::RoModule; AArch64, __RTLD_PAST_19XX__ not defined)
// (the test compiles .refs/w5/ro_proof.c' static_asserts of the same offsets and sizeof against LibHakkun's header)
typedef struct __attribute__((aligned(8))) RoModule {
    uint64_t next, prev;     // 0x00, 0x08  nn::util::IntrusiveListBaseNode (and padding: see the _Static_asserts)
    uint64_t p_plt;          // 0x10        m_pPlt (DT_JMPREL)
    uint64_t p_dyn;          // 0x18        m_pDyn (DT_RELA / DT_REL)
    uint64_t base;           // 0x20        m_Base
    uint64_t dynamic;        // 0x28        m_pDynamicSection
    uint8_t is_plt_rela;     // 0x30        m_IsPltRela (bool)
    uint8_t _31[7];
    uint64_t plt_rel_sz;     // 0x38        m_PltRelSz
    uint64_t init;           // 0x40        m_pInit (DT_INIT)
    uint64_t fini;           // 0x48        m_pFini (DT_FINI)
    uint64_t buckets;        // 0x50        m_pBuckets / m_pGnuBloomFilter
    uint64_t chains;         // 0x58        m_pChains / m_GnuHashMaskwords
    uint64_t strtab;         // 0x60        m_pStrTab
    uint64_t dynsym;         // 0x68        m_pDynSym
    uint64_t strsz;          // 0x70        m_StrSz
    uint64_t got;            // 0x78        m_pGot (DT_PLTGOT)
    uint64_t dyn_rela_sz;    // 0x80        m_DynRelaSz
    uint64_t dyn_rel_sz;     // 0x88        m_DynRelSz
    uint64_t rel_count;      // 0x90        m_RelCount
    uint64_t rela_count;     // 0x98        m_RelaCount
    uint64_t symbols;        // 0xA0        m_Symbols / m_GnuHashShift2
    uint64_t hash_size;      // 0xA8        m_HashSize / m_pGnuHash
    uint64_t got_stub_ptr;   // 0xB0
    uint64_t b8;             // 0xB8
    uint8_t c0[3];           // 0xC0
    uint8_t flags;           // 0xC3        bit 1 _m_IsPltRela, bit 2 m_BindNow, bit 4 m_IsGnuHash
    uint8_t pad[0x44];       // 0xC4        rtld's own padding (0x40) and the stride: 0x108
} RoModule;
_Static_assert(sizeof(RoModule) == 0x108, "RoModule is 0x108 bytes");
_Static_assert(offsetof(RoModule, prev) == 0x08 && offsetof(RoModule, p_plt) == 0x10 && offsetof(RoModule, p_dyn) == 0x18 &&
                   offsetof(RoModule, base) == 0x20 && offsetof(RoModule, dynamic) == 0x28 &&
                   offsetof(RoModule, is_plt_rela) == 0x30 && offsetof(RoModule, plt_rel_sz) == 0x38 &&
                   offsetof(RoModule, init) == 0x40 && offsetof(RoModule, fini) == 0x48 && offsetof(RoModule, buckets) == 0x50 &&
                   offsetof(RoModule, chains) == 0x58 && offsetof(RoModule, strtab) == 0x60 &&
                   offsetof(RoModule, dynsym) == 0x68 && offsetof(RoModule, strsz) == 0x70 && offsetof(RoModule, got) == 0x78 &&
                   offsetof(RoModule, dyn_rela_sz) == 0x80 && offsetof(RoModule, dyn_rel_sz) == 0x88 &&
                   offsetof(RoModule, rel_count) == 0x90 && offsetof(RoModule, rela_count) == 0x98 &&
                   offsetof(RoModule, symbols) == 0xA0 && offsetof(RoModule, hash_size) == 0xA8 &&
                   offsetof(RoModule, got_stub_ptr) == 0xB0 && offsetof(RoModule, b8) == 0xB8 && offsetof(RoModule, c0) == 0xC0 &&
                   offsetof(RoModule, flags) == 0xC3 && offsetof(RoModule, pad) == 0xC4,
               "RoModule's fields");

#define RO_FLAG_IS_PLT_RELA (1u << 1)
#define RO_FLAG_BIND_NOW (1u << 2)
#define RO_FLAG_GNU_HASH (1u << 4)

// ---- the dynamic section (ELF's tags, as hk/ro/ElfUtil.h parseDynamic reads them)
enum { DT_NULL = 0, DT_PLTRELSZ = 2, DT_HASH = 4, DT_STRTAB = 5, DT_SYMTAB = 6, DT_RELA = 7, DT_RELASZ = 8,
       DT_STRSZ = 10, DT_INIT = 12, DT_FINI = 13, DT_REL = 17, DT_RELSZ = 18, DT_PLTREL = 20, DT_PLTGOT = 3,
       DT_JMPREL = 23, DT_BIND_NOW = 24, DT_RELACOUNT = 0x6ffffff9, DT_GNU_HASH = 0x6ffffef5 };
enum { ELF_REL = 17, ELF_RELA = 7 };  // DT_PLTREL's values (the tag numbers themselves)

typedef struct {  // hk::ro::detail::DynamicData: the moduleBase-relative values' addresses
    uint64_t plt_got, hash, gnu_hash;  // d_ptr's: DT_PLTGOT, DT_HASH, DT_GNU_HASH (absolute: base + the value)
    uint64_t rel, rela, plt, dynsym, dynstr, init, fini;
    uint64_t rel_size, rela_size, rel_count, rela_count, plt_rel_size, dynstr_size;
    bool is_rela, bind_now;
} Dynamic;

static uint64_t rd64(uint64_t a) { uint64_t v; memcpy(&v, (const void *)(uintptr_t)a, 8); return v; }
static uint32_t rd32(uint64_t a) { uint32_t v; memcpy(&v, (const void *)(uintptr_t)a, 4); return v; }

static void parse_dynamic(uint64_t base, uint64_t dynamic, Dynamic *d) {
    memset(d, 0, sizeof *d);
    d->is_rela = true;
    if (!dynamic) return;
    for (uint64_t e = dynamic; e && rd64(e) != DT_NULL; e += 16) {  // (a bad section ends it: e's own 0)
        uint64_t tag = rd64(e), val = rd64(e + 8);
        switch (tag) {
        case DT_PLTRELSZ: d->plt_rel_size = val; break;
        case DT_PLTGOT: d->plt_got = base + val; break;
        case DT_HASH: d->hash = base + val; break;
        case DT_GNU_HASH: d->gnu_hash = base + val; break;
        case DT_STRTAB: d->dynstr = base + val; break;
        case DT_STRSZ: d->dynstr_size = val; break;
        case DT_SYMTAB: d->dynsym = base + val; break;
        case DT_REL: d->rel = base + val; break;
        case DT_RELA: d->rela = base + val; break;
        case DT_JMPREL: d->plt = base + val; break;
        case DT_RELSZ: d->rel_size = val; break;
        case DT_RELACOUNT: d->rela_count = val; break;
        case DT_RELASZ: d->rela_size = val; break;
        case DT_INIT: d->init = base + val; break;
        case DT_FINI: d->fini = base + val; break;
        case DT_PLTREL: d->is_rela = val == ELF_RELA; break;
        case DT_BIND_NOW: d->bind_now = true; break;
        default: break;  // (DT_RELENT / DT_RELAENT / DT_SYMENT: asserted on the console, not needed here)
        }
    }
    if (!d->rel_count) d->rel_count = d->rel_size / 16;  // (Elf_Rel: 2 x 8)
}

// ---- the nodes
// rtld's Initialize (src/rtld/RoModule.cpp), field by field (hk/ro/RoModule.h: this file's RoModule). `node` is
// nn::ro::detail::RoModule* on the console: a module's bss (the mod's own .bss.rtldmodule) or the list that holds them.
// The module has to be relocated first: DT_STRTAB, DT_PLTGOT and the rest hold guest addresses by then.
void rtld_ro_module_init(void *node, uint64_t base, uint64_t dynamic) {
    RoModule *volatile m = node;  // (volatile: these stores are what the caller's memory gets, and in this order)
    memset((void *)m, 0, sizeof *m);
    m->next = m->prev = (uint64_t)(uintptr_t)m;
    m->base = base;
    m->dynamic = dynamic;
    Dynamic d;
    parse_dynamic(base, dynamic, &d);
    uint64_t buckets = 0, chains = 0, symbols = 0, hash_size = 0;
    if (d.gnu_hash) {  // (the union's GNU hash fields: m_IsGnuHash when there is a gnu hash, as Initialize)
        buckets = d.gnu_hash + 16;                             // m_pGnuBloomFilter = &gnuHashTable[4]
        chains = (uint64_t)(uint32_t)rd32(d.gnu_hash + 8);     // m_GnuHashMaskwords = gnuHashTable[2]
        symbols = (uint64_t)(uint32_t)rd32(d.gnu_hash + 12);   // m_GnuHashShift2 = gnuHashTable[3]
        hash_size = d.gnu_hash;                                // m_pGnuHash
        m->flags |= RO_FLAG_GNU_HASH;
    } else if (d.hash) {  // (the union's ELF hash fields: m_HashSize hashTable[0], m_Symbols [1], buckets, chains)
        hash_size = (uint64_t)(uint32_t)rd32(d.hash);          // m_HashSize = hashTable[0]
        symbols = (uint64_t)(uint32_t)rd32(d.hash + 4);        // m_Symbols = hashTable[1]
        buckets = d.hash + 8;                                  // m_pBuckets = &hashTable[2]
        chains = d.hash + 8 + 4ull * hash_size;                // m_pChains = &hashTable[2 + m_HashSize]
    }
    m->plt_rel_sz = d.plt_rel_size;
    m->got = d.plt_got;
    m->buckets = buckets;
    m->chains = chains;
    m->strtab = d.dynstr;
    m->dynsym = d.dynsym;
    m->strsz = d.dynstr_size;
    m->p_dyn = d.rela ? d.rela : d.rel;  // (both, when there are both: as Initialize)
    m->dyn_rel_sz = d.rel_size;
    m->dyn_rela_sz = d.rela_size;
    m->init = d.init;
    m->fini = d.fini;
    m->is_plt_rela = d.is_rela;
    m->p_plt = d.plt;
    m->rel_count = d.rel_count;
    m->rela_count = d.rela_count;
    m->symbols = symbols;
    m->hash_size = hash_size;
    if (d.bind_now) m->flags |= RO_FLAG_BIND_NOW;
    if (d.is_rela) m->flags |= RO_FLAG_IS_PLT_RELA;
}

// For tests: a node built at an address that came back from here unchanged but unknown to the compiler (see
// rtld_node_init_at), and the node worked on as rtld.c's own code does (by that address).
#if defined(RTLD_TEST)  // (tests/codemod_os_test.c: none of the app builds them)
uint64_t rtld_test_unseen(uint64_t a) { asm volatile("" : "+r"(a)); return a; }
void rtld_node_init_at(uint64_t node, uint64_t base, uint64_t dynamic) { rtld_ro_module_init((void *)(uintptr_t)node, base, dynamic); }
const char *rtld_node_symbol_at(uint64_t node, const char *name, uint64_t *value) {
    return rtld_ro_module_symbol((const void *)(uintptr_t)node, name, value);
}
#endif

// RoModuleList's pushBack with the list object for the sentinel: the new node's next and the old back's next are the
// list itself (begin() is list->back, ++ follows prev, end() is the list object).
void rtld_list_push_back(void *list, void *node) {
    RoModule *l = list, *m = node;
    if (m->next != (uint64_t)(uintptr_t)m) return;  // (already on a list)
    m->next = (uint64_t)(uintptr_t)l;
    m->prev = l->prev;
    ((RoModule *)(uintptr_t)l->prev)->next = (uint64_t)(uintptr_t)m;
    l->prev = (uint64_t)(uintptr_t)m;
}

// "GNU\0" in the last two pages of .rodata, its 16-byte build ids 4 bytes after it (hk/ro/RoModule.cpp findBuildId).
const uint8_t *rtld_find_build_id(uint64_t rodata_start, uint64_t rodata_end) {
    for (uint64_t s = rodata_end >= 0x2000 ? rodata_end - 0x2000 : rodata_start; s + 4 <= rodata_end; s++)
        if (rd32(s) == 0x00554e47) return (const uint8_t *)(uintptr_t)(s + 4);  // ("GNU\0", little-endian)
    return NULL;
}

// GetSymbolByName's ELF hash (sysv: the bucket a name is in)
uint32_t rtld_elf_bucket_hash(const char *name) {
    uint32_t h = 0, g;
    for (const uint8_t *p = (const uint8_t *)name; *p; p++) {
        h = (h << 4) + *p;
        if ((g = h & 0xf0000000u) != 0) h ^= g >> 24;
        h &= ~g;
    }
    return h;
}

// GetSymbolByName (src/rtld/RoModule.cpp): the named symbol through the node's hash, NULL if it has none. `name` returned:
// it is the module's strtab's (a node's fields point there). (LibHakkun only asks this of a module with DT_HASH; a GNU hash
// module's lookup would be its GetSymbolByNameGnu.)
const char *rtld_ro_module_symbol(const void *node, const char *name, uint64_t *value) {
    const RoModule *m = node;
    if (!m->buckets || !m->chains || !m->strtab || !m->dynsym || !m->hash_size) return NULL;
    if (m->flags & RO_FLAG_GNU_HASH) return NULL;
    uint32_t symidx = rd32(m->buckets + 4ull * (rtld_elf_bucket_hash(name) % m->hash_size));
    while (symidx) {
        uint64_t sym = m->dynsym + 24ull * symidx;
        const char *sname = (const char *)(uintptr_t)(m->strtab + rd32(sym));
        if (sname && !strcmp(sname, name)) {
            if (value) *value = rd64(sym + 8);  // (st_value)
            return sname;
        }
        symidx = rd32(m->chains + 4ull * symidx);
    }
    return NULL;
}

// ---- the boot's state (built again after a reboot, and to load another game's modules)
static bool g_on;              // a code mod is loaded: this file's work is on (loader_load's decision)
static bool g_host_data;       // g_pAutoLoadList is registered, with the list in the modules' data
static void *g_list;           // the RoModuleList (guest memory), NULL: not built this boot
static void *g_host_slot;      // the 8 bytes that hold the list's address (LibHakkun's own g_pAutoLoadList)
static int g_nnodes;           // modules on the list
static char g_exefs[1024];     // where the modules were loaded from (rtld: exefs/rtld)
static char g_rtld_path[1100];

// The rtld image is loader.c's (load_rtld): its pages are listed there, with every module's.

// RW aliases: LibHakkun maps one of every module's .text and .rodata before it uses the module, and writes the game's code
// through it (its hooks, and the trampoline pool it keeps in its own .text). Here: each module's text and rodata regions.
static int g_nalias;
typedef struct { uint64_t addr, size, src; } Alias;
static Alias g_alias[16];
int rtld_alias_count(void) { return g_nalias; }
bool rtld_alias_at(int i, uint64_t *addr, uint64_t *size, uint64_t *src) {
    if (i < 0 || i >= g_nalias) return false;
    *addr = g_alias[i].addr, *size = g_alias[i].size, *src = g_alias[i].src;
    return true;
}

// A module's node where rtld keeps it: its MOD0 module_object (MOD0 at base + *(u32*)(base + 4); the module_object
// offset is relative to MOD0, at +0x18). For the mod (LibHakkun) that is its .bss.rtldmodule, in its bss - which is
// zero at load, as rtld has it before Initialize.
uint64_t rtld_node_address(uint64_t base) {
    uint32_t mod0 = rd32(base + 4);
    return base + mod0 + (uint64_t)(int64_t)(int32_t)rd32(base + mod0 + 0x18);
}

void *rtld_list(void) { return g_list; }
int rtld_node_count(void) { return g_nnodes; }
bool rtld_on(void) { return g_on; }
const char *rtld_image_path(void) { return g_rtld_path; }

// The alias of [src, src+size) that rtld.c mapped at `addr` (kernel.c's svc 0x74: LibHakkun's mapRoToRw of a module's text
// or rodata - the pages it writes the game's code through).
bool rtld_alias_source(uint64_t addr, uint64_t size, uint64_t src) {
    for (int i = 0; i < g_nalias; i++)
        if (g_alias[i].addr == addr && g_alias[i].src == src && size <= g_alias[i].size) return true;
    return false;
}

// svc 0x75: an alias gone again - the window's own pages there (LibHakkun never unmaps them; this is for completeness).
bool rtld_alias_unmap(uint64_t addr, uint64_t size) {
    for (int i = 0; i < g_nalias; i++)
        if (g_alias[i].addr == addr && size <= g_alias[i].size) {
            if (!plat_unalias(addr, size)) return false;
            g_alias[i] = g_alias[--g_nalias];
            return true;
        }
    return false;
}

void rtld_reset(void) {
    g_list = NULL;
    g_host_slot = NULL;
    g_nnodes = 0;
    g_nalias = 0;
}

// LibHakkun's g_pAutoLoadList, where the mod's own definition of it is (its dynsym's symbol): its value is where the runtime
// puts the list (rtld_register_host_data). NULL if the module doesn't export it.
bool rtld_mod_autoload_list(uint64_t base, uint64_t *out) {
    static const char *const names[] = {"_ZN2nn2ro6detail15g_pAutoLoadListE", "g_pAutoLoadList"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        uint64_t v = 0;
        if (rtld_ro_module_symbol((void *)(uintptr_t)rtld_node_address(base), names[i], &v)) {
            *out = v;  // (the symbol's value: a module's address without its base until it is relocated)
            return true;
        }
    }
    return false;
}

// Before loader_load relocates a code mod: the list, and the address every g_pAutoLoadList reference gets (rtld's, in
// the modules' data: LibHakkun writes the list into it and reads it back, and so does sail).
void rtld_prepare(const char *exefs, bool subsdk4) {
    rtld_reset();
    g_host_data = false;
    g_on = subsdk4;
    if (!g_on) return;
    snprintf(g_exefs, sizeof g_exefs, "%s", exefs ? exefs : "");
    snprintf(g_rtld_path, sizeof g_rtld_path, "%s/rtld", g_exefs);
    if (!loader_nso_size(g_rtld_path)) {
        LOG("[rtld] no exefs/rtld next to the modules: the code mod's module list (LibHakkun's initModuleList) has no "
            "rtld in it, and its init will stop there\n");
        return;
    }
    g_list = hle_alloc(16);  // the RoModuleList {front, back}, both the list itself while it is empty
    ((uint64_t *)g_list)[0] = ((uint64_t *)g_list)[1] = (uint64_t)(uintptr_t)g_list;
}

// A code mod's module before its image is copied in (loader.c load_nso): its .text's pages are shared (its trampoline
// pool is zeros there, and LibHakkun writes the backups through an alias of it: the alias has to be the same pages,
// platform.h plat_share - rtld_build maps it), and the page of its bss that holds its own node (its MOD0's module_object:
// .bss.rtldmodule) is zeroed (after a reboot the window's pages come back as the last boot's list left them).
bool rtld_module_pages(uint64_t base) {
    if (!g_on) return true;
    uint64_t data_off = rd32(base + 0x34 + 0x10 * 2), data_size = rd32(base + 0x38 + 0x10 * 2), bss_size = rd32(base + 0x3C);
    if (!plat_share(base, data_off + 1)) {
        LOG("[rtld] %#llx: its .text can't be shared: no trampolines, no hooks\n", (unsigned long long)base);
        return false;
    }
    if (!bss_size) return true;
    uint64_t node = rtld_node_address(base), page = node & ~(uint64_t)0xfff;
    if (node < base + data_off || node + sizeof(RoModule) > base + data_off + data_size + bss_size) {
        LOG("[rtld] %#llx: its MOD0's module_object %#llx isn't in its bss: no node of its own\n", (unsigned long long)base,
            (unsigned long long)node);
        return false;
    }
    if (!plat_share(page, 0x1000)) return false;
    memset((void *)(uintptr_t)page, 0, 0x1000);
    return true;
}

// After loader_load relocated every module (rtld has no unresolved symbol: it is loaded as data, and this is its one use of
// it): where the mod's g_pAutoLoadList is, so that the relocation's references to it - the mod's own - get that address.
bool rtld_register_host_data(void) {
    if (!g_on || !g_list) return false;
    Module *mod = loader_module("subsdk4");
    // (the mod's own variable, from the loader's symbol index - its exports are in it; LibHakkun may read it directly,
    // not through its GOT, so the list's address goes into the variable itself)
    uint64_t slot = loader_find_symbol("_ZN2nn2ro6detail15g_pAutoLoadListE");
    if (mod && (slot < mod->base || slot + 8 > mod->base + mod->size)) slot = 0;  // (only the mod's own)
    if (!mod || !slot) {
        LOG("[rtld] the code mod has no nn::ro::detail::g_pAutoLoadList: no module list for its init\n");
        return false;
    }
    if (!loader_set_host_data("_ZN2nn2ro6detail15g_pAutoLoadListE", slot)) {  // (cleared by a reboot: loader_hostdata.c)
        LOG("[rtld] g_pAutoLoadList can't be at %#llx\n", (unsigned long long)slot);
        return false;
    }
    g_host_slot = (void *)(uintptr_t)slot;
    *(void **)g_host_slot = g_list;  // (rtld: the list is there before anything reads it)
    g_host_data = true;
    return true;
}

// ---- the boot: every module's RW aliases, and the list's nodes (kernel.c kernel_init lists the aliases)

// The modules the list holds, the way LibHakkun sorts them (by base: rtld, main, subsdk0, subsdk4, sdk).
typedef struct { Module *m; uint64_t node; } ListEntry;
static int list_entry_cmp(const void *a, const void *b) {
    uint64_t x = ((const ListEntry *)a)->m->base, y = ((const ListEntry *)b)->m->base;
    return x < y ? -1 : x > y;
}

// An RW alias of [src, src+size) at the first free place in the ASLR region that doesn't overlap the alias or the heap
// regions (LibHakkun's findAslr); false with why.
static bool map_ro_to_rw(uint64_t src, uint64_t size, uint64_t *out, char *why, size_t why_size) {
    const uint64_t page = 0x1000, limit = GUEST_HI - size;
    uint64_t pages = (limit - ALIAS_BASE) / page;
    uint64_t start = pages ? (uint64_t)rand() % pages : 0;
    for (uint64_t i = 0; pages && i <= pages; i++) {
        uint64_t dst = ALIAS_BASE + ((start + i) % (pages + 1)) * page;
        if (dst + size > limit) continue;
        if (kernel_query_type(dst) != 0 || kernel_query_type(dst + size - 1) != 0) continue;  // (a page that isn't free)
        if (dst < HEAP_BASE + HEAP_MAX && HEAP_BASE < dst + size) continue;
        if (!plat_alias(dst, src, size)) {
            snprintf(why, why_size, "no alias of %#llx+%#llx at %#llx (plat_alias)", (unsigned long long)src,
                     (unsigned long long)size, (unsigned long long)dst);
            return false;
        }
        *out = dst;
        return true;
    }
    snprintf(why, why_size, "no free range of %#llx in the ASLR region", (unsigned long long)size);
    return false;
}

// A module's .text and .rodata (LibHakkun's mapRw, for every module of its list). The mod's .text is where its own
// trampolines' backups go (its pool is zeros in its image, and written through the alias), so the pages that hold it are
// shared at load (rtld_module_pages, before loader_load copies the image in).
static bool module_aliases(Module *m, char *why, size_t why_size) {
    for (int i = 0; i < 2; i++) {
        uint64_t off = i ? m->ro_off : m->text_off, size = i ? m->ro_size : m->text_size;
        if (!size || g_nalias == (int)(sizeof g_alias / sizeof g_alias[0])) continue;
        uint64_t dst;
        if (!map_ro_to_rw(m->base + off, size, &dst, why, why_size)) return false;
        g_alias[g_nalias++] = (Alias){dst, size, m->base + off};
    }
    return true;
}

// Everything before the mod's DT_INIT: every module's RW aliases and the list's nodes, as LibHakkun's initModuleList walks
// them. False (why set): the mod doesn't run this boot (its init would abort at the first module it can't map: the player
// gets the game without the mod).
bool rtld_build(char *why, size_t why_size) {
    if (!g_on) return false;
    // rtld's slot: below main's, in a section of its own, where LibHakkun's sort puts it first. A constant on Linux and
    // Windows (the _Static_assert above); on macOS what platform/macos.c's scan found, 0 when there was no free 16 MB
    // below the game - the mod doesn't run then, as for every other reason it can't.
    uint64_t base = RTLD_BASE;
    if (!base) {
        snprintf(why, why_size, "no free 16 MB below the game for rtld (macOS keeps 0xFC0000000-0x7000000000 for itself)\n");
        return false;
    }
    if (base + RTLD_SIZE > MAIN_BASE) {
        snprintf(why, why_size, "rtld's slot %#llx+%#llx isn't below main's\n", (unsigned long long)base,
                 (unsigned long long)RTLD_SIZE);
        return false;
    }
    if (!g_list || !g_host_data) {
        snprintf(why, why_size, "no module list (rtld_prepare / rtld_register_host_data)\n");
        return false;
    }
    Module *rtld = loader_rtld_module();
    if (!rtld) {
        snprintf(why, why_size, "no rtld image (%s)\n", g_rtld_path);
        return false;
    }
    // The modules the list holds, by base: rtld, then the game's (and the mod, between subsdk0 and sdk).
    ListEntry e[6];
    int n = 0;
    e[n++] = (ListEntry){rtld, 0};
    for (int i = 0; i < g_nmodules && n < 6; i++)
        if (&g_modules[i] != rtld) e[n++] = (ListEntry){&g_modules[i], 0};
    qsort(e, (size_t)n, sizeof e[0], list_entry_cmp);
    for (int i = 0; i < n; i++) e[i].node = rtld_node_address(e[i].m->base);  // (aliases: LibHakkun's own svc 0x74)
    // The list: a node per module, filled as rtld's Initialize does once the module is relocated, and on the list.
    for (int i = 0; i < n; i++) {
        RoModule *node = (RoModule *)(uintptr_t)e[i].node;
        rtld_ro_module_init(node, e[i].m->base, e[i].m->dynamic);
        rtld_list_push_back(g_list, node);
    }
    *(void **)g_host_slot = g_list;  // (what LibHakkun reads: *g_pAutoLoadList)
    g_nnodes = n;
    const uint8_t *id = rtld_find_build_id(rtld->base + rtld->ro_off, rtld->base + rtld->ro_off + rtld->ro_size);
    LOG("[rtld] %d modules for the code mod's list (rtld %#llx, main %#llx%s; the rtld image's build id %02x%02x%02x%02x"
        "%02x%02x%02x%02x; %d RW aliases)\n", n, (unsigned long long)rtld->base, (unsigned long long)loader_module("main")->base,
        loader_module("subsdk4") ? ", subsdk4" : "", id ? id[0] : 0, id ? id[1] : 0, id ? id[2] : 0, id ? id[3] : 0,
        id ? id[4] : 0, id ? id[5] : 0, id ? id[6] : 0, id ? id[7] : 0, g_nalias);
    if (!id) LOG("[rtld] no \"GNU\\0\" build id in the rtld image's last two pages of .rodata\n");
    return true;
}
