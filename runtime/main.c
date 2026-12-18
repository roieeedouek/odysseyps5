// Super Odyssey PC Recomp entry: load modules, set up the kernel, run nn::init::Start on the main thread.
#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include "codemod.h"
#include "gamelib.h"
#include "gamelib_codemod.h"
#include "diagnostics.h"
#include "paths.h"
#include "settings.h"
#include "smoo_install.h"
#include "hle.h"
#include "kernel.h"
#include "rt.h"
#include "romfs_build.h"
#include "ui/setup.h"
#include "updater.h"

const char *g_romfs_dir;

#ifndef __APPLE__
static void ui_exit_if_open(void) {
    extern SDL_Window *ui_window(void);
    extern void vk_exit_now(void);
    SDL_Window *w = ui_window();
    if (w) { SDL_HideWindow(w); vk_exit_now(); }
}
#else
static void ui_exit_if_open(void) {}
#endif

// rtld normally passes these to nn::init::Start: run every module's init/fini arrays.
static void run_array(Cpu *c, uint64_t arr, uint64_t size) {
    for (uint64_t i = 0; i < size / 8; i++) {
        uint64_t fn = ((uint64_t *)arr)[i];
        if (fn) guest_call(c, fn);
    }
}

// nn::init::Start calls x2 right after nnosInitialize and x3 after nninitStartup, just before
// nnMain: SDK constructors run early, the game's run once nninitStartup has set up its heap.
// rtld runs a module's DT_INIT, which registers it (and its TLS template) with musl via
// __nnmusl_init_dso and then runs its init_array; fall back to the array if there is no DT_INIT.
static void module_init(Cpu *c, Module *m) {
    LOG("init %s (DT_INIT %llx, %llu init_array entries)\n", m->name, m->init, m->init_array_sz / 8);
    if (m->init) guest_call(c, m->init);
    else run_array(c, m->init_array, m->init_array_sz);
}

// The modules' init, in rtld's order: main, subsdk0, subsdk4 (a code mod), sdk (the monitor's rtld builds g_AutoLoad as it
// starts them and main is index 1: codemod.h's place for the mod, between subsdk0 and sdk). Here, in the two rtld calls
// nn::init::Start makes (its x2 and x3):
// - x2, right after nnosInitialize: sdk. The system libraries' constructors run first: the game's code and a code mod's
//   call the SDK's services, whose objects are those constructors' (a service handle is what they make).
// - x3, after nninitStartup: subsdk0 (Odyssey's multimedia library) and subsdk4 after it, then main: their constructors
//   may allocate and main depends on them.
// A code mod's DT_INIT is LibHakkun's __module_entry__ (the mod is linked with -Wl,-init=__module_entry__, with
// HAKKUN_STANDALONE off). It is not an rtld: it builds its own view of the module list (initModuleList), loads the symbols
// it needs from the sail database, runs its constructors (callInitializers) and calls hkMain, which installs its hooks
// into the game's code. It does not start or relocate the other modules, and it calls neither nninitStartup nor nnMain:
// this runtime does, in this order (subsdk0, subsdk4, main), so main's constructors and nninitStartup run on the code as
// the mod hooked it.
static void rtld_init_sdk(Cpu *c) { module_init(c, loader_module("sdk")); }
static void rtld_init_main(Cpu *c) {
    Module *sub = loader_module("subsdk0");
    if (sub) module_init(c, sub);
    Module *mod = loader_module("subsdk4");
    if (mod) {
        // rtld's list and the modules' RW aliases, as rtld builds them before it starts a module: LibHakkun's
        // initModuleList (the mod's first line) needs them (runtime/rtld.c). Without them the mod's init would abort
        // (HK_ABORT_UNLESS): the game runs without it.
        char why[400];
        if (!rtld_build(why, sizeof why)) {
            LOG("[codemod] %s doesn't run this boot: %s", codemod_state()->mod ? codemod_state()->mod->name : "the code mod",
                why);
            mod = NULL;
        }
    }
    if (mod) module_init(c, mod);
    module_init(c, loader_module("main"));
}

