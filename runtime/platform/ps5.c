// PS5 host layer (runtime/platform.h), __PROSPERO__: the console's kernel through the payload SDK (ps5-kit).
//
// The guest window. An anonymous mapping on the console is flexible memory (FMEM): a title has ~720 MiB of it, far too
// little for the guest's 12.5 GB window. The window is direct memory (DMEM, ~12 GiB) instead: reserved as address space
// (ps5_vrange_reserve_at, at most 16 GiB) and backed in 64 KiB units as they are touched - a fault in a reserved unit
// (the crash handler) maps direct memory there and the access is retried, as Linux backs an untouched anonymous page.
// What the kernel or the GPU must find backed (read() into guest memory, the renderer's host-memory import) is backed at
// once by plat_commit. Units are mapped read/write for the CPU and the GPU (0x30): the Vulkan back end imports the
// game's memory (VK_EXT_external_memory_host), so every protection change in the window keeps the GPU bits
// (plat_protect, ps5_guest_mprotect) or the GPU faults on the pool. The kernel hands direct memory out as it was left:
// a unit is zeroed through a mapping of its own first and only then mapped where the game looks, so no thread can see
// (or have its store wiped by) the zeros being written (wondersps5 host/ps5/zero_first.h: 7 of 120 starts crashed
// before that order). A reset (in-place reboot) unmaps the units and keeps their direct memory for the next commits.
//
// The log. stdout and stderr go into a pipe; a thread of their own sends each chunk to klog at once and appends it to
// the log file in batches (every 250 ms or 16 KiB): no game or render thread ever waits on the console's file system.
// ps5_klog_now writes past it (a crash outruns the thread).
//
// The exit. exit() and returning from main end the title as a crash on the console: the shell is asked to close it
// (sceSystemServiceLoadExec("exit")), and the caller waits for that.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <pthread_np.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/filio.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <ps5platform/context.h>
#include <ps5platform/heap.h>
#include <ps5platform/kernel.h>
#include <ps5platform/klog.h>
#include <ps5platform/libc.h>
#include <ps5platform/shm.h>

#include "../platform.h"
#include "../rt.h"

#undef mprotect  // (this file is where ps5_compat.h's mprotect goes: the real one is called for addresses outside the window)

int sceSystemServiceHideSplashScreen(void);
int sceSystemServiceLoadExec(const char *path, const char *const *argv);
int sceKernelUsleep(unsigned int microseconds);
int scePthreadGetprio(pthread_t thread, int *prio);
int scePthreadSetprio(pthread_t thread, int prio);

#define PS5_TITLE_DIR "/data/homebrew/PPSA99202"

// The window's end and the heap's limit (rt.h): Extended memory changes them, once, before the game boots.
uint64_t g_guest_hi = GUEST_HI_DEFAULT, g_heap_max = HEAP_MAX_DEFAULT;

// The clock. plat_now_ns is read hundreds of thousands of times a second (the audio mixer's waits, the vsync timer,
// frame pacing, the profilers). sceKernelGetProcessTimeCounter (libkernel, exported: ps5-kit exported.txt) reads the
// CPU's invariant TSC in user space - no system call - where clock_gettime may enter the kernel. It counts from the
// process's start, so it is offset to read as CLOCK_MONOTONIC did at the switch (same magnitudes, never 0, no jump for
// a caller that read the old clock just before). Until clock_init (plat_init, after the env file), when the counter
// looks wrong, or with ODYSSEY_PS5_CLOCK=gettime: clock_gettime, as before. plat_init logs both clocks' cost a call.
uint64_t sceKernelGetProcessTimeCounter(void);
uint64_t sceKernelGetProcessTimeCounterFrequency(void);
static uint64_t clk_mult, clk_offset;  // ns = counter * clk_mult >> 32, + clk_offset (clk_mult 0: clock_gettime)
static uint64_t mono_gettime_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static inline uint64_t counter_ns(uint64_t c, uint64_t mult) { return (uint64_t)(((unsigned __int128)c * mult) >> 32); }
static uint64_t now_ns(void) {
    uint64_t mult = __atomic_load_n(&clk_mult, __ATOMIC_ACQUIRE);  // (a plain load on x86)
    if (__builtin_expect(mult != 0, 1)) return counter_ns(sceKernelGetProcessTimeCounter(), mult) + clk_offset;
    return mono_gettime_ns();
}
static const char *clock_init(void) {
    const char *e = getenv("ODYSSEY_PS5_CLOCK");
    if (e && !strcmp(e, "gettime")) return "clock_gettime (ODYSSEY_PS5_CLOCK=gettime)";
    uint64_t hz = sceKernelGetProcessTimeCounterFrequency();
    if (hz < 1000000ull || hz > 100000000000ull) return "clock_gettime (no counter frequency)";
    // (the counter must agree with the monotonic clock: 2 ms apart, within 2%)
    uint64_t m0 = mono_gettime_ns(), c0 = sceKernelGetProcessTimeCounter();
    sceKernelUsleep(2000);
    uint64_t m1 = mono_gettime_ns(), c1 = sceKernelGetProcessTimeCounter();
    if (c1 <= c0 || m1 <= m0) return "clock_gettime (the counter stands still)";
    double ratio = (double)(c1 - c0) * 1e9 / (double)hz / (double)(m1 - m0);
    if (ratio < 0.98 || ratio > 1.02) return "clock_gettime (the counter disagrees with CLOCK_MONOTONIC)";
    uint64_t mult = (uint64_t)((1000000000ull << 32) / hz);  // (< 2^42 for hz >= 1 MHz: c * mult fits 128 bits)
    uint64_t c = sceKernelGetProcessTimeCounter(), m = mono_gettime_ns();
    clk_offset = m - counter_ns(c, mult);                  // (unsigned: wraps back on the add in now_ns)
    __atomic_store_n(&clk_mult, mult, __ATOMIC_RELEASE);   // (last: now_ns switches only with the offset in place)
    return "sceKernelGetProcessTimeCounter";
}
// (plat_init's log line: what one read of each clock costs here, ns)
static void clock_cost(double *gettime, double *counter) {
    enum { N = 2000 };
    volatile uint64_t sink = 0;
    uint64_t t0 = mono_gettime_ns();
    for (int i = 0; i < N; i++) sink += mono_gettime_ns();
    uint64_t t1 = mono_gettime_ns();
    for (int i = 0; i < N; i++) sink += sceKernelGetProcessTimeCounter();
    uint64_t t2 = mono_gettime_ns();
    (void)sink;
    *gettime = (double)(t1 - t0) / N, *counter = (double)(t2 - t1) / N;
}
static long self_tid(void) { return (long)pthread_getthreadid_np(); }

