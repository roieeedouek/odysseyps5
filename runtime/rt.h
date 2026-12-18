// Runtime-internal declarations.
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>

#include "cpu.h"
#include "platform.h"

#define LOG(...) fprintf(stderr, __VA_ARGS__)
#define FATAL(...) (fprintf(stderr, "FATAL: " __VA_ARGS__), rt_fatal_trace())
// A debug switch (an ODYSSEY_* variable) that is set or not, read once: for code the game calls thousands of times a
// second - getenv on Windows searches the whole environment under the C library's lock (nvnTextureInitialize /
// Finalize spent ~11% of the game thread's busy time in it, 2026-11-21).
#define ENV_ON(name) ({ static int env_on_ = -1; if (env_on_ < 0) env_on_ = getenv(name) != NULL; env_on_; })

// ---- address space layout (guest addresses == host addresses)
// Guest addresses must fit in 39 bits, so the guest lives in a 12.5 GB window at 0x70_0000_0000 claimed at startup (see
// main.c). macOS keeps 0xFC0000000-0x7000000000 reserved in every process (no access;
// mach_vm_allocate there fails with KERN_NO_SPACE - the app, dyld's shared cache, stacks and malloc sit lower), so the code mod's rtld slot can't sit directly below main there:
// platform/macos.c reserves it at the highest free 16 MB-aligned place below 0xF00000000.
//
// PS5 (__PROSPERO__): Mesa RADV reserves [256 GiB, 512 GiB) of the process for device memory, which 0x70_0000_0000
// (448 GiB) sits in. The whole layout moves down to 64 GiB (0x10_0000_0000): every region keeps its offset from GUEST_LO,
// so the default window [0x1000000000, 0x1320000000) - 12.5 GiB - fits in one 16 GiB-aligned PS5 virtual range
// reservation, and the code mod's rtld slot isn't part of it (GUEST_RESERVE_LO == GUEST_LO). Code that names a game
// address uses MAIN_ADDR(offset) & co (below) - never a 0x70... literal - so it is right at either base; the generated
// code is lifted at the PS5 bases (tools/gen.py, tools/odyssey_patches.py rebases its sites to them).
#ifdef __PROSPERO__
#define GUEST_LO     0x1000000000ull
#define GUEST_HI_DEFAULT  0x1320000000ull
#define GUEST_HI_EXTENDED 0x1450000000ull
#else
#define GUEST_LO     0x7000000000ull
// The window's end: GUEST_HI_DEFAULT, or GUEST_HI_EXTENDED with Extended memory on (HEAP_MAX below). A variable, set
// once before the game boots (kernel_memory_layout_init) and never changed after.
#define GUEST_HI_DEFAULT  0x7320000000ull
#define GUEST_HI_EXTENDED 0x7450000000ull   // (the heap's 8 GB end + the same 256 MB the default leaves after it)
#endif
extern uint64_t g_guest_hi;  // (defined by the platform file: platform/linux.c, windows.c, macos.c)
#define GUEST_HI     g_guest_hi
// rtld (a code mod's module list, runtime/rtld.c): the game's own rtld image, below main's slot - 16 MB, which main
// leaves free on 1.0.0 and 1.4.1 (its image starts at MAIN_BASE). No code mod: the window is unchanged, nothing of it
// is claimed or loaded.
#define RTLD_SIZE    0x0001000000ull
#ifdef __APPLE__
// macOS: where platform/macos.c's scan found a free 16 MB below the game (0: none this boot, and the code mod doesn't run
// - rtld.c's why). Never inside the window, and 16 MB-aligned, so an alias of it at a 64 KB-congruent address in
// ALIAS_BASE is at the same offset in its pages as its source (platform/macos.c plat_alias).
#define RTLD_BASE rt_rtld_base()   // (platform.h: the reservation's base)
// ... and the window is upstream's again: [GUEST_LO, GUEST_HI), with the rtld slot a reservation of its own below it.
#define GUEST_RESERVE_LO GUEST_LO
#elif defined(__PROSPERO__)
// PS5: the slot's address is kept (MAIN_BASE - 16 MB), but it is outside the reservation, which starts at main's base -
// [GUEST_LO, GUEST_HI) is 16 GiB-aligned for the PS5's virtual range reservation. A code mod (and so rtld) isn't
// supported on PS5: nothing is ever mapped there.
#define RTLD_BASE    0x0FFF000000ull
#define GUEST_RESERVE_LO GUEST_LO
#else
#define RTLD_BASE    0x6FFF000000ull   // (MAIN_BASE - 16 MB: LibHakkun sorts its module list by base, rtld first)
// The host reservation starts at the rtld slot (main.c): with no code mod nothing is ever mapped or reported there
// (query_memory still starts the guest's view at GUEST_LO).
#define GUEST_RESERVE_LO RTLD_BASE
#endif
// As the console's rtld has them (main, subsdk0, sdk): the bases `make gen` generates the modules at. Each image fits in
// its slot (a slot's size is what the next base leaves it: main's in 48 MB, subsdk0's in 16 MB, sdk's in 0x8000000).
#define MAIN_BASE    (GUEST_LO + 0x0000000000ull)   // PC 0x7000000000, PS5 0x1000000000
#define SUBSDK0_BASE (GUEST_LO + 0x0003000000ull)   // Odyssey's multimedia library
#define SDK_BASE     (GUEST_LO + 0x0004000000ull)   // system libraries: image fits in 0x8000000 (128 MB)
// A game address by its offset in its module: what the console (and the PC build) has at 0x7000000000 + off is at
// MAIN_ADDR(off) here (PS5: 0x1000000000 + off). Constant expressions, so static tables may use them.
#define MAIN_ADDR(off)    (MAIN_BASE + (uint64_t)(off))
#define SUBSDK0_ADDR(off) (SUBSDK0_BASE + (uint64_t)(off))
#define SDK_ADDR(off)     (SDK_BASE + (uint64_t)(off))
// subsdk4 (a code mod, codemod.h): the first 2 MB boundary after subsdk0's image (after main's, without a subsdk0) - on
// 1.0.0, whose images are main 0x7000000000-0x70025a8000, subsdk0 0x7003000000-0x70036bb000 and sdk
// 0x7004000000-0x7004a11000: 0x7003800000. It lies between subsdk0 and sdk, as on the console (LibHakkun sorts the module
// list by base: index 0 rtld, 1 main, the last sdk), so its image has to end at or before SDK_BASE; and LibHakkun writes
// B / BL into it from main's and sdk's code, so it is within 128 MB of both (0x7003800000 is 56 MB from main's base).
// The exact rule is subsdk4_base's (runtime/codemod.c: 0, with why, when it fails; the mod then doesn't load).
// (each at its offset from GUEST_LO: PC 0x70..., PS5 0x10...)
#define HLE_BASE     (GUEST_LO + 0x0080000000ull)   // fake addresses for host-implemented functions
#define HLE_SIZE     0x0000100000ull
#define TLS_BASE     (GUEST_LO + 0x0090000000ull)
#define TLS_SIZE     0x0000100000ull
#define HLE_HEAP     (GUEST_LO + 0x0092000000ull)   // guest-visible memory owned by host code
#define HLE_HEAP_SIZE 0x000E000000ull
#define ALIAS_BASE   (GUEST_LO + 0x0100000000ull)   // alias region (svcMapMemory targets)
#define ALIAS_SIZE   0x0100000000ull
#define HEAP_BASE    (GUEST_LO + 0x0240000000ull)
// The most the game's heap can grow to (svcSetHeapSize). 3.25 GB, as always; with Extended memory on (settings.ini
// extended_memory, Settings > Mods & Online; #279: HD texture packs whose code patch makes the game's root heap
// ~6 GB) 8 GB, as the Switch emulators' 8 GB memory option the packs are made for. HEAP_MAX_DEFAULT is also the bound shaders are
// translated with (maxwell_gmem_size): it stays the same either way, so no shader is translated or prepared again -
// with Extended memory on, shaders reach the heap only through windows (nvn/vulkan/exec.c gwin_*), whose offsets are
// far under it. kernel.c kernel_memory_layout_init sets these, once, before the game boots.
#define HEAP_MAX_DEFAULT  0x00D0000000ull   // 3.25 GB
#define HEAP_MAX_EXTENDED 0x0200000000ull   // 8 GB: HEAP_BASE + it = 0x7440000000 (PS5 0x1440000000), inside 39 bits
extern uint64_t g_heap_max;  // (defined with g_guest_hi)
#define HEAP_MAX     g_heap_max
bool rt_extended_memory(void);  // Extended memory is on this run (kernel.c)

