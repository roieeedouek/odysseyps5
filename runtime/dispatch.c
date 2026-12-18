// Guest address -> recompiled function lookup, and host (HLE) function registry.
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "codemod_sites.h"  // codemod_site_original (a code mod's trampolines)
#include "diagnostics.h"    // diagnostics_reason (the fatal line again, last)
#include "gamelib.h"
#include "hle.h"

typedef struct { const uint64_t *addrs; const GuestFn *fns; uint64_t count, lo, hi; } FnTable;
static FnTable tables[GAMELIB_MAX_MODULES];  // one per module of the game code library
static int ntables;

// HLE stubs live at fake addresses HLE_BASE + 16*i
#define MAX_HLE 4096
typedef struct { const char *name; HostFn fn; } HleSlot;
static HleSlot hle_slots[MAX_HLE];
static int hle_count;

// Overrides of recompiled guest functions (by address)
#define MAX_OVERRIDE 1024
static struct { uint64_t addr; HostFn fn; const char *name; } overrides[MAX_OVERRIDE];
static int override_count;

// Host implementations registered by name (runtime/hle/*.c fill this via HLE_FUNC)
typedef struct { const char *name; HostFn fn; } HleImpl;
#ifdef __APPLE__
extern const HleImpl __start_hle_impls[] __asm__("section$start$__DATA$__hle_impls");
extern const HleImpl __stop_hle_impls[] __asm__("section$end$__DATA$__hle_impls");
#elif defined(__linux__) || defined(__PROSPERO__)
extern const HleImpl __start_hle_impls[], __stop_hle_impls[];  // (ELF: defined by the linker)
#else
// PE/COFF: the linker sorts .hle$a < .hle$m (entries, hle.h) < .hle$z by the text after '$'.
__attribute__((section(".hle$a"), used)) static const HleImpl __start_hle_impls[1];
__attribute__((section(".hle$z"), used)) static const HleImpl __stop_hle_impls[1];
#endif

HostFn hle_lookup_impl(const char *name) {
    const char *skip = getenv("ODYSSEY_HLE_SKIP");  // debugging: disable HLE for names containing this
    if (skip && strstr(name, skip)) return NULL;
    const HleImpl *start = __start_hle_impls, *stop = __stop_hle_impls;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    for (const HleImpl *p = start; p < stop; p++)
        if (p->name && !strcmp(p->name, name)) return p->fn;
    return NULL;
}

static void hle_unimplemented(Cpu *c);

uint64_t hle_register(const char *name, HostFn fn) {
    for (int i = 0; i < hle_count; i++)
        if (!strcmp(hle_slots[i].name, name)) return HLE_BASE + 16ull * i;
    if (hle_count == MAX_HLE) FATAL("too many HLE stubs\n");
    hle_slots[hle_count].name = strdup(name);
    hle_slots[hle_count].fn = fn;
    return HLE_BASE + 16ull * hle_count++;
}

static void dcache_invalidate(uint64_t addr);
void hle_override(uint64_t addr, HostFn fn, const char *name) {
    // A reboot registers the same hooks again: replace the entry, don't append one (the table outlives a reboot because
    // its callers register once per process - "Restart game" would lose their hooks if it were reset).
    dcache_invalidate(addr);
    for (int i = 0; i < override_count; i++)
        if (overrides[i].addr == addr) {
            overrides[i].fn = fn;
            overrides[i].name = name;
            return;
        }
    if (override_count == MAX_OVERRIDE) FATAL("too many overrides\n");
    overrides[override_count].addr = addr;
    overrides[override_count].fn = fn;
    overrides[override_count].name = name;
    override_count++;
}

static __thread uint64_t unimpl_pc;
static int unimpl_counts[MAX_HLE];
static void hle_unimplemented(Cpu *c) {
    int i = (int)((unimpl_pc - HLE_BASE) / 16);
    if (unimpl_counts[i]++ < 3)
        LOG("[hle] UNIMPLEMENTED %s (x0=%llx x1=%llx lr=%llx) -> returning 0\n", hle_slots[i].name, c->x[0],
            c->x[1], c->x[30]);
    c->x[0] = 0;
}

