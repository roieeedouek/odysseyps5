#include "settings.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include <SDL3/SDL.h>

#include "hle.h"
#include "input_bind.h"
#include "platform.h"

#define SETTINGS_FILE settings_file()

// The settings file: settings.ini in the data root (before 0.4.1: powermoon.ini, renamed at the first start - the
// name came from the project's first name). ODYSSEY_SETTINGS=<path>: another file (test runs never touch the player's).
static const char *settings_file(void) {
    const char *e = getenv("ODYSSEY_SETTINGS");
    if (e && *e) return e;
    static bool moved;
    if (!moved) {
        moved = true;
        FILE *now = fopen("settings.ini", "rb"), *old = now ? NULL : fopen("powermoon.ini", "rb");
        if (now) fclose(now);
        if (old) {
            fclose(old);
            if (rename("powermoon.ini", "settings.ini") == 0) LOG("[settings] powermoon.ini renamed to settings.ini\n");
            else LOG("[settings] couldn't rename powermoon.ini to settings.ini: reading and saving powermoon.ini\n");
        }
    }
    FILE *f = fopen("settings.ini", "rb");
    if (f) { fclose(f); return "settings.ini"; }
    f = fopen("powermoon.ini", "rb");  // (the rename failed: a read-only folder, the file in use)
    if (f) { fclose(f); return "powermoon.ini"; }
    return "settings.ini";
}
const char *settings_current_file(void) { return settings_file(); }

Settings g_settings = {
    .window_mode = BORDERLESS,  // (owner 2026-11-16: the first-start defaults, the same on Windows, Linux and the Steam Deck)
    .volume = 1.0f,
    .reverb = true,
    .movie_audio = true,
    .discord_presence = false,  // (off until the player turns it on - owner 2026-11-17)
    .online = false,            // (vanilla: no network and no code mod until a player turns Online multiplayer (SMOO-Plus) on)
    .show_fps = false,
    .overlay_size = 1, .overlay_opacity = 80,
    .overlay_corner = OVERLAY_BOTTOM_LEFT,  // (owner 2026-11-20: the performance overlay bottom left by default)
    .overlay_gpu = true, .overlay_cpu = true, .overlay_ram = true, .overlay_graph = true, .overlay_hardware = true,
    .overlay_render = true, .overlay_position = true,
#ifdef __APPLE__
    .upscaler = UPSCALE_METALFX,
#else
    .upscaler = UPSCALE_BILINEAR,
#endif
    .dlss_sharpness = 20,
    .dlss_rcas_sharpness = 20,
    .temporal_off = true,
    .fsr3_mode = DLSS_QUALITY,
    .fsr3_sharpness = 20,
    .fsr3_cas_sharpness = 20,
    .fsr4_mode = DLSS_QUALITY, .fsr4_sharpness = 20, .fsr4_cas_sharpness = 20,
    .xess_mode = DLSS_QUALITY, .xess_sharpness = 20, .xess_cas_sharpness = 20,
    .fsr1_sharpness = 90,
    .deband = true,
    .motion_blur = true,  // (as the Switch)
    .hud_quality = 0,  // (Switch: as the game draws it. The 0.4.4 sharpening, hud_sharpen, made the art look aliased - owner 2026-11-21)
    .antialias = AA_OFF,  // (owner 2026-11-20: the defaults for everyone - Off)
    .rumble = true,
    .rumble_strength = 100,
    .renhdrum = true,
    .motion = true,
    .motion_shake_pad = -1,
    .motion_shake_key = 514,  // (BIND_MOUSE_MIDDLE: the middle mouse button - nothing else uses it by default)
    .up_pad = -1, .up_key = 0,
    .down_pad = -1, .down_key = 0, .controller_style = 0,      // (no key by default)
    .spin_pad = -1, .spin_key = 21,   // (SDL_SCANCODE_R: free in the default keyboard layout)
    .shot_pad = -1, .shot_key = 69,   // (SDL_SCANCODE_F12)
    .walk_pad = -1, .walk_key = 225, .walk_speed = 30,  // (SDL_SCANCODE_LSHIFT: as emulators do; settings_load drops it if the player's own keys use it)
    .mouse_camera = true,
    .mouse_menus = true,
    .fov = 100,
    // First start (owner, 2026-11-16): the Switch's docked setup (console_mode docked), its dynamic resolution off
    // (always the full resolution) and VSync off (owner 2026-11-20, after a day of Fast: Off again for new players).
    .game_dynres = false,
    .vsync = VSYNC_OFF,
    .res_mode = RES_DISPLAY,  // (100%: the display's resolution - owner 2026-11-20)
    .memory = MEMORY_NORMAL,  // (owner 2026-11-20; Auto picked Low under 12 GB of RAM)
    .low_gpu_memory = false,  // (owner 2026-11-20: opt-in, not chosen by the GPU memory's size)
    .extended_memory = false,  // (#279: opt-in, for HD texture packs)
    .hdr_peak = 1000,
    .hdr_game_white = 203,
    .hdr_ui_white = 203,
    .hdr_eotf22 = true,
    .hdr_tonemap = 1,
    .grade_exposure = 100,
    .grade_highlights = 50,
    .grade_shadows = 50,
    .grade_contrast = 50,
    .grade_saturation = 50,
    .grade_highlight_sat = 50,
    .grade_bloom = 50,
    .mouse_sensitivity = 100,
    .mouse_sensitivity_y = 100,
    .snapshot_camera = 100,
    .stick_camera_x = 100, .stick_camera_y = 100,
    .sherm_aim_x = 100, .sherm_aim_y = 100,
    .aniso = ANISO_GAME,  // (the game's own level, as on the Switch - owner 2026-11-16: the defaults look as the original)
    .frame_rate = FPS_60,
    .shader_preload = false,  // (it costs a lot of memory: nvn/vulkan/exec.c preload_room)
    // (Faster kingdom arrival off by default since 2026-11-20 - owner; its four parts stay on, used once it is turned on)
    .fast_arrival = true, .arrival_mip_views = true, .arrival_barriers = true, .arrival_precreate = true, .arrival_submit = true,
    .early_fences = 1,   // (on: nvn/objects.c nvnSyncWait; owner 2026-11-16: the speed-ups on by default, every platform)
    .record_thread = 0,  // (Off for everyone - owner 2026-11-20; -1 Auto: on with an NVIDIA GPU, nvn/vulkan/exec.c dq_enabled)
    // (the Switch's controllers apply their own; 0 let a worn stick drift the map pointer, #22, #37, #106. 5% as Switch
    // emulators; it was 10%, then the owner asked for 5 with finer control, 2026-11-19)
    .stick_deadzone_l = 5, .stick_deadzone_r = 5,
    .stick_range_l = 100, .stick_range_r = 100,
    .motion_gyro_sens = 100,
    .motion_shake_threshold = 0,
    .dsu = 0, .dsu_host = "127.0.0.1", .dsu_port = 26760, .dsu_slot = 0,
    .skip_intro = true,
    .warmup = WARMUP_AUTO,  // (Long - every recorded pipeline ready before play - where the PC has the memory for it)
    .check_updates = true,
    .config_at_start = true,
    .menu_guide_button = true,
};

volatile bool g_app_unfocused;

// The Steam Deck's first start (no settings file yet): the same settings as everywhere else, fitted to its screen - its
// own 1280 x 800 rendered and shown 1:1 (100%) and filled: the game's view made 16:10 (runtime/hle/odyssey_wide.c)
// instead of 16:9 with bars, the HUD at the picture's edges. (The battery saver's lighter settings - 75% with FSR 1,
// the game's handheld rendering - were the Deck's defaults before 2026-11-16; owner: one set of defaults.)
static void settings_steam_deck(void) {
    // (Multithreaded rendering off here: one scripted run in four with it on hung the Deck's GPU - "illegal register
    // access in command stream", a GPU reset - while never with it off; owner 2026-11-16: off on the Deck until found)
    g_settings.record_thread = 0;  // (Off, as everywhere)
    g_settings.res_mode = RES_DISPLAY;
    g_settings.aspect = ASPECT_FILL;
    g_settings.hud_edges = 1;
    // Steam button opens the SteamOS overlay on top of the game; keep it from toggling our settings menu behind it (#251).
    g_settings.menu_guide_button = false;
}

#ifdef __PROSPERO__
// PS5's first start (no settings file yet; the file, read after, wins): a TV at 16:9, fullscreen, rendered at 2160p
// (2x the Switch's docked 1080p) - ODYSSEY_PS5_RES=2160 / 4k / 1440 / 1080 / display / dynamic picks another - at
// 60 FPS (ODYSSEY_NATIVE_120=1 / 120 / 90: the 90 / 120 Hz draws, runtime/hle/odyssey_120.c), PlayStation button
// icons (the DualSense), no mouse, and nothing of the PC's: no Steam Deck or low-end PC choices, no update checks, no
// Discord, no configuration page before the game (no mouse or keyboard to leave it with).
static void settings_ps5(void) {
    g_settings.window_mode = BORDERLESS;
    g_settings.aspect = ASPECT_16_9;
    g_settings.console_mode = CONSOLE_DOCKED;
    g_settings.game_dynres = false;
    g_settings.res_mode = 2;  // (2x: 3840 x 2160)
    const char *res = getenv("ODYSSEY_PS5_RES");
    if (res && *res) {
        if (!strcmp(res, "2160") || !strcmp(res, "2160p") || !strcmp(res, "4k") || !strcmp(res, "4K")) g_settings.res_mode = 2;
        else if (!strcmp(res, "1440") || !strcmp(res, "1440p")) g_settings.res_mode = RES_1440;
        else if (!strcmp(res, "1080") || !strcmp(res, "1080p")) g_settings.res_mode = 1;
        else if (!strcmp(res, "display") || !strcmp(res, "100")) g_settings.res_mode = RES_DISPLAY;
        else if (!strcmp(res, "dynamic")) g_settings.res_mode = RES_DYNAMIC, g_settings.game_dynres = true;
        else LOG("[settings] ODYSSEY_PS5_RES=%s: not 2160, 4k, 1440, 1080, display or dynamic - 2160p kept\n", res);
    }
    g_settings.frame_rate = FPS_60;
    const char *hz = getenv("ODYSSEY_NATIVE_120");
    if (hz && *hz) {
        int v = atoi(hz);
        if (v == 90) g_settings.frame_rate = FPS_90;
        else if (v == 1 || v == 120) g_settings.frame_rate = FPS_120;
    }
    g_settings.prompts = PROMPTS_PLAYSTATION;
    g_settings.mouse_camera = false;
    g_settings.mouse_menus = false;
    g_settings.check_updates = false;
    g_settings.discord_presence = false;
    g_settings.online = false;
    g_settings.config_at_start = false;
    g_settings.extended_memory = false;  // (the 12.5 GiB window: one 16 GiB PS5 reservation, rt.h)
}
#endif