// ================================================================================================ the log
static int g_log_fd = -1;                 // the log file
static int g_pipe_r = -1;                 // stdout + stderr's pipe, read by log_reader
static char g_log_path[256];
static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;
#define LOG_BUF_SIZE (256u << 10)
#define LOG_FLUSH_BYTES (16u << 10)
#define LOG_FLUSH_NS (250ull * 1000000ull)
static char log_buf[LOG_BUF_SIZE];
static size_t log_len;
static uint64_t log_flushed_at;

static void log_write_all(const char *p, size_t n) {
    while (g_log_fd >= 0 && n) {
        ssize_t w = write(g_log_fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return;
        p += w, n -= (size_t)w;
    }
}
static void log_flush_locked(void) {
    if (log_len) log_write_all(log_buf, log_len);
    log_len = 0;
    log_flushed_at = now_ns();
}
// A chunk for the file: batched, written when 16 KiB have gathered (or by log_flusher within 250 ms)
static void log_append(const char *p, size_t n) {
    if (g_log_fd < 0 || !n) return;
    pthread_mutex_lock(&log_lock);
    if (log_len + n > LOG_BUF_SIZE) log_flush_locked();
    if (n >= LOG_BUF_SIZE) log_write_all(p, n);
    else memcpy(log_buf + log_len, p, n), log_len += n;
    if (log_len >= LOG_FLUSH_BYTES) log_flush_locked();
    pthread_mutex_unlock(&log_lock);
}

static void *log_reader(void *arg) {
    (void)arg;
    pthread_set_name_np(pthread_self(), "OdysseyLog");
    static char buf[4096];
    for (;;) {
        ssize_t n = read(g_pipe_r, buf, sizeof buf - 1);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        buf[n] = 0;
        sceKernelDebugOutText(0, buf);
        log_append(buf, (size_t)n);
    }
    return NULL;
}
static void *log_flusher(void *arg) {
    (void)arg;
    pthread_set_name_np(pthread_self(), "OdysseyLogFlush");
    for (;;) {
        sceKernelUsleep((unsigned)(LOG_FLUSH_NS / 1000));
        pthread_mutex_lock(&log_lock);
        if (log_len && now_ns() - log_flushed_at >= LOG_FLUSH_NS / 2) log_flush_locked();
        pthread_mutex_unlock(&log_lock);
    }
    return NULL;
}

void ps5_log_flush(void) {
    fflush(stdout);
    fflush(stderr);
    // (what is still in the pipe: the reader takes it within a few ms)
    for (int i = 0; i < 200 && g_pipe_r >= 0; i++) {
        int pending = 0;
        if (ioctl(g_pipe_r, FIONREAD, &pending) != 0 || pending <= 0) break;
        sceKernelUsleep(1000);
    }
    pthread_mutex_lock(&log_lock);
    log_flush_locked();
    pthread_mutex_unlock(&log_lock);
}

// (straight to klog and the file: a crash handler's lines; never waits on the log thread)
static void log_raw(const char *p, size_t n) {
    if (g_log_fd < 0 || !n) return;
    if (pthread_mutex_trylock(&log_lock) == 0) {  // (in order after what the thread gathered)
        log_flush_locked();
        log_write_all(p, n);
        pthread_mutex_unlock(&log_lock);
    } else log_write_all(p, n);
}
void ps5_klog_now(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof line - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n > (int)sizeof line - 2) n = (int)sizeof line - 2;
    line[n] = '\n', line[n + 1] = 0;
    sceKernelDebugOutText(0, line);
    log_raw(line, (size_t)n + 1);
}

const char *plat_log_path(void) { return g_log_path; }

static void mkdirs(const char *path) {  // (each parent; the kernel applies no umask for a title)
    char d[256];
    snprintf(d, sizeof d, "%s", path);
    for (char *c = d + 1; *c; c++)
        if (*c == '/') { *c = 0; mkdir(d, 0777); *c = '/'; }
    mkdir(d, 0777);
}

static void log_open(void) {
    static const char *const dirs[] = {PS5_TITLE_DIR "/logs", "/data/odyssey-ps5/logs", "/app0/logs"};
    const char *name = plat_configure_mode() ? "odyssey_ps5_configure.log" : "odyssey_ps5.log";
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs && g_log_fd < 0; i++) {
        mkdirs(dirs[i]);
        snprintf(g_log_path, sizeof g_log_path, "%s/%s", dirs[i], name);
        g_log_fd = open(g_log_path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    }
    if (g_log_fd < 0) g_log_path[0] = 0;
    log_flushed_at = now_ns();
}

// stdout and stderr into the pipe: descriptors 1 and 2 where the console lets a title dup2 them, else the streams
static bool log_capture(void) {
    int fds[2];
    if (pipe(fds) != 0) return false;
    g_pipe_r = fds[0];
    bool fd2 = dup2(fds[1], STDERR_FILENO) == STDERR_FILENO, fd1 = dup2(fds[1], STDOUT_FILENO) == STDOUT_FILENO;
    if (!fd2) {
        FILE *f = fdopen(fds[1], "w");
        if (f) stderr = f;
    }
    if (!fd1) {
        FILE *f = fdopen(fd2 ? STDERR_FILENO : fds[1], "w");
        if (f) stdout = f;
    }
    if (fd1 && fd2) close(fds[1]);
    setvbuf(stderr, NULL, _IONBF, 0);  // (one write per fprintf: a pipe write never waits on the file system)
    setvbuf(stdout, NULL, _IOLBF, 0);
    pthread_t t;
    if (pthread_create(&t, NULL, log_reader, NULL) != 0) {  // (nothing reads the pipe: writes fail rather than wait)
        fcntl(STDERR_FILENO, F_SETFL, O_NONBLOCK);
        fcntl(fileno(stderr), F_SETFL, O_NONBLOCK);
        return false;
    }
    pthread_detach(t);
    if (pthread_create(&t, NULL, log_flusher, NULL) == 0) pthread_detach(t);
    return true;
}

