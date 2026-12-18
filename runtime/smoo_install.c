// Settings > Online's SMOO-Plus (runtime/smoo_install.h): the release's zip, downloaded from the mod's own GitHub
// release and put in the app's data folder - no zip to unzip into mods/, one switch in the game's settings.
//
// Why a download at all: the release can't ship with the app. Its romfs/ holds modified copies of the game's own layout
// files (Nintendo's), and this project ships no game files - so the app fetches the release from its authors' release,
// as the smoo.it server list is fetched, when the player turns the switch on (or at a start with it on and no whole copy
// installed: smoo_install_boot). runtime/codemod.h pins which release
// (URL, zip size, the zip's and its subsdk4's SHA-256): a zip that isn't that one, or code that isn't the release's, is
// never unpacked, published or used.
//
// Nothing half-done is ever used: the download and the unpacking happen in a temporary folder under the copy's own
// folder, the unpacked copy is checked, and only then is it renamed into place - the game's scan only ever sees a whole,
// verified copy (or none). A failure removes the temporary folder and leaves whatever was installed before.
//
// The extraction is the same as the Brazilian translation's installer (runtime/ptbr_install.c): Windows' system tar
// (bsdtar), Linux's bundled bsdtar and - if that one can't read the zip - the system's /usr/bin/bsdtar, macOS's
// /usr/bin/tar (also bsdtar). Only a zip whose SHA-256 matches is unpacked, so no path in it is the player's.
#include "smoo_install.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "codemod.h"   // the pinned release (CODEMOD_SMOO_*)
#include "download.h"  // download_https_file: the updater's transport
#include "mods.h"      // mods_online_dir: where the copy is kept
#include "nxcrypto.h"  // nx_sha256
#include "paths.h"     // rt_data_root, rt_resource
#include "platform.h"  // plat_spawn / plat_proc_wait / plat_proc_kill / plat_remove_tree
#include "rt.h"        // LOG
#include "settings.h"  // settings_online (the start's rule)
#include "utf8file.h"  // rt_fopen_utf8

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static SmooInstallStatus g_status;
static bool g_busy;
static bool g_auto_done;  // (a start or a removal this run: no download until Retry or the next run)
static bool g_boot_download;  // (the start's own, not the Online page's: its end says SMOO-Plus is ready)
static atomic_bool g_ready_notice;  // (a start download finished: the menu's corner note)
static atomic_bool g_cancelled;
static char g_root[1024];  // the data root this download's was asked for
static char g_zip[1500];   // the zip to install from, instead of the download (smoo_install_local: a test's)

static void state(int value, float progress, const char *error) {
    pthread_mutex_lock(&g_lock);
    g_status.state = value;
    g_status.progress = progress;
    snprintf(g_status.error, sizeof g_status.error, "%s", error ? error : "");
    pthread_mutex_unlock(&g_lock);
}

void smoo_install_status(SmooInstallStatus *out) {
    pthread_mutex_lock(&g_lock);
    *out = g_status;
    pthread_mutex_unlock(&g_lock);
}

bool smoo_install_busy(void) {
    pthread_mutex_lock(&g_lock);
    bool busy = g_busy;
    pthread_mutex_unlock(&g_lock);
    return busy;
}

void smoo_install_cancel(void) { atomic_store(&g_cancelled, true); }

static bool is_dir(const char *p) {
    struct stat sb;
    return stat(p, &sb) == 0 && S_ISDIR(sb.st_mode);
}

// The installed copy's folder under `root` (mods_download_root's rule: <root>/online/<the release's folder>).
static bool copy_dir(const char *root, char *out, size_t cap) {
    char base[1024];
    return mods_online_dir(root, base, sizeof base) &&
           (size_t)snprintf(out, cap, "%s/%s", base, CODEMOD_SMOO_FOLDER) < cap;
}

