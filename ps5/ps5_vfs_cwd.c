// OdysseyPS5: Virtual CWD for PS5 titles.
// PS5's kernel refuses chdir() with EPERM in title processes, whereas the
// Odyssey runtime calls chdir(data_root) once at startup and thereafter opens
// relative paths ("extracted/exefs/main", "extracted/romfs.bin",
// "cache/shaders.pack", "settings.ini", "save/...").
//
// Wrapping chdir + POSIX path syscalls via ld.lld --wrap transparently rebases
// every relative path against g_vcwd with zero overhead for absolute paths.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char g_vcwd[1024];

extern int __real_open(const char *path, int flags, ...);
extern FILE *__real_fopen(const char *path, const char *mode);
extern int __real_stat(const char *path, struct stat *st);
extern int __real_lstat(const char *path, struct stat *st);
extern int __real_mkdir(const char *path, mode_t mode);
extern int __real_rmdir(const char *path);
extern int __real_unlink(const char *path);
extern int __real_remove(const char *path);
extern int __real_rename(const char *oldpath, const char *newpath);
extern int __real_chdir(const char *path);
extern DIR *ps5_opendir(const char *path);
extern int ps5_access(const char *path, int mode);
extern char *__real_ps5_getcwd(char *buf, size_t size);

static const char *vcwd_resolve(const char *path, char *buf, size_t cap) {
    if (!path || !path[0] || path[0] == '/' || !g_vcwd[0]) return path;
    while (path[0] == '.' && path[1] == '/') path += 2;
    if (!path[0] || (path[0] == '.' && !path[1])) {
        snprintf(buf, cap, "%s", g_vcwd);
        return buf;
    }
    snprintf(buf, cap, "%s/%s", g_vcwd, path);
    return buf;
}

int __wrap_chdir(const char *path) {
    if (!path || !path[0]) { errno = EINVAL; return -1; }
    char resolved[1024];
    const char *p = vcwd_resolve(path, resolved, sizeof resolved);
    struct stat st;
    if (__real_stat(p, &st) != 0) return -1;
    if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
    size_t len = strlen(p);
    while (len > 1 && p[len - 1] == '/') len--;
    if (len >= sizeof g_vcwd) { errno = ENAMETOOLONG; return -1; }
    memcpy(g_vcwd, p, len);
    g_vcwd[len] = '\0';
    return 0;
}

char *__wrap_ps5_getcwd(char *buf, size_t size) {
    if (g_vcwd[0]) {
        size_t need = strlen(g_vcwd) + 1;
        if (!buf) {
            char *out = __builtin_malloc(need);
            if (!out) { errno = ENOMEM; return NULL; }
            memcpy(out, g_vcwd, need);
            return out;
        }
        if (size < need) { errno = ERANGE; return NULL; }
        memcpy(buf, g_vcwd, need);
        return buf;
    }
    return __real_ps5_getcwd(buf, size);
}

int __wrap_open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    char buf[1536];
    const char *p = vcwd_resolve(path, buf, sizeof buf);
    if (flags & O_CREAT) return __real_open(p, flags, mode);
    return __real_open(p, flags);
}

FILE *__wrap_fopen(const char *path, const char *mode) {
    char buf[1536];
    return __real_fopen(vcwd_resolve(path, buf, sizeof buf), mode);
}

int __wrap_stat(const char *path, struct stat *st) {
    char buf[1536];
    return __real_stat(vcwd_resolve(path, buf, sizeof buf), st);
}

int __wrap_lstat(const char *path, struct stat *st) {
    char buf[1536];
    return __real_lstat(vcwd_resolve(path, buf, sizeof buf), st);
}

int __wrap_mkdir(const char *path, mode_t mode) {
    char buf[1536];
    return __real_mkdir(vcwd_resolve(path, buf, sizeof buf), mode);
}

int __wrap_rmdir(const char *path) {
    char buf[1536];
    return __real_rmdir(vcwd_resolve(path, buf, sizeof buf));
}

int __wrap_unlink(const char *path) {
    char buf[1536];
    return __real_unlink(vcwd_resolve(path, buf, sizeof buf));
}

int __wrap_remove(const char *path) {
    char buf[1536];
    return __real_remove(vcwd_resolve(path, buf, sizeof buf));
}

int __wrap_rename(const char *oldpath, const char *newpath) {
    char b1[1536], b2[1536];
    return __real_rename(vcwd_resolve(oldpath, b1, sizeof b1), vcwd_resolve(newpath, b2, sizeof b2));
}

DIR *odyssey_ps5_opendir(const char *path) {
    char buf[1536];
    return ps5_opendir(vcwd_resolve(path, buf, sizeof buf));
}

int odyssey_ps5_access(const char *path, int mode) {
    char buf[1536];
    return ps5_access(vcwd_resolve(path, buf, sizeof buf), mode);
}