// A low-end PC's first start (owner 2026-12-04): the open crash and slowness reports come from integrated graphics
// (Intel HD / UHD) and 8 GB of RAM on the full defaults, so there the menu's low-end choices are made from the start
// instead of after a crash - integrated graphics: internal resolution 50% of Docked rendering with the game's dynamic
// resolution (the "Apply low-end PC preset" button's picture part); under 12 GB of RAM: Memory use Low; both:
// Low GPU memory mode too (#99, #120: "Out of graphics memory" a few seconds in). Not the Steam Deck (its own, above)
// nor a Mac. The start page says what was chosen (settings_low_end_note). ODYSSEY_LOW_END=igpu / ram / both / 0
// stands in for the PC's own for tests.
static char g_low_end_note[400];
const char *settings_low_end_note(void) { return g_low_end_note; }
#ifndef __APPLE__
int vk_first_start_gpu_type(void);  // (nvn/vulkan/device.c: the type of the card the renderer will pick, -1 none)
#endif
static void settings_low_end(bool note) {
#if defined(__APPLE__) || defined(__PROSPERO__)
    (void)note;
#else
    if (plat_is_steam_deck()) return;
    const char *e = getenv("ODYSSEY_LOW_END");
    uint64_t ram = plat_total_ram();
    bool igpu, low_ram;
    if (e && *e) {
        igpu = !strcmp(e, "igpu") || !strcmp(e, "both");
        low_ram = !strcmp(e, "ram") || !strcmp(e, "both");
    } else {
        low_ram = ram && ram < (12ull << 30);
        igpu = vk_first_start_gpu_type() == 1;  // (VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
    }
    if (!igpu && !low_ram) return;
    char what[200] = "";
    // (Docked at 50% rather than Handheld at 75%, 2026-12-11: Handheld's scene is 640x720 whatever the resolution
    // setting - smeared sideways in a wide window - and its 16:9 targets at 75% cost more. Radeon 780M, GPU busy:
    // Metro 10.6 vs 12.6 ms, Sand 9.9 vs 12.8 at 1080p; 60 FPS in every kingdom at 1080p, Metro's lowest 2 s 58.5 vs
    // 55.0 at 1440p. FSR 1 instead of bilinear cost too much there: Sand 1440p 60 -> 48.5.)
    if (igpu) {
        g_settings.res_mode = RES_Q50, g_settings.game_dynres = true, g_settings.console_mode = CONSOLE_DOCKED;
        g_settings.deband = false;  // avoids 2x VRAM/bandwidth RGBA16F promotion on bandwidth-limited iGPUs
        snprintf(what, sizeof what, "internal resolution 50%%, dynamic resolution, smooth gradients off");
    }
    if (low_ram) {
        g_settings.memory = MEMORY_LOW;
        size_t l = strlen(what);
        snprintf(what + l, sizeof what - l, "%sMemory use Low", l ? ", " : "");
    }
    if (igpu && low_ram) {
        g_settings.low_gpu_memory = true;
        size_t l = strlen(what);
        snprintf(what + l, sizeof what - l, ", Low GPU memory mode");
    }
    char pc[80];  // (RAM rounded to whole GB: Windows counts an 8 GB laptop's as 7.8 or so)
    snprintf(pc, sizeof pc, "%s%s", igpu ? "integrated graphics" : "", igpu && low_ram ? " and " : "");
    if (low_ram)
        snprintf(pc + strlen(pc), sizeof pc - strlen(pc), "%llu GB of RAM", (unsigned long long)((ram + (512ull << 20)) >> 30));
    if (note)
        snprintf(g_low_end_note, sizeof g_low_end_note, "This PC has %s, so lighter settings were chosen: %s. You can change "
                 "any of them in Settings.", pc, what);
    LOG("[settings] low-end PC (%s): %s\n", pc, what);
#endif
}
static int g_game_dynres_latched = -1;
bool settings_game_dynres(void) {
    if (g_game_dynres_latched < 0) {
        const char *e = getenv("ODYSSEY_GAME_DYNRES");
        g_game_dynres_latched = e && *e ? atoi(e) != 0 : g_settings.game_dynres;
    }
    return g_game_dynres_latched != 0;
}
// Online multiplayer (SMOO-Plus): the console's network - the setting, or ODYSSEY_ONLINE=0 / 1 for one run (read once).
// Vanilla is off: nn::nifm says the network is unavailable, so the game's online features carry on offline
// (hle/nifm.c). bsd:u, bsd:s and sfdnsres are the socket and resolver services themselves and serve whatever the game asks
// them for, as on the console. It is also what lets a known code mod run (runtime/mods.c: MOD_CODE_NEEDS_ONLINE).
static int g_online_latched = -1;
bool settings_online(void) {
    if (g_online_latched < 0) {
        const char *e = getenv("ODYSSEY_ONLINE");
        g_online_latched = e && *e ? atoi(e) != 0 : g_settings.online;
    }
    return g_online_latched != 0;
}
static int g_handheld_latched = -1;
bool settings_handheld(void) {
    if (g_handheld_latched < 0) {
        const char *e = getenv("ODYSSEY_HANDHELD");
        g_handheld_latched = e && *e ? atoi(e) != 0 : g_settings.console_mode == CONSOLE_HANDHELD;
    }
    return g_handheld_latched != 0;
}
// Cut: the first k bytes of s, a character whole at the end and nothing after it (its UTF-8 sequence: a lead byte and
// its continuation bytes), k <= cap. Copies them to out (cap + 1 bytes) and returns k.
static size_t utf8_cut(const char *s, char *out, size_t cap) {
    size_t i = 0, cut = 0;
    while (s[i]) {
        unsigned char c = (unsigned char)s[i];
        // (each mask in parentheses: a leading byte's length from its high bits - 1, 2, 3 or 4 bytes)
        size_t len = (c & 0x80) == 0 ? 1 : (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : (c & 0xf8) == 0xf0 ? 4 : 1;
        size_t k = 1;
        for (; k < len; k++)
            if (((unsigned char)s[i + k] & 0xc0) != 0x80) break;  // (not UTF-8 there: its first byte alone)
        bool whole = k == len;  // (the string's end in the middle of a sequence: its bytes left out)
        len = whole ? len : 1;
        if (i + len > cap) break;
        i += len;
        if (whole) cut = i;
    }
    memcpy(out, s, cut);
    out[cut] = 0;
    return cut;
}
// The account nickname (services/acc.c): ODYSSEY_PLAYER_NAME, else the setting, else "Link" - the vanilla Switch's -
// cut to what a server is shown (the Switch's account nickname: 32 bytes of UTF-8, never a character split). Read once,
// as the game and a code mod ask for it at boot: a change applies at the next start. Cut from the source: a snprintf
// into a buffer first leaves a longer name's character's first byte at its end.
static char g_player_name[33];
static bool g_player_name_read;  // (file scope: tests/settings_player_name_test.c starts over)
const char *settings_player_name(void) {
    if (!g_player_name_read) {
        g_player_name_read = true;
        const char *e = getenv("ODYSSEY_PLAYER_NAME");
        utf8_cut(e && *e ? e : g_settings.player_name[0] ? g_settings.player_name : "Link", g_player_name, sizeof g_player_name - 1);
    }
    return g_player_name;
}
// The online mod's server choice (runtime/smooit.h): ODYSSEY_SMOO_SERVER, else the setting; "" = none, so the mod asks
// with its own keyboard as it always did. Read when the keyboard appears (not once a start), so a server picked in the
// menu fills in the mod's own "Change Server IP / Port" keyboards in the same run. ASCII ("host:port"); an unusable
// value is ignored by the keyboard prefill.
const char *settings_smoo_server(void) {
    const char *e = getenv("ODYSSEY_SMOO_SERVER");
    return e && *e ? e : g_settings.smoo_server;
}
static const char *const warmups[WARMUP_COUNT] = {"auto", "normal", "long"};

void settings_warmup_budget(unsigned *ms, unsigned *mb) {
    int ram_mb = SDL_GetSystemRAM();
    // (Until 2026-11-17 Auto was Long with 32 GB or more. Each pipeline prepared ahead keeps ~1 MB of NVIDIA driver memory: Long's 7,650 cost
    // ~6 GB more in RAM than Normal's ~1,700 - on a 16 GB PC that meant swapping, #75 / #61; 2026-11-16)
    // (Auto since 2026-11-17: 1 GB on every PC - the first-scene pipelines and the most recent ones. 120 FPS routes through
    // six kingdoms, this PC: Long 8,925 pipelines and 14.7 GB in RAM at the start, Normal 1,883 and 11.3 GB, 1 GB 304
    // and 10.8 GB - FPS, hitches in play and at arrivals the same; none at all: more hitches. #94: Long took 32 GB PCs
    // to 10 GB in RAM at the start.)
    if (g_settings.warmup == WARMUP_AUTO) {
        *ms = 15000;
        *mb = 1024;
        return;
    }
    int w = g_settings.warmup;
    (void)ram_mb;
    if (w == WARMUP_LONG) {  // (what the 120 FPS launcher used: 30 s, up to 12 GB - at most half of this PC's memory)
        *ms = 30000;
        *mb = ram_mb > 0 && ram_mb / 2 < 12288 ? (unsigned)(ram_mb / 2) : 12288;
    } else {
        *ms = 15000;
        *mb = 3072;
    }
}

static const char *const dlss_modes[DLSS_MODE_COUNT] = {"off", "dlaa", "quality", "balanced", "performance"};
static const char *const dlss_presets[DLSS_PRESET_COUNT] = {"default", "k", "l", "m"};
static const char *const temporal_backends[TEMPORAL_BACKEND_COUNT] = {"dlss", "fsr3", "fsr4", "xess", "fsr2"};
static const char *const fsr3_modes[DLSS_MODE_COUNT] = {"off", "native", "quality", "balanced", "performance"};
static const char *const window_modes[WINDOW_MODE_COUNT] = {"windowed", "borderless", "exclusive"};
static const char *const display_modes[DISPLAY_MODE_COUNT] = {"auto", "1080p", "1440p", "2160p"};

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

static int named_option(const char *value, const char *const *options, int count) {
    for (int i = 0; i < count; i++) if (!strcmp(value, options[i])) return i;
    return 0;
}

static int g_aniso_start = -1;
int settings_aniso_at_start(void) {
    if (g_aniso_start < 0) {
        const char *e = getenv("ODYSSEY_ANISO");  // (tests: ODYSSEY_ANISO=0 / 2 / 4 / 8 / 16)
        g_aniso_start = e ? atoi(e) : g_settings.aniso;
        if (g_aniso_start != 2 && g_aniso_start != 4 && g_aniso_start != 8 && g_aniso_start != 16) g_aniso_start = 0;
    }
    return g_aniso_start;
}

static bool g_boot_captured;
static Settings g_boot_settings;

void settings_reset_latched(void) {
    g_aniso_start = -1;
    g_game_dynres_latched = -1;
    g_online_latched = -1;
    g_handheld_latched = -1;
    g_player_name_read = false;
    g_boot_captured = false;
}

void settings_capture_boot_state(void) {
    if (g_boot_captured) return;
    g_boot_settings = g_settings;
    g_boot_captured = true;
}

int settings_texture_detail_at_start(void) {
    if (!g_boot_captured) return g_settings.texture_detail;
    return g_boot_settings.texture_detail;
}

int settings_record_thread_at_start(void) {
    if (!g_boot_captured) return g_settings.record_thread;
    return g_boot_settings.record_thread;
}

int settings_pending_restarts(char *summary, size_t cap) {
    if (summary && cap) summary[0] = 0;
    if (!g_boot_captured) return 0;
    int count = 0;
    size_t pos = 0;
    const Settings *b = &g_boot_settings;
    const Settings *c = &g_settings;
#define CHECK_PEND(cond, label) do { \
        if (cond) { \
            count++; \
            if (summary && cap && pos + 2 < cap) \
                pos += (size_t)snprintf(summary + pos, cap - pos, "%s%s", pos ? ", " : "", label); \
        } \
    } while (0)
    CHECK_PEND(strcmp(b->gpu, c->gpu) != 0, "Graphics card");
    CHECK_PEND(b->aniso != c->aniso, "Anisotropic filtering");
    CHECK_PEND(b->texture_detail != c->texture_detail, "Texture detail");
    CHECK_PEND(b->console_mode != c->console_mode, "Console mode");
    CHECK_PEND(b->game_dynres != c->game_dynres, "Dynamic resolution");
    CHECK_PEND(b->memory != c->memory, "Memory use");
    CHECK_PEND(b->low_gpu_memory != c->low_gpu_memory, "Low GPU memory mode");
    CHECK_PEND(b->extended_memory != c->extended_memory, "Extended memory");
    CHECK_PEND(b->record_thread != c->record_thread, "Multithreaded rendering");
    CHECK_PEND(b->low_latency != c->low_latency, "Low latency");
    CHECK_PEND((b->frame_gen == FG_DLSS) != (c->frame_gen == FG_DLSS), "DLSS frame generation");
    CHECK_PEND(b->audio_output != c->audio_output, "Audio output");
    CHECK_PEND(b->language != c->language, "Language");
    CHECK_PEND(b->menu_language != c->menu_language, "Menu language");
    CHECK_PEND(b->online != c->online, "Online multiplayer");
    CHECK_PEND(strcmp(b->player_name, c->player_name) != 0, "Player name");
    CHECK_PEND(b->amiibo != c->amiibo, "amiibo");
    CHECK_PEND(b->skip_intro != c->skip_intro, "Skip start-up screen");
    CHECK_PEND(b->switch2 != c->switch2, "Switch 2 controllers");
    CHECK_PEND(b->warmup != c->warmup, "Warm-up at start");
#undef CHECK_PEND
    return count;
}