// Claim the guest address range before anything else can map there. The host allocator places
// regions at random addresses in the same window; on a collision, re-exec for a fresh layout.
// (macOS also reserves the code mod's rtld slot below the window there, at a free place of its own: rt.h RTLD_BASE.)
#ifdef __PROSPERO__
// PS5: no re-exec of itself, and the platform library (libps5platform: its own constructors, then plat_init's
// platform_init) must be up before memory is reserved - so the window is claimed at the start of main(), right after
// plat_init (below), not from a constructor. [GUEST_RESERVE_LO, GUEST_HI) = [0x1000000000, 0x1320000000): one 16 GiB
// vrange reservation, below RADV's [256 GiB, 512 GiB). Extended memory grows it later (kernel_memory_layout_init).
static void reserve_guest_space_ps5(void) {
    if (plat_reserve_guest_space(GUEST_RESERVE_LO, GUEST_HI)) {
        LOG("[ps5] guest window %llx-%llx reserved\n", (unsigned long long)GUEST_RESERVE_LO, (unsigned long long)GUEST_HI);
        return;
    }
    fprintf(stderr, "FATAL: guest address range %llx-%llx is not free\n", (unsigned long long)GUEST_RESERVE_LO,
            (unsigned long long)GUEST_HI);
    plat_terminate();
}
#else
__attribute__((constructor(101))) static void reserve_guest_space(void) {
    if (plat_reserve_guest_space(GUEST_RESERVE_LO, GUEST_HI)) return;
    const char *tries = getenv("ODYSSEY_REEXEC");
    int n = tries ? atoi(tries) : 0;
    if (n >= 20) {
        fprintf(stderr, "FATAL: guest address range %llx-%llx is not free\n", GUEST_RESERVE_LO, GUEST_HI);
        exit(1);
    }
    char buf[16];
    snprintf(buf, sizeof buf, "%d", n + 1);
    setenv("ODYSSEY_REEXEC", buf, 1);
    plat_exec(NULL);
    perror("re-exec");
    exit(1);
}
#endif

// ------------------------------------------------------------------ boot / in-place reboot
// Restarting the game (menu) reboots it inside this process: the window, GPU device, settings and shader caches stay.
// rt_request_reboot (menu, any thread) makes ui_run return on the main thread, which then: stops every guest thread
// (kernel_stop_threads: each unwinds at its next svc / HLE call / wait), stops the host threads that read guest memory
// (quiesce_host_threads, below), resets the renderer (textures, address-keyed caches) and all per-boot host state
// (RT_ON_RESET hooks: services, HLE features, audio), empties the kernel, wipes guest memory, and boots again.
static _Atomic int g_reboot;
void rt_request_reboot(int kind) {
    LOG("[reboot] requested\n");
    g_reboot = kind;
}
int rt_reboot_requested(void) { return g_reboot; }

// ODYSSEY_REBOOT_AT=<frame>[,...] (test): restart the game in place at that presented frame (frames count on).
// Called by the presenter every frame.
void reboot_test_frame(uint64_t frame) {
    static const char *next;
    static int init;
    if (!init) { init = 1; next = getenv("ODYSSEY_REBOOT_AT"); }
    if (!next || !*next || (long)frame < atol(next)) return;
    next = strchr(next, ',');
    if (next) next++;
    rt_request_reboot(RT_REBOOT_GAME);
}

#ifdef __APPLE__
extern const ResetFn __start_resets[] __asm__("section$start$__DATA$__rt_reset");
extern const ResetFn __stop_resets[] __asm__("section$end$__DATA$__rt_reset");
#elif defined(__linux__) || defined(__PROSPERO__)
extern const ResetFn __start_resets[], __stop_resets[];  // (ELF - PS5's too, ld.lld: defined by the linker)
#else
// PE/COFF: .rst$a < .rst$m (entries, hle.h) < .rst$z (the linker sorts by the text after '$')
__attribute__((section(".rst$a"), used)) static const ResetFn __start_resets[1];
__attribute__((section(".rst$z"), used)) static const ResetFn __stop_resets[1];
#endif

void backend_reset(void);             // renderer: GPU idle, game textures and address-keyed caches dropped
void backend_guest_memory_reset(void);  // renderer: guest memory was replaced (re-wrap the heap)
void backend_clear_window(void);      // a black frame while the game is down

