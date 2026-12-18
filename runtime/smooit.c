// The smoo.it server list and the online mod's keyboard prefill (runtime/smooit.h).
//
// smoo.it publishes its public SMOO-Plus servers as JSON. The list feeds the menu's Server choice and fills the mod's
// own "IP Address" / "Port" keyboards in, so a player can pick a public server instead of typing one. Everything here
// is off by default: with the smoo_server setting empty, or no code mod running, nothing changes.
//
// The parser is hand-written on purpose: one small, tolerant scanner instead of a JSON library the build doesn't need
// (unknown fields are skipped, escaped quotes work, and a truncated or garbage document returns no servers instead of
// crashing). The fetch goes through the updater's download_https_file (runtime/download.h), which is the runtime's one
// HTTPS path; it runs on a detached thread the menu starts, never on the game thread.
#include "smooit.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "download.h"
#include "paths.h"
#include "rt.h"
#include "settings.h"

#define SMOOIT_REFRESH_INTERVAL 300  // (seconds: the automatic refresh at most this often; Refresh ignores it)
#define SMOOIT_DOWNLOAD_LIMIT (1024u * 1024u)
#define SMOOIT_FILE "smoo-servers.json"

static const char *const SMOOIT_URLS[] = {
    "https://api.smoo.it/servers.json",
    "https://api2.smoo.it/servers.json",
};

// ---- the JSON scanner
// A cursor over [p, end) that never reads past end (the caller's buffer need not be NUL-terminated). Bad input makes
// the functions return false; the callers then stop and keep what was parsed so far.
typedef struct {
    const char *p, *end;
} Jet;