// The game's own text languages: its RomFS carries these per region (regionUS/USen|USes|USfr, regionEU/EUen|EUes|...,
// regionJP/JPja, regionKR/KRkr, regionTW/TWch, regionCN/CNch), and the game picks one from the system language it
// reads back (runtime/services/am.c), exactly as it does on the console. Codes as the Switch reports them.
const char *const g_language_codes[N_LANGUAGES] = {"auto", "ja", "en-US", "es", "fr", "de", "it", "nl", "ru", "ko",
                                                   "zh-CN", "zh-TW", "pt-BR", "es-419"};
const char *const g_language_names[N_LANGUAGES] = {"Auto", "Japanese", "English", "Spanish", "French", "German",
                                                   "Italian", "Dutch", "Russian", "Korean", "Chinese (Simplified)",
                                                   "Chinese (Traditional)", "Portugu\xc3\xaas (Brasil)",
                                                   "Spanish (Latin America)"};

// LANG_AUTO: the host's own language (LANG=es_ES.UTF-8 -> es, es-MX -> es-419), en-US when it is none of the game's.
static const char *host_language(void) {
    char loc_buf[32] = "";
    const char *e = NULL;
#ifdef _WIN32
    WCHAR wloc[LOCALE_NAME_MAX_LENGTH];
    if (GetUserDefaultLocaleName(wloc, LOCALE_NAME_MAX_LENGTH) > 0) {
        size_t i = 0;
        for (; wloc[i] && i < sizeof loc_buf - 1; i++) loc_buf[i] = wloc[i] < 128 ? (char)wloc[i] : 0;
        loc_buf[i] = 0;
        e = loc_buf;
    }
#elif defined(__linux__)
    e = getenv("LC_ALL");
    if (!e || !*e) e = getenv("LC_MESSAGES");
    if (!e || !*e) e = getenv("LANG");
#endif
    if (!e || !*e || !strcmp(e, "C") || !strcmp(e, "POSIX")) return "en-US";
    char l[8] = {0}, r[8] = {0};
    size_t n = 0;
    for (const char *p = e; *p && *p != '.' && *p != '@' && *p != '_' && *p != '-' && n < sizeof l - 1; p++)
        l[n++] = (char)(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
    if (e[n] == '_' || e[n] == '-') {
        size_t m = 0;
        for (const char *p = e + n + 1; *p && *p != '.' && *p != '@' && *p != '_' && *p != '-' && m < sizeof r - 1; p++)
            r[m++] = (char)(*p >= 'a' && *p <= 'z' ? *p - 32 : *p);
    }
    if (!strcmp(l, "es")) return (!r[0] || !strcmp(r, "ES")) ? "es" : "es-419";
    if (!strcmp(l, "zh")) return (!strcmp(r, "TW") || !strcmp(r, "HK") || !strcmp(r, "MO") || !strcmp(r, "HANT")) ? "zh-TW" : "zh-CN";
    static const struct { const char *loc, *code; } map[] = {{"ja", "ja"}, {"ko", "ko"}, {"ru", "ru"}, {"nl", "nl"},
                                                             {"de", "de"}, {"it", "it"}, {"fr", "fr"}};
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
        if (!strcmp(l, map[i].loc)) return map[i].code;
    return "en-US";
}

const char *settings_language(void) {
    int i = g_settings.language;
    // A traducao substitui USen; o jogo nao possui um idioma pt-BR nativo.
    if (i == LANG_PT_BR) return "en-US";
    return i > LANG_AUTO && i < N_LANGUAGES ? g_language_codes[i] : host_language();
}

const char *settings_language_name(void) {
    if (g_settings.language == LANG_PT_BR) return g_language_names[LANG_PT_BR];
    const char *c = settings_language();
    for (int i = 0; i < N_LANGUAGES; i++)
        if (!strcmp(c, g_language_codes[i])) return g_language_names[i];
    return "English";
}

static char **g_mod_off;  // the switched-off mods' folders (relative to mods/)
static int g_nmod_off;

bool settings_mod_off(const char *id) {
    for (int i = 0; i < g_nmod_off; i++)
        if (!strcmp(g_mod_off[i], id)) return true;
    return false;
}

void settings_set_mod_off(const char *id, bool off) {
    for (int i = 0; i < g_nmod_off; i++) {
        if (strcmp(g_mod_off[i], id)) continue;
        if (!off) { free(g_mod_off[i]); g_mod_off[i] = g_mod_off[--g_nmod_off]; }
        return;
    }
    if (!off) return;
    g_mod_off = realloc(g_mod_off, sizeof *g_mod_off * (g_nmod_off + 1));
    g_mod_off[g_nmod_off++] = strdup(id);
}

static bool g_settings_loaded;  // (file scope: tests/settings_player_name_test.c starts over)
void settings_load(void) {
    if (g_settings_loaded) return;
    g_settings_loaded = true;
    // Steam Deck: fitted to its screen unless chosen otherwise (the settings file, read below, wins)
#ifdef __PROSPERO__
    settings_ps5();  // (PS5: its own first-start choices, the file wins as on the Deck)
#else
    if (plat_is_steam_deck()) settings_steam_deck();
#endif
    FILE *f = fopen(SETTINGS_FILE, "r");
    if (!f && !getenv("ODYSSEY_SETTINGS")) f = fopen("odyssey.ini", "r");  // (the settings of the earlier builds)
    if (!f && !getenv("ODYSSEY_SETTINGS")) f = fopen("larecomp.ini", "r");
    if (!f) {  // (a first start)
        settings_low_end(true);
        return;
    }
    char line[700];
    bool mouse_vertical_set = false;
    bool walk_key_saved = false;  // (the file has the walk modifier's key: the player has been through its binding)
    while (fgets(line, sizeof line, f)) {
        char key[64];
        char val[600];  // (a mod's folder can be long)
        if (sscanf(line, " %63[^= ] = %599[^\n]", key, val) < 2) continue;
        for (size_t n = strlen(val); n && (val[n - 1] == ' ' || val[n - 1] == '\r'); n--) val[n - 1] = 0;
        if (!strcmp(key, "fullscreen")) g_settings.window_mode = atoi(val) ? BORDERLESS : WINDOWED;
        else if (!strcmp(key, "window_mode")) g_settings.window_mode = named_option(val, window_modes, WINDOW_MODE_COUNT);
        else if (!strcmp(key, "display_resolution")) {
            g_settings.display_resolution = named_option(val, display_modes, DISPLAY_MODE_COUNT);
            if (!g_settings.display_w && settings_display_height(g_settings.display_resolution))  // (the old choices)
                g_settings.display_h = settings_display_height(g_settings.display_resolution),
                g_settings.display_w = g_settings.display_h * 16 / 9;
        }
        else if (!strcmp(key, "display_size")) {
            int w = 0, h = 0;
            if (sscanf(val, "%dx%d", &w, &h) == 2 && w >= 320 && h >= 200 && w <= 16384 && h <= 16384)
                g_settings.display_w = w, g_settings.display_h = h;
            else g_settings.display_w = g_settings.display_h = 0;
        }
        else if (!strcmp(key, "refresh_rate")) { int r = atoi(val); g_settings.refresh_rate = r >= 0 && r <= 1000 ? r : 0; }
        else if (!strcmp(key, "vsync")) {  // (before 2026-11-16: "on" was mailbox - now Fast - and "strict" FIFO - now On)
            static const char *const v[VSYNC_COUNT] = {"on", "off", "strict", "adaptive"};
            g_settings.vsync = VSYNC_OFF;
            for (int i = 0; i < VSYNC_COUNT; i++) if (!strcmp(val, v[i])) g_settings.vsync = i;
        }
        else if (!strcmp(key, "vsync_mode")) {
            static const char *const v[VSYNC_COUNT] = {"fast", "off", "on", "adaptive"};
            g_settings.vsync = VSYNC_OFF;
            for (int i = 0; i < VSYNC_COUNT; i++) if (!strcmp(val, v[i])) g_settings.vsync = i;
        }
        else if (!strcmp(key, "monitor")) { int m = atoi(val); g_settings.monitor = m >= 0 && m <= 64 ? m : 0; }
        else if (!strcmp(key, "mod_off")) settings_set_mod_off(val, true);
        else if (!strcmp(key, "volume")) g_settings.volume = (float)atof(val);
        else if (!strcmp(key, "reverb")) g_settings.reverb = atoi(val) != 0;
        else if (!strcmp(key, "audio_output"))
            g_settings.audio_output = !strcmp(val, "stereo") ? AUDIO_OUT_STEREO : !strcmp(val, "5.1") ? AUDIO_OUT_SURROUND : AUDIO_OUT_AUTO;
        else if (!strcmp(key, "movie_audio")) g_settings.movie_audio = atoi(val) != 0;
        else if (!strcmp(key, "show_fps")) g_settings.show_fps = atoi(val) != 0;
        else if (!strcmp(key, "adaptive_frame_rate")) g_settings.adaptive_fps = atoi(val) != 0;
        else if (!strcmp(key, "performance_overlay")) g_settings.performance_overlay = atoi(val) != 0;
        else if (!strcmp(key, "overlay_corner")) { int v = atoi(val); g_settings.overlay_corner = v >= 0 && v < OVERLAY_CORNER_COUNT ? v : 0; }
        else if (!strcmp(key, "overlay_size")) { int v = atoi(val); g_settings.overlay_size = v >= 0 && v <= 2 ? v : 1; }
        else if (!strcmp(key, "overlay_opacity")) { int v = atoi(val); g_settings.overlay_opacity = v < 0 ? 0 : v > 100 ? 100 : v; }
        else if (!strcmp(key, "overlay_gpu")) g_settings.overlay_gpu = atoi(val) != 0;
        else if (!strcmp(key, "overlay_cpu")) g_settings.overlay_cpu = atoi(val) != 0;
        else if (!strcmp(key, "overlay_ram")) g_settings.overlay_ram = atoi(val) != 0;
        else if (!strcmp(key, "overlay_graph")) g_settings.overlay_graph = atoi(val) != 0;
        else if (!strcmp(key, "overlay_hardware")) g_settings.overlay_hardware = atoi(val) != 0;
        else if (!strcmp(key, "overlay_render")) g_settings.overlay_render = atoi(val) != 0;
        else if (!strcmp(key, "overlay_position")) g_settings.overlay_position = atoi(val) != 0;
        else if (!strcmp(key, "vibration")) g_settings.rumble = atoi(val) != 0;
        else if (!strcmp(key, "vibration_strength")) { int v = atoi(val); g_settings.rumble_strength = v >= 25 && v <= 100 ? v : 100; }
        else if (!strcmp(key, "renhdrum")) g_settings.renhdrum = atoi(val) != 0;
        else if (!strcmp(key, "switch2")) { int v = atoi(val); g_settings.switch2 = v >= 0 && v <= 2 ? v : 0; }
        else if (!strcmp(key, "motion")) g_settings.motion = atoi(val) != 0;
        else if (!strcmp(key, "motion_invert_x")) g_settings.motion_invert_x = atoi(val) != 0;
        else if (!strcmp(key, "motion_invert_y")) g_settings.motion_invert_y = atoi(val) != 0;
        else if (!strcmp(key, "motion_gyro_bias")) {
            float b[3];
            if (sscanf(val, "%f %f %f", &b[0], &b[1], &b[2]) == 3 && fabsf(b[0]) < 0.1f && fabsf(b[1]) < 0.1f && fabsf(b[2]) < 0.1f)
                memcpy(g_settings.motion_gyro_bias, b, sizeof b);
        }
        else if (!strcmp(key, "motion_shake_pad")) { int v = atoi(val); g_settings.motion_shake_pad = v >= -1 && v < 64 ? v : -1; }
        else if (!strcmp(key, "shake_homing")) g_settings.shake_homing = atoi(val) != 0;
        else if (!strcmp(key, "dsu")) g_settings.dsu = atoi(val) != 0;
        else if (!strcmp(key, "dsu_host")) snprintf(g_settings.dsu_host, sizeof g_settings.dsu_host, "%s", *val ? val : "127.0.0.1");
        else if (!strcmp(key, "dsu_port")) { int v = atoi(val); g_settings.dsu_port = v > 0 && v < 65536 ? v : 26760; }
        else if (!strcmp(key, "dsu_slot")) { int v = atoi(val); g_settings.dsu_slot = v >= 0 && v < 4 ? v : 0; }
        else if (!strcmp(key, "motion_shake_key")) { int v = atoi(val); g_settings.motion_shake_key = v >= 0 && v < 1024 ? v : 0; }
        else if (!strcmp(key, "stick_deadzone")) {  // (before 0.4.11: one for both sticks. 0 and 10 were the defaults
            // written by older versions - 0 is what let the map pointer drift (#106) - so they become the new default)
            int v = atoi(val) < 0 ? 0 : atoi(val) > 50 ? 50 : atoi(val);
            if (v == 0 || v == 10) v = 5;
            g_settings.stick_deadzone_l = g_settings.stick_deadzone_r = v;
        }
        else if (!strcmp(key, "stick_deadzone_left")) g_settings.stick_deadzone_l = atoi(val) < 0 ? 0 : atoi(val) > 50 ? 50 : atoi(val);
        else if (!strcmp(key, "stick_deadzone_right")) g_settings.stick_deadzone_r = atoi(val) < 0 ? 0 : atoi(val) > 50 ? 50 : atoi(val);
        else if (!strcmp(key, "stick_range_left")) g_settings.stick_range_l = atoi(val) < 50 ? 50 : atoi(val) > 150 ? 150 : atoi(val);
        else if (!strcmp(key, "stick_range_right")) g_settings.stick_range_r = atoi(val) < 50 ? 50 : atoi(val) > 150 ? 150 : atoi(val);
        else if (!strcmp(key, "motion_gyro_sensitivity")) g_settings.motion_gyro_sens = atoi(val) < 25 ? 25 : atoi(val) > 400 ? 400 : atoi(val);
        else if (!strcmp(key, "down_pad")) { int v = atoi(val); g_settings.down_pad = v >= -1 && v < 64 ? v : -1; }
        else if (!strcmp(key, "down_key")) { int v = atoi(val); g_settings.down_key = v >= 0 && v < 1024 ? v : 0; }
        else if (!strcmp(key, "controller_style")) { int v = atoi(val); g_settings.controller_style = v >= 0 && v <= 2 ? v : 0; }
        else if (!strcmp(key, "up_pad")) { int v = atoi(val); g_settings.up_pad = v >= -1 && v < 64 ? v : -1; }
        else if (!strcmp(key, "up_key")) { int v = atoi(val); g_settings.up_key = v >= 0 && v < 1024 ? v : 0; }
        else if (!strcmp(key, "spin_pad")) { int v = atoi(val); g_settings.spin_pad = v >= -1 && v < 64 ? v : -1; }
        else if (!strcmp(key, "spin_key")) { int v = atoi(val); g_settings.spin_key = v >= 0 && v < 1024 ? v : 0; }
        else if (!strcmp(key, "shot_pad")) { int v = atoi(val); g_settings.shot_pad = v >= -1 && v < 64 ? v : -1; }
        else if (!strcmp(key, "shot_key")) { int v = atoi(val); g_settings.shot_key = v >= 0 && v < 1024 ? v : 0; }
        else if (!strcmp(key, "walk_pad")) { int v = atoi(val); g_settings.walk_pad = v >= -1 && v < 64 ? v : -1; }
        else if (!strcmp(key, "walk_key")) { int v = atoi(val); g_settings.walk_key = v >= 0 && v < 1024 ? v : 0; walk_key_saved = true; }
        else if (!strcmp(key, "walk_mode")) g_settings.walk_mode = atoi(val) != 0;
        else if (!strcmp(key, "walk_speed")) g_settings.walk_speed = atoi(val) < 15 ? 15 : atoi(val) > 90 ? 90 : atoi(val);
        else if (!strcmp(key, "amiibo")) g_settings.amiibo = atoi(val) < 0 ? 0 : atoi(val);
        else if (!strcmp(key, "mouse_smoothing")) g_settings.mouse_smoothing = atoi(val) < 0 ? 0 : atoi(val) > 90 ? 90 : atoi(val);
        else if (!strcmp(key, "motion_shake_threshold")) g_settings.motion_shake_threshold = atoi(val) < 0 ? 0 : atoi(val) > 20 ? 20 : atoi(val);
        else if (!strcmp(key, "resolution")) {
            int n = atoi(val);
            g_settings.res_mode = !strcmp(val, "dynamic") ? RES_DYNAMIC : !strcmp(val, "75%") ? RES_Q75 :
                                  !strcmp(val, "50%") ? RES_Q50 : !strcmp(val, "25%") ? RES_Q25 : !strcmp(val, "1440p") ? RES_1440 : !strcmp(val, "100%") ? RES_DISPLAY :
                                  (n >= 1 && n <= 4) ? n : n > 4 ? 4 : RES_MATCH;
        }
        else if (!strcmp(key, "upscaler")) g_settings.upscaler = !strcmp(val, "bilinear") ? UPSCALE_BILINEAR : UPSCALE_SHARP;  // (metalfx / fsr1: this OS's)
        else if (!strcmp(key, "antialias")) g_settings.antialias = !strcmp(val, "off") ? AA_OFF : !strcmp(val, "fxaa") ? AA_FXAA : AA_SMAA;
        else if (!strcmp(key, "dlss_mode")) g_settings.dlss_mode = named_option(val, dlss_modes, DLSS_MODE_COUNT);
        else if (!strcmp(key, "dlss_preset")) g_settings.dlss_preset = named_option(val, dlss_presets, DLSS_PRESET_COUNT);
        else if (!strcmp(key, "temporal_backend")) g_settings.temporal_backend = named_option(val, temporal_backends, TEMPORAL_BACKEND_COUNT);
        else if (!strcmp(key, "upscale_method")) g_settings.temporal_off = !strcmp(val, "off");
        else if (!strcmp(key, "frame_generation")) g_settings.frame_gen = atoi(val) ? FG_FSR : FG_OFF;  // (0.2.12 dev)
        else if (!strcmp(key, "frame_gen")) g_settings.frame_gen = !strcmp(val, "fsr") ? FG_FSR : !strcmp(val, "dlss") ? FG_DLSS : FG_OFF;
        else if (!strcmp(key, "hud_position")) g_settings.hud_edges = strcmp(val, "centered") != 0;
        else if (!strcmp(key, "snapshot_ui")) g_settings.snapshot_clean = !strcmp(val, "hidden");
        else if (!strcmp(key, "narrow_view")) g_settings.narrow_full = !strcmp(val, "full");
        else if (!strcmp(key, "low_latency")) { int v = atoi(val); g_settings.low_latency = v >= 0 && v <= 2 ? v : 0; }
        else if (!strcmp(key, "fsr3_mode")) g_settings.fsr3_mode = named_option(val, fsr3_modes, DLSS_MODE_COUNT);
        else if (!strcmp(key, "fsr4_mode")) g_settings.fsr4_mode = named_option(val, fsr3_modes, DLSS_MODE_COUNT);
        else if (!strcmp(key, "xess_mode")) g_settings.xess_mode = named_option(val, fsr3_modes, DLSS_MODE_COUNT);
        else if (!strcmp(key, "fsr4_cas")) g_settings.fsr4_cas = atoi(val) != 0;
        else if (!strcmp(key, "xess_cas")) g_settings.xess_cas = atoi(val) != 0;
        else if (!strcmp(key, "fsr4_sharpness") || !strcmp(key, "fsr4_cas_sharpness") ||
                 !strcmp(key, "xess_sharpness") || !strcmp(key, "xess_cas_sharpness")) {
            int n = atoi(val); n = n < 0 ? 0 : n > 100 ? 100 : n;
            if (!strcmp(key, "fsr4_sharpness")) g_settings.fsr4_sharpness = n;
            else if (!strcmp(key, "fsr4_cas_sharpness")) g_settings.fsr4_cas_sharpness = n;
            else if (!strcmp(key, "xess_sharpness")) g_settings.xess_sharpness = n;
            else g_settings.xess_cas_sharpness = n;
        }
        else if (!strcmp(key, "fsr3_cas")) g_settings.fsr3_cas = atoi(val) != 0;
        else if (!strcmp(key, "fsr3_sharpness") || !strcmp(key, "fsr3_cas_sharpness")) {
            int n = atoi(val); n = n < 0 ? 0 : n > 100 ? 100 : n;
            if (!strcmp(key, "fsr3_sharpness")) g_settings.fsr3_sharpness = n;
            else g_settings.fsr3_cas_sharpness = n;
        }
        else if (!strcmp(key, "dlss_cas")) g_settings.dlss_cas = atoi(val) != 0;
        else if (!strcmp(key, "dlss_sharpness")) {
            int n = atoi(val);
            g_settings.dlss_sharpness = n < 0 ? 0 : n > 100 ? 100 : n;
        }
        else if (!strcmp(key, "fsr1_sharpness")) {
            int n = atoi(val);
            g_settings.fsr1_sharpness = n < 0 ? 0 : n > 100 ? 100 : n;
        }
        else if (!strcmp(key, "dlss_rcas_sharpness")) {
            int n = atoi(val);
            g_settings.dlss_rcas_sharpness = n < 0 ? 0 : n > 100 ? 100 : n;
        }
        else if (!strcmp(key, "deband")) g_settings.deband = atoi(val) != 0;
        else if (!strcmp(key, "motion_blur")) g_settings.motion_blur = atoi(val) != 0;
        else if (!strcmp(key, "fov")) g_settings.fov = atoi(val) < 70 ? 70 : atoi(val) > 150 ? 150 : atoi(val);
        else if (!strcmp(key, "shadow_soft")) g_settings.shadow_soft = atoi(val) != 0;
        else if (!strcmp(key, "shadow_distance")) g_settings.shadow_distance = atoi(val) < 0 ? 0 : atoi(val) > 2 ? 2 : atoi(val);
        else if (!strcmp(key, "snapshot_full_rate")) g_settings.snapshot_full_rate = atoi(val) != 0;
        else if (!strcmp(key, "mouse_no_recenter")) g_settings.mouse_no_recenter = atoi(val) != 0;
        else if (!strcmp(key, "first_person_mario")) g_settings.first_person_mario = atoi(val) != 0;
        else if (!strcmp(key, "hud_quality")) g_settings.hud_quality = !strcmp(val, "high") || atoi(val) > 0;
        else if (!strcmp(key, "hud_sharpen")) {}  // (0.4.4 - 0.5.4: the sharpening HUD quality replaced; not carried over)
        else if (!strcmp(key, "aspect")) {
            g_settings.aspect = ASPECT_16_9;
            for (int i = 0; i < ASPECT_COUNT; i++) if (!strcmp(val, ASPECT_NAMES[i])) g_settings.aspect = i;
        }
        else if (!strcmp(key, "console_mode")) g_settings.console_mode = !strcmp(val, "handheld") ? CONSOLE_HANDHELD : CONSOLE_DOCKED;
        else if (!strcmp(key, "game_dynres")) g_settings.game_dynres = atoi(val) != 0;
        else if (!strcmp(key, "frame_interp")) {}  // (120 FPS interpolation: removed 2026-11-16 - it crashed; an old "1" is ignored)
        else if (!strcmp(key, "aniso")) {
            int n = atoi(val);
            g_settings.aniso = n == 2 || n == 4 || n == 8 || n == 16 ? n : ANISO_GAME;  // ("game")
        }
        else if (!strcmp(key, "shader_preload")) g_settings.shader_preload = atoi(val) != 0;
        else if (!strcmp(key, "shader_known_only")) g_settings.shader_known_only = atoi(val) != 0;
        else if (!strcmp(key, "shadow_quality")) {
            int v = !strcmp(val, "low") ? 3 : atoi(val);
            g_settings.shadow_quality = v < 0 ? 0 : v > 3 ? 3 : v;
        }
        else if (!strcmp(key, "bloom_quality"))  // (switch / high / off)
            g_settings.bloom_quality = !strcmp(val, "off") ? 2 : !strcmp(val, "high") || atoi(val) == 1 ? 1 : 0;
        else if (!strcmp(key, "ambient_occlusion"))  // (off / medium / high; 0.7.0's "on" was today's High)
            g_settings.ambient_occlusion = !strcmp(val, "medium") ? 1 : !strcmp(val, "high") || !strcmp(val, "on") ? 2 : 0;
        else if (!strcmp(key, "draw_distance")) g_settings.draw_distance = atoi(val) < 0 ? 0 : atoi(val) > 2 ? 2 : atoi(val);
        // (on / off; "auto" and the older 0 / 1 were the earlier defaults - now on, as the default is)
        else if (!strcmp(key, "early_fences")) g_settings.early_fences = strcmp(val, "off") != 0;
        else if (!strcmp(key, "record_thread")) g_settings.record_thread = !strcmp(val, "on") ? 1 : !strcmp(val, "off") ? 0 : -1;
        else if (!strcmp(key, "texture_detail")) g_settings.texture_detail = atoi(val) < 0 ? 0 : atoi(val) > 2 ? 2 : atoi(val);
        else if (!strcmp(key, "low_gpu_memory")) g_settings.low_gpu_memory = atoi(val) != 0;
        else if (!strcmp(key, "extended_memory")) g_settings.extended_memory = atoi(val) != 0;
        else if (!strcmp(key, "gpu")) snprintf(g_settings.gpu, sizeof g_settings.gpu, "%s", strcmp(val, "auto") ? val : "");
        // (the nickname as typed: spaces inside it stay, only the line's ending was trimmed. 32 bytes at most - a
        // character cut there is dropped where it is used, settings_player_name)
        else if (!strcmp(key, "player_name")) snprintf(g_settings.player_name, sizeof g_settings.player_name, "%s", val);
        // (the online mod's server, "host:port"; empty = no choice. ASCII, so a plain snprintf is enough)
        else if (!strcmp(key, "smoo_server")) snprintf(g_settings.smoo_server, sizeof g_settings.smoo_server, "%s", val);
        else if (!strcmp(key, "hdr")) g_settings.hdr = atoi(val) != 0;
        else if (!strcmp(key, "hdr_peak")) g_settings.hdr_peak = clampi(atoi(val), 400, 10000);
        else if (!strcmp(key, "hdr_game_white")) g_settings.hdr_game_white = clampi(atoi(val), 80, 500);
        else if (!strcmp(key, "hdr_ui_white")) g_settings.hdr_ui_white = clampi(atoi(val), 80, 500);
        else if (!strcmp(key, "hdr_eotf22")) g_settings.hdr_eotf22 = atoi(val) != 0;
        else if (!strcmp(key, "hdr_tonemap")) g_settings.hdr_tonemap = !strcmp(val, "vanilla") ? 0 : 1;
        else if (!strcmp(key, "grade_exposure")) g_settings.grade_exposure = clampi(atoi(val), 0, 200);
        else if (!strcmp(key, "grade_highlights")) g_settings.grade_highlights = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_shadows")) g_settings.grade_shadows = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_contrast")) g_settings.grade_contrast = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_saturation")) g_settings.grade_saturation = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_highlight_saturation")) g_settings.grade_highlight_sat = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_blowout")) g_settings.grade_blowout = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_flare")) g_settings.grade_flare = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "grade_bloom")) g_settings.grade_bloom = clampi(atoi(val), 0, 100);
        else if (!strcmp(key, "memory"))
            g_settings.memory = !strcmp(val, "normal") ? MEMORY_NORMAL : !strcmp(val, "low") ? MEMORY_LOW : MEMORY_AUTO;
        else if (!strcmp(key, "shader_wait")) g_settings.shader_wait = atoi(val) != 0;
        else if (!strcmp(key, "fast_arrival")) g_settings.fast_arrival = atoi(val) != 0;
        else if (!strcmp(key, "arrival_mip_views")) g_settings.arrival_mip_views = atoi(val) != 0;
        else if (!strcmp(key, "arrival_barriers")) g_settings.arrival_barriers = atoi(val) != 0;
        else if (!strcmp(key, "arrival_precreate")) g_settings.arrival_precreate = atoi(val) != 0;
        else if (!strcmp(key, "arrival_submit")) g_settings.arrival_submit = atoi(val) != 0;
        else if (!strcmp(key, "frame_rate")) {  // (frames per second; another number: the nearest offered)
            int want = atoi(val), best = FPS_60;
            if (!strcmp(val, "display")) want = -1, best = FPS_AUTO;
            for (int i = 0; i < FPS_AUTO && want >= 0; i++)
                if (abs(settings_fps_hz(i) - want) < abs(settings_fps_hz(best) - want)) best = i;
            g_settings.frame_rate = best;
        }
        else if (!strcmp(key, "skip_intro")) g_settings.skip_intro = atoi(val) != 0;
        else if (!strcmp(key, "warmup")) g_settings.warmup = named_option(val, warmups, WARMUP_COUNT);
        else if (!strcmp(key, "mute_unfocused")) g_settings.mute_unfocused = atoi(val) != 0;
        else if (!strcmp(key, "discord_presence")) g_settings.discord_presence = atoi(val) != 0;
        else if (!strcmp(key, "online")) g_settings.online = atoi(val) != 0;
        else if (!strcmp(key, "check_updates")) g_settings.check_updates = atoi(val) != 0;
        else if (!strcmp(key, "config_at_start")) g_settings.config_at_start = atoi(val) != 0;
        else if (!strcmp(key, "reduce_motion")) g_settings.reduce_motion = atoi(val) != 0;
        else if (!strcmp(key, "menu_dark")) g_settings.menu_dark = atoi(val) != 0;
        else if (!strcmp(key, "menu_guide_button")) g_settings.menu_guide_button = atoi(val) != 0;
        else if (!strcmp(key, "mouse_camera")) g_settings.mouse_camera = atoi(val) != 0;
        else if (!strcmp(key, "mouse_menus")) g_settings.mouse_menus = atoi(val) != 0;
        else if (!strcmp(key, "mouse_sensitivity")) {
            g_settings.mouse_sensitivity = atoi(val) < 25 ? 25 : atoi(val) > 400 ? 400 : atoi(val);
            if (!mouse_vertical_set) g_settings.mouse_sensitivity_y = g_settings.mouse_sensitivity;
        }
        else if (!strcmp(key, "mouse_sensitivity_y")) {
            g_settings.mouse_sensitivity_y = atoi(val) < 25 ? 25 : atoi(val) > 400 ? 400 : atoi(val);
            mouse_vertical_set = true;
        }
        else if (!strcmp(key, "mouse_invert_x")) g_settings.mouse_invert_x = atoi(val) != 0;
        else if (!strcmp(key, "mouse_invert_y")) g_settings.mouse_invert_y = atoi(val) != 0;
        else if (!strcmp(key, "snapshot_camera"))
            g_settings.snapshot_camera = atoi(val) < 10 ? 10 : atoi(val) > 200 ? 200 : atoi(val);
        else if (!strcmp(key, "stick_camera_x"))
            g_settings.stick_camera_x = atoi(val) < 25 ? 25 : atoi(val) > 400 ? 400 : atoi(val);
        else if (!strcmp(key, "stick_camera_y"))
            g_settings.stick_camera_y = atoi(val) < 25 ? 25 : atoi(val) > 400 ? 400 : atoi(val);
        else if (!strcmp(key, "sherm_aim_x"))
            g_settings.sherm_aim_x = atoi(val) < 25 ? 25 : atoi(val) > 400 ? 400 : atoi(val);
        else if (!strcmp(key, "sherm_aim_y"))
            g_settings.sherm_aim_y = atoi(val) < 25 ? 25 : atoi(val) > 400 ? 400 : atoi(val);
        else if (!strcmp(key, "stick_camera_invert_x")) g_settings.stick_camera_invert_x = atoi(val) != 0;
        else if (!strcmp(key, "stick_camera_invert_y")) g_settings.stick_camera_invert_y = atoi(val) != 0;
        else if (!strcmp(key, "button_prompts"))
            g_settings.prompts = !strcmp(val, "controller") ? PROMPTS_CONTROLLER : !strcmp(val, "keyboard") ? PROMPTS_KEYBOARD :
                                 !strcmp(val, "switch") ? PROMPTS_SWITCH : !strcmp(val, "xbox") ? PROMPTS_XBOX :
                                 !strcmp(val, "playstation") ? PROMPTS_PLAYSTATION : PROMPTS_AUTO;
        else if (!strcmp(key, "language")) {  // ("auto" or one of the game's codes; anything else: auto)
            g_settings.language = LANG_AUTO;
            for (int i = 1; i < N_LANGUAGES; i++)
                if (!strcmp(val, g_language_codes[i])) g_settings.language = i;
        }
        else if (!strcmp(key, "menu_language"))
        {
            g_settings.menu_language = MENU_LANG_AUTO;
            const char *code = !strcmp(val, "en") ? "en-US" : val;  // (the earlier values: "en", "ko")
            for (int i = 1; i < N_LANGUAGES; i++)
                if (!strcmp(code, g_language_codes[i])) g_settings.menu_language = i;
        }
        else bind_settings_load(key, val);  // bind_pad_* / bind_key_*: runtime/hle/bindings.c (others: ignored)
    }
    fclose(f);
    // A settings file from before the walk modifier: its default key (Left Shift) must not take the key from a game
    // input the player bound to it - an extra action's key no longer presses its game button (bind_action_owns_key).
    if (!walk_key_saved)
        for (int i = 0; i < BIND_KEY_COUNT; i++)
            if (g_bind_key[i] == g_settings.walk_key) g_settings.walk_key = 0;
    if (g_settings.volume < 0) g_settings.volume = 0;
    if (g_settings.volume > 2) g_settings.volume = 2;
    settings_aniso_at_start();  // (latched now: the menu's changes apply at the next start)
    LOG("[settings] loaded %s (show at start %d)\n", SETTINGS_FILE, g_settings.config_at_start);
}