// ---- loader.c
typedef struct Module {
    const char *name;
    uint8_t build_id[8];  // (the first 8 bytes of the NSO's 32)
    uint64_t base, size;
    uint64_t text_off, text_size, ro_off, ro_size, data_off, data_size;
    uint64_t dynamic, init, fini, init_array, init_array_sz, fini_array, fini_array_sz;
    uint64_t symtab, strtab, nsyms;
    const char *file;  // the NSO it was loaded from (main, sdk, ...)
    bool codemod;      // a code mod's module (subsdk4: every import that can't run is reported, codemod.h)
} Module;

extern Module g_modules[5];
extern int g_nmodules;
Module *loader_module(const char *name);  // NULL if that module isn't loaded
Module *loader_rtld_module(void);  // a code mod's rtld image (data only, not in g_modules); NULL: none
uint64_t loader_peek_base(const char *name);  // its base (rt.h's, above) whatever is loaded; 0: not a game module
// The guest image size an NSO loads as (load_nso: its data segment's end plus bss, to 16 KB); 0: not an NSO.
uint64_t loader_nso_size(const char *path);
bool loader_main_is_v141(void);           // main is Super Mario Odyssey 1.4.1's (runtime/odyssey_v141.h)

// Which game the loaded files are, from main's build id (loader_load): Odyssey's own hooks (hle/odyssey_*.c,
// tools/odyssey_patches.py) only run for its version 1.0.0.
typedef enum { GAME_OTHER, GAME_ODYSSEY = 2 } Game;
extern Game g_game;
static inline bool game_is_odyssey(void) { return g_game == GAME_ODYSSEY; }
void odyssey_boot(void);  // each boot after dispatch_init: Odyssey test tools (hle/odyssey_warp.c)
void odyssey_coop_boot(void);
void odyssey_native_120_boot(void);
bool odyssey_native_120_enabled(void);  // (90 or 120 draws a second: the extra-draw loop on)
int odyssey_native_hz(void);              // its draws a second: 90 or 120 (60: off)
Game loader_peek_game(const char *nso_path);  // from the file's header alone, before loading (GAME_OTHER: unknown)
void loader_load(const char *exefs_dir);  // (again after a reboot: modules are reloaded into wiped memory)
uint64_t loader_find_symbol(const char *name);
const char *loader_symbol_at(uint64_t addr, uint64_t *offset);
// Make loader_load load one more module (name, path, base) if one runs (a code mod: runtime/rtld.c): NULL: it stays out.
// Called before loader_load. (The rtld image: a code mod's module list's index 0.)
void loader_add_module(const char *name, const char *path, uint64_t base);
// A code mod's rtld image (`loader_add_module("rtld", ...)`; rt.h RTLD_BASE): loaded as data, never run, and not one of
// g_modules. Its pages (text_off/text_size, ro..., data... and size: as load_nso's), for kernel_init's regions.
bool loader_rtld_image(uint64_t *base, uint64_t *size, uint64_t *text_off, uint64_t *text_size, uint64_t *ro_off,
                       uint64_t *ro_size, uint64_t *data_off, uint64_t *data_size);

