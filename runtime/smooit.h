// The public server list of the SMOO-Plus online mod, from smoo.it (runtime/smooit.c).
//
// The mod asks for its server with the game's software keyboard the first time and keeps the answer in its own save;
// its pause menu can change it later. The list here is what the menu offers and what the keyboard is filled in from:
// smoo.it publishes it as JSON (https://api.smoo.it/servers.json, mirror https://api2.smoo.it/servers.json).
//
// With the setting smoo_server empty (the default) nothing of this runs: the keyboard and everything else work as
// they did before. Refreshes only happen while the Online setting is on.
#pragma once
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SMOOIT_MAX_SERVERS 64  // (the most servers the runtime keeps)
#define SMOOIT_HOST_MAX 64
#define SMOOIT_IPV4_MAX 16

// state: false = offline, true or a settings string / object = online; missing or null is unknown (a number is
// treated as 0 = offline / non-zero = online). The menu shows unknown ones as neither online nor offline, and still
// offers them.
enum { SMOO_STATE_UNKNOWN = 0, SMOO_STATE_ONLINE, SMOO_STATE_OFFLINE };

typedef struct {
    char host[SMOOIT_HOST_MAX];   // the name the player picks, e.g. "example.smoo.it" (never the IPv4: the mod
                                  // resolves names itself, SocketClient.cpp: InetAton, then GetHostByName -> sfdnsres)
    char ipv4[SMOOIT_IPV4_MAX];   // the list's address for the host, for information only ("" if the list has none)
    int port;
    int state;                    // SMOO_STATE_*
} SmooServer;

// The JSON list's servers, in the order the file has them. The shape is read tolerantly: the document's "servers" is
// either an array of objects or an object of them (the real api.smoo.it/servers.json is the object form), strings may
// contain escaped quotes, unknown fields are skipped, and entries without a host or a port (1-65535) are left out.
// Never touches memory past len and never crashes on garbage. Returns how many were written (at most max, and at most
// SMOOIT_MAX_SERVERS); 0 for garbage, an empty list or a bad argument.
int smooit_parse(const char *json, size_t len, SmooServer *out, int max);

// The cached list (the last successful download, else <data root>/smoo-servers.json from an earlier run). Loads the
// file on the first call. Safe to call from the menu thread while a refresh runs. Returns the number written, at most
// max (and SMOOIT_MAX_SERVERS).
int smooit_list(SmooServer *out, int max);

// Downloads the list into <data root>/smoo-servers.json, api.smoo.it first then api2.smoo.it. Blocking (a background
// thread's job: smooit_refresh_start) and at most once per 5 minutes unless forced. Only while settings_online().
// False: why says what failed; the last saved file stays in use (smooit_list). True: why names the count.
bool smooit_refresh(char *why, size_t cap);
bool smooit_refresh_force(char *why, size_t cap);  // the menu's "Refresh list": ignores the 5-minute limit
// Starts smooit_refresh on a detached thread and returns at once (the game thread never waits for the network).
// False: already refreshing, or (force false) refreshed less than 5 minutes ago, or Online is off.
bool smooit_refresh_start(bool force);
bool smooit_refresh_busy(void);                    // a refresh thread is running ("Refreshing...")
void smooit_refresh_status(char *out, size_t cap); // the last refresh's one line ("" before any)

// The keyboard prefill (runtime/hle/swkbd.c): the online mod's own server prompts. `header` is the keyboard's header
// text (UTF-8), `server` the smoo_server setting ("host:port", "" = no choice). An IP prompt gets the host, a port
// prompt the port; anything else, an empty server, or a server without a valid port: NULL (and buf ""). Otherwise buf
// holds the text and is returned. Pure: no settings, I/O or global state, so tests/smooit_test.c checks every prompt.
const char *swkbd_smoo_prefill(const char *header, const char *server, char *buf, size_t cap);

#ifdef __cplusplus
}
#endif