// odyssey_env.txt: KEY=VALUE lines (# comments), set where the environment doesn't have them already
static int load_env_file(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    char line[1024];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        size_t l = strlen(s);
        while (l && (s[l - 1] == '\n' || s[l - 1] == '\r' || s[l - 1] == ' ' || s[l - 1] == '\t')) s[--l] = 0;
        if (!*s || *s == '#') continue;
        if (!strncmp(s, "export ", 7)) s += 7;
        char *eq = strchr(s, '=');
        if (!eq || eq == s) continue;
        char *k_end = eq;
        while (k_end > s && (k_end[-1] == ' ' || k_end[-1] == '\t')) k_end--;
        *k_end = 0;
        char *v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        size_t vl = strlen(v);
        if (vl >= 2 && (v[0] == '"' || v[0] == '\'') && v[vl - 1] == v[0]) v[vl - 1] = 0, v++;
        if (setenv(s, v, 0) == 0) n++;
    }
    fclose(f);
    return n;
}
static const char *g_env_file;
static int g_env_count = -1;
static void load_env(void) {
    static const char *const files[] = {PS5_TITLE_DIR "/odyssey_env.txt", "/app0/odyssey_env.txt",
                                        "/data/odyssey-ps5/odyssey_env.txt"};
    for (size_t i = 0; i < sizeof files / sizeof *files; i++)
        if ((g_env_count = load_env_file(files[i])) >= 0) { g_env_file = files[i]; return; }
}

// ================================================================================================ the guest window
#define UNIT 0x10000ull           // commit granularity: direct memory's allocation unit
#define PIECE (16ull << 30)       // the most one reservation was measured to get
#define WINDOW_CAP (16ull << 30)  // the most the window may span (its tables are made for this)
#define MAX_UNITS (WINDOW_CAP / UNIT)
#define BLOCK (64ull << 20)       // direct memory is taken in blocks of this (one allocation, many units)
#define GPU_RW 0x30               // PS5_KERNEL_PROT_GPU_READ | PS5_KERNEL_PROT_GPU_WRITE
#define DIRECT_TYPE 12            // write-back, CPU and GPU coherent (RADV's guest type)
#define CPU_RW (PS5_KERNEL_PROT_CPU_READ | PS5_KERNEL_PROT_CPU_WRITE)
#define KPAGE 0x4000ull           // the kernel's page

enum { U_RESERVED = 0, U_COMMITTED = 1 };
static uint64_t win_lo, win_hi;          // reserved [win_lo, win_hi); 0 before plat_reserve_guest
static uint8_t *unit_state;              // MAX_UNITS bytes
static int64_t *unit_phys;               // a committed unit's direct memory
static int64_t *free_units;              // direct memory of units given back (plat_reset_guest), taken first by commits
static size_t free_count;                // (<= MAX_UNITS: each unit of direct memory is committed once or free once)
static pthread_mutex_t window_lock = PTHREAD_MUTEX_INITIALIZER;
static _Atomic long window_owner;        // the thread holding window_lock (a fault inside a commit is a crash)
static int64_t block_next, block_end;    // direct memory of the current block not mapped yet
static _Atomic uint64_t committed_bytes;
static uint64_t commit_maps, commit_late, commit_say = 4096;
static uint64_t commit_ns_all;
static bool zero_first = true;           // ODYSSEY_PS5_ZERO_FIRST=0: zeroed at its place, after the mapping (as it was)

static inline bool in_window(uint64_t lo, uint64_t hi) { return win_hi && lo >= win_lo && hi <= win_hi && lo < hi; }
bool ps5_guest_backed(uint64_t addr) {
    if (!in_window(addr, addr + 1)) return false;
    return __atomic_load_n(&unit_state[(addr - win_lo) / UNIT], __ATOMIC_ACQUIRE) == U_COMMITTED;
}

static void window_lock_take(void) {
    pthread_mutex_lock(&window_lock);
    atomic_store_explicit(&window_owner, self_tid(), memory_order_relaxed);
}
static void window_lock_give(void) {
    atomic_store_explicit(&window_owner, 0, memory_order_relaxed);
    pthread_mutex_unlock(&window_lock);
}

// n bytes of direct memory, contiguous in the current block or a new one (64 MiB, smaller when memory is fragmented,
// down to one unit); -1 when there is none
static int64_t direct_take(uint64_t n, uint64_t *got) {
    if (block_next >= block_end) {
        uint64_t size = n > BLOCK ? (n + BLOCK - 1) & ~(BLOCK - 1) : BLOCK;
        if (size > (1ull << 30)) size = 1ull << 30;
        int64_t at = 0;
        while (sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), size, UNIT, DIRECT_TYPE, &at) != 0) {
            if (size <= UNIT) return -1;
            size = (size / 2 + UNIT - 1) & ~(UNIT - 1);
        }
        block_next = at, block_end = at + (int64_t)size;
    }
    const uint64_t left = (uint64_t)(block_end - block_next);
    *got = n < left ? n : left;
    const int64_t at = block_next;
    block_next += (int64_t)*got;
    return at;
}

// size bytes of direct memory phys at want, all zeros, read/write for the CPU and the GPU. Zeroed through a mapping of
// this thread's own first (no GPU bits, no fixed place); only then mapped where the game looks. 0, or the kernel's error.
static int map_zeroed(uint64_t want, uint64_t size, int64_t phys) {
    bool zeroed = false;
    if (zero_first) {
        void *own = NULL;
        if (sceKernelMapDirectMemory(&own, size, CPU_RW, 0, phys, UNIT) == 0 && own) {
            memset(own, 0, size);
            sceKernelMunmap(own, size);
            zeroed = true;
        }
    }
    void *at = (void *)(uintptr_t)want;
    int r = sceKernelMapDirectMemory(&at, size, CPU_RW | GPU_RW, PS5_KERNEL_MAP_FIXED, phys, UNIT);
    if (r || at != (void *)(uintptr_t)want) return r ? r : -1;
    if (!zeroed) memset((void *)(uintptr_t)want, 0, size), commit_late++;
    return 0;
}