// ---- dispatch.c
typedef void (*HostFn)(Cpu *c);
void dispatch_init(void);
GuestFn dispatch_lookup(uint64_t addr);
uint64_t hle_register(const char *name, HostFn fn);  // returns fake guest address
HostFn hle_lookup_impl(const char *name);
void hle_override(uint64_t guest_addr, HostFn fn, const char *name);
void rt_fatal_trace(void) __attribute__((noreturn));
void rt_print_guest_chain(const Cpu *c);  // lr and the x29 frame chain, with symbol names (stderr)
void crash_handler_install(void);  // per thread (alternate signal stack)
void rt_tramp_init(void);  // a code mod's text as loaded, for its trampolines' backups (dispatch.c, main.c)
// At pc, the backup of a trampoline on an entry site T: the lifted body of T (runtime/dispatch.c; the test runs it on
// hand-made backups). text, loaded: the mod's .text live and as the image had it, base and size where; t->site: the entry
// site's lifted body there (NULL: none). False with why set: a backup's words that aren't one (the FATAL's reason).
typedef struct {
    GuestFn (*site)(uint64_t site);                // an entry site's lifted original body (NULL: no site)
    bool (*orig)(uint64_t site, uint32_t *word);   // its original word (the backup's first)
} RtTrampSites;
GuestFn rt_tramp_lookup(const uint32_t *text, const uint32_t *loaded, uint64_t base, uint64_t size,
                        const RtTrampSites *t, uint64_t pc, bool *why);