static void jet_ws(Jet *j) {
    while (j->p < j->end && (*j->p == ' ' || *j->p == '\t' || *j->p == '\n' || *j->p == '\r')) j->p++;
}
static bool jet_take(Jet *j, char c) {
    jet_ws(j);
    if (j->p >= j->end || *j->p != c) return false;
    j->p++;
    return true;
}
static int jet_hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
// A JSON string's value, decoded (\" \\ \/ \b \f \n \r \t and \uXXXX; non-ASCII becomes '?', host names are ASCII).
// out may be NULL (skip only). Unterminated strings fail, but out is always terminated when cap > 0.
static bool jet_string(Jet *j, char *out, size_t cap) {
    jet_ws(j);
    if (j->p >= j->end || *j->p != '"') return false;
    j->p++;
    size_t k = 0;
    bool done = false;
    while (j->p < j->end) {
        unsigned char c = (unsigned char)*j->p++;
        if (c == '"') { done = true; break; }
        if (c == '\\' && j->p < j->end) {
            char e = *j->p++;
            switch (e) {
            case '"': c = '"'; break;
            case '\\': c = '\\'; break;
            case '/': c = '/'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'u': {
                unsigned v = 0;
                int i = 0;
                for (; i < 4 && j->p < j->end; i++) {
                    int h = jet_hex(*j->p);
                    if (h < 0) break;
                    v = v * 16 + (unsigned)h;
                    j->p++;
                }
                if (i != 4) return false;
                // (a surrogate pair: a host name has no room for one; anything past ASCII is dropped to '?')
                if (v >= 0xd800 && v <= 0xdbff && j->end - j->p >= 6 && j->p[0] == '\\' && j->p[1] == 'u') {
                    unsigned lo = 0;
                    int n = 0;
                    const char *q = j->p + 2;
                    for (; n < 4 && q < j->end; n++) {
                        int h = jet_hex(*q);
                        if (h < 0) break;
                        lo = lo * 16 + (unsigned)h;
                        q++;
                    }
                    if (n == 4 && lo >= 0xdc00 && lo <= 0xdfff) j->p = q;  // (the pair is one character: not ASCII)
                }
                c = v < 0x80 ? (unsigned char)v : '?';
                break;
            }
            default: c = (unsigned char)e; break;
            }
        }
        if (out && k + 1 < cap) out[k] = (char)c;
        k++;
    }
    if (out && cap) out[k < cap ? k : cap - 1] = 0;
    return done;
}
// Skips one JSON value of any kind, objects and arrays included (depth-capped: a corrupt file can't recurse forever).
static bool jet_skip(Jet *j, int depth) {
    if (depth > 32) return false;
    jet_ws(j);
    if (j->p >= j->end) return false;
    char c = *j->p;
    if (c == '"') return jet_string(j, NULL, 0);
    if (c == '{' || c == '[') {
        char close = c == '{' ? '}' : ']';
        j->p++;
        jet_ws(j);
        if (j->p < j->end && *j->p == close) { j->p++; return true; }
        for (;;) {
            if (c == '{') {
                if (!jet_string(j, NULL, 0)) return false;
                if (!jet_take(j, ':')) return false;
            }
            if (!jet_skip(j, depth + 1)) return false;
            jet_ws(j);
            if (j->p < j->end && *j->p == ',') { j->p++; continue; }
            if (j->p < j->end && *j->p == close) { j->p++; return true; }
            return false;
        }
    }
    // number, true, false, null: up to the next separator
    const char *start = j->p;
    while (j->p < j->end && *j->p != ' ' && *j->p != '\t' && *j->p != '\n' && *j->p != '\r' && *j->p != ',' &&
           *j->p != '}' && *j->p != ']')
        j->p++;
    return j->p > start;
}
// A non-negative integer (a port). A float or a negative number leaves the cursor mid-token: the entry then fails,
// which is what we want - the port field is an integer.
static bool jet_uint(Jet *j, unsigned *out) {
    jet_ws(j);
    if (j->p >= j->end || *j->p < '0' || *j->p > '9') return false;
    unsigned v = 0;
    while (j->p < j->end && *j->p >= '0' && *j->p <= '9') {
        unsigned d = (unsigned)(*j->p++ - '0');
        v = v > 100000u ? 100000u : v * 10 + d;  // (saturate: the port check below rejects anything that big)
    }
    *out = v;
    return true;
}
// state: true / a settings string / a settings object = online, false = offline, everything else unknown.
static int jet_state(Jet *j) {
    jet_ws(j);
    if (j->p >= j->end) return SMOO_STATE_UNKNOWN;
    char c = *j->p;
    if (c == '"') {
        char s[2];
        if (jet_string(j, s, sizeof s) && s[0]) return SMOO_STATE_ONLINE;
        return SMOO_STATE_UNKNOWN;
    }
    if (c == '{') return jet_skip(j, 0) ? SMOO_STATE_ONLINE : SMOO_STATE_UNKNOWN;
    if (c == 't' && j->end - j->p >= 4 && !memcmp(j->p, "true", 4)) { j->p += 4; return SMOO_STATE_ONLINE; }
    if (c == 'f' && j->end - j->p >= 5 && !memcmp(j->p, "false", 5)) { j->p += 5; return SMOO_STATE_OFFLINE; }
    if (c == 'n' && j->end - j->p >= 4 && !memcmp(j->p, "null", 4)) { j->p += 4; return SMOO_STATE_UNKNOWN; }
    unsigned v;
    if (jet_uint(j, &v)) return v ? SMOO_STATE_ONLINE : SMOO_STATE_OFFLINE;
    (void)jet_skip(j, 0);
    return SMOO_STATE_UNKNOWN;
}
// One server object. True when its braces closed, whether or not it has every field; the caller decides what is
// usable. Fields the parser doesn't know are skipped.
static bool jet_server(Jet *j, SmooServer *s) {
    memset(s, 0, sizeof *s);
    s->state = SMOO_STATE_UNKNOWN;
    if (!jet_take(j, '{')) return false;
    jet_ws(j);
    if (j->p < j->end && *j->p == '}') { j->p++; return true; }
    for (;;) {
        char key[32];
        if (!jet_string(j, key, sizeof key)) return false;
        if (!jet_take(j, ':')) return false;
        if (!strcmp(key, "host")) {
            if (!jet_string(j, s->host, sizeof s->host)) return false;
        } else if (!strcmp(key, "ipv4")) {
            if (!jet_string(j, s->ipv4, sizeof s->ipv4)) return false;
        } else if (!strcmp(key, "port")) {
            unsigned v = 0;
            if (!jet_uint(j, &v)) return false;
            if (v >= 1 && v <= 65535) s->port = (int)v;
        } else if (!strcmp(key, "state")) {
            s->state = jet_state(j);
        } else if (!jet_skip(j, 0)) {
            return false;
        }
        jet_ws(j);
        if (j->p < j->end && *j->p == ',') { j->p++; continue; }
        if (j->p < j->end && *j->p == '}') { j->p++; return true; }
        return false;
    }
}
static bool usable(const SmooServer *s) { return s->host[0] && s->port >= 1 && s->port <= 65535; }
// "servers": an array of server objects (the shape in the brief's excerpt) or an object of them (what
// api.smoo.it/servers.json really is). Both are accepted; the entries' own fields give the host and port.
static int jet_servers(Jet *j, SmooServer *out, int max) {
    jet_ws(j);
    if (j->p >= j->end) return 0;
    int kept = 0;
    bool array = *j->p == '[';
    if (!array && *j->p != '{') return 0;
    char close = array ? ']' : '}';
    j->p++;
    jet_ws(j);
    if (j->p < j->end && *j->p == close) { j->p++; return 0; }
    for (;;) {
        if (!array) {  // (an object of servers: "<key>": { ... })
            if (!jet_string(j, NULL, 0)) break;
            if (!jet_take(j, ':')) break;
        }
        SmooServer s;
        if (!jet_server(j, &s)) break;
        if (usable(&s)) {
            if (kept < max) out[kept] = s;
            kept++;
        }
        jet_ws(j);
        if (j->p < j->end && *j->p == ',') { j->p++; continue; }
        if (j->p < j->end && *j->p == close) { j->p++; break; }
        break;
    }
    return kept > max ? max : kept;
}