// Fresh zeroed memory over every reserved unit of units [u, end); window_lock held. False: no direct memory left.
static bool commit_units(uint64_t u, uint64_t end) {
    const uint64_t t0 = now_ns();
    uint64_t bytes = 0;
    while (u < end) {
        if (unit_state[u] == U_COMMITTED) { u++; continue; }
        uint64_t run = u;
        while (run < end && unit_state[run] != U_COMMITTED) run++;
        uint64_t need = (run - u) * UNIT;
        while (need) {
            uint64_t got = 0;
            int64_t phys;
            if (free_count) {  // (given-back units, as many as lie one after another: one mapping)
                uint64_t k = 1;
                while (k < need / UNIT && k < free_count &&
                       free_units[free_count - 1 - k] == free_units[free_count - k] - (int64_t)UNIT)
                    k++;
                free_count -= k;
                phys = free_units[free_count], got = k * UNIT;
            } else phys = direct_take(need, &got);
            if (phys < 0) return false;
            const uint64_t want = win_lo + u * UNIT;
            int r = map_zeroed(want, got, phys);
            commit_maps++;
            if (r) {
                ps5_klog_now("[ps5] guest commit: mapping %#llx+%#llx failed (%#x)", (unsigned long long)want,
                             (unsigned long long)got, (unsigned)r);
                // (the memory back where it came from: the next try takes it again)
                for (uint64_t k = 0; k < got / UNIT; k++) free_units[free_count++] = phys + (int64_t)(k * UNIT);
                return false;
            }
            for (uint64_t k = 0; k < got / UNIT; k++) {
                unit_phys[u + k] = phys + (int64_t)(k * UNIT);
                __atomic_store_n(&unit_state[u + k], U_COMMITTED, __ATOMIC_RELEASE);
            }
            atomic_fetch_add_explicit(&committed_bytes, got, memory_order_relaxed);
            bytes += got;
            u += got / UNIT, need -= got;
        }
    }
    const uint64_t dt = now_ns() - t0;
    commit_ns_all += dt;
    if (dt >= 20000000ull)
        ps5_klog_now("[ps5] guest commit: %llu MiB backed in %llu ms", (unsigned long long)(bytes >> 20),
                     (unsigned long long)(dt / 1000000));
    if (commit_maps >= commit_say) {
        ps5_klog_now("[ps5] guest commit: %llu mappings so far in %llu ms (%llu zeroed after mapping), %llu MiB backed",
                     (unsigned long long)commit_maps, (unsigned long long)(commit_ns_all / 1000000),
                     (unsigned long long)commit_late, (unsigned long long)(atomic_load(&committed_bytes) >> 20));
        while (commit_say <= commit_maps) commit_say *= 2;
    }
    return true;
}

// commit_units, waiting for memory when there is none (the game gives an area's memory back while it loads the next):
// tried again for up to 10 s. window_lock held on entry and on return, not while waiting.
static bool commit_units_wait(uint64_t u, uint64_t end) {
    for (int tries = 0;; tries++) {
        if (commit_units(u, end)) {
            if (tries) ps5_klog_now("[ps5] guest commit: memory found after %d ms", tries * 20);
            return true;
        }
        if (!tries || tries == 500)
            ps5_klog_now("[ps5] guest commit: no direct memory left (%llu MiB committed)%s",
                         (unsigned long long)(atomic_load(&committed_bytes) >> 20), tries ? "" : ": waiting for some");
        if (tries == 500) return false;
        window_lock_give();
        if (!tries) ps5_heap_trim();
        sceKernelUsleep(20000);
        window_lock_take();
    }
}

static bool commit_range(uint64_t addr, uint64_t size) {
    if (!size || !in_window(addr, addr + size)) return true;
    const uint64_t u = (addr - win_lo) / UNIT, end = (addr + size - win_lo + UNIT - 1) / UNIT;
    bool all = true;  // (lock-free when everything is backed already)
    for (uint64_t k = u; k < end && all; k++) all = __atomic_load_n(&unit_state[k], __ATOMIC_ACQUIRE) == U_COMMITTED;
    if (all) return true;
    window_lock_take();
    bool ok = commit_units_wait(u, end);
    window_lock_give();
    return ok;
}

// [lo, hi) reserved, in pieces of at most 16 GiB; false with nothing kept
static bool reserve_range(uint64_t lo, uint64_t hi) {
    for (uint64_t at = lo; at < hi; at += PIECE) {
        uint64_t n = hi - at < PIECE ? hi - at : PIECE;
        int r = ps5_vrange_reserve_at((void *)(uintptr_t)at, n);
        if (r) {
            ps5_klog_now("[ps5] guest window: %#llx+%#llx not reserved (%#x)", (unsigned long long)at,
                         (unsigned long long)n, (unsigned)r);
            for (uint64_t back = lo; back < at; back += PIECE)
                ps5_vrange_release((void *)(uintptr_t)back, hi - back < PIECE ? hi - back : PIECE);
            return false;
        }
    }
    return true;
}

static void handlers_install(void);

bool plat_reserve_guest(uint64_t lo, uint64_t hi) {
    if (win_hi) return lo == win_lo && hi <= win_hi;
    const char *e = getenv("ODYSSEY_PS5_ZERO_FIRST");
    if (e && !strcmp(e, "0")) zero_first = false;
    lo &= ~(UNIT - 1), hi = (hi + UNIT - 1) & ~(UNIT - 1);
    if (hi <= lo || hi - lo > WINDOW_CAP) {
        ps5_klog_now("[ps5] guest window: %#llx..%#llx is more than %llu GiB", (unsigned long long)lo,
                     (unsigned long long)hi, (unsigned long long)(WINDOW_CAP >> 30));
        return false;
    }
    if (!unit_state) {
        unit_state = calloc(MAX_UNITS, 1);
        unit_phys = calloc(MAX_UNITS, sizeof *unit_phys);
        free_units = calloc(MAX_UNITS, sizeof *free_units);
        if (!unit_state || !unit_phys || !free_units) {
            ps5_klog_now("[ps5] guest window: no memory for its tables");
            return false;
        }
    }
    if (!reserve_range(lo, hi)) return false;
    win_lo = lo, win_hi = hi;
    handlers_install();  // (process-wide at once: any thread's first touch of the window is a fault to back)
    ps5_klog_now("[ps5] guest window: %#llx..%#llx reserved (%llu MiB), direct memory %llu MiB", (unsigned long long)lo,
                 (unsigned long long)hi, (unsigned long long)((hi - lo) >> 20),
                 (unsigned long long)(sceKernelGetDirectMemorySize() >> 20));
    return true;
}