uint64_t guest_sym(const char *name) {
    // small cache: callers pass string literals, so pointer identity is a good key
    static struct { const char *name; uint64_t addr; } cache[64];
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    for (int i = 0; i < 64 && cache[i].name; i++)
        if (cache[i].name == name) { uint64_t a = cache[i].addr; pthread_mutex_unlock(&m); return a; }
    pthread_mutex_unlock(&m);
    uint64_t a = loader_find_symbol(name);
    if (!a) FATAL("guest symbol %s not found\n", name);
    pthread_mutex_lock(&m);
    for (int i = 0; i < 64; i++) if (!cache[i].name) { cache[i].name = name; cache[i].addr = a; break; }
    pthread_mutex_unlock(&m);
    return a;
}

static uint64_t hle_next = HLE_HEAP;
RT_ON_RESET(hle_heap_reset) { hle_next = HLE_HEAP; }  // (guest memory, wiped by the reboot)

void *hle_alloc(uint64_t size) {
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&m);
    uint64_t a = hle_next;
    hle_next += (size + 63) & ~63ull;
    if (hle_next > HLE_HEAP + HLE_HEAP_SIZE) FATAL("HLE heap exhausted\n");
    pthread_mutex_unlock(&m);
    plat_commit(a, size);
    memset((void *)a, 0, size);
    return (void *)a;
}

// The modules a library has to have, in order: main, subsdk0 (Odyssey's multimedia library: a library made with it), and
// sdk; subsdk4 (a code mod) between subsdk0 and sdk when one runs (loader.c's order, gamebuild.c's GEN_MODS)
static int module_order(const char *name) {
    return !strcmp(name, "main") ? 0 : !strcmp(name, "subsdk0") ? 1 : !strcmp(name, "subsdk4") ? 2 : !strcmp(name, "sdk") ? 3 : -1;
}

static uint64_t (*g_byhost)[2];  // {host address, guest address}, sorted by host address (built at dispatch_init)
static uint64_t g_byhost_n;
static int cmp_host(const void *a, const void *b);
static void host_fns_build(void) {
    uint64_t total = 0, k = 0;
    for (int t = 0; t < ntables; t++) total += tables[t].count;
    uint64_t (*v)[2] = total ? malloc(total * sizeof *v) : NULL;
    if (!v) return;
    for (int t = 0; t < ntables; t++)
        for (uint64_t i = 0; i < tables[t].count; i++) {
            v[k][0] = (uint64_t)(uintptr_t)tables[t].fns[i];
            v[k++][1] = tables[t].addrs[i];
        }
    qsort(v, k, sizeof *v, cmp_host);
    uint64_t (*old)[2] = g_byhost;
    g_byhost_n = k;
    g_byhost = v;
    free(old);
}

void dispatch_init(void) {  // (after gamelib_load and loader_load)
    const GameLibTables *g = gamelib_tables();
    ntables = 0;
    // The library and what's loaded have to be the same set of modules: the code mod (subsdk4) runs exactly when the
    // library has it (it was built with the mod: its .id says which, gamelib.c), and nothing else is one or the other's
    // alone. Without a code mod, that is the vanilla library and main, subsdk0 and sdk, as before.
    for (uint32_t i = 0; i < g->nmodules; i++)
        if (module_order(g->modules[i].name) < 0) FATAL("the game code has an unknown module %s\n", g->modules[i].name);
    bool modded = false;
    for (uint32_t k = 0; k < g->nmodules; k++) modded |= !strcmp(g->modules[k].name, "subsdk4");
    if (modded != (loader_module("subsdk4") != NULL)) {
        if (modded) FATAL("the game code has subsdk4 (a code mod's) but subsdk4 isn't loaded (rebuild it: make gen && make)\n");
        FATAL("the code mod's game code isn't built (rebuild it: make gen && make)\n");
    }
    for (int i = 0; i < g_nmodules; i++) {
        bool found = false;
        for (uint32_t k = 0; k < g->nmodules; k++) found |= !strcmp(g->modules[k].name, g_modules[i].name);
        if (!found) FATAL("no game code for exefs/%s (make gen && make)\n", g_modules[i].name);
    }
    for (uint32_t i = 0; i < g->nmodules; i++) {
        const GameLibModule *gm = &g->modules[i];
        uint64_t n = *gm->count;
        // the code must have been generated from this module at the base it was loaded at (Makefile `gen`, loader.c)
        Module *m = loader_module(gm->name);
        if (!m) FATAL("the game code has a module %s that isn't in exefs/\n", gm->name);
        if (!n || gm->addrs[0] < m->base + m->text_off || gm->addrs[n - 1] >= m->base + m->text_off + m->text_size)
            FATAL("the game code's %s isn't from the loaded %s (rebuild it: make gen && make)\n", gm->name, m->name);
        tables[ntables++] = (FnTable){gm->addrs, gm->fns, n, gm->addrs[0], gm->addrs[n - 1]};
    }
    host_fns_build();
}

