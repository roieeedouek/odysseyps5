// PS5 (__PROSPERO__) compatibility for the runtime: included via runtime/platform.h on the console only, in C11 and
// C++17. The console's libc is FreeBSD 11's (the SDK's sysroot), with a title's sandbox on top: some calls fault or are
// refused for a title, and libps5platform.a has ps5_-prefixed replacements (ps5platform/libc.h). The link binds most
// standard names to those (kit.json --defsym); the ones it doesn't bind and the runtime calls are mapped here.
#pragma once
#ifndef __PROSPERO__
#error "ps5_compat.h is for the PS5 build only"
#endif

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <pthread_np.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- the guest window's protection (runtime/platform/ps5.c)
// The window's pages are direct memory mapped for the CPU and the GPU (the renderer imports them,
// VK_EXT_external_memory_host); a protection change without the GPU bits (0x30) leaves the GPU faulting on them. mprotect
// on an address in the window keeps them (the renderer's guard pages, nvn/vulkan/exec.c); elsewhere it is mprotect.
int ps5_guest_mprotect(const void *addr, size_t len, int prot);

// ---- diagnostics and the exit (runtime/platform/ps5.c)
// A line straight to klog and the log file, past the async log thread (a crash outruns it). printf-style; '\n' added.
void ps5_klog_now(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// What the log thread holds, written to the log file now (before the process ends).
void ps5_log_flush(void);
// The CRT calls this when main returns: the shell is asked to close the title (exit() is reported as a crash). Never
// returns.
void catchReturnFromMain(int status) __attribute__((noreturn));
// The eboot's load address (backtraces print offsets from it).
uintptr_t ps5_exe_base(void);
// Whether addr's 64 KiB unit of the guest window is backed by direct memory now (a signal handler may ask: no lock).
bool ps5_guest_backed(uint64_t addr);
// (Linux's plat_error_box, for code that calls it on any POSIX host: to klog and the log on the console)
void plat_error_box(const char *text);

// ---- libc a title lacks or is refused (ps5platform/libc.h; not bound by the link's --defsym list)
char *ps5_getcwd(char *buffer, size_t size);
char *ps5_realpath(const char *path, char *resolved);
long ps5_sysconf(int name);
int ps5_isatty(int fd);

#ifdef __cplusplus
}
#endif

// (function-like macros after the system headers that declare the real names: &name and later includes are untouched)
#define getcwd(buf, size) ps5_getcwd((buf), (size))          // libc's faults for a title (__getcwd is libkernel_sys only)
#define realpath(path, resolved) ps5_realpath((path), (resolved))  // refused for a title (EPERM), even for /app0
#define sysconf(name) ps5_sysconf((name))                   // the CPUs a title's threads run on (13, not 16)
#define isatty(fd) ps5_isatty((fd))                         // no system module exports it
#ifndef PS5_COMPAT_NO_MPROTECT_WRAP
#define mprotect(addr, len, prot) ps5_guest_mprotect((addr), (len), (prot))
#endif

// ---- Linux / Windows names the runtime uses
#ifndef O_BINARY
#define O_BINARY 0
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef MAP_NORESERVE
#define MAP_NORESERVE 0  // (FreeBSD 11 dropped it: untouched anonymous pages cost nothing anyway)
#endif
#ifndef CLOCK_BOOTTIME
#define CLOCK_BOOTTIME CLOCK_MONOTONIC
#endif
#ifndef CLOCK_MONOTONIC_RAW
#define CLOCK_MONOTONIC_RAW CLOCK_MONOTONIC
#endif
#ifndef CLOCK_MONOTONIC_COARSE
#define CLOCK_MONOTONIC_COARSE CLOCK_MONOTONIC_FAST
#endif
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_PI_2
#define M_PI_2 1.57079632679489661923
#endif
#ifndef M_SQRT2
#define M_SQRT2 1.41421356237309504880
#endif
#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

// Linux's thread id (FreeBSD has the calling thread's id under another name)
static inline pid_t ps5_gettid(void) { return (pid_t)pthread_getthreadid_np(); }
#define gettid() ps5_gettid()

// Linux's pthread_setname_np (FreeBSD 11: pthread_set_name_np, no result)
static inline int ps5_pthread_setname_np(pthread_t thread, const char *name) {
    pthread_set_name_np(thread, name);
    return 0;
}
#define pthread_setname_np(thread, name) ps5_pthread_setname_np((thread), (name))