// ---- kernel.c
typedef struct KThread KThread;
void kernel_init(void);
void kernel_stop_threads(void (*idle)(void));  // reboot: unwind every guest thread and join it (idle: called while waiting)
void kernel_reset(void);                       // reboot: empty handle table, memory map, thread list
KThread *kernel_create_main_thread(uint64_t entry, uint64_t stack_size, int prio);
void kernel_run_main(KThread *t, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t x3);
uint32_t kernel_current_thread_handle(void);
// Core gates (kernel.c): a guest thread about to wait in host code (vsync, GPU) lets the other threads of its core
// run; it takes the core back when it returns to guest code (SVC exit, HLE return, kernel_gate_reenter).
void kernel_block_begin(void);
void kernel_gate_reenter(void);
// A stretch of guest code run off the core gate (a decoder: no shared per-core state) - unlike kernel_block_begin, an SVC
// inside it (a file read, a lock) doesn't take the core back on its way out; kernel_ungated_end does. Nests.
void kernel_ungated_begin(void);
void kernel_ungated_end(void);
void kernel_preempt_point(void);  // (fnprof.c: a function entry while a higher-priority thread waits for a core)
Cpu *kernel_current_cpu(void);

// ---- ipc.c
typedef struct Service Service;
int ipc_handle_request(Cpu *c, uint32_t handle);
uint32_t ipc_connect_named_port(const char *name);