// Host threads that read guest memory, stopped before the renderer lets go of it (backend_reset: on Linux the Vulkan
// backend unmaps the placed guest heap at HEAP_BASE, exec.c vk_exec_reset). Their RT_ON_RESET hooks run after
// backend_reset, so they only free what is left there.
void audio_stop_threads(void);        // services/audio.c: the mixer (reads ADSR/ADPCM wave data) and the audout thread
void rq_drain(void);                  // nvn/rqueue.c: the queued lists, fences and presents (they read guest memory)
#ifndef __APPLE__
void interp_quiesce(void);            // nvn/vulkan/device.c: a frame's matching / replay, queued or running
void vk_shader_jobs_quiesce(void);    // nvn/vulkan/exec.c: shader jobs (they read the shader code)
#endif
// (macOS has none of those: the Metal backend has no render thread (rqueue.c rq_enabled), no interpolation thread and no
// background shader jobs - it translates, compiles and submits on the game thread - and its backend_reset waits for the
// GPU and drops the guest heap's wrapper itself, metal.m. The audio threads and the render queue above apply to every OS.)

// Reboot, step 1.5: every host thread that may read the game's memory stops before the backend drops it. The audio
// mixer did not, and read wave data in the unmapped heap during a restart (renderer_tick -> adpcm_next, signal 11).
// Nothing hands them new work once the guest threads have stopped: what is queued is drained or dropped, and only a
// job already running is waited out.
static void quiesce_host_threads(void) {
    uint64_t t0 = plat_now_ns();
    audio_stop_threads();
    rq_drain();
#ifndef __APPLE__
    interp_quiesce();          // (a frame the drained queue handed over: its replay reads guest buffers)
    vk_shader_jobs_quiesce();  // (last: a replay's or a list's draws may still have queued a job)
#endif
    LOG("[reboot] host threads quiesced in %llums\n", (unsigned long long)((plat_now_ns() - t0) / 1000000));
}

static void reboot_idle(void) {  // (main thread, while guest threads stop) keep the window alive
    SDL_Event e;
    while (SDL_PollEvent(&e))
        if (e.type == SDL_EVENT_QUIT) { LOG("window closed\n"); extern void vk_exit_now(void); vk_exit_now(); }
}

static void teardown(void) {
    uint64_t t0 = plat_now_ns();
    kernel_stop_threads(reboot_idle);
    quiesce_host_threads();
    backend_clear_window();
    backend_reset();
    const ResetFn *start = __start_resets, *stop = __stop_resets;
    __asm__("" : "+r"(start), "+r"(stop));  // separate objects: keep the compiler from reasoning about them
    int n = 0;
    for (const ResetFn *p = start; p < stop; p++)
        if (*p) { (*p)(); n++; }
    kernel_reset();
    // macOS: the code mod's rtld slot below the window keeps its reservation (the next boot's loader shares its image
    // there again); the window's own pages come back zero.
    if (!plat_reset_guest(GUEST_LO, GUEST_HI)) FATAL("cannot reset guest memory\n");
    backend_guest_memory_reset();
    g_nmodules = 0;
    g_reboot = RT_REBOOT_NONE;
    LOG("[reboot] game torn down in %llums (%d reset hooks)\n", (unsigned long long)((plat_now_ns() - t0) / 1000000), n);
}

// A code mod (runtime/codemod.h) is on, and the loaded library is the plain game code: the game runs without the mod
// (boot, above). loader_load (which scans again) reads this: no mod, no subsdk4, and a vanilla run. dispatch_init then
// finds the vanilla library's modules and no subsdk4, which is what is loaded - as with no code mod at all.
void codemod_off(void) {
    CodeModState *s = codemod_state_writable();
    snprintf(s->why, sizeof s->why, "%s", "the game code loaded is the one without its hooks");
    s->mod = NULL;  // (its path, hash and base stay: only what runs is none)
}