void settings_save(void) {
    FILE *f = fopen(SETTINGS_FILE, "w");
    if (!f) { LOG("[settings] cannot write %s\n", SETTINGS_FILE); return; }
    fprintf(f, "# Super Odyssey PC Recomp settings (edited from the in-game menu: F1, F8, the game's Options > PC Settings, or the controller's Home button)\n");
    fprintf(f, "window_mode = %s\n", window_modes[g_settings.window_mode]);
    fprintf(f, "display_resolution = %s\n", display_modes[g_settings.display_resolution]);
    if (g_settings.display_w) fprintf(f, "display_size = %dx%d\n", g_settings.display_w, g_settings.display_h);
    else fprintf(f, "display_size = auto\n");
    fprintf(f, "refresh_rate = %d\n", g_settings.refresh_rate);
    {
        static const char *const v[VSYNC_COUNT] = {"fast", "off", "on", "adaptive"};
        fprintf(f, "vsync_mode = %s\n", v[g_settings.vsync >= 0 && g_settings.vsync < VSYNC_COUNT ? g_settings.vsync : VSYNC_OFF]);
    }
    fprintf(f, "monitor = %d\n", g_settings.monitor);
    fprintf(f, "volume = %.2f\n", g_settings.volume);
    fprintf(f, "reverb = %d\n", g_settings.reverb);
    fprintf(f, "audio_output = %s\n", g_settings.audio_output == AUDIO_OUT_STEREO ? "stereo" :
                                      g_settings.audio_output == AUDIO_OUT_SURROUND ? "5.1" : "auto");
    fprintf(f, "movie_audio = %d\n", g_settings.movie_audio);
    fprintf(f, "show_fps = %d\n", g_settings.show_fps);
    fprintf(f, "adaptive_frame_rate = %d\n", g_settings.adaptive_fps);
    fprintf(f, "performance_overlay = %d\n", g_settings.performance_overlay);
    fprintf(f, "overlay_corner = %d\noverlay_size = %d\noverlay_opacity = %d\n", g_settings.overlay_corner,
            g_settings.overlay_size, g_settings.overlay_opacity);
    fprintf(f, "overlay_gpu = %d\noverlay_cpu = %d\noverlay_ram = %d\noverlay_graph = %d\n", g_settings.overlay_gpu,
            g_settings.overlay_cpu, g_settings.overlay_ram, g_settings.overlay_graph);
    fprintf(f, "overlay_hardware = %d\noverlay_render = %d\noverlay_position = %d\n", g_settings.overlay_hardware,
            g_settings.overlay_render, g_settings.overlay_position);
    fprintf(f, "vibration = %d\n", g_settings.rumble);
    fprintf(f, "vibration_strength = %d\n", g_settings.rumble_strength);
    fprintf(f, "renhdrum = %d\n", g_settings.renhdrum);
    fprintf(f, "switch2 = %d\n", g_settings.switch2);
    fprintf(f, "motion = %d\n", g_settings.motion);
    fprintf(f, "motion_invert_x = %d\n", g_settings.motion_invert_x);
    fprintf(f, "motion_invert_y = %d\n", g_settings.motion_invert_y);
    fprintf(f, "motion_gyro_bias = %.5f %.5f %.5f\n", g_settings.motion_gyro_bias[0], g_settings.motion_gyro_bias[1],
            g_settings.motion_gyro_bias[2]);
    fprintf(f, "motion_shake_pad = %d\n", g_settings.motion_shake_pad);
    fprintf(f, "motion_shake_key = %d\n", g_settings.motion_shake_key);
    fprintf(f, "shake_homing = %d\n", g_settings.shake_homing);
    fprintf(f, "dsu = %d\ndsu_host = %s\ndsu_port = %d\ndsu_slot = %d\n", g_settings.dsu, g_settings.dsu_host, g_settings.dsu_port,
            g_settings.dsu_slot);
    fprintf(f, "spin_pad = %d\nspin_key = %d\nshot_pad = %d\nshot_key = %d\n", g_settings.spin_pad, g_settings.spin_key,
            g_settings.shot_pad, g_settings.shot_key);
    fprintf(f, "up_pad = %d\nup_key = %d\n", g_settings.up_pad, g_settings.up_key);
    fprintf(f, "down_pad = %d\ndown_key = %d\ncontroller_style = %d\n", g_settings.down_pad, g_settings.down_key,
            g_settings.controller_style);
    fprintf(f, "walk_pad = %d\nwalk_key = %d\nwalk_mode = %d\nwalk_speed = %d\n", g_settings.walk_pad, g_settings.walk_key,
            g_settings.walk_mode, g_settings.walk_speed);
    fprintf(f, "mouse_smoothing = %d\n", g_settings.mouse_smoothing);
    fprintf(f, "amiibo = %d\n", g_settings.amiibo);
    fprintf(f, "mouse_no_recenter = %d\n", g_settings.mouse_no_recenter);
    fprintf(f, "motion_blur = %d\n", g_settings.motion_blur);
    fprintf(f, "snapshot_full_rate = %d\n", g_settings.snapshot_full_rate);
    fprintf(f, "fov = %d\n", g_settings.fov);
    fprintf(f, "shadow_soft = %d\n", g_settings.shadow_soft);
    fprintf(f, "shadow_distance = %d\n", g_settings.shadow_distance);
    fprintf(f, "first_person_mario = %d\n", g_settings.first_person_mario);
    fprintf(f, "stick_deadzone_left = %d\n", g_settings.stick_deadzone_l);
    fprintf(f, "stick_deadzone_right = %d\n", g_settings.stick_deadzone_r);
    fprintf(f, "stick_range_left = %d\n", g_settings.stick_range_l);
    fprintf(f, "stick_range_right = %d\n", g_settings.stick_range_r);
    fprintf(f, "motion_gyro_sensitivity = %d\n", g_settings.motion_gyro_sens);
    fprintf(f, "motion_shake_threshold = %d\n", g_settings.motion_shake_threshold);
    fprintf(f, "upscaler = %s\n", g_settings.upscaler == UPSCALE_METALFX ? "metalfx" : g_settings.upscaler == UPSCALE_FSR1 ? "fsr1" : "bilinear");
    fprintf(f, "antialias = %s\n", g_settings.antialias == AA_SMAA ? "smaa" : g_settings.antialias == AA_FXAA ? "fxaa" : "off");
    fprintf(f, "dlss_mode = %s\n", dlss_modes[g_settings.dlss_mode]);
    fprintf(f, "dlss_preset = %s\n", dlss_presets[g_settings.dlss_preset]);
    fprintf(f, "upscale_method = %s\n", g_settings.temporal_off ? "off" : temporal_backends[g_settings.temporal_backend]);
    fprintf(f, "frame_gen = %s\n", g_settings.frame_gen == FG_FSR ? "fsr" : g_settings.frame_gen == FG_DLSS ? "dlss" : "off");
    fprintf(f, "low_latency = %d\n", g_settings.low_latency);
    fprintf(f, "hud_position = %s\n", g_settings.hud_edges ? "edges" : "centered");
    fprintf(f, "snapshot_ui = %s\n", g_settings.snapshot_clean ? "hidden" : "shown");
    fprintf(f, "narrow_view = %s\n", g_settings.narrow_full ? "full" : "cropped");
    fprintf(f, "temporal_backend = %s\n", temporal_backends[g_settings.temporal_backend]);
    fprintf(f, "fsr3_mode = %s\n", fsr3_modes[g_settings.fsr3_mode]);
    fprintf(f, "fsr3_sharpness = %d\n", g_settings.fsr3_sharpness);
    fprintf(f, "fsr3_cas = %d\n", g_settings.fsr3_cas);
    fprintf(f, "fsr3_cas_sharpness = %d\n", g_settings.fsr3_cas_sharpness);
    fprintf(f, "fsr4_mode = %s\nfsr4_sharpness = %d\nfsr4_cas = %d\nfsr4_cas_sharpness = %d\n",
        fsr3_modes[g_settings.fsr4_mode], g_settings.fsr4_sharpness, g_settings.fsr4_cas, g_settings.fsr4_cas_sharpness);
    fprintf(f, "xess_mode = %s\nxess_sharpness = %d\nxess_cas = %d\nxess_cas_sharpness = %d\n",
        fsr3_modes[g_settings.xess_mode], g_settings.xess_sharpness, g_settings.xess_cas, g_settings.xess_cas_sharpness);
    fprintf(f, "dlss_cas = %d\n", g_settings.dlss_cas);
    fprintf(f, "dlss_sharpness = %d\n", g_settings.dlss_sharpness);
    fprintf(f, "dlss_rcas_sharpness = %d\n", g_settings.dlss_rcas_sharpness);
    fprintf(f, "fsr1_sharpness = %d\n", g_settings.fsr1_sharpness);
    fprintf(f, "deband = %d\n", g_settings.deband);
    fprintf(f, "hud_quality = %s\n", g_settings.hud_quality ? "high" : "switch");
    fprintf(f, "aspect = %s\n", ASPECT_NAMES[g_settings.aspect >= 0 && g_settings.aspect < ASPECT_COUNT ? g_settings.aspect : 0]);
    fprintf(f, "console_mode = %s\n", g_settings.console_mode == CONSOLE_HANDHELD ? "handheld" : "docked");
    fprintf(f, "game_dynres = %d\n", g_settings.game_dynres);
    if (g_settings.aniso) fprintf(f, "aniso = %d\n", g_settings.aniso);
    else fprintf(f, "aniso = game\n");
    if (g_settings.frame_rate == FPS_AUTO) fprintf(f, "frame_rate = display\n");
    else fprintf(f, "frame_rate = %d\n", settings_fps_hz(g_settings.frame_rate));
    fprintf(f, "shader_preload = %d\n", g_settings.shader_preload);
    fprintf(f, "shader_known_only = %d\n", g_settings.shader_known_only);
    fprintf(f, "shadow_quality = %d\n", g_settings.shadow_quality);
    fprintf(f, "bloom_quality = %s\n", g_settings.bloom_quality == 2 ? "off" : g_settings.bloom_quality ? "high" : "switch");
    fprintf(f, "ambient_occlusion = %s\n", g_settings.ambient_occlusion == 2 ? "high" : g_settings.ambient_occlusion ? "medium" : "off");
    fprintf(f, "draw_distance = %d\n", g_settings.draw_distance);
    fprintf(f, "texture_detail = %d\n", g_settings.texture_detail);
    fprintf(f, "early_fences = %s\n", g_settings.early_fences ? "on" : "off");
    fprintf(f, "record_thread = %s\n", g_settings.record_thread > 0 ? "on" : g_settings.record_thread == 0 ? "off" : "auto");
    fprintf(f, "memory = %s\n", g_settings.memory == MEMORY_NORMAL ? "normal" : g_settings.memory == MEMORY_LOW ? "low" : "auto");
    fprintf(f, "low_gpu_memory = %d\n", g_settings.low_gpu_memory);
    fprintf(f, "extended_memory = %d\n", g_settings.extended_memory);
    fprintf(f, "gpu = %s\n", g_settings.gpu[0] ? g_settings.gpu : "auto");
    fprintf(f, "player_name = %s\n", g_settings.player_name);
    fprintf(f, "smoo_server = %s\n", g_settings.smoo_server);
    fprintf(f, "hdr = %d\n", g_settings.hdr);
    fprintf(f, "hdr_peak = %d\n", g_settings.hdr_peak);
    fprintf(f, "hdr_game_white = %d\n", g_settings.hdr_game_white);
    fprintf(f, "hdr_ui_white = %d\n", g_settings.hdr_ui_white);
    fprintf(f, "hdr_eotf22 = %d\n", g_settings.hdr_eotf22);
    fprintf(f, "hdr_tonemap = %s\n", g_settings.hdr_tonemap ? "hdr" : "vanilla");
    fprintf(f, "grade_exposure = %d\n", g_settings.grade_exposure);
    fprintf(f, "grade_highlights = %d\n", g_settings.grade_highlights);
    fprintf(f, "grade_shadows = %d\n", g_settings.grade_shadows);
    fprintf(f, "grade_contrast = %d\n", g_settings.grade_contrast);
    fprintf(f, "grade_saturation = %d\n", g_settings.grade_saturation);
    fprintf(f, "grade_highlight_saturation = %d\n", g_settings.grade_highlight_sat);
    fprintf(f, "grade_blowout = %d\n", g_settings.grade_blowout);
    fprintf(f, "grade_flare = %d\n", g_settings.grade_flare);
    fprintf(f, "grade_bloom = %d\n", g_settings.grade_bloom);
    fprintf(f, "shader_wait = %d\n", g_settings.shader_wait);
    fprintf(f, "fast_arrival = %d\n", g_settings.fast_arrival);
    fprintf(f, "arrival_mip_views = %d\n", g_settings.arrival_mip_views);
    fprintf(f, "arrival_barriers = %d\n", g_settings.arrival_barriers);
    fprintf(f, "arrival_precreate = %d\n", g_settings.arrival_precreate);
    fprintf(f, "arrival_submit = %d\n", g_settings.arrival_submit);
    fprintf(f, "skip_intro = %d\n", g_settings.skip_intro);
    fprintf(f, "warmup = %s\n", warmups[g_settings.warmup >= 0 && g_settings.warmup < WARMUP_COUNT ? g_settings.warmup : 0]);
    fprintf(f, "mute_unfocused = %d\n", g_settings.mute_unfocused);
    fprintf(f, "discord_presence = %d\n", g_settings.discord_presence);
    fprintf(f, "online = %d\n", g_settings.online);
    fprintf(f, "check_updates = %d\n", g_settings.check_updates);
    fprintf(f, "config_at_start = %d\n", g_settings.config_at_start);
    fprintf(f, "reduce_motion = %d\n", g_settings.reduce_motion);
    fprintf(f, "menu_dark = %d\n", g_settings.menu_dark);
    fprintf(f, "menu_guide_button = %d\n", g_settings.menu_guide_button);
    fprintf(f, "mouse_camera = %d\n", g_settings.mouse_camera);
    fprintf(f, "mouse_menus = %d\n", g_settings.mouse_menus);
    fprintf(f, "mouse_sensitivity = %d\n", g_settings.mouse_sensitivity);
    fprintf(f, "mouse_sensitivity_y = %d\n", g_settings.mouse_sensitivity_y);
    fprintf(f, "mouse_invert_x = %d\n", g_settings.mouse_invert_x);
    fprintf(f, "mouse_invert_y = %d\n", g_settings.mouse_invert_y);
    fprintf(f, "snapshot_camera = %d\n", g_settings.snapshot_camera);
    fprintf(f, "stick_camera_x = %d\n", g_settings.stick_camera_x);
    fprintf(f, "stick_camera_y = %d\n", g_settings.stick_camera_y);
    fprintf(f, "stick_camera_invert_x = %d\n", g_settings.stick_camera_invert_x);
    fprintf(f, "sherm_aim_x = %d\n", g_settings.sherm_aim_x);
    fprintf(f, "sherm_aim_y = %d\n", g_settings.sherm_aim_y);
    fprintf(f, "stick_camera_invert_y = %d\n", g_settings.stick_camera_invert_y);
    fprintf(f, "button_prompts = %s\n", g_settings.prompts == PROMPTS_CONTROLLER ? "controller" :
                                        g_settings.prompts == PROMPTS_KEYBOARD ? "keyboard" :
                                        g_settings.prompts == PROMPTS_SWITCH ? "switch" :
                                        g_settings.prompts == PROMPTS_XBOX ? "xbox" :
                                        g_settings.prompts == PROMPTS_PLAYSTATION ? "playstation" : "auto");
    if (g_settings.res_mode == RES_DYNAMIC) fprintf(f, "resolution = dynamic\n");
    else if (g_settings.res_mode == RES_Q75) fprintf(f, "resolution = 75%%\n");
    else if (g_settings.res_mode == RES_Q25) fprintf(f, "resolution = 25%%\n");
    else if (g_settings.res_mode == RES_Q50) fprintf(f, "resolution = 50%%\n");
    else if (g_settings.res_mode == RES_1440) fprintf(f, "resolution = 1440p\n");
    else if (g_settings.res_mode == RES_DISPLAY) fprintf(f, "resolution = 100%%\n");
    else if (g_settings.res_mode >= 1 && g_settings.res_mode <= 8) fprintf(f, "resolution = %dx\n", g_settings.res_mode);
    else fprintf(f, "resolution = match\n");
    fprintf(f, "language = %s\n", g_language_codes[g_settings.language > LANG_AUTO && g_settings.language < N_LANGUAGES
                                                     ? g_settings.language : LANG_AUTO]);
    fprintf(f, "menu_language = %s\n", g_settings.menu_language > 0 && g_settings.menu_language < N_LANGUAGES ? g_language_codes[g_settings.menu_language] : "auto");
    for (int i = 0; i < g_nmod_off; i++) fprintf(f, "mod_off = %s\n", g_mod_off[i]);
    bind_settings_save(f);
    fclose(f);
}

