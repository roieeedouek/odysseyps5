// Settings > Online's own copy of SMOO-Plus (runtime/smoo_install.c): one switch, and the release is downloaded,
// checked and put where the game finds it - no zip to unzip into mods/. The release's zip and the code in it are the
// ones runtime/codemod.h pins (its URL, size and both SHA-256); nothing unverified is unpacked, published or used.
#pragma once
#include <stdbool.h>
#include <stddef.h>

enum { SMOO_INSTALL_IDLE, SMOO_INSTALL_DOWNLOAD, SMOO_INSTALL_VERIFY, SMOO_INSTALL_EXTRACT, SMOO_INSTALL_PUBLISH,
       SMOO_INSTALL_READY, SMOO_INSTALL_FAILED, SMOO_INSTALL_CANCELLED };
typedef struct {
    int state;
    float progress;  // 0..1: the download's, or 1 once it is done (the checks and the unpacking are quick)
    char error[256];
} SmooInstallStatus;

#ifdef __cplusplus
extern "C" {
#endif
void smoo_install_status(SmooInstallStatus *out);
bool smoo_install_busy(void);
// The downloaded copy is there (its exefs/subsdk4: the installer publishes only a whole, checked copy).
bool smoo_install_installed(const char *data_root);
// The start's rule, on its own (the test): Online multiplayer on, nothing installed, and no copy of the player's own in
// mods/ that runs this start - the start downloads the app's copy. Any installed copy counts (one that can't run for
// these game files would be downloaded again to no end).
bool smoo_install_wanted(bool online, bool installed, bool own_code_mod);
// runtime/main.c's boot, once, after the mods were scanned: smoo_install_wanted's answer for this run, downloaded in
// the background (the Online page's download; logged, one line). true: it started one. The next start runs the copy.
bool smoo_install_boot(void);
// The menu's, every frame while Settings > Online is open and the switch is on: starts the download when nothing is
// installed, once a run (a failure waits for Retry, not for the next frame). true: it started one.
bool smoo_install_auto(const char *data_root);
// true once: a download smoo_install_boot started has finished (the menu's "SMOO-Plus is ready" corner note, telling the
// player it applies at the next start).
bool smoo_install_take_ready_notice(void);
// The player's Retry, or the switch just turned on: the same again (nothing when it is installed already).
bool smoo_install_retry(const char *data_root);
// The same from a zip already on this disk (tests, without network): the same pinned checks run on it.
bool smoo_install_local(const char *data_root, const char *zip);
// The switch turned off while it runs: the download stops (the temporary folder is removed, nothing is published).
void smoo_install_cancel(void);
// "Remove the downloaded SMOO-Plus": the installed copy and nothing else. false: there is none, or a download runs.
bool smoo_install_remove(const char *data_root);
// The two checks the download goes through before anything is unpacked or used, on their own: the zip's size and SHA-256,
// and an unpacked copy's (its exefs/subsdk4's SHA-256 and its romfs/). False, why set: it isn't the release's.
bool smoo_install_check_zip(const char *zip, char *why, size_t cap);
bool smoo_install_check_dir(const char *dir, char *why, size_t cap);
#ifdef __cplusplus
}
#endif