bool smoo_install_installed(const char *data_root) {
    char dir[1200], sub[1400];
    if (!copy_dir(data_root, dir, sizeof dir)) return false;
    snprintf(sub, sizeof sub, "%s/exefs/subsdk4", dir);
    struct stat sb;
    return stat(sub, &sb) == 0 && !S_ISDIR(sb.st_mode);
}

// ---- the checks (a download goes through both before anything is unpacked or published)
// A file's SHA-256 as hex, its size at most `max`. False: it can't be read, is empty, or is larger.
static bool file_sha256_hex(const char *path, uint64_t max, char hex[65]) {
    FILE *f = rt_fopen_utf8(path, "rb");
    if (!f) return false;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return false; }
    long n = ftell(f);
    bool ok = n > 0 && (uint64_t)n <= max && fseek(f, 0, SEEK_SET) == 0;
    uint8_t *data = ok ? malloc((size_t)n) : NULL;
    ok = ok && data && fread(data, 1, (size_t)n, f) == (size_t)n && !ferror(f);
    fclose(f);
    if (ok) {
        uint8_t h[32];
        nx_sha256(data, (size_t)n, h);
        for (int i = 0; i < 32; i++) snprintf(hex + 2 * i, 3, "%02x", h[i]);
    }
    free(data);
    return ok;
}

bool smoo_install_check_zip(const char *zip, char *why, size_t cap) {
    if (why && cap) why[0] = 0;
    char hex[65];
    // (the size is part of it: a truncated download is refused before its hash is even compared)
    FILE *f = zip ? rt_fopen_utf8(zip, "rb") : NULL;
    if (!f) {
        if (why && cap) snprintf(why, cap, "The download couldn't be read. Nothing was installed.");
        return false;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        if (why && cap) snprintf(why, cap, "The download couldn't be read. Nothing was installed.");
        return false;
    }
    long size = ftell(f);
    fclose(f);
    if ((uint64_t)(size < 0 ? 0 : size) != CODEMOD_SMOO_ZIP_SIZE) {
        if (why && cap)
            snprintf(why, cap, "The download isn't the SMOO-Plus release (its size is wrong). Nothing was installed.");
        return false;
    }
    if (!file_sha256_hex(zip, CODEMOD_SMOO_ZIP_SIZE, hex) || strcmp(hex, CODEMOD_SMOO_ZIP_SHA256)) {
        if (why && cap)
            snprintf(why, cap, "The download doesn't match the SMOO-Plus release (its SHA-256 is another one). Nothing "
                               "was installed.");
        return false;
    }
    return true;
}

bool smoo_install_check_dir(const char *dir, char *why, size_t cap) {
    if (why && cap) why[0] = 0;
    char path[1600], hex[65];
    snprintf(path, sizeof path, "%s/exefs/subsdk4", dir ? dir : "");
    // (the release's own subsdk4: its code is what the runtime loads as a fourth module)
    if (!file_sha256_hex(path, SUBSDK4_MAX, hex) || strcmp(hex, CODEMOD_SMOO_SUBSDK4_SHA256)) {
        if (why && cap)
            snprintf(why, cap, "The unpacked copy isn't SMOO-Plus's code (subsdk4's SHA-256 is another one). Nothing was "
                               "installed.");
        return false;
    }
    snprintf(path, sizeof path, "%s/romfs", dir ? dir : "");
    if (!is_dir(path)) {
        if (why && cap)
            snprintf(why, cap, "The unpacked copy has no romfs folder (the game's layout files SMOO-Plus changes). Nothing "
                               "was installed.");
        return false;
    }
    return true;
}

// ---- the download, the unpacking, the copy
static bool progress(uint64_t got, uint64_t total, void *ctx) {
    (void)ctx;
    state(SMOO_INSTALL_DOWNLOAD, total ? (float)((double)got / (double)total) : 0, NULL);
    return !atomic_load(&g_cancelled);
}