GuestFn dispatch_lookup(uint64_t addr) {
    for (int t = 0; t < ntables; t++) {
        FnTable *ft = &tables[t];
        if (addr < ft->lo || addr > ft->hi) continue;
        uint64_t lo = 0, hi = ft->count;
        while (lo < hi) {
            uint64_t mid = (lo + hi) / 2;
            if (ft->addrs[mid] < addr) lo = mid + 1;
            else hi = mid;
        }
        if (lo < ft->count && ft->addrs[lo] == addr) return ft->fns[lo];
    }
    return NULL;
}

// Small direct-mapped cache in front of the binary search
#define DCACHE 4096
static __thread struct { uint64_t addr; GuestFn fn; } dcache[DCACHE];
static void dcache_invalidate(uint64_t addr) {
    unsigned h = (unsigned)(addr >> 2) & (DCACHE - 1);
    if (dcache[h].addr == addr) dcache[h].addr = 0;
}

// The HLE function at a fake address (debug output), NULL if none
const char *hle_slot_name(uint64_t addr) {
    if (addr < HLE_BASE || addr >= HLE_BASE + HLE_SIZE) return NULL;
    int i = (int)((addr - HLE_BASE) / 16);
    return i < hle_count ? hle_slots[i].name : NULL;
}

// HLE calls go through here: the HLE function may wait in host code (vsync, GPU) and hand its core on
// (kernel_block_begin); the thread takes it back before it returns to guest code (kernel.c core gates)
static __thread GuestFn t_hle_fn;
static void hle_tramp(Cpu *c) {
    GuestFn f = t_hle_fn;
    f(c);
    kernel_gate_reenter();
}

// ---- trampolines (a code mod's hooks: docs/smoo-plus.md)
// LibHakkun's HkTrampoline at a function's entry T writes `B hook` there and keeps a backup {origInstr, bRetInstr} in its
// own .text - origInstr the word that was at T, bRetInstr `B T+4`. The mod calls orig through a function pointer: the
// backup's address, which the generator lifted as a function of zeros (a trap, rt_udf). Here, before the generated table: a
// pc the backup starts at gets the lifted original body of the site at T (codemod_site_original) instead - T's whole
// original body, with x30 the mod's return address already. Nothing else in the mod's text is decoded: a pc that differs
// from the image and isn't a backup goes to the generated table as before (a function's own unresolved B, a callee's).
//
// The mod's text as the image had it is what says a backup is one (LibHakkun wrote both its words); it is in two copies,
// the live words and the loaded ones, compared the way the generator's checks are. Kept once per boot (rt_tramp_init).

#define MAX_TRAMPS 128
typedef struct { uint64_t pc, site; GuestFn fn; } TrampEntry;
static TrampEntry g_tramp[MAX_TRAMPS];  // (a backup starts once: one entry per function, not per call)
static int g_ntramp;

static const uint32_t *g_mod_text;    // the mod's .text, live
static const uint32_t *g_mod_loaded;  // the same words as the image had them
static uint64_t g_mod_text_base, g_mod_text_size;

void rt_tramp_init(void) {  // (main.c's boot: after the modules were loaded, before anything of the mod runs)
    g_ntramp = 0;
    free((void *)g_mod_text);
    free((void *)g_mod_loaded);
    g_mod_text = g_mod_loaded = NULL;
    g_mod_text_base = g_mod_text_size = 0;
    Module *mod = loader_module("subsdk4");
    if (!mod || !mod->text_size || (mod->text_size & 3)) return;
    uint32_t *live = malloc(mod->text_size), *loaded;
    if (!live) return;
    loaded = malloc(mod->text_size);
    if (!loaded) {
        free(live);
        return;
    }
    memcpy(loaded, (const void *)(uintptr_t)(mod->base + mod->text_off), mod->text_size);
    memcpy(live, loaded, mod->text_size);
    g_mod_text = live, g_mod_loaded = loaded;
    g_mod_text_base = mod->base + mod->text_off;
    g_mod_text_size = mod->text_size;
}

static uint32_t live_word(uint64_t a) {  // (the code's memory: what the lifted copies of it read, runtime/codemod_sites.c)
    return *(const volatile uint32_t *)(uintptr_t)a;
}