static void boot(const char *root) {
    char exefs[1024], romfs[1024], npdm_path[1024];
    snprintf(exefs, sizeof exefs, "%s/exefs", root);
    snprintf(romfs, sizeof romfs, "%s/romfs", root);
    snprintf(npdm_path, sizeof npdm_path, "%s/main.npdm", exefs);
    if (!g_romfs_dir) g_romfs_dir = strdup(romfs);

    char why[512];
    codemod_scan();  // (which code mod runs this start: which library to load, and subsdk4)
    // Settings > Online's SMOO-Plus: Online multiplayer on, no copy installed and no copy of the player's own in mods/
    // that runs - this start fetches the app's copy in the background (runtime/smoo_install.c smoo_install_boot; the
    // next start's scan finds it). After codemod_scan: it is what loaded the settings and scanned the mods, and the
    // download must not delay the game. The configure and setup-only starts return before boot() (main, above).
    smoo_install_boot();
    if (!gamelib_load(root, why, sizeof why)) FATAL("%s\n", why);
    // A code mod on, and the plain game code loaded (no library built with it): the game runs without the mod. Its
    // library (odyssey_game-<its hash>.<ext>, runtime/codemod.h) is a developer build - `make codemod` (README) - not
    // something the game builds for the player yet. Without it there is no subsdk4 either: the mod's hooks aren't in
    // the game code this run.
#ifdef _WIN32
    // (Windows maps the aliases only with the window in placeholder mode: platform/windows_mem.c; an older Windows
    // without VirtualAlloc2 / MapViewOfFile3 got the plain window, and the mod can't run)
    {
        extern bool win_guest_placeholders(void);  // runtime/platform/windows_mem.c
        if (codemod_state()->mod && !win_guest_placeholders()) {
            LOG("[codemod] %s: this Windows can't map a page twice (VirtualAlloc2 / MapViewOfFile3 need Windows 10 "
                "1803): running without the mod\n", codemod_state()->mod->name);
            codemod_off();
        }
    }
#endif
    if (!gamelib_is_modded() && codemod_state()->mod) {
        LOG("[codemod] %s's game code isn't built (dev: make codemod CODEMOD=<path> SITES=<manifest>): "
            "running without the mod\n", codemod_state()->mod->name);
        codemod_off();
    }
    loader_load(exefs);  // (subsdk4 after its base was checked: a mod that can't run is left out, with why in the log)
    // A code mod's text as loaded, for its trampolines' backups (runtime/dispatch.c: rt_tramp_init). Nothing without one.
    if (loader_module("subsdk4")) rt_tramp_init();
    { extern void settings_load(void); settings_load(); }
    kernel_init();
    dispatch_init();
    if (game_is_odyssey()) {
        odyssey_boot();
        odyssey_native_120_boot();
        odyssey_coop_boot();
    }

    uint32_t stack_size = 0x100000;
    int prio = 44;
    FILE *f = fopen(npdm_path, "rb");
    if (f) {
        uint8_t meta[0x80];
        if (fread(meta, 1, sizeof meta, f) == sizeof meta && !memcmp(meta, "META", 4)) {
            prio = meta[0xE];
            stack_size = *(uint32_t *)(meta + 0x1C);
        }
        fclose(f);
    }
    LOG("main thread: prio %d, stack 0x%x\n", prio, stack_size);

    uint64_t start = loader_find_symbol("_ZN2nn4init5StartEmmPFvvES2_");
    if (!start) FATAL("nn::init::Start not found\n");
    uint64_t init_fn = hle_register("<rtld_init_sdk>", rtld_init_sdk);
    uint64_t fini_fn = hle_register("<rtld_init_main>", rtld_init_main);
    KThread *t = kernel_create_main_thread(start, stack_size, prio);
    kernel_run_main(t, t->handle, 0, init_fn, fini_fn);  // nn::init::Start(thread_handle, args_region, init, fini)
}