// bsdtar, in the order they are tried: the one ODYSSEY_BSDTAR names (a test's, or a player's), the app's own (Linux's
// AppImage ships one: usr/bin/bsdtar), then the system's - the same as the translation installer. A bundled libarchive
// built without a zip codec refuses the release's deflate zip ("Unsupported ZIP compression method (8: deflation)"),
// so the system's (libarchive-tools) is the second chance. macOS ships bsdtar as its own tar (libarchive's), so it
// reads a zip too; Windows' is its system tar.exe.
#define EXTRACTORS 4

static int add_extractor(char paths[EXTRACTORS][1200], int n, const char *path) {
    for (int i = 0; i < n; i++)
        if (!strcmp(paths[i], path)) return n;  // (the same path twice, e.g. ODYSSEY_BSDTAR naming the app's own)
    if (n < EXTRACTORS && snprintf(paths[n], sizeof paths[0], "%s", path) < (int)sizeof paths[0]) n++;
    return n;
}

static int extractors(char paths[EXTRACTORS][1200]) {
    int n = 0;
    const char *named = getenv("ODYSSEY_BSDTAR");
    if (named && *named) n = add_extractor(paths, n, named);
#ifdef _WIN32
    char sys[1200];
    UINT len = GetSystemDirectoryA(sys, (UINT)(sizeof sys - 12));
    if (len && len < sizeof sys - 12) {
        strcat(sys, "\\tar.exe");
        n = add_extractor(paths, n, sys);
    }
#else
    char app[1200];
    if (rt_resource("bsdtar", NULL, app, sizeof app)) n = add_extractor(paths, n, app);
    if (!access("/usr/bin/bsdtar", X_OK)) n = add_extractor(paths, n, "/usr/bin/bsdtar");
#ifdef __APPLE__
    if (!access("/usr/bin/tar", X_OK)) n = add_extractor(paths, n, "/usr/bin/tar");  // (bsdtar there)
#endif
#endif
    return n;
}

// The zip's one folder stripped, so `into` becomes the release's folder as the game expects it (exefs/, romfs/). Each
// bsdtar is tried in turn: a failure (a codec it doesn't have, a partial extraction) is logged and the next one gets
// the zip, and its own errors go after the first's in extract.log.
static bool unpack(const char *zip, const char *into, const char *log_path) {
    char tar[EXTRACTORS][1200];
    int n = extractors(tar);
    for (int i = 0; i < n; i++) {
        const char *args[] = {tar[i], "-xf", zip, "-C", into, "--strip-components", "1", NULL};
        PlatProc p = plat_spawn(args, log_path, i > 0);
        if (!p) {
            LOG("[online] %s couldn't be started\n", tar[i]);
            continue;
        }
        int code = -1;
        for (int elapsed = 0; elapsed < 600; elapsed++) {  // (30 s: 2.5 MB)
            code = plat_proc_wait(p, false);
            if (code >= 0) break;
            if (atomic_load(&g_cancelled)) { plat_proc_kill(p); return false; }
#ifdef _WIN32
            Sleep(50);
#else
            usleep(50000);
#endif
        }
        if (code < 0) {  // (still running at 30 s: nothing more to wait for)
            plat_proc_kill(p);
            code = 255;
        }
        if (code == 0) {
            LOG("[online] the zip was unpacked with %s\n", tar[i]);
            return true;
        }
        LOG("[online] %s couldn't unpack the zip (exit %d)\n", tar[i], code);
    }
    return false;
}

// A zip already on this disk, into the temporary folder (still only CODEMOD_SMOO_ZIP_SIZE bytes: a file that isn't the
// release isn't read to its end).
static bool copy_zip(const char *from, const char *to) {
    FILE *in = rt_fopen_utf8(from, "rb"), *out = in ? rt_fopen_utf8(to, "wb") : NULL;
    bool ok = in && out;
    uint64_t total = 0;
    char data[16384];
    size_t n;
    while (ok && (n = fread(data, 1, sizeof data, in))) {
        total += n;
        ok = total <= CODEMOD_SMOO_ZIP_SIZE && !atomic_load(&g_cancelled) && fwrite(data, 1, n, out) == n;
    }
    if (in) { ok = ok && !ferror(in); fclose(in); }
    if (out && fclose(out)) ok = false;
    return ok;
}