// The function at pc when it is the backup of a trampoline on an entry site T (NULL: not one), false with why when it looks
// like one and isn't (the FATAL's reason). The test hands its own text and sites to the same code.
GuestFn rt_tramp_lookup(const uint32_t *text, const uint32_t *loaded, uint64_t base, uint64_t size,
                        const RtTrampSites *t, uint64_t pc, bool *why) {
    *why = false;
    if (!text || pc < base || pc + 8 > base + size) return NULL;  // (not the mod's text)
    for (int i = 0; i < g_ntramp; i++)
        if (g_tramp[i].pc == pc) return g_tramp[i].fn;
    if (live_word(pc) == loaded[(pc - base) / 4] && live_word(pc + 4) == loaded[(pc - base) / 4 + 1])
        return NULL;  // (not a trampoline's: both words as the image has them)
    // {orig, B T+4}: the second word a B (imm26) to T+4, the first the word the site at T had (a B hook now)
    uint32_t w1 = live_word(pc + 4);
    if ((w1 & 0xFC000000u) != 0x14000000u) {  // (not a B: not a backup's second word, whose target a B's is)
        *why = true;
        return NULL;
    }
    uint64_t target = pc + 4 + (uint64_t)(int64_t)((int32_t)((w1 & 0x03FFFFFFu) << 6) >> 6) * 4;  // (a B's imm26)
    if (target < 4) {  // (before the text: not a backup's B)
        *why = true;
        return NULL;
    }
    uint64_t site = target - 4;  // (T: the hooked game function, in main or sdk)
    GuestFn fn = t->site ? t->site(site) : NULL;
    uint32_t orig = 0;
    if (!fn || !t->orig || !t->orig(site, &orig) || live_word(pc) != orig) {
        *why = true;
        return NULL;
    }
    if (g_ntramp == MAX_TRAMPS) return fn;  // (resolved, not kept: the next call decodes it again)
    g_tramp[g_ntramp] = (TrampEntry){pc, site, fn}, g_ntramp++;
    LOG("[codemod] trampoline %#llx: the lifted original at %#llx (the backup of the entry %#llx)\n", (unsigned long long)pc,
        (unsigned long long)(uintptr_t)fn, (unsigned long long)site);
    return fn;
}

static GuestFn tramp_site(uint64_t site) { return codemod_site_original(site); }

static GuestFn dispatch_slow(Cpu *c) {
    uint64_t pc = c->pc;
    if (pc >= HLE_BASE && pc < HLE_BASE + HLE_SIZE) {
        rt_unwind_point();  // (HLE calls aren't cached below, so every one passes here: a reboot's safe point)
        int i = (int)((pc - HLE_BASE) / 16);
        if (i < hle_count) {
            if (hle_slots[i].fn) { t_hle_fn = hle_slots[i].fn; return hle_tramp; }
            unimpl_pc = pc;
            return hle_unimplemented;
        }
    }
    for (int i = 0; i < override_count; i++)
        if (overrides[i].addr == pc) {
            unsigned h = (unsigned)(pc >> 2) & (DCACHE - 1);
            dcache[h].addr = pc;
            dcache[h].fn = overrides[i].fn;
            return overrides[i].fn;
        }
    // A code mod's trampolines, for a pc inside its own .text (the words there differ from the image's) and before the
    // generated table, whose functions there are the zeros the pool was: one its own, as any other, goes on to the table.
    static const RtTrampSites tramp = {tramp_site, codemod_site_orig_word};
    if (g_mod_text && pc >= g_mod_text_base && pc + 8 <= g_mod_text_base + g_mod_text_size) {
        bool why;
        GuestFn tp = rt_tramp_lookup(g_mod_text, g_mod_loaded, g_mod_text_base, g_mod_text_size, &tramp, pc, &why);
        if (why)
            FATAL("code mod: %#llx and the word after it (%#x, %#x) look like a trampoline's backup that isn't one: not a "
                  "\"B T+4\" back to an entry site of the manifest with that site's original word (a mid site doesn't run "
                  "from a trampoline)\n", (unsigned long long)pc, live_word(pc), live_word(pc + 4));
        if (tp) return tp;
    }
    GuestFn f = dispatch_lookup(pc);
    if (!f) {
        uint64_t off;
        const char *s = loader_symbol_at(c->x[30], &off);
        FATAL("no function at %llx (lr=%llx %s+%llx)\n", pc, c->x[30], s ? s : "?", off);
    }
    unsigned h = (unsigned)(pc >> 2) & (DCACHE - 1);
    dcache[h].addr = pc;
    dcache[h].fn = f;
    return f;
}