// Low memory: chosen, or Auto on a PC with less than 12 GB of RAM (an 8 GB laptop - its integrated GPU's memory is that
// RAM too). ODYSSEY_LOW_MEMORY=1 / 0 decides for tests.
bool settings_low_memory(void) {
    const char *e = getenv("ODYSSEY_LOW_MEMORY");
    if (e && *e) return atoi(e) != 0;
    if (g_settings.memory != MEMORY_AUTO) return g_settings.memory == MEMORY_LOW;
    static int low = -1;
    if (low < 0) {
        extern uint64_t plat_total_ram(void);
        uint64_t ram = plat_total_ram();
        low = ram && ram < (12ull << 30);
        LOG("[settings] %llu MB of RAM: %s memory use\n", (unsigned long long)(ram >> 20), low ? "low" : "normal");
    }
    return low;
}

volatile int g_display_hz;
// Match display (FPS_AUTO): the highest rate up to 120 the display's refresh is a whole multiple of - every frame on
// screen equally long, at a rate PCs hold (144 Hz -> 72, 240 -> 120, 180 -> 90, 120 -> 120, 60 -> 60); none: the
// refresh itself when it is one of the rates (165), else 60. Measured 2026-11-16, RTX 4090, 144 Hz, borderless: 60 FPS
// alternates 2 and 3 refreshes (p99 19 ms); 72: 2 refreshes each (p99 16 ms, 0-2 held per 10 s); 144: busy stretches
// at ~113 FPS (235 held per 10 s).
int settings_fps_hz(int frame_rate) {
    static const int hz[FPS_AUTO] = {60, 90, 120, 72, 100, 144, 165, 180, 240, 80, 30, 40, 45};
    if (frame_rate == FPS_AUTO) {
        int d = g_display_hz, best = 0;
        for (int i = 0; i < FPS_AUTO; i++)
            if (d > 0 && hz[i] >= 60 && hz[i] <= 120 && d % hz[i] == 0 && hz[i] > best) best = hz[i];
        for (int i = 0; !best && i < FPS_AUTO; i++) if (hz[i] >= 60 && hz[i] == d) best = d;
        return best ? best : 60;
    }
    return frame_rate >= 0 && frame_rate < FPS_AUTO ? hz[frame_rate] : 60;
}
int settings_game_hz(void) { return settings_fps_hz(g_settings.frame_rate); }