// (tests) ODYSSEY_MEM_TRACE=1: memory in RAM / committed every half second from the start, in the log - each jump next
// to the log lines around it shows which step of the start-up it came from
static int mem_trace(void *arg) {
    (void)arg;
    uint64_t t0 = plat_now_ns(), last = 0;
    for (;;) {
        uint64_t c = plat_private_bytes();
        LOG("[memtrace] %.1f s: %llu MB in RAM, %llu MB committed\n", (plat_now_ns() - t0) / 1e9,
            (unsigned long long)(plat_resident_bytes() >> 20), (unsigned long long)(c >> 20));
#ifdef _WIN32
        extern void plat_mem_map_log(void);  // (what it is made of, each time it moved by 150 MB)
        if (c > last + (150ull << 20) || c + (150ull << 20) < last) { plat_mem_map_log(); last = c; }
#endif
        SDL_Delay(500);
    }
    return 0;
}

// ODYSSEY_TEST_CRASH=<kind> (tests of the crash report and its notices, 2026-11-19): ODYSSEY_TEST_CRASH_AFTER seconds
// (default 20) into the game, stop as that kind of crash does - the same error lines as the real ones. vram: a Vulkan
// call out of device memory; ram: out of host memory; devlost: Vulkan device lost; illegal: an illegal instruction;
// fatal: another FATAL error; segv: an access violation; ram-segv: an access violation with memory reported low
// (ODYSSEY_TEST_MEMORY_LOW). missing-file is in services/fs.c: the RomFS image opened under a name that isn't there.
static int test_crash(void *arg) {
    const char *kind = arg, *after = getenv("ODYSSEY_TEST_CRASH_AFTER");
    SDL_Delay((Uint32)((after ? atof(after) : 20) * 1000));
    LOG("[test] crash: %s\n", kind);
    if (!strcmp(kind, "vram")) FATAL("vmaCreateImage(g_vk.vma, &ci, &ai, &b->image, &b->mem, NULL) failed: %d (%s:%d)\n", -2, __FILE__, __LINE__);
    if (!strcmp(kind, "ram")) FATAL("nvn: out of host memory for commands\n");
    if (!strcmp(kind, "devlost")) FATAL("vkQueueSubmit(g_vk.queue, 1, &si, fence) failed: %d (%s:%d)\n", -4, __FILE__, __LINE__);
    if (!strcmp(kind, "illegal")) __builtin_trap();
    if (!strcmp(kind, "fatal")) FATAL("test: the game asked for something the PC port does not have yet\n");
    if (!strcmp(kind, "ram-segv")) {
#ifdef _WIN32
        _putenv_s("ODYSSEY_TEST_MEMORY_LOW", "1");
#else
        setenv("ODYSSEY_TEST_MEMORY_LOW", "1", 1);
#endif
    }
    *(volatile int *)(uintptr_t)8 = 1;
    return 0;
}

int main(int argc, char **argv) {
    // --configure: the configuration program (Super Odyssey Configuration.exe starts the game's program so) - the
    // settings page alone, no game; set before plat_init, which names the log after it (platform.h plat_log_name)
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--configure")) {
#ifdef _WIN32
            _putenv_s("ODYSSEY_CONFIGURE", "1");
#else
            setenv("ODYSSEY_CONFIGURE", "1", 1);
#endif
        }
    plat_init();
#ifdef __PROSPERO__
    reserve_guest_space_ps5();  // (first thing after the platform is up: nothing else may map in the window)
#endif
    diagnostics_init();
    {   // how it was started, when not plainly: arguments, and the switches that change the start (a launcher may pass
        // them; a Recomp Launcher player's log, 2026-11-20, skipped the start page and setup without saying why)
        char line[512] = "";
        for (int i = 1; i < argc && strlen(line) < sizeof line - 64; i++) snprintf(line + strlen(line), sizeof line - strlen(line), " %s", argv[i]);
        static const char *const vars[] = {"ODYSSEY_NO_CONFIG", "ODYSSEY_CONFIG", "ODYSSEY_PREPARE", "ODYSSEY_PRECOMPILE",
                                           "ODYSSEY_DATA_ROOT", "ODYSSEY_SETTINGS", "ODYSSEY_HIDDEN"};
        for (size_t i = 0; i < sizeof vars / sizeof *vars && strlen(line) < sizeof line - 64; i++)
            if (getenv(vars[i])) snprintf(line + strlen(line), sizeof line - strlen(line), " %s=%s", vars[i], getenv(vars[i]));
        if (line[0]) LOG("[start]%s\n", line);
    }
    if (getenv("ODYSSEY_MEM_TRACE")) SDL_DetachThread(SDL_CreateThread(mem_trace, "memtrace", NULL));