// (one reservation from the code mod's rtld slot to the window's end, as on Linux)
bool plat_reserve_guest_space(uint64_t lo, uint64_t hi) { return plat_reserve_guest(lo, hi); }

bool plat_extend_guest(uint64_t lo, uint64_t hi, uint64_t new_hi) {
    (void)lo, (void)hi;
    if (!win_hi) return false;
    new_hi = (new_hi + UNIT - 1) & ~(UNIT - 1);
    if (new_hi <= win_hi) return true;  // (nothing held beyond the window here: nothing to give back)
    if (new_hi - win_lo > WINDOW_CAP) {
        ps5_klog_now("[ps5] guest window: extending to %#llx would pass the %llu GiB the window may span",
                     (unsigned long long)new_hi, (unsigned long long)(WINDOW_CAP >> 30));
        return false;
    }
    window_lock_take();
    bool ok = reserve_range(win_hi, new_hi);
    if (ok) win_hi = new_hi;
    window_lock_give();
    if (ok) ps5_klog_now("[ps5] guest window: extended to %#llx", (unsigned long long)new_hi);
    return ok;
}

void plat_commit(uint64_t addr, uint64_t size) {
    if (!commit_range(addr, size))
        ps5_klog_now("[ps5] plat_commit %#llx+%#llx: no direct memory", (unsigned long long)addr, (unsigned long long)size);
}

// Every committed unit of [lo, hi) unmapped and reserved again (zero at its next touch), its direct memory kept for the
// next commits. Parts of units only partly inside are zeroed.
bool plat_reset_guest(uint64_t lo, uint64_t hi) {
    if (!win_hi) return false;
    if (lo < win_lo) lo = win_lo;
    if (hi > win_hi) hi = win_hi;
    if (lo >= hi) return true;
    const uint64_t ulo = (lo + UNIT - 1) & ~(UNIT - 1), uhi = hi & ~(UNIT - 1);
    if (lo < ulo && ps5_guest_backed(lo)) memset((void *)(uintptr_t)lo, 0, (ulo < hi ? ulo : hi) - lo);
    if (uhi < hi && uhi >= ulo && ps5_guest_backed(uhi)) memset((void *)(uintptr_t)uhi, 0, hi - uhi);
    bool ok = true;
    uint64_t units = 0;
    const uint64_t t0 = now_ns();
    window_lock_take();
    for (uint64_t at = ulo; at < uhi;) {
        const uint64_t u = (at - win_lo) / UNIT;
        if (unit_state[u] != U_COMMITTED) { at += UNIT; continue; }
        uint64_t n = 1;
        while (at + n * UNIT < uhi && unit_state[u + n] == U_COMMITTED) n++;
        for (uint64_t k = 0; k < n; k++) __atomic_store_n(&unit_state[u + k], U_RESERVED, __ATOMIC_RELEASE);
        void *place = (void *)(uintptr_t)at;
        if (sceKernelMunmap(place, n * UNIT) != 0 ||
            sceKernelReserveVirtualRange(&place, n * UNIT, PS5_KERNEL_MAP_FIXED, UNIT) != 0 ||
            place != (void *)(uintptr_t)at) {
            ps5_klog_now("[ps5] guest reset: %#llx+%#llx could not be reserved again", (unsigned long long)at,
                         (unsigned long long)(n * UNIT));
            ok = false;  // (its memory is lost; the units read as reserved and are backed afresh when touched)
        } else {
            for (uint64_t k = 0; k < n; k++) free_units[free_count++] = unit_phys[u + k];
        }
        atomic_fetch_sub_explicit(&committed_bytes, n * UNIT, memory_order_relaxed);
        units += n;
        at += n * UNIT;
    }
    window_lock_give();
    ps5_klog_now("[ps5] guest reset: %llu MiB given back in %llu ms", (unsigned long long)(units * UNIT >> 20),
                 (unsigned long long)((now_ns() - t0) / 1000000));
    return ok;
}

int plat_written_pages(uint64_t addr, uint64_t size, uint64_t *pages, int max, uint64_t *page) {  // (no write tracking)
    (void)addr, (void)size, (void)pages, (void)max, (void)page;
    return -1;
}

// Whole kernel pages (16 KiB); in the window backed first (a guard on an untouched page stays a guard) and with the GPU
// bits kept.
static int protect_bits(int prot) {
    return (prot & PROT_READ ? PS5_KERNEL_PROT_CPU_READ : 0) | (prot & PROT_WRITE ? PS5_KERNEL_PROT_CPU_WRITE : 0);
}
int ps5_guest_mprotect(const void *addr, size_t len, int prot) {
    const uint64_t lo = (uint64_t)(uintptr_t)addr & ~(KPAGE - 1), hi = ((uint64_t)(uintptr_t)addr + len + KPAGE - 1) & ~(KPAGE - 1);
    if (!len || !in_window(lo, hi)) return mprotect(addr, len, prot);
    if (!commit_range(lo, hi - lo)) { errno = ENOMEM; return -1; }
    int r = sceKernelMprotect((const void *)(uintptr_t)lo, hi - lo, protect_bits(prot) | GPU_RW);
    if (r) { errno = EINVAL; return -1; }
    return 0;
}
int plat_protect(uint64_t addr, uint64_t size, int prot) {
    int p = prot == PLAT_PROT_NONE ? PROT_NONE : prot == PLAT_PROT_READ ? PROT_READ : PROT_READ | PROT_WRITE;
    return ps5_guest_mprotect((const void *)(uintptr_t)addr, size, p);
}