// "Restore defaults" (#173; the configuration program and the start page): every setting back to the first-start one,
// with the picture and the timing as the Switch's - only the window stays fullscreen at the display's resolution (the
// first-start window already is). The three first-start extras the Switch doesn't have go off here: smooth gradients
// (deband), the skipped Joy-Con tips screen (skip_intro) and the early frame hand-off (early_fences). The shader warm-up
// stays: it only prepares shaders before play, which the Switch's precompiled ones never need. Kept, as the player's own
// and not the picture's: the controls (and the bindings, a file section of their own), the languages, the chosen
// graphics card and display, the volume, the start page, update checks and Discord. The old file is kept beside it as
// settings.backup-<date>.ini (the reset undone by renaming it back).
static Settings g_first_start;
__attribute__((constructor)) static void keep_first_start(void) { g_first_start = g_settings; }

bool settings_restore_switch(char *backup, size_t backup_size) {
    if (backup && backup_size) backup[0] = 0;
    const char *file = SETTINGS_FILE;
    FILE *in = fopen(file, "rb");
    if (in) {  // (the copy first: no reset without its backup)
        char name[600];
        const char *slash = strrchr(file, '/'), *bs = strrchr(file, 92);  // (92: a backslash)
        if (bs && (!slash || bs > slash)) slash = bs;
        time_t now = time(NULL);
        struct tm tm;
#ifdef _WIN32
        localtime_s(&tm, &now);
#else
        localtime_r(&now, &tm);
#endif
        snprintf(name, sizeof name, "%.*ssettings.backup-%04d%02d%02d-%02d%02d%02d.ini", slash ? (int)(slash - file + 1) : 0, file,
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
        FILE *out = fopen(name, "wb");
        bool ok = out != NULL;
        char buf[8192];
        size_t n;
        while (ok && (n = fread(buf, 1, sizeof buf, in)) > 0) ok = fwrite(buf, 1, n, out) == n;
        fclose(in);
        if (out && fclose(out) != 0) ok = false;
        if (!ok) { LOG("[settings] restore defaults: the backup %s could not be written; nothing changed\n", name); return false; }
        if (backup && backup_size) snprintf(backup, backup_size, "%s", name);
    }
    Settings keep = g_settings;
    g_settings = g_first_start;
    memcpy(g_settings.gpu, keep.gpu, sizeof keep.gpu);  // (before settings_low_end so hybrid laptops probe the chosen GPU)
#ifdef __PROSPERO__
    settings_ps5();
#else
    if (plat_is_steam_deck()) settings_steam_deck();
#endif
    settings_low_end(false);  // (a low-end PC's first-start choices again)
    g_settings.low_gpu_memory = false;  // (Restore defaults: don't silently enable Low GPU memory mode)
    g_settings.deband = false;
    g_settings.skip_intro = false;
    g_settings.early_fences = 0;
    // the player's own
#define KEEP(f) g_settings.f = keep.f
    KEEP(motion); KEEP(motion_shake_pad); KEEP(motion_invert_x); KEEP(motion_invert_y); KEEP(motion_shake_key);
    memcpy(g_settings.motion_gyro_bias, keep.motion_gyro_bias, sizeof keep.motion_gyro_bias);
    KEEP(spin_pad); KEEP(spin_key); KEEP(shot_pad); KEEP(shot_key); KEEP(amiibo); KEEP(first_person_mario);
    KEEP(up_pad); KEEP(up_key); KEEP(down_pad); KEEP(down_key); KEEP(controller_style);
    KEEP(walk_pad); KEEP(walk_key); KEEP(walk_mode); KEEP(walk_speed);
    KEEP(mouse_no_recenter); KEEP(mouse_smoothing); KEEP(rumble); KEEP(rumble_strength); KEEP(renhdrum); KEEP(switch2);
    KEEP(stick_deadzone_l); KEEP(stick_deadzone_r); KEEP(stick_range_l); KEEP(stick_range_r); KEEP(motion_gyro_sens);
    KEEP(shake_homing); KEEP(dsu); KEEP(dsu_port); KEEP(dsu_slot);
    memcpy(g_settings.dsu_host, keep.dsu_host, sizeof keep.dsu_host);
    KEEP(motion_shake_threshold); KEEP(mouse_camera); KEEP(mouse_menus); KEEP(mouse_sensitivity);
    KEEP(mouse_sensitivity_y); KEEP(mouse_invert_x); KEEP(mouse_invert_y); KEEP(snapshot_camera); KEEP(stick_camera_x); KEEP(stick_camera_y);
    KEEP(sherm_aim_x); KEEP(sherm_aim_y);
    KEEP(stick_camera_invert_x); KEEP(stick_camera_invert_y); KEEP(prompts); KEEP(language); KEEP(menu_language);
    KEEP(monitor); KEEP(volume); KEEP(mute_unfocused); KEEP(config_at_start); KEEP(reduce_motion); KEEP(menu_dark); KEEP(menu_guide_button); KEEP(check_updates); KEEP(discord_presence);
    KEEP(online);
#undef KEEP
    memcpy(g_settings.gpu, keep.gpu, sizeof keep.gpu);
    memcpy(g_settings.player_name, keep.player_name, sizeof keep.player_name);
    memcpy(g_settings.smoo_server, keep.smoo_server, sizeof keep.smoo_server);  // (the player's server choice, as the name)
    settings_save();
    LOG("[settings] restored the defaults (as the Switch)%s%s\n", backup && backup[0] ? "; the old settings kept as " : "",
        backup && backup[0] ? backup : "");
    return true;
}