#ifdef _WIN32
    setvbuf(stderr, NULL, _IONBF, 0);  // the Windows CRT treats _IOLBF as full buffering
#else
    setvbuf(stderr, NULL, _IOLBF, 0);
#endif
    { extern void input_steam_motion_prepare(void); input_steam_motion_prepare(); }  // (before SDL sees controllers)
#ifdef __linux__
    // Setup's shader pass compiles every program in the game files once into the driver's own disk cache (~650 MB on
    // NVIDIA, 2026-11-19), from which the game's first draws take them in ~0.1 ms; Mesa's default limit is 1 GB, shared
    // with other programs. (Under Steam, Steam's own setting is kept.)
    setenv("MESA_SHADER_CACHE_MAX_SIZE", "4G", 0);
#endif
    const char *root = "extracted";  // (in the data root)
    bool build_romfs = false;
    const char *prepare = NULL;
    const char *unpack_seed = NULL;  // --unpack-seed <out>: the shipped pipeline seed, unpacked there
    bool launcher_prepare = false;   // --prepare [--game <folder>]: RecompLauncher's setup step (setup.mm setup_prepare_cli)
    const char *launcher_game = NULL;
    static char arg_root[1024];
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--play")) {  // straight into the game, without the configuration page
#ifdef _WIN32
            _putenv_s("ODYSSEY_NO_CONFIG", "1");
            _putenv_s("ODYSSEY_PLAY", "1");  // (a due shader preparation still shows on the page: setup.mm config_run)
#else
            setenv("ODYSSEY_NO_CONFIG", "1", 1);
            setenv("ODYSSEY_PLAY", "1", 1);
#endif
            continue;
        }
        else if (!strcmp(argv[i], "--configure")) continue;  // (above)
        else if (!strcmp(argv[i], "--build-romfs")) build_romfs = true;
        else if (!strcmp(argv[i], "--unpack-seed") && i + 1 < argc) unpack_seed = argv[++i];  // (tools/release.sh)
        else if (!strcmp(argv[i], "--prepare-shaders") && i + 1 < argc) prepare = argv[++i];
        else if (!strcmp(argv[i], "--prepare")) launcher_prepare = true;
        else if (!strcmp(argv[i], "--game") && i + 1 < argc) launcher_game = argv[++i];
        else if (!strncmp(argv[i], "--game=", 7)) launcher_game = argv[i] + 7;
        else if (!strcmp(argv[i], "--data-root") && i + 1 < argc) {  // (the game's own, for its shader preparation)
#ifdef _WIN32
            _putenv_s("ODYSSEY_DATA_ROOT", argv[++i]);
#else
            setenv("ODYSSEY_DATA_ROOT", argv[++i], 1);
#endif
        }
        else if (argv[i][0] != '-' && !realpath(argv[i], arg_root)) root = argv[i];  // (relative to where we started)
        else if (argv[i][0] != '-') root = arg_root;
    }
    rt_paths_init();  // the data root becomes the working directory (runtime/paths.h)
    if (launcher_prepare) {  // (no window, nothing else of the game: the game files and the game code, then exit)
        extern int setup_prepare_cli(const char *game);
        return setup_prepare_cli(launcher_game);
    }
#ifndef __APPLE__
    // --prepare-shaders <list>: the shader preparation's own process, started by the game (runtime/nvn/vulkan/exec.c)
#ifndef __APPLE__
    if (unpack_seed) {  // (after rt_paths_init: the seed is found next to the executable)
        extern bool vk_seed_unpack(const char *src, const char *dst);
        char seed[1100];
        bool ok = rt_resource("pipeline-seed.bin.zst", "data/pipeline-seed.bin.zst", seed, sizeof seed) &&
                  vk_seed_unpack(seed, unpack_seed);
        LOG("pipeline seed %s\n", ok ? "unpacked" : "not unpacked");
        return ok ? 0 : 1;
    }
#else
    (void)unpack_seed;
#endif
    if (prepare) {
        extern int vk_prepare_main(const char *list);
        return vk_prepare_main(prepare);
    }