// Always tail-calls guest code, so chains of indirect jumps don't grow the host stack.
// HLE stubs are handled directly here (skipping dispatch_slow and TLS t_hle_fn bounce).
void rt_dispatch(Cpu *c) {
    uint64_t pc = c->pc;
    if (__builtin_expect(pc >= HLE_BASE && pc < HLE_BASE + HLE_SIZE, 0)) {
        rt_unwind_point();
        int i = (int)((pc - HLE_BASE) / 16);
        if (__builtin_expect(i < hle_count && hle_slots[i].fn != NULL, 1)) {
            hle_slots[i].fn(c);
            kernel_gate_reenter();
            return;
        }
    }
    unsigned h = (unsigned)(pc >> 2) & (DCACHE - 1);
    GuestFn f = dcache[h].addr == pc ? dcache[h].fn : dispatch_slow(c);
    __attribute__((musttail)) return f(c);
}

void guest_call(Cpu *c, uint64_t addr) {
    uint64_t lr = c->x[30];
    c->x[30] = 0;
    c->pc = addr;
    rt_dispatch(c);
    c->x[30] = lr;
}

// Host pc -> recompiled guest function containing it ("f_<addr>"), for hosts without symbol lookup.
static int cmp_host(const void *a, const void *b) {
    uint64_t x = ((const uint64_t *)a)[0], y = ((const uint64_t *)b)[0];
    return x < y ? -1 : x > y;
}
// (profiling, ODYSSEY_SAMPLE) every game function's host and guest address, as binary pairs of u64: samples inside the
// game code library are named with it
void rt_dump_host_fns(const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    for (int t = 0; t < ntables; t++)
        for (uint64_t i = 0; i < tables[t].count; i++) {
            uint64_t v[2] = {(uint64_t)(uintptr_t)tables[t].fns[i], tables[t].addrs[i]};
            fwrite(v, sizeof v, 1, f);
        }
    fclose(f);
}
const char *rt_host_fn_name(uint64_t pc, uint64_t *offset) {
    static __thread char name[32];
    uint64_t (*byhost)[2] = g_byhost;
    uint64_t n = g_byhost_n;
    if (!byhost || !n) return NULL;  // prebuilt in dispatch_init so signal handlers never call malloc/qsort
    uint64_t lo = 0, hi = n;  // last entry with host address <= pc
    while (lo < hi) {
        uint64_t mid = (lo + hi) / 2;
        if (byhost[mid][0] <= pc) lo = mid + 1;
        else hi = mid;
    }
    if (!lo || pc - byhost[lo - 1][0] > 0x100000) return NULL;
    snprintf(name, sizeof name, "f_%llx", (unsigned long long)byhost[lo - 1][1]);
    if (offset) *offset = pc - byhost[lo - 1][0];
    return name;
}

static const char *host_sym(uint64_t pc, uint64_t *offset) {
    // (game functions first: they live in odyssey_game.dll, which the OS lookup can only name as a whole)
    const char *s = rt_host_fn_name(pc, offset);
    return s ? s : plat_symbol(pc, offset);
}

// The guest's call chain: lr, then the frame records {previous x29, return address} that x29 links (mangled names).
void rt_print_guest_chain(const Cpu *c) {
    uint64_t off;
    const char *s = loader_symbol_at(c->x[30], &off);
    fprintf(stderr, "  lr  %llx %s+%llx\n", c->x[30], s ? s : "?", off);
    uint64_t fp = c->x[29];
    for (int i = 0; i < 24 && fp >= GUEST_LO && fp < GUEST_HI && !(fp & 7); i++) {
        uint64_t next = ((uint64_t *)(uintptr_t)fp)[0], ret = ((uint64_t *)(uintptr_t)fp)[1];
        if (!ret) break;
        s = loader_symbol_at(ret, &off);
        fprintf(stderr, "  #%-2d %llx %s+%llx\n", i, ret, s ? s : "?", off);
        if (next <= fp) break;
        fp = next;
    }
}

