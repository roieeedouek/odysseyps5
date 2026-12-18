// Minimal host CLI around runtime/nxpkg.c for unpacking Switch NSP/NSZ/XCI/XCZ packages
// into <outdir>/exefs/* and <outdir>/romfs.bin (with full AES + IVFC hash verification).
// Usage: nx_unpack <package.nsp|.nsz|.xci|.xcz> <prod.keys> <outdir>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#define make_dir(p) _mkdir(p)
#else
#define make_dir(p) mkdir((p), 0755)
#endif

#include "nxpkg.h"

static void progress_cb(uint64_t done, uint64_t total) {
    static int last_pct = -1;
    int pct = total ? (int)(done * 100 / total) : 100;
    if (pct >= last_pct + 5 || pct == 100) {
        if (pct != last_pct) {
            fprintf(stderr, "\r[extract] romfs.bin: %3d%% (%llu / %llu MiB)",
                    pct, (unsigned long long)(done >> 20), (unsigned long long)(total >> 20));
            fflush(stderr);
            last_pct = pct;
        }
    }
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: nx_unpack <package.nsp|.nsz|.xci|.xcz> <prod.keys> <outdir>\n");
        return 2;
    }
    const char *pkg = argv[1];
    const char *keys = argv[2];
    const char *outdir = argv[3];

    if (make_dir(outdir) != 0 && errno != EEXIST) {
        fprintf(stderr, "[extract] ERROR: cannot create %s: %s\n", outdir, strerror(errno));
        return 1;
    }

    char why[512] = "";
    NxPkg *p = nxpkg_open(pkg, keys, why, sizeof why);
    if (!p) {
        fprintf(stderr, "[extract] ERROR: failed to open %s: %s\n", pkg, why);
        return 1;
    }

    char exefs_dir[2048];
    snprintf(exefs_dir, sizeof exefs_dir, "%s/exefs", outdir);
    fprintf(stderr, "[extract] Extracting ExeFS -> %s ...\n", exefs_dir);
    if (!nxpkg_extract_exefs(p, exefs_dir, why, sizeof why)) {
        fprintf(stderr, "[extract] ERROR: exefs: %s\n", why);
        nxpkg_close(p);
        return 1;
    }

    char romfs_path[2048];
    snprintf(romfs_path, sizeof romfs_path, "%s/romfs.bin", outdir);
    uint64_t rsz = nxpkg_romfs_size(p);
    fprintf(stderr, "[extract] Extracting RomFS (%llu MiB) -> %s ...\n",
            (unsigned long long)(rsz >> 20), romfs_path);
    if (!nxpkg_extract_romfs(p, romfs_path, progress_cb, why, sizeof why)) {
        fprintf(stderr, "\n[extract] ERROR: romfs: %s\n", why);
        nxpkg_close(p);
        return 1;
    }
    fprintf(stderr, "\n[extract] Verified ExeFS + RomFS extracted cleanly.\n");
    nxpkg_close(p);
    return 0;
}