// ---- shared pages and aliases (a code mod's RW view of the modules' code): not on the console
bool plat_share(uint64_t addr, uint64_t size) { (void)addr, (void)size; return false; }
bool plat_alias(uint64_t dst, uint64_t src, uint64_t size) { (void)dst, (void)src, (void)size; return false; }
bool plat_unalias(uint64_t dst, uint64_t size) { (void)dst, (void)size; return false; }

static atomic_bool gpu_owned_heap;
void plat_guest_heap_gpu_owned(bool owned) { atomic_store(&gpu_owned_heap, owned); }

// ================================================================================================ time
uint64_t plat_now_ns(void) { return now_ns(); }

// Slept to within ~250 us of t (the kernel's sleeps overshoot by up to a few hundred us), then spun: frame pacing
// stays on the microsecond.
void plat_sleep_until_ns(uint64_t t) {
    for (;;) {
        uint64_t now = now_ns();
        if (now >= t) return;
        uint64_t left = t - now;
        if (left <= 250000ull) break;
        uint64_t us = (left - 200000ull) / 1000ull;
        if (us > 1000000ull) us = 1000000ull;
        sceKernelUsleep((unsigned)us);
    }
    while (now_ns() < t) __builtin_ia32_pause();
}

// Thread priorities, the console's scale: 256 highest .. 767 lowest; a title's threads start at 700.
#define PRIO_HIGHEST 256
#define PRIO_LOWEST 767
static int prio_normal = 700, prio_high = 600, prio_rt = 400;
static int prio_env(const char *name, int dflt) {
    const char *e = getenv(name);
    int v = e && *e ? atoi(e) : dflt;
    return v < PRIO_HIGHEST ? PRIO_HIGHEST : v > PRIO_LOWEST ? PRIO_LOWEST : v;
}
static void prio_init(void) {
    int p = 0;
    if (scePthreadGetprio(pthread_self(), &p) == 0 && p >= PRIO_HIGHEST && p <= PRIO_LOWEST) prio_normal = p;
    prio_normal = prio_env("ODYSSEY_PS5_PRIO_NORMAL", prio_normal);
    prio_high = prio_env("ODYSSEY_PS5_PRIO_HIGH", prio_normal - 100 > PRIO_HIGHEST ? prio_normal - 100 : PRIO_HIGHEST);
    prio_rt = prio_env("ODYSSEY_PS5_PRIO_RT", 400 < prio_high ? 400 : prio_high);
}
void plat_thread_realtime(uint64_t period_ns) {
    (void)period_ns;
    scePthreadSetprio(pthread_self(), prio_rt);  // (fails quietly where not allowed)
}
int plat_thread_boost_begin(void) {
    int old = 0;
    if (scePthreadGetprio(pthread_self(), &old) != 0) return -1;
    if (old > prio_rt) scePthreadSetprio(pthread_self(), prio_rt);
    return old;
}
void plat_thread_boost_end(int old) {
    if (old >= PRIO_HIGHEST && old <= PRIO_LOWEST) scePthreadSetprio(pthread_self(), old);
}
void plat_thread_guest_priority(bool high) { scePthreadSetprio(pthread_self(), high ? prio_high : prio_normal); }

// ================================================================================================ process
static atomic_bool g_splash_hidden;
void plat_ps5_hide_splash(void) {
    if (!atomic_exchange(&g_splash_hidden, true)) {
        int rc = sceSystemServiceHideSplashScreen();
        fprintf(stderr, "[ps5] splash hidden on first frame (%d)\n", rc);
    }
}

void plat_init(void) {
    load_env();
    log_open();
    bool captured = log_capture();
    if (!captured) ps5_klog_capture_stderr("[odyssey] ");
    prio_init();
    const char *clk = clock_init();
    double clk_gt = 0, clk_ctr = 0;
    clock_cost(&clk_gt, &clk_ctr);
    fprintf(stderr, "[ps5] clock: %s (a read: clock_gettime %.0f ns, the process time counter %.0f ns)\n", clk, clk_gt, clk_ctr);
    fprintf(stderr, "[ps5] Super Mario Odyssey PS5 starts: log %s (%s), env %s (%d set), splash deferred until first frame\n",
            g_log_path[0] ? g_log_path : "(none)", captured ? "async" : "klog only", g_env_file ? g_env_file : "(none)",
            g_env_count);
    size_t flex = 0;
    sceKernelAvailableFlexibleMemorySize(&flex);
    fprintf(stderr, "[ps5] direct memory %llu MiB, flexible memory free %llu MiB, guest window %#llx..%#llx%s\n",
            (unsigned long long)(sceKernelGetDirectMemorySize() >> 20), (unsigned long long)(flex >> 20),
            (unsigned long long)win_lo, (unsigned long long)win_hi, win_hi ? "" : " (not reserved yet)");
    fprintf(stderr, "[ps5] thread priorities: normal %d, high %d, realtime %d\n", prio_normal, prio_high, prio_rt);
    if (win_hi) handlers_install();
}

bool plat_exe_path(char *buf, size_t size) {
    if (!buf || size < sizeof "/app0/eboot.bin") return false;
    memcpy(buf, "/app0/eboot.bin", sizeof "/app0/eboot.bin");
    return true;
}
bool plat_is_steam_deck(void) { return false; }

// (a title can't replace itself: main.c's re-exec for a fresh address layout has nothing to go to)
void plat_exec(char *const argv[]) {
    (void)argv;
    ps5_klog_now("[ps5] plat_exec: a title can't re-exec itself");
}

static void close_title(void) __attribute__((noreturn));
static void close_title(void) {
    plat_ps5_hide_splash();
    ps5_log_flush();
    sceSystemServiceLoadExec("exit", NULL);
    for (int i = 0;; i++) {  // (the shell closes the title asynchronously)
        sceKernelUsleep(100000);
        if (i == 100) sceSystemServiceLoadExec("exit", NULL);  // (asked again after 10 s)
    }
}
void plat_terminate(void) {
    fprintf(stderr, "[ps5] terminate: asking the shell to close the title\n");
    close_title();
}
void catchReturnFromMain(int status) {
    fprintf(stderr, "[ps5] main returned %d: asking the shell to close the title\n", status);
    close_title();
}