#else
    (void)prepare;
#endif
    if (plat_configure_mode()) {  // (settings only: no setup, no update clean-up, no game - runtime/ui/setup.mm)
        extern void configure_run(void);
        configure_run();
        ui_exit_if_open();
        return 0;
    }
    updater_startup();  // (after an update: the old process gone, its old files removed)
    if (build_romfs) {  // --build-romfs: <root>/romfs.bin from <root>/romfs, as the start screen's setup does
        char dir[1100], out[1100], why[256];
        snprintf(dir, sizeof dir, "%s/romfs", root);
        snprintf(out, sizeof out, "%s/romfs.bin", root);
        LOG("building %s from %s (%llu MB of files)\n", out, dir, (unsigned long long)(romfs_dir_bytes(dir) >> 20));
        if (!romfs_build(dir, out, NULL, why, sizeof why)) { LOG("romfs: %s\n", why); return 1; }
        LOG("done\n");
        return 0;
    }
    // The game files: Super Mario Odyssey 1.0.0 (README). Not set up yet (first start), or no game code built for this
    // version of the app (an update): the setup page (runtime/ui/setup.mm) - the player's own files copied in, the game
    // code recompiled here. A source checkout has extracted/ and build/odyssey_game.* already.
    if (!setup_ready(root) && !setup_run(root)) { ui_exit_if_open(); return 0; }
    if (!config_run()) { ui_exit_if_open(); return 0; }  // (the configuration page: settings, then Play or Exit - runtime/ui/setup.mm)
    // (a source checkout: the RomFS image made from extracted/romfs first if it isn't there yet, as --build-romfs)
    {
        char dir[1100], out[1100], why[256];
        snprintf(dir, sizeof dir, "%s/romfs", root);
        snprintf(out, sizeof out, "%s/romfs.bin", root);
        FILE *f = fopen(out, "rb");
        if (f) fclose(f);
        else {
            LOG("building %s from %s (%llu MB of files, once)\n", out, dir, (unsigned long long)(romfs_dir_bytes(dir) >> 20));
            if (!romfs_build(dir, out, NULL, why, sizeof why)) FATAL("romfs: %s\n", why);
        }
    }
#ifndef __APPLE__
    {   // shaders listed by the last runs compiled ahead, before the game's device (runtime/nvn/vulkan/device.c)
        extern void vk_prepare_before_start(void);
        vk_prepare_before_start();
    }
#endif
    // SDL's event pump checks audio device events. Initialize the subsystem on
    // this thread before guest audio services can open streams.
    const char *no_audio = getenv("ODYSSEY_NO_AUDIO");
#ifdef __linux__
    // Linux: SDL's PulseAudio output first (PipeWire's own PulseAudio server on SteamOS and most distributions), then
    // PipeWire, then ALSA. SDL's PipeWire output dropped out at the game's start on several systems, which
    // SDL_AUDIO_DRIVER=pulseaudio fixed (#15). SDL_AUDIO_DRIVER still picks one.
    if (!getenv("SDL_AUDIO_DRIVER")) SDL_SetHint(SDL_HINT_AUDIO_DRIVER, "pulseaudio,pipewire,alsa");
#endif
    if ((!no_audio || !strcmp(no_audio, "0")) && !SDL_InitSubSystem(SDL_INIT_AUDIO))
        LOG("[audio] SDL audio init failed: %s\n", SDL_GetError());
    if (getenv("ODYSSEY_TEST_CRASH") && strcmp(getenv("ODYSSEY_TEST_CRASH"), "missing-file"))
        SDL_DetachThread(SDL_CreateThread(test_crash, "testcrash", (void *)getenv("ODYSSEY_TEST_CRASH")));
    // Extended memory (#279, rt.h HEAP_MAX): the guest window grows before anything of the game is in it - after the
    // configuration page, so turning it on there applies to this start. Kept for the whole process (reboots too).
    { extern void settings_load(void); settings_load(); }
    kernel_memory_layout_init(g_settings.extended_memory);
    for (;;) {
        boot(root);
        ui_run();  // window and input on the main thread; returns when a reboot is requested
        teardown();
    }
}