void rt_fatal_trace(void) {
    fprintf(stderr, "host backtrace (guest functions are f_<addr>):\n");
    plat_print_backtrace();
    Cpu *c = kernel_current_cpu();
    if (c) {
        fprintf(stderr, "guest: sp=%llx lr=%llx\n", c->sp, c->x[30]);
        for (int i = 0; i < 31; i += 4)
            fprintf(stderr, "  x%-2d %016llx  x%-2d %016llx  x%-2d %016llx  x%-2d %016llx\n", i, c->x[i], i + 1,
                    c->x[i + 1], i + 2, c->x[i + 2], i + 3, c->x[i + 3]);
        fprintf(stderr, "guest call chain:\n");
        rt_print_guest_chain(c);
    }
    {   // the reason once more, as the log's last line: a launcher's crash note quotes only the log's last 2 KB, which
        // the backtraces fill (#270, #281: the reason was cut off)
        char head[256], advice[512], detail[480];
        diagnostics_reason(head, sizeof head, advice, sizeof advice, detail, sizeof detail);
        fprintf(stderr, "[fatal] %s: %s\n", head, detail);
    }
    plat_fatal_notice();
    // our crash handler also catches SIGABRT: without this abort() re-entered it forever (a 5 GB log)
    signal(SIGABRT, SIG_DFL);
    abort();
}

void rt_udf(Cpu *c, uint64_t pc) {
    (void)c;
    FATAL("undefined instruction / trap at %llx\n", pc);
}

void rt_brk(Cpu *c, uint32_t imm, uint64_t pc) {
    (void)c;
    FATAL("brk #%u at %llx\n", imm, pc);
}

// ---- crash reporting

// Debug data watchpoint: the page is protected; accesses in [lo, hi) are attributed to the host
// function (f_<guest addr>) doing them, then the page is reopened until the next re-arm.
uint64_t g_watch_lo, g_watch_hi;
static uint64_t watch_page;
static void *watch_thread(void *a) {
    (void)a;
    int r = plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_NONE);
    fprintf(stderr, "[watch] page %llx protect -> %d\n", (unsigned long long)watch_page, r);
    for (;;) { plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_NONE); usleep(100); }
    return NULL;
}
void watch_arm(void) {
    if (!g_watch_lo && !watch_page) {  // (debug) ODYSSEY_WATCH=<lo>,<hi> (hex guest addresses), from frame ODYSSEY_WATCH_AT
        static int init;
        static unsigned long long lo, hi, at;
        if (!init) {
            init = 1;
            const char *e = getenv("ODYSSEY_WATCH");
            if (e) sscanf(e, "%llx,%llx", &lo, &hi);
            if ((e = getenv("ODYSSEY_WATCH_AT"))) at = strtoull(e, NULL, 10);
        }
        extern uint64_t renderer_present_count(void);
        if (lo && renderer_present_count() >= at) g_watch_lo = lo, g_watch_hi = hi;
    }
    if (!g_watch_lo || watch_page) return;
    watch_page = g_watch_lo & ~(PLAT_PAGE - 1);
    pthread_t t;
    pthread_create(&t, NULL, watch_thread, NULL);
}

bool rt_fault_watch(uint64_t fa, uint64_t pc) {
    if (!watch_page || fa < watch_page || fa >= watch_page + PLAT_PAGE) return false;
    if (fa >= g_watch_lo && fa < g_watch_hi) {
        static char seen[64][48];
        static int nseen;
        const char *nm = host_sym(pc, NULL);
        if (!nm) nm = "?";
        char key[48];  // (each function + offset once)
        snprintf(key, sizeof key, "%.36s+%llx", nm, (unsigned long long)(fa - g_watch_lo));
        bool found = false;
        for (int i = 0; i < nseen; i++) found |= !strcmp(seen[i], key);
        if (!found && nseen < 64) {
            snprintf(seen[nseen++], 48, "%s", key);
            fprintf(stderr, "[watch] +%#llx by %s\n", fa - g_watch_lo, nm);
        }
    }
    plat_protect(watch_page, PLAT_PAGE, PLAT_PROT_RW);
    return true;
}

void rt_fault_report(const char *what, uint64_t fa, uint64_t pc, uint64_t lr) {
    extern void diagnostics_fault(const char *, uint64_t, uint64_t, uint64_t);
    diagnostics_fault(what, fa, pc, lr);
    uint64_t po = 0, lo = 0;
    const char *ps = host_sym(pc, &po), *ls = host_sym(lr, &lo);
    extern void diagnostics_fault_where(const char *, uint64_t);
    diagnostics_fault_where(ps, po);  // (the report's "Where": game code, a driver, or ours)
    fprintf(stderr, "\n*** %s accessing %#llx\n    host pc %llx (%s+%llx)\n    host lr %llx (%s+%llx)\n", what,
            (unsigned long long)fa, (unsigned long long)pc, ps ? ps : "?", (unsigned long long)po,
            (unsigned long long)lr, ls ? ls : "?", (unsigned long long)lo);
    rt_fatal_trace();
}

void crash_handler_install(void) { plat_crash_handler_install(); }