// ---- child processes: a title starts none
PlatProc plat_spawn(const char *const argv[], const char *log_path, bool append_log) {
    (void)log_path, (void)append_log;
    ps5_klog_now("[ps5] plat_spawn %s: a title starts no processes", argv && argv[0] ? argv[0] : "?");
    return 0;
}
int plat_proc_wait(PlatProc p, bool block) { (void)p, (void)block; return 255; }  // (never started: failed)
void plat_proc_kill(PlatProc p) { (void)p; }

// rm -rf, through libps5platform's directory streams (libc's opendir is refused to a title)
bool plat_remove_tree(const char *dir) {
    struct stat st;
    if (lstat(dir, &st) != 0) return errno == ENOENT;
    if (!S_ISDIR(st.st_mode)) return unlink(dir) == 0;
    bool ok = true;
    DIR *d = ps5_opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = ps5_readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            size_t n = strlen(dir) + strlen(e->d_name) + 2;
            char *p = malloc(n);
            if (!p) { ok = false; continue; }
            snprintf(p, n, "%s/%s", dir, e->d_name);
            ok &= plat_remove_tree(p);
            free(p);
        }
        ps5_closedir(d);
    } else ok = false;
    return rmdir(dir) == 0 && ok;
}

// ================================================================================================ diagnostics
uintptr_t ps5_exe_base(void) {
    extern char __executable_start[] __attribute__((weak));  // (lld defines both where the script doesn't)
    extern char __ehdr_start[] __attribute__((weak));
    return __executable_start ? (uintptr_t)__executable_start : (uintptr_t)__ehdr_start;
}

const char *plat_symbol(uint64_t pc, uint64_t *offset) { (void)pc, (void)offset; return NULL; }  // (no symbols on the console)

const char *rt_host_fn_name(uint64_t pc, uint64_t *offset);  // runtime/dispatch.c

// Frame pointers from here up: eboot offsets (llvm-symbolizer on the unstripped eboot names them)
static void backtrace_from(uintptr_t fp, uintptr_t pc, bool raw) {
    const uintptr_t base = ps5_exe_base();
    for (int f = 0; f < 32; f++) {
        uint64_t off = 0;
        const char *s = pc ? rt_host_fn_name(pc, &off) : NULL;
        if (raw) ps5_klog_now("  #%-2d %016llx eboot+%llx %s", f, (unsigned long long)pc, (unsigned long long)(pc - base), s ? s : "");
        else if (s) fprintf(stderr, "  #%-2d %016llx %s+%llx (eboot+%llx)\n", f, (unsigned long long)pc, s, (unsigned long long)off,
                            (unsigned long long)(pc - base));
        else fprintf(stderr, "  #%-2d %016llx eboot+%llx\n", f, (unsigned long long)pc, (unsigned long long)(pc - base));
        if (!fp || (fp & 7) || fp < 0x100000) break;
        const uintptr_t *frame = (const uintptr_t *)fp;
        const uintptr_t next = frame[0];
        pc = frame[1];
        if (!pc || next <= fp || next - fp > (16u << 20)) break;
        fp = next;
    }
}
void plat_print_backtrace(void) {
    backtrace_from((uintptr_t)__builtin_frame_address(0), (uintptr_t)__builtin_return_address(0), false);
}

uint64_t plat_process_cpu_ns(void) {
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) != 0) return 0;
    return ((uint64_t)ru.ru_utime.tv_sec + (uint64_t)ru.ru_stime.tv_sec) * 1000000000ull +
           ((uint64_t)ru.ru_utime.tv_usec + (uint64_t)ru.ru_stime.tv_usec) * 1000ull;
}
uint64_t plat_heap_bytes(void) {
    struct ps5_heap_stats s;
    memset(&s, 0, sizeof s);
    ps5_heap_stats(&s);
    return s.in_use_bytes;
}
uint64_t plat_heap_held_bytes(void) {
    struct ps5_heap_stats s;
    memset(&s, 0, sizeof s);
    ps5_heap_stats(&s);
    return s.mapped_bytes;
}
uint64_t plat_guest_bytes(void) { return atomic_load(&committed_bytes); }
uint64_t plat_private_bytes(void) { return plat_guest_bytes() + plat_heap_held_bytes(); }
uint64_t plat_resident_bytes(void) { return plat_private_bytes(); }  // (no paging on the console: committed is resident)
uint64_t plat_total_ram(void) { return (uint64_t)sceKernelGetDirectMemorySize(); }
void plat_heap_histogram(void) {
    struct ps5_heap_stats s;
    memset(&s, 0, sizeof s);
    ps5_heap_stats(&s);
    fprintf(stderr, "[ps5] heap: %llu MiB mapped (peak %llu), %llu MiB in use, %u segments, %u arenas, %llu libc fallbacks\n",
            (unsigned long long)(s.mapped_bytes >> 20), (unsigned long long)(s.peak_bytes >> 20),
            (unsigned long long)(s.in_use_bytes >> 20), s.segments, s.arenas, s.libc_fallbacks);
}
void plat_heap_check(const char *where) { (void)where; }
void plat_sample_this_thread(uint64_t now_ms) { (void)now_ms; }

void plat_parent_line(const char *line) { fprintf(stderr, "%s\n", line); }
void plat_error_box(const char *text) { ps5_klog_now("[ps5] error: %s", text); }
void plat_fatal_notice(void) {
    ps5_klog_now("[ps5] fatal error: the details are in %s", g_log_path[0] ? g_log_path : "klog");
    ps5_log_flush();
}

// ---- the crash handler: demand-backing of the guest window, the renderer's guard pages, watchpoints, crashes
extern int renderer_guard_fault(uint64_t addr, bool can_step, bool is_write) __attribute__((weak));

static _Atomic uint64_t seq_next_unit = UINT64_MAX;  // (the unit after the last fault's batch: a sequential touch)
static _Atomic unsigned seq_streak;
static _Atomic long report_tid;