// ---- rtld.c: the parts of rtld a code mod sees (docs/smoo-plus.md). Nothing here does anything without
// a code mod (loader_module("subsdk4") != NULL): vanilla loads no rtld, lists no pages and builds no module list.
// Before loader_load relocates a code mod: the module list (rtld_prepare), and after it, where LibHakkun's
// g_pAutoLoadList is (rtld_register_host_data). A code mod's page of its own before its image is copied in
// (rtld_module_pages, loader.c load_nso). False: the mod doesn't run this boot, or its hooks can't work (logged).
void rtld_prepare(const char *exefs, bool subsdk4);
bool rtld_register_host_data(void);
bool rtld_module_pages(uint64_t base);
// The boot, after the modules' relocation and before a code mod's DT_INIT (main.c): every module's RW alias and the list's
// nodes, as LibHakkun's initModuleList makes them. False, why set: the mod's init would abort - the game runs without it.
bool rtld_build(char *why, size_t why_size);
void rtld_reset(void);                      // (nothing of the last boot)
bool rtld_on(void);                         // a code mod is loaded: rtld's work is on
uint64_t rtld_node_address(uint64_t base);  // a module's RoModule node (its MOD0's module_object)
void *rtld_list(void);                   // the RoModuleList, 0: not built
int rtld_node_count(void);                  // modules on the list
const char *rtld_image_path(void);          // where the rtld image comes from (exefs/rtld)
// The RW aliases the modules got (src: what they alias). The kernel lists them as Alias regions (kernel.c
// rtld_kernel_init), so QueryMemory doesn't report them free.
int rtld_alias_count(void);
bool rtld_alias_at(int i, uint64_t *addr, uint64_t *size, uint64_t *src);
bool rtld_alias_source(uint64_t addr, uint64_t size, uint64_t src);  // (kernel.c svc 0x74: one rtld.c made)
bool rtld_alias_unmap(uint64_t addr, uint64_t size);  // (svc 0x75: the alias gone again)

// ---- rtld.c's pieces (tests/codemod_os_test.c runs them on real NSOs): the node of a module, its symbols, the list
void rtld_ro_module_init(void *node, uint64_t base, uint64_t dynamic);  // rtld's RoModule::Initialize, addr: a 0x108 node
const char *rtld_ro_module_symbol(const void *node, const char *name, uint64_t *value);  // GetSymbolByName (DT_HASH)
uint32_t rtld_elf_bucket_hash(const char *name);
void rtld_list_push_back(void *list, void *node);  // RoModuleList::pushBack, the list object as the sentinel
const uint8_t *rtld_find_build_id(uint64_t rodata_start, uint64_t rodata_end);
bool rtld_mod_autoload_list(uint64_t base, uint64_t *value);  // the mod's own g_pAutoLoadList's symbol
#if defined(RTLD_TEST)  // (tests/codemod_os_test.c, built with -DRTLD_TEST: a node at an address the compiler can't know)
uint64_t rtld_test_unseen(uint64_t addr);
void rtld_node_init_at(uint64_t node, uint64_t base, uint64_t dynamic);  // (rtld_ro_module_init, by address)
const char *rtld_node_symbol_at(uint64_t node, const char *name, uint64_t *value);  // (rtld_ro_module_symbol, by address)
#endif

// ---- in-place reboot (main.c): boot the game again without leaving the process
enum { RT_REBOOT_NONE, RT_REBOOT_GAME };  // GAME: boot the game again (the menu, tests)
void rt_request_reboot(int kind);  // any thread; the window loop (ui_run) returns it and main() carries it out
int rt_reboot_requested(void);
extern volatile int g_rt_unwind;   // set while guest threads are being stopped (kernel.c)
void rt_unwind_point(void);        // guest threads: unwind to thread_main if a reboot is stopping them
// A host wait that only ends when asked (a service's blocking host call: bsd.c's sockets): a service registers its stop
// here once, and kernel_stop_threads runs every one as unwinding starts, before it waits for the guest threads - so a
// thread sitting in such a call wakes, returns through its svc, and reaches the reboot's safe point. The function runs
// on every reboot: it must be safe to call again.
void rt_unwind_hook(void (*fn)(void));

// ---- ui (runtime/nvn/metal.m)
int ui_run(void);  // window loop; returns the reboot kind requested (the window stays open)

// ---- helpers
void guest_call(Cpu *c, uint64_t addr);   // call guest function at addr (saves/restores x30)
uint64_t guest_sym(const char *name);     // cached loader_find_symbol, fatal if missing
void *hle_alloc(uint64_t size);           // zeroed guest-visible memory (never freed)
extern const char *g_romfs_dir;