int smooit_parse(const char *json, size_t len, SmooServer *out, int max) {
    if (!json || !len || !out || max <= 0) return 0;
    if (max > SMOOIT_MAX_SERVERS) max = SMOOIT_MAX_SERVERS;
    Jet j = {json, json + len};
    if (!jet_take(&j, '{')) return 0;
    int n = 0;
    bool have = false;
    for (;;) {
        char key[32];
        jet_ws(&j);
        if (j.p >= j.end) break;
        if (*j.p == '}') { j.p++; break; }
        if (!jet_string(&j, key, sizeof key)) break;
        if (!jet_take(&j, ':')) break;
        if (!strcmp(key, "servers") && !have) {
            n = jet_servers(&j, out, max);
            have = true;
        } else if (!jet_skip(&j, 0)) {
            break;
        }
        jet_ws(&j);
        if (j.p < j.end && *j.p == ',') { j.p++; continue; }
        if (j.p < j.end && *j.p == '}') { j.p++; break; }
        break;
    }
    return n;
}

// ---- the cached list and the download's state
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static SmooServer g_cache[SMOOIT_MAX_SERVERS];
static int g_cache_n;
static bool g_cache_loaded;
static time_t g_last_attempt;  // (the rate limit's clock: set when a fetch starts, success or not)
static bool g_busy;
static char g_status[256];

static void list_path(char *out, size_t cap) {
    const char *root = rt_data_root();
    if (root && *root) snprintf(out, cap, "%s/%s", root, SMOOIT_FILE);
    else snprintf(out, cap, "%s", SMOOIT_FILE);  // (the runtime makes the data root the working directory)
}
static int load_list_file(const char *path, SmooServer *out, int max) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long size = ftell(f);
    if (size <= 0 || (unsigned long)size > SMOOIT_DOWNLOAD_LIMIT) { fclose(f); return 0; }
    rewind(f);
    char *buf = malloc((size_t)size);
    size_t got = buf ? fread(buf, 1, (size_t)size, f) : 0;
    fclose(f);
    int n = buf ? smooit_parse(buf, got, out, max) : 0;
    free(buf);
    return n;
}

int smooit_list(SmooServer *out, int max) {
    if (!out || max <= 0) return 0;
    if (max > SMOOIT_MAX_SERVERS) max = SMOOIT_MAX_SERVERS;
    char path[1200];
    list_path(path, sizeof path);
    pthread_mutex_lock(&g_lock);
    if (!g_cache_loaded) {
        g_cache_loaded = true;
        g_cache_n = load_list_file(path, g_cache, SMOOIT_MAX_SERVERS);
    }
    int n = g_cache_n < max ? g_cache_n : max;
    memcpy(out, g_cache, (size_t)n * sizeof *out);
    pthread_mutex_unlock(&g_lock);
    return n;
}