// A fault at addr in a reserved unit: backed, with up to 1 MiB after it when the touches run sequentially. False: not
// backed (no direct memory, or this thread was committing already).
static bool fault_commit(uint64_t addr) {
    if (atomic_load_explicit(&window_owner, memory_order_relaxed) == self_tid()) return false;
    const uint64_t u = (addr - win_lo) / UNIT, units = (win_hi - win_lo) / UNIT;
    unsigned streak = atomic_load_explicit(&seq_streak, memory_order_relaxed);
    streak = atomic_load_explicit(&seq_next_unit, memory_order_relaxed) == u ? streak + 1 : 0;
    const uint64_t n = streak >= 4 ? 16 : streak >= 1 ? 4 : 1;  // 64 KiB, then 256 KiB, then 1 MiB
    const uint64_t end = u + n < units ? u + n : units;
    window_lock_take();
    bool ok = commit_units_wait(u, end);
    window_lock_give();
    atomic_store_explicit(&seq_streak, streak, memory_order_relaxed);
    atomic_store_explicit(&seq_next_unit, end, memory_order_relaxed);
    return ok;
}

static void crash_handler(int sig, siginfo_t *si, void *ctx) {
    ucontext_t *uc = (ucontext_t *)ctx;
    const uint64_t fa = (uint64_t)(uintptr_t)si->si_addr;
    const uint64_t pc = (uint64_t)uc->uc_mcontext.mc_rip, sp = (uint64_t)uc->uc_mcontext.mc_rsp;
    const uint64_t err = (uint64_t)uc->uc_mcontext.mc_err;
    const bool present = (err & 1) != 0, is_write = (err & 2) != 0;
    if ((sig == SIGSEGV || sig == SIGBUS) && in_window(fa, fa + 1)) {
        if (!ps5_guest_backed(fa)) {
            if (fault_commit(fa)) return;  // (backed: the access is retried)
            ps5_klog_now("[ps5] guest fault at %#llx (pc %#llx): the unit could not be backed", (unsigned long long)fa,
                         (unsigned long long)pc);
        } else if (!present) return;  // (backed by another thread meanwhile)
    }
    int g = sig == SIGSEGV && renderer_guard_fault ? renderer_guard_fault(fa, false, is_write) : 0;
    if (g) return;  // (a page guarded until the GPU's write to it was done: waited for, opened, retried)
    if (rt_fault_watch(fa, pc)) return;
    // a crash. Said at once (the report's own lines go through the log thread, which the process's end can outrun);
    // a fault while reporting one is left to the console.
    const long me = self_tid();
    long none = 0;
    if (atomic_load(&report_tid) == me) {
        ps5_klog_now("[ps5] signal %d at pc %#llx while reporting a crash", sig, (unsigned long long)pc);
        signal(sig, SIG_DFL);
        return;
    }
    atomic_compare_exchange_strong(&report_tid, &none, me);
    const uintptr_t base = ps5_exe_base();
    uint64_t lr = 0;
    if (sp && !(sp & 7) && (sig != SIGSEGV || (fa & ~0xFFFull) != (sp & ~0xFFFull))) lr = *(const uint64_t *)(uintptr_t)sp;
    ps5_klog_now("[ps5] signal %d at pc %#llx (eboot+%#llx), address %#llx (%s, %s, err %#llx), sp %#llx, [sp] %#llx", sig,
                 (unsigned long long)pc, (unsigned long long)(pc - base), (unsigned long long)fa, is_write ? "write" : "read",
                 present ? "protection" : "not present", (unsigned long long)err, (unsigned long long)sp,
                 (unsigned long long)lr);
    backtrace_from((uintptr_t)uc->uc_mcontext.mc_rbp, (uintptr_t)pc, true);
    char what[32];
    snprintf(what, sizeof what, "signal %d", sig);
    rt_fault_report(what, fa, pc, lr);
}

static void handlers_install(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;  // (a nested fault on another unit is handled too)
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
}

// The thread's alternate signal stack: direct memory (64 KiB, ODYSSEY_PS5_SIGSTACK_KB), given back when the thread ends
static pthread_key_t altstack_key;
static pthread_once_t altstack_once = PTHREAD_ONCE_INIT;
static size_t altstack_size = 64u << 10;
static void altstack_free(void *p) {
    stack_t off;
    memset(&off, 0, sizeof off);
    off.ss_flags = SS_DISABLE;
    sigaltstack(&off, NULL);
    ps5_vrange_release(p, altstack_size);
}
static void altstack_key_make(void) {
    const char *e = getenv("ODYSSEY_PS5_SIGSTACK_KB");
    size_t kb = e && *e ? (size_t)atoi(e) : 64;
    if (kb < 64) kb = 64;
    altstack_size = ((kb << 10) + UNIT - 1) & ~(size_t)(UNIT - 1);
    pthread_key_create(&altstack_key, altstack_free);
}

void plat_crash_handler_install(void) {
    pthread_once(&altstack_once, altstack_key_make);
    if (!pthread_getspecific(altstack_key)) {  // (once a thread)
        void *base = NULL;
        if (ps5_vrange_reserve(altstack_size, NULL, UNIT, &base) == 0 && base) {
            if (ps5_vrange_commit(base, altstack_size, PS5_SHM_READ | PS5_SHM_WRITE) == 0) {
                stack_t ss;
                memset(&ss, 0, sizeof ss);
                ss.ss_sp = base, ss.ss_size = altstack_size;
                if (sigaltstack(&ss, NULL) == 0) pthread_setspecific(altstack_key, base);
                else ps5_vrange_release(base, altstack_size);
            } else ps5_vrange_release(base, altstack_size);
        }
    }
    handlers_install();
}

void *plat_ps5_stack_alloc(size_t size) {
    size_t n = (size + UNIT - 1) & ~(size_t)(UNIT - 1);
    void *base = NULL;
    if (ps5_vrange_reserve(n + UNIT, NULL, UNIT, &base) != 0 || !base) return NULL;
    void *usable = (char *)base + UNIT;
    if (ps5_vrange_commit(usable, n, PS5_SHM_READ | PS5_SHM_WRITE) != 0) {
        ps5_vrange_release(base, n + UNIT);
        return NULL;
    }
    return usable;
}
