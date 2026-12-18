// First start: the player's own game files (runtime/ui/setup.mm). Shown before the game boots when the data root
// has no game files yet, or no game code built for this version of the app.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// The game files under root (the data root's extracted/) are Super Mario Odyssey 1.0.0 with their RomFS image (or the
// romfs folder it is made from) and game code built for this version.
bool setup_ready(const char *root);
// The setup page until it's done (true: start the game) or the window is closed (false). Main thread.
bool setup_run(const char *root);
// The configuration page before the game (settings, then Play or Exit): true to play. Skipped when turned off, for
// test runs and with --play. Main thread.
bool config_run(void);
// Setup mode of the menu (menu.mm): it draws the setup page and takes every input while on.
void menu_setup_mode(bool on);
// The page itself, drawn by the menu while setup mode is on: its fonts (ImFont *; the output scale is set already).
void setup_draw(float scale, void *font, void *font_big);

// The Action Guide alone (#157), from the menu: its pages out of a game file (the base game's or the update's) into
// the data root's extracted/manual, without running setup again. keys "" or NULL: looked for near the game file, as
// setup does. Runs on its own thread; false: one is already running.
bool setup_manual_add(const char *package, const char *keys);
// 0 idle, 1 working, 2 added, -1 failed (why: the reason). Any thread.
int setup_manual_status(char *why, size_t why_size);
// Whether the guide's pages are there (extracted/manual has an index.html where the game looks).
bool setup_manual_installed(void);
// The keys setup would use for this game file ("" when none are found near it).
const char *setup_manual_find_keys(const char *package);

#ifdef __cplusplus
}
#endif