static void *worker(void *unused) {
    (void)unused;
    char root[1100], base[1200], stage[1400], zip[1600], unpacked[1600], final[1400], log_path[1600], why[256] = "";
    char error[256] = "Couldn't prepare an installation folder. Check the game-data folder's permissions.";
    bool ok = false, own_stage = false;
    snprintf(root, sizeof root, "%s", g_root);
    if (!mods_online_dir(root, base, sizeof base)) goto done;
    snprintf(final, sizeof final, "%s/%s", base, CODEMOD_SMOO_FOLDER);
    if (!is_dir(base) && mkdir(base, 0755) && errno != EEXIST) goto done;
    for (int i = 0; i < 8 && !own_stage; i++) {
        snprintf(stage, sizeof stage, "%s/.smoo-install-%08x", base, arc4random());
        own_stage = !mkdir(stage, 0755);
    }
    if (!own_stage) goto done;
    snprintf(zip, sizeof zip, "%s/package.zip", stage);
    snprintf(unpacked, sizeof unpacked, "%s/unpacked", stage);
    snprintf(log_path, sizeof log_path, "%s/extract.log", stage);
    if (atomic_load(&g_cancelled)) goto done;
    if (g_zip[0]) {
        if (!copy_zip(g_zip, zip)) {
            snprintf(error, sizeof error, "Couldn't read the SMOO-Plus zip. Nothing was installed.");
            goto done;
        }
    } else if (!download_https_file(CODEMOD_SMOO_ZIP_URL, zip, CODEMOD_SMOO_ZIP_SIZE, progress, NULL, why, sizeof why)) {
        LOG("[online] the download failed: %s\n", why[0] ? why : "(no reason)");
        snprintf(error, sizeof error, "Couldn't download SMOO-Plus. Check the connection, then Retry.");
        goto done;
    }
    if (atomic_load(&g_cancelled)) goto done;
    state(SMOO_INSTALL_VERIFY, 1, NULL);
    if (!smoo_install_check_zip(zip, error, sizeof error)) goto done;
    if (mkdir(unpacked, 0755) && errno != EEXIST) {
        snprintf(error, sizeof error, "Couldn't prepare an installation folder. Check the game-data folder's permissions.");
        goto done;
    }
    state(SMOO_INSTALL_EXTRACT, 1, NULL);
    if (!unpack(zip, unpacked, log_path)) {
        snprintf(error, sizeof error, "Couldn't unpack SMOO-Plus: the system's tar or bsdtar isn't there, or the download "
                                      "was damaged. Nothing was installed.");
        goto done;
    }
    if (!smoo_install_check_dir(unpacked, error, sizeof error)) goto done;
    if (atomic_load(&g_cancelled)) goto done;
    state(SMOO_INSTALL_PUBLISH, 1, NULL);
    // (a copy from an older install or a crash: removed only now, with the new one whole and checked, and replaced by
    // one rename - never a folder that is part one and part the other)
    if (is_dir(final) && !plat_remove_tree(final)) {
        snprintf(error, sizeof error, "Couldn't replace the installed copy. Check the game-data folder's permissions.");
        goto done;
    }
    if (rename(unpacked, final)) {
        snprintf(error, sizeof error, "Couldn't move the copy into place. Check the game-data folder's permissions.");
        goto done;
    }
    ok = true;
done:
    if (own_stage) plat_remove_tree(stage);
    if (ok) LOG("[online] SMOO-Plus %s installed: %s (the next start builds its game code)\n", CODEMOD_SMOO_RELEASE, final);
    else if (!atomic_load(&g_cancelled)) LOG("[online] SMOO-Plus wasn't installed: %s\n", error);
    state(ok ? SMOO_INSTALL_READY : atomic_load(&g_cancelled) ? SMOO_INSTALL_CANCELLED : SMOO_INSTALL_FAILED,
          ok ? 1 : 0, ok || atomic_load(&g_cancelled) ? NULL : error);
    pthread_mutex_lock(&g_lock);
    if (ok && g_boot_download) atomic_store(&g_ready_notice, true);  // (the menu's note: it applies at the next start)
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

static bool start(const char *root, const char *zip, bool boot) {
    pthread_mutex_lock(&g_lock);
    if (g_busy) { pthread_mutex_unlock(&g_lock); return false; }
    if (!root || strlen(root) >= sizeof g_root || (zip && strlen(zip) >= sizeof g_zip)) {
        g_status.state = SMOO_INSTALL_FAILED;
        snprintf(g_status.error, sizeof g_status.error, "The game-data path is too long.");
        pthread_mutex_unlock(&g_lock);
        return false;
    }
    snprintf(g_root, sizeof g_root, "%s", root);
    snprintf(g_zip, sizeof g_zip, "%s", zip ? zip : "");
    atomic_store(&g_cancelled, false);
    g_boot_download = boot;
    g_status = (SmooInstallStatus){.state = SMOO_INSTALL_DOWNLOAD};
    g_busy = true;
    pthread_mutex_unlock(&g_lock);
    pthread_t thread;
    if (pthread_create(&thread, NULL, worker, NULL)) {
        state(SMOO_INSTALL_FAILED, 0, "Couldn't start the download. Retry.");
        pthread_mutex_lock(&g_lock);
        g_busy = false;
        pthread_mutex_unlock(&g_lock);
        return false;
    }
    pthread_detach(thread);
    return true;
}

bool smoo_install_retry(const char *data_root) {
    if (smoo_install_installed(data_root)) return false;  // (nothing to do: the copy is there)
    return start(data_root, NULL, false);
}
bool smoo_install_local(const char *data_root, const char *zip) {
    if (!zip || !*zip) return false;
    return start(data_root, zip, false);
}

bool smoo_install_wanted(bool online, bool installed, bool own_code_mod) {
    return online && !installed && !own_code_mod;
}

// The automatic download (the start's and the Online page's): once a run and only when nothing is installed.
static bool auto_start(const char *data_root, bool boot) {
    pthread_mutex_lock(&g_lock);
    bool go = !g_busy && !g_auto_done && !smoo_install_installed(data_root);
    if (go) g_auto_done = true;
    pthread_mutex_unlock(&g_lock);
    return go && start(data_root, NULL, boot);
}

bool smoo_install_auto(const char *data_root) { return auto_start(data_root, false); }

bool smoo_install_boot(void) {
    atomic_store(&g_ready_notice, false);  // (a reboot uses the copy already: no stale note from the last boot)
    if (!smoo_install_wanted(settings_online(), smoo_install_installed(rt_data_root()), mods_own_code_mod() != NULL))
        return false;
    if (!auto_start(rt_data_root(), true)) return false;
    LOG("[online] Online multiplayer (SMOO-Plus) is on and no copy is installed: downloading SMOO-Plus in the background "
        "(it applies at the next start; Settings > Online shows it)\n");
    return true;
}

bool smoo_install_take_ready_notice(void) { return atomic_exchange(&g_ready_notice, false); }

bool smoo_install_remove(const char *data_root) {
    char dir[1200];
    pthread_mutex_lock(&g_lock);
    bool go = !g_busy;  // (a removal while one runs would remove the folder it is about to publish)
    g_auto_done = true;  // (not downloaded again by the next frame's smoo_install_auto: the player just removed it)
    pthread_mutex_unlock(&g_lock);
    if (!go || !copy_dir(data_root, dir, sizeof dir) || !is_dir(dir)) return false;
    bool ok = plat_remove_tree(dir);
    LOG("[online] the downloaded SMOO-Plus%s: %s\n", ok ? " was removed" : " couldn't be removed", dir);
    if (ok) state(SMOO_INSTALL_IDLE, 0, NULL);
    return ok;
}