// The download itself. The caller has checked settings_online() and the rate limit. Tries the two hosts in order; a
// parsed list with at least one server is written over the saved file and takes the lock's cache. On failure the last
// saved file is loaded (if it wasn't yet) and stays what smooit_list serves.
static bool refresh_body(char *why, size_t cap) {
    char path[1200], tmp[1220];
    list_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    char last[220] = "Couldn't download the list.";
    for (size_t i = 0; i < sizeof SMOOIT_URLS / sizeof *SMOOIT_URLS; i++) {
        char err[220] = "";
#ifdef __PROSPERO__
        // (download_https_file lives in updater.c, which the PS5 build leaves out - no updater, no HTTPS transport: the
        // saved list, if there is one, is what smooit_list serves)
        (void)SMOOIT_URLS[i], (void)tmp;
        snprintf(err, sizeof err, "Downloading the server list isn't available on PS5.");
        if (true) {
#else
        if (!download_https_file(SMOOIT_URLS[i], tmp, SMOOIT_DOWNLOAD_LIMIT, NULL, NULL, err, sizeof err)) {
#endif
            snprintf(last, sizeof last, "%s", err[0] ? err : "The download failed.");
            continue;
        }
        SmooServer parsed[SMOOIT_MAX_SERVERS];
        int n = load_list_file(tmp, parsed, SMOOIT_MAX_SERVERS);
        if (n <= 0) {
            remove(tmp);
            snprintf(last, sizeof last, "The downloaded list had no servers.");
            continue;
        }
        // (a temp file renamed over the saved one: a half-written download is never the cached list. Windows can't
        // rename over an existing file, so a failed first try removes it and tries again - the old list stays until
        // then.)
        bool saved = rename(tmp, path) == 0;
        if (!saved) {
            remove(path);
            saved = rename(tmp, path) == 0;
        }
        pthread_mutex_lock(&g_lock);
        memcpy(g_cache, parsed, (size_t)n * sizeof parsed[0]);
        g_cache_n = n;
        g_cache_loaded = true;
        snprintf(g_status, sizeof g_status, "%d server%s from smoo.it", n, n == 1 ? "" : "s");
        pthread_mutex_unlock(&g_lock);
        LOG("[smooit] server list: %d servers from %s%s\n", n, SMOOIT_URLS[i], saved ? "" : " (couldn't save it)");
        if (why && cap) snprintf(why, cap, "%d server%s from smoo.it.", n, n == 1 ? "" : "s");
        return true;
    }
    pthread_mutex_lock(&g_lock);
    if (!g_cache_loaded) {
        g_cache_loaded = true;
        g_cache_n = load_list_file(path, g_cache, SMOOIT_MAX_SERVERS);
    }
    int have = g_cache_n;
    snprintf(g_status, sizeof g_status, "%s%s", last, have ? " Using the saved list." : " No saved list yet.");
    pthread_mutex_unlock(&g_lock);
    LOG("[smooit] refresh failed: %s (%d saved servers in use)\n", last, have);
    if (why && cap) snprintf(why, cap, "%s%s", last, have ? " Using the saved list." : " No saved list yet.");
    return false;
}

// The rate limit is checked and stamped before the fetch, so a failing network is retried at most every 5 minutes
// too, not once a frame while the menu is open.
static bool refresh_limited(bool force, char *why, size_t cap) {
    if (why && cap) why[0] = 0;
    if (!settings_online()) {
        if (why && cap)
            snprintf(why, cap, "Online multiplayer (SMOO-Plus) is off: turn it on in Settings > Online and restart the "
                               "game.");
        return false;
    }
    time_t now = time(NULL);
    pthread_mutex_lock(&g_lock);
    if (g_busy) {
        pthread_mutex_unlock(&g_lock);
        if (why && cap) snprintf(why, cap, "A refresh is already running.");
        return false;
    }
    if (!force && g_last_attempt && now >= g_last_attempt && now - g_last_attempt < SMOOIT_REFRESH_INTERVAL) {
        pthread_mutex_unlock(&g_lock);
        if (why && cap) snprintf(why, cap, "Refreshed less than 5 minutes ago.");
        return false;
    }
    g_last_attempt = now;
    pthread_mutex_unlock(&g_lock);
    return refresh_body(why, cap);
}

bool smooit_refresh(char *why, size_t cap) { return refresh_limited(false, why, cap); }
bool smooit_refresh_force(char *why, size_t cap) { return refresh_limited(true, why, cap); }

static void *refresh_thread(void *arg) {
    (void)arg;
    char why[256];
    refresh_body(why, sizeof why);
    pthread_mutex_lock(&g_lock);
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

// The menu calls this every frame while the Online tab shows Server; the rate limit makes the repeated calls free. The
// thread is detached and the caller returns at once, so the game thread never waits for the network.
bool smooit_refresh_start(bool force) {
    if (!settings_online()) {
        pthread_mutex_lock(&g_lock);
        snprintf(g_status, sizeof g_status,
                 "Online multiplayer (SMOO-Plus) is off: turn it on in Settings > Online and restart the game.");
        pthread_mutex_unlock(&g_lock);
        return false;
    }
    time_t now = time(NULL);
    pthread_mutex_lock(&g_lock);
    if (g_busy) { pthread_mutex_unlock(&g_lock); return false; }
    if (!force && g_last_attempt && now >= g_last_attempt && now - g_last_attempt < SMOOIT_REFRESH_INTERVAL) {
        pthread_mutex_unlock(&g_lock);
        return false;
    }
    g_last_attempt = now;
    g_busy = true;
    snprintf(g_status, sizeof g_status, "Refreshing...");
    pthread_mutex_unlock(&g_lock);
    pthread_t t;
    if (pthread_create(&t, NULL, refresh_thread, NULL)) {
        pthread_mutex_lock(&g_lock);
        g_busy = false;
        snprintf(g_status, sizeof g_status, "Couldn't start the refresh.");
        pthread_mutex_unlock(&g_lock);
        return false;
    }
    pthread_detach(t);
    return true;
}

bool smooit_refresh_busy(void) {
    pthread_mutex_lock(&g_lock);
    bool busy = g_busy;
    pthread_mutex_unlock(&g_lock);
    return busy;
}
void smooit_refresh_status(char *out, size_t cap) {
    if (!out || !cap) return;
    pthread_mutex_lock(&g_lock);
    snprintf(out, cap, "%s", g_status);
    pthread_mutex_unlock(&g_lock);
}

// ---- the keyboard prefill
// The mod's server prompts, exactly as SMOO-Plus shows them:
//   src/server/Client.cpp                  - the first connection: "IP Address", then "Port"
//   src/Scene/StageSceneStateModConfig.cpp - the pause menu's config: "Enter Server IP Address" / "Enter Server Port"
//   src/states/StageSceneStateServerConfig.cpp - and its save-file warnings.
// Only these exact headers prefill anything: any other keyboard (a name, a search field) is left untouched.
static const struct {
    const char *header;
    bool port;
} SMOO_PROMPTS[] = {
    {"IP Address", false},
    {"Enter Server IP Address", false},
    {"Save File does not contain an IP!", false},
    {"Port", true},
    {"Enter Server Port", true},
    {"Save File does not contain a port!", true},
};

const char *swkbd_smoo_prefill(const char *header, const char *server, char *buf, size_t cap) {
    if (buf && cap) buf[0] = 0;
    if (!header || !server || !buf || cap < 2 || !header[0] || !server[0]) return NULL;
    bool port = false, ok = false;
    for (size_t i = 0; i < sizeof SMOO_PROMPTS / sizeof *SMOO_PROMPTS; i++)
        if (!strcmp(header, SMOO_PROMPTS[i].header)) {
            port = SMOO_PROMPTS[i].port;
            ok = true;
            break;
        }
    if (!ok) return NULL;
    // The setting is "host:port". A server without a usable port fills neither prompt in: a host alone still wouldn't
    // connect, and half-answering the port keyboard would be wrong.
    const char *colon = strrchr(server, ':');
    if (!colon || colon == server) return NULL;
    size_t host_len = (size_t)(colon - server);
    if (host_len >= SMOOIT_HOST_MAX) return NULL;
    long v = 0;
    int digits = 0;
    for (const char *p = colon + 1; *p; p++) {
        if (*p < '0' || *p > '9') return NULL;
        v = v * 10 + (*p - '0');
        if (++digits > 5 || v > 65535) return NULL;
    }
    if (!digits || v < 1) return NULL;
    if (port) snprintf(buf, cap, "%ld", v);
    else snprintf(buf, cap, "%.*s", (int)host_len, server);
    return buf;
}
