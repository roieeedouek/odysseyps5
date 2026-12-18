// Controller input: SDL keyboard/gamepad -> nn::hid Npad state.
//
// Both go through the player's bindings (runtime/hle/bindings.c, defaults there: keyboard WASD left stick, arrows
// d-pad, K/J/L/I = A/B/X/Y, Q/E = L/R, 1/3 = ZL/ZR, Enter / Backspace = Plus / Minus, numpad 8/4/5/6 right stick;
// controller by position, Switch A = east).
#include <SDL3/SDL.h>
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../hle.h"
#include "../nvn/nvn.h"
#include "../nvn/renderer.h"
#include "../settings.h"
#include "../input_bind.h"
#include "../input_players.h"
#include "../input_family.h"
#include "../input_hints.h"
#include "../kernel.h"
#include "../nvn/kbprompts.h"
#include "motion_gate.h"
#include "dsu.h"
#include "dualsense_haptics.h"
#include "../switch2.h"
#include "../xinput_fallback.h"

enum {
    BTN_A = 0, BTN_B, BTN_X, BTN_Y, BTN_LSTICK, BTN_RSTICK, BTN_L, BTN_R, BTN_ZL, BTN_ZR, BTN_PLUS, BTN_MINUS,
    BTN_LEFT, BTN_UP, BTN_RIGHT, BTN_DOWN
};

_Static_assert(BTN_DOWN == BIND_DOWN && BTN_ZL == BIND_ZL, "bindings follow the button bits");

static _Atomic uint64_t key_buttons, pad_buttons;
static _Atomic uint64_t pending_presses;
static _Thread_local uint64_t tick_buttons;
static _Thread_local bool tick_input_active;
static _Atomic int32_t key_lx, key_ly, key_rx, key_ry, pad_lx, pad_ly, pad_rx, pad_ry;
static uint8_t keys_down[BIND_KEY_CODE_COUNT];  // (keys, then the mouse buttons: input_bind.h)
static _Atomic bool shake_pad_down;  // (the shake button: event thread -> hid_sixaxis_states)
static _Atomic bool walk_pad_down;   // (the walk modifier's controller button, held: event thread -> fill_state)
static _Atomic uint64_t shake_inject_until_ns;  // (Homing throw: fill_state -> the motion history, a short shake)
static _Atomic bool spin_pad_pressed, shot_pad_pressed;  // (the spin throw's / screenshot's button pressed: -> fill_state)
static _Atomic bool spin_key_pressed, shot_key_pressed;  // (their keys / mouse buttons)
static _Atomic bool up_pad_pressed, up_key_pressed, down_pad_pressed, down_key_pressed;  // (the up throw's button / key pressed: -> fill_state)
static SDL_Gamepad *pad;
static _Atomic bool pad_is_fine;  // (Switch Pro / Joy-Con / DualSense: cached on event thread for input_vibration)
static pthread_mutex_t pad_rumble_lock = PTHREAD_MUTEX_INITIALIZER;  // guards pad close vs SDL_RumbleGamepad
#ifdef _WIN32
static bool haptics_shutdown;
static _Atomic bool haptics_refresh_pending;

void input_haptics_refresh(void) {
    atomic_store(&haptics_refresh_pending, true);
}

static void haptics_apply_pending(void) {
    if (!atomic_exchange(&haptics_refresh_pending, false)) return;
    pthread_mutex_lock(&pad_rumble_lock);
    if (!haptics_shutdown) dualsense_haptics_set_pad(pad);
    pthread_mutex_unlock(&pad_rumble_lock);
}

void input_haptics_shutdown(void) {
    pthread_mutex_lock(&pad_rumble_lock);
    if (!haptics_shutdown) {
        haptics_shutdown = true;
        dualsense_haptics_shutdown();
    }
    pthread_mutex_unlock(&pad_rumble_lock);
}
#endif
// ---- The Steam Deck's gyro with Steam Input on (#68, #89, #100). Steam gives the game its virtual controller
// (0x28de/0x11ff: buttons and sticks as the player set them up in Steam) and hides the Deck's own controller
// (0x28de/0x1205) through SDL_GAMECONTROLLER_IGNORE_DEVICES - and the virtual one has no motion sensors, so the game
// never saw the gyro ("motion: none on this controller", the owner's Deck 2026-11-19). input_steam_motion_prepare
// (main.c, before SDL looks at controllers) takes the Deck's controller off that list; it is then opened for its
// gyro and accelerometer only: its buttons and sticks are dropped (input_motion_only_event), the virtual one keeps
// playing. With Steam Input off for the game there is no virtual controller and the Deck's is used as usual.
// ODYSSEY_DECK_GYRO=0: off (Steam's list as it was).
static bool steam_motion_unhidden;
static SDL_JoystickID motion_src_id;  // the controller whose sensors feed the game's motion (pad's, or the Deck's own)
void input_steam_motion_prepare(void) {
#ifdef __linux__
    const char *ig = getenv("SDL_GAMECONTROLLER_IGNORE_DEVICES"), *off = getenv("ODYSSEY_DECK_GYRO");
    if (!ig || !strstr(ig, "0x28de/0x1205") || !getenv("SteamVirtualGamepadInfo") || (off && !strcmp(off, "0"))) return;
    char out[4096] = "", tok[64];
    const char *p = ig;
    while (*p) {
        size_t n = strcspn(p, ",");
        snprintf(tok, sizeof tok, "%.*s", (int)(n < sizeof tok ? n : sizeof tok - 1), p);
        if (strcmp(tok, "0x28de/0x1205") && tok[0] && strlen(out) + strlen(tok) + 2 < sizeof out) {
            if (out[0]) strcat(out, ",");
            strcat(out, tok);
        }
        p += n + (p[n] == ',');
    }
    setenv("SDL_GAMECONTROLLER_IGNORE_DEVICES", out, 1);
    steam_motion_unhidden = true;
    LOG("[input] Steam Input: the Steam Deck's own controller opened for its gyro (Steam's virtual controller has none)\n");
#endif
}
// Under Steam Input the Deck's motion sensor sends zeros (not even gravity) when the Steam layout doesn't use the gyro:
// Steam has set the controller's IMU mode off. Ask it for raw gyro and accelerometer again - the feature report SDL's
// Steam Controller driver sends (SETTING_IMU_MODE, 48 = SEND_RAW_ACCEL | SEND_RAW_GYRO) - on the controller's own
// interface (2). At most every 2 s, and only while the readings stay all zero.
static void steam_deck_imu_on(void) {
#ifdef __linux__
    static uint64_t last;
    uint64_t now = plat_now_ns();
    if (last && now - last < 2000000000ull) return;
    last = now;
    SDL_hid_device_info *list = SDL_hid_enumerate(0x28de, 0x1205), *d;
    SDL_hid_device *h = NULL;
    for (d = list; d && !h; d = d->next) if (d->interface_number == 2) h = SDL_hid_open_path(d->path);
    SDL_hid_free_enumeration(list);
    if (!h) { LOG("[input] motion: the Steam Deck's controller could not be opened to turn its motion sensor on\n"); return; }
    unsigned char buf[65] = {0, 0x87, 3, 48, 0x18, 0x00};
    int rc = SDL_hid_send_feature_report(h, buf, sizeof buf);
    SDL_hid_get_feature_report(h, buf, sizeof buf);  // (a report may linger after a settings change, as SDL does)
    SDL_hid_close(h);
    static int logged;
    if (logged++ < 4) LOG("[input] motion: asked the Steam Deck's controller for raw gyro and accelerometer (%d)\n", rc);
#endif
}
// The Deck's own controller while Steam's virtual one is there: motion only
// (Steam's virtual controller reports the Deck's own ids, 28de:1205, from virtualgamepadinfo.txt: it is told apart by
// its Steam handle, which only Steam's virtual controllers have)
static bool steam_virtual_id(SDL_JoystickID id) {
    SDL_Gamepad *g = SDL_GetGamepadFromID(id);
    if (!g) g = SDL_OpenGamepad(id);
    return g && SDL_GetGamepadSteamHandle(g) != 0;
}
static bool motion_only_id(SDL_JoystickID id) {
    if (!steam_motion_unhidden || SDL_GetGamepadVendorForID(id) != 0x28de || SDL_GetGamepadProductForID(id) != 0x1205 ||
        steam_virtual_id(id))
        return false;
    int n = 0;
    bool virt = false;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; i < n; i++) virt |= ids[i] != id && steam_virtual_id(ids[i]);
    SDL_free(ids);
    return virt;
}
// (device.c / setup.mm event loops, before the menus) its buttons, sticks and touchpads: not a second controller
bool input_motion_only_event(const SDL_Event *e) {
    if (!steam_motion_unhidden) return false;
    switch (e->type) {
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: return motion_only_id(e->gbutton.which);
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: return motion_only_id(e->gaxis.which);
    case SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN: case SDL_EVENT_GAMEPAD_TOUCHPAD_UP: case SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION:
        return motion_only_id(e->gtouchpad.which);
    default: return false;
    }
}
static atomic_uint primary_id;
static uint32_t style_events[8]; // readable guest handles, checked again when signaling
uint32_t input_primary_id(void) { return atomic_load(&primary_id); }
void input_cappy_style_changed(void) {
    pthread_mutex_lock(&g_klock);
    for (unsigned i = 0; i < sizeof style_events / sizeof *style_events; i++) {
        KObject *event = handle_get(style_events[i]);
        if (event && event->type == KOBJ_EVENT) kernel_signal(event);
    }
    pthread_mutex_unlock(&g_klock);
}
static _Atomic int64_t sampling;

// Host keys / buttons held by a test script (ODYSSEY_HOST_INPUT, input_frame): they go through the bindings
static uint8_t test_keys[BIND_KEY_CODE_COUNT];
static _Atomic uint32_t test_pad;
static _Atomic int32_t test_lx, test_ly;  // (a resting stick's drift: "lstick" in ODYSSEY_HOST_INPUT)
static bool host_test;  // (then a real controller is left out: the player's own pad must not spoil the test)

static int held_key(int sc) { return sc > 0 && sc < BIND_KEY_CODE_COUNT && (keys_down[sc] || test_keys[sc]); }
static _Atomic uint64_t wheel_release_ns[2];  // a wheel turn is a press this long (BIND_WHEEL_UP / _DOWN)
#define WHEEL_PRESS_NS 80000000ull

static void latch_presses(uint64_t buttons) {
    if (buttons && odyssey_native_120_enabled()) atomic_fetch_or(&pending_presses, buttons);
}

static uint64_t menu_mouse_bits(void);  // (the mouse in the game's menus: below)
static bool menu_mouse_owns(int sc);    // a mouse button held as a menu button (its own binding then sleeps)
static int bound_key(int sc) { return held_key(sc) && !menu_mouse_owns(sc); }
// (a key given to an extra action - shake, spin throw, screenshot - doesn't also press the game input it is bound to)
static int game_key(int sc) { return bound_key(sc) && !bind_action_owns_key(sc); }

// Through the bindings (runtime/hle/bindings.c: g_bind_key), read on every key event, so a rebind applies at once.
static bool game_not_playing(void);
static int8_t menu_enter_latch;  // Enter (either): 1 the menus' A while held, -1 its own binding, 0 up (decided as it goes down)
static bool in_game_menu(void);
// The event thread and the game's frames (menu_mouse_frame) both work the buttons out: one at a time, or the one that
// read the state first could store it last - a button just let go stayed pressed, and a controller's player, whose
// presses never come through here, kept it (#290).
static pthread_mutex_t keyboard_lock = PTHREAD_MUTEX_INITIALIZER;
static void recompute_keyboard_locked(void);
static void recompute_keyboard(void) {
    pthread_mutex_lock(&keyboard_lock);
    recompute_keyboard_locked();
    pthread_mutex_unlock(&keyboard_lock);
}
static void recompute_keyboard_locked(void) {
    // Enter in the game's menus is their A - confirm, as a left click - whatever it is bound to for play (#130: the
    // menus have their own keys, the same in every one). Which one is decided as it goes down.
    if (!held_key(SDL_SCANCODE_RETURN) && !held_key(SDL_SCANCODE_KP_ENTER)) menu_enter_latch = 0;
    else if (!menu_enter_latch) menu_enter_latch = in_game_menu() ? 1 : -1;
    uint64_t b = menu_mouse_bits() | (menu_enter_latch == 1 ? 1ull << BIND_A : 0);
    bool menus = in_game_menu();
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (game_key(menus ? bind_menu_key(i) : g_bind_key[i])) b |= 1ull << i;
    // Esc, as in a native PC game (it can't be bound): in play it pauses (+); in the game's menus it goes back (B) - out
    // of Options, a shop or the map, and on the pause menu's first page back to the game. Which one is chosen as it goes
    // down.
    static int esc_bit = -1;
    if (!held_key(SDL_SCANCODE_ESCAPE)) esc_bit = -1;
    else if (esc_bit < 0) esc_bit = game_not_playing() ? BIND_B : BIND_PLUS;
    if (esc_bit >= 0) b |= 1ull << esc_bit;
    latch_presses(b & ~atomic_exchange(&key_buttons, b));
    key_lx = (game_key(g_bind_key[BIND_LS_RIGHT]) - game_key(g_bind_key[BIND_LS_LEFT])) * 32767;
    key_ly = (game_key(g_bind_key[BIND_LS_UP]) - game_key(g_bind_key[BIND_LS_DOWN])) * 32767;
    key_rx = (game_key(g_bind_key[BIND_RS_RIGHT]) - game_key(g_bind_key[BIND_RS_LEFT])) * 32767;
    key_ry = (game_key(g_bind_key[BIND_RS_UP]) - game_key(g_bind_key[BIND_RS_DOWN])) * 32767;
    // the spin throw's and screenshot's keys: their presses (taken by fill_state)
    static bool spin_was, shot_was, up_was;
    bool spin = bound_key(g_settings.spin_key), shot = bound_key(g_settings.shot_key), up = bound_key(g_settings.up_key);
    if (up && !up_was) atomic_store(&up_key_pressed, true);
    up_was = up;
    static bool down_was;
    bool down = bound_key(g_settings.down_key);
    if (down && !down_was) atomic_store(&down_key_pressed, true);
    down_was = down;
    if (spin && !spin_was) atomic_store(&spin_key_pressed, true);
    if (shot && !shot_was) atomic_store(&shot_key_pressed, true);
    spin_was = spin, shot_was = shot;
}

// The Controls tab's stick deadzone and range (percent, each stick: input_bind.h stick_shape). The SDL gamepad is read
// directly, so a deadzone set elsewhere (Steam Input's) doesn't apply.
void stick_shape(float *x, float *y, bool right) {
    float dz = (right ? g_settings.stick_deadzone_r : g_settings.stick_deadzone_l) / 100.0f;
    float range = (right ? g_settings.stick_range_r : g_settings.stick_range_l) / 100.0f;
    float r = sqrtf(*x * *x + *y * *y);
    if (r <= dz || r <= 0) { *x = *y = 0; return; }
    float m = fminf((r - dz) / (1 - dz), 1) * range;  // (the new length)
    float k = (m > 1 ? 1 : m) / r;  // (a full tilt at most: the game's sticks go no further)
    *x *= k, *y *= k;
}
// (the Controls tab) what the game gets from a controller stick now, -1..1 (0 without a controller)
void input_stick_now(int right, float *x, float *y) {
    *x = (right ? pad_rx : pad_lx) / 32767.0f, *y = (right ? pad_ry : pad_ly) / 32767.0f;
}
static void deadzone(int32_t *x, int32_t *y, bool right) {
    float fx = *x / 32767.0f, fy = *y / 32767.0f;
    stick_shape(&fx, &fy, right);
    *x = (int32_t)lroundf(fx * 32767), *y = (int32_t)lroundf(fy * 32767);
}

// Controller buttons (and the triggers as buttons) -> Switch buttons through g_bind_pad; the sticks stay the sticks.
static uint32_t pad_held_back;  // buttons held when a menu closed: the game doesn't get them until they're let go
static uint32_t read_pad_host(void) {
    uint32_t host = 0;
    if (pad && !host_test) {
        for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT; i++)
            if (SDL_GetGamepadButton(pad, (SDL_GamepadButton)i)) host |= 1u << i;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000) host |= 1u << PADB_LTRIGGER;
        if (SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000) host |= 1u << PADB_RTRIGGER;
    }
    return host;
}
static void recompute_pad(void) {
    uint32_t host = read_pad_host();
    pad_held_back &= host;
    host = (host & ~pad_held_back) | test_pad;
    uint64_t b = 0;
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (g_bind_pad[i] >= 0 && g_bind_pad[i] < PADB_HOST_COUNT && (host >> g_bind_pad[i] & 1) &&
            !bind_action_owns_pad(g_bind_pad[i])) b |= 1ull << i;  // (an extra action's button isn't a game button)
    latch_presses(b & ~atomic_exchange(&pad_buttons, b));
    if (!pad || host_test) { pad_lx = test_lx, pad_ly = test_ly, pad_rx = pad_ry = 0; return; }
    int32_t x = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX), y = -SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY);
    deadzone(&x, &y, false);
    pad_lx = x, pad_ly = y;
    x = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX), y = -SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY);
    deadzone(&x, &y, true);
    pad_rx = x, pad_ry = y;
}

// Mouse camera (Controls tab "Mouse camera", `mouse_camera` in settings.ini): while the game has the window and no
// menu is up, the pointer is held in the window (SDL relative mode, input_mouse_window) and its movement turns the
// camera: the speed of the movement, sampled every ~12 ms (the game reads it several times a frame), is a stick's
// tilt. MOUSE_FULL counts a second make a full tilt at 100% sensitivity; any movement tilts at least MOUSE_MIN, past
// the camera's own threshold, so a slow movement still turns it.
// Mario's follow camera takes it as degrees (input_mouse_direct, odyssey_120.c follow_update). Every other camera that
// asks (hle__ZNK18ProjectCameraInput14calcInputStick below: captures, races, fixed cameras) gets it as a stick tilt of
// at most MOUSE_OVER (full tilt: that camera's own top speed); what a quick movement had beyond that is carried into
// the next updates (up to MOUSE_CARRY full tilts), so the camera still turns as far, at the speed a stick could. (Up
// to 1.3.4 it was up to 10 full tilts at once: in the Bound Bowl race, whose camera turns faster than Mario's, a normal
// hand movement spun it round, #283.) Elsewhere (no camera asking: the map, menus) it is the right stick, up to full tilt.
// ODYSSEY_MOUSE_FULL / ODYSSEY_MOUSE_OVER (1..40) override them (tuning).
#define MOUSE_FULL 400.0f
#define MOUSE_MIN 0.25f
#define MOUSE_OVER 1.0f
#define MOUSE_CARRY 2.0f
static _Atomic uint64_t g_camera_asked_ns;  // the game's camera last read its stick (the mouse goes there, not the pad)
static _Atomic int32_t mouse_acc_x, mouse_acc_y;  // movement since the last sample, in 1/16 counts
static _Atomic bool mouse_held;                   // the pointer is held: its movement goes to the camera
static void mouse_add(float dx, float dy) {
    atomic_fetch_add(&mouse_acc_x, (int32_t)lroundf(dx * 16));
    atomic_fetch_add(&mouse_acc_y, (int32_t)lroundf(dy * 16));
}
static void mouse_forget(void) { atomic_store(&mouse_acc_x, 0), atomic_store(&mouse_acc_y, 0); }

// The mouse in the game's own menus (#64; Controls > "Mouse in menus", `mouse_menus` in powermoon.ini): while the
// game's camera isn't reading its stick - the title and file select, the pause menu, shops, dialogue, the map, but not
// while Mario is being played - the menus have their own controls, the same in every one whatever is bound for play
// (#130): left click (and Enter, above) A - confirm -, right click and the Back button B - back -, and each wheel notch
// the wheel hasn't been bound to one D-pad step up or down. While a button is held as a menu button its binding gives
// nothing (#90: Mouse Left bound to Y; the menu doesn't also see Y). (Up to 1.4.1 a mouse button bound to the game's A
// or B was that in the menus, #151, and on the map a bound left click kept its binding: with Mouse Left bound to Y a
// click there opened the lists instead of warping, and the prompts asked for the right button to confirm.)
// On the map a left click is A when it is a tap - warp to what the cursor is on -, and a hold or a drag moves the map
// (below: map_drag). Whether a press is a menu press is decided when it starts, so a click begun in a menu ends as it
// began; a click that focuses the window is not a press. ODYSSEY_LOG_MOUSE=1 logs the switches between menu and play.
#define MENU_MOUSE_CAMERA_NS 250000000ull  // the camera this long silent: not playing (it reads its stick every update)
#define MENU_WHEEL_HOLD_NS 50000000ull     // a wheel step: the D-pad this long held, then as long released
static const struct { int code, bit; } k_menu_mouse[] = {
    {BIND_MOUSE_LEFT, BIND_A}, {BIND_MOUSE_RIGHT, BIND_B}, {BIND_MOUSE_X1, BIND_B}};
static uint8_t menu_mouse_latch[3];          // the button each mouse button gives while held: bit + 1, 0xff none, 0 up
#define LATCH_MAP 0xfe                       // (the left button held on the map: a tap or a drag, below)
// The map and the left button (#130): a click is A for MAP_TAP_HOLD_NS after it is let go - travel to what the cursor
// is on -, however long it was held; once the pointer has moved MAP_TAP_MOVE layout units from where it went down, the
// press is a drag: the pointer's movement is the left stick (the map follows the hand) and letting go does nothing. (A
// Steam Deck touchpad click moves the pointer a little as the pad is pressed: 10 units and a 450 ms limit made most
// of its clicks drags - no travel, Deck 2026-12-12.) Each press logs what it was.
#define MAP_TAP_MOVE 28.0f
#define MAP_TAP_HOLD_NS 90000000ull
static _Atomic uint64_t map_tap_until_ns;    // the tap's A, held until then
static uint64_t map_press_ns;                // the left button went down on the map then
static float map_press_x, map_press_y;       // ... with the pointer there (layout units)
static bool map_dragging;
static _Atomic int32_t map_drag_lx, map_drag_ly;  // the drag as the left stick
static _Atomic uint64_t menu_wheel_bit;      // the D-pad bit a wheel step holds now
static _Atomic int menu_wheel_steps[2];      // wheel notches waiting: up, down
static _Atomic int32_t menu_map_zoom;        // on the map, a wheel step tilts the right stick instead: its y now
static _Atomic uint64_t window_focus_ns;     // when the window last came to the front
static bool mouse_code_bound(int code) {
    for (int i = 0; i < BIND_KEY_COUNT; i++)
        if (g_bind_key[i] == code) return true;
    return bind_action_owns_key(code);
}
// In play the game reads its camera every update; in its menus it doesn't
static bool game_not_playing(void) { return plat_now_ns() - atomic_load(&g_camera_asked_ns) > MENU_MOUSE_CAMERA_NS; }
static bool in_game_menu(void) {
    extern bool menu_input_captured(void);
    if (!g_settings.mouse_menus || menu_input_captured()) return false;
    return plat_now_ns() - atomic_load(&g_camera_asked_ns) > MENU_MOUSE_CAMERA_NS;
}
// The pointer (prototype; runtime/hle/odyssey_pointer.c): in a menu the pointer is free and shown, and its place in
// the game's layout coordinates (1280 x 720, the origin in the middle, y up - the space the game's layouts use) is
// kept for the menus that know where their items are (runtime/hle/odyssey_pointer.c).
static _Atomic double pic[6];                 // the picture in the window's pixels: x, y, w, h; the drawable's w, h
static _Atomic float pointer_lx, pointer_ly;  // the pointer in layout coordinates
static _Atomic uint64_t pointer_moved_ns;     // when it last moved (inside the picture)
void input_set_picture(double vx, double vy, double vw, double vh, double dw, double dh) {
    atomic_store(&pic[0], vx), atomic_store(&pic[1], vy), atomic_store(&pic[2], vw), atomic_store(&pic[3], vh);
    atomic_store(&pic[4], dw), atomic_store(&pic[5], dh);
}
// real: a move of the hand (not a 1-2 px jitter, nor SDL putting the pointer back when it was freed): only that
// counts as the pointer having moved. (#252: a resting mouse's jitter, or the pointer put back as the map frees it,
// kept it "moving" - over "No" in the map's travel question it took the selection, and A did nothing.)
static void pointer_motion(SDL_Window *w, float x, float y, bool real) {
    int ww = 0, wh = 0, pw = 0, ph = 0;
    if (!w || !SDL_GetWindowSize(w, &ww, &wh) || !SDL_GetWindowSizeInPixels(w, &pw, &ph) || ww <= 0 || wh <= 0) return;
    double px = x * pw / ww, py = y * ph / wh, vw = atomic_load(&pic[2]), vh = atomic_load(&pic[3]);
    if (vw <= 0 || vh <= 0) return;
    double u = (px - atomic_load(&pic[0])) / vw, v = (py - atomic_load(&pic[1])) / vh;
    if (u < 0 || u > 1 || v < 0 || v > 1) return;
    atomic_store(&pointer_lx, (float)(u * 1280 - 640));
    atomic_store(&pointer_ly, (float)(360 - v * 720));
    if (real) atomic_store(&pointer_moved_ns, plat_now_ns());
}
static _Atomic bool pointer_pad_last;  // (below)
// Where the pointer is in the game's layout space, if it moved lately in a menu (a still pointer doesn't take the
// selection back from the keys / controller), and the mouse is the device in use (a controller or key press since
// hands the menus back to them until the mouse moves again)
bool input_pointer_layout(float *x, float *y) {
    if (!in_game_menu() || atomic_load(&pointer_pad_last) || plat_now_ns() - atomic_load(&pointer_moved_ns) > 400000000ull)
        return false;
    *x = atomic_load(&pointer_lx), *y = atomic_load(&pointer_ly);
    return true;
}
// Which device was used last for pointing: a controller (or the keyboard) press hides the game menus' pointer until the
// mouse moves, clicks or scrolls again. Hidden at the start (it shows on the first mouse use). The settings menu (F1)
// draws its own pointer regardless (runtime/ui/menu.mm).
static _Atomic bool pointer_pad_last = true;
static _Atomic uint64_t pointer_mode_ns;  // when the pointer was last held / freed (the warp back isn't a mouse use)
static _Atomic uint64_t pointer_used_ns;  // the mouse's last move / click / wheel (#109: idle, the pointer hides)
static void pointer_note_device(bool is_pad) {
    if (!is_pad) atomic_store(&pointer_used_ns, plat_now_ns());
    if (atomic_load(&pointer_pad_last) == is_pad) return;
    atomic_store(&pointer_pad_last, is_pad);
    static int lm = -1;
    if (lm < 0) lm = getenv("ODYSSEY_LOG_MOUSE") != NULL;
    if (lm) LOG("[input] menu pointer: %s\n", is_pad ? "hidden (controller / keys)" : "shown (mouse)");
}
// The system pointer shown over the game (runtime/ui/menu.mm): in its menus, where the pointer isn't held, and only
// while the mouse is the device in use - moved, clicked or scrolled in the last 3 s. (#109: the game doesn't ask for
// the camera in a cutscene either, which counts as a menu; the pointer showed over cutscenes.)
#define POINTER_IDLE_NS 3000000000ull
bool input_pointer_visible(void) {
    bool v = !atomic_load(&mouse_held) && !atomic_load(&pointer_pad_last) && in_game_menu() &&
             plat_now_ns() - atomic_load(&pointer_used_ns) < POINTER_IDLE_NS;
    static int lm = -1, was = -1;
    if (lm < 0) lm = getenv("ODYSSEY_LOG_MOUSE") != NULL;
    if (lm && v != was) LOG("[input] game menu pointer %s\n", v ? "visible" : "hidden"), was = v;
    return v;
}
// A wheel notch (0 up, 1 down): one D-pad step in a menu, if the wheel isn't bound to anything
static void menu_wheel_notch(int down) {
    if (mouse_code_bound(down ? BIND_WHEEL_DOWN : BIND_WHEEL_UP) || !in_game_menu()) return;
    if (atomic_load(&menu_wheel_steps[down]) < 8) atomic_fetch_add(&menu_wheel_steps[down], 1);
}
// The A now held is a left click: where it is, in layout coordinates (PC Settings' own pages: which of a row's arrows)
bool input_menu_click(float *x, float *y) {
    uint8_t l = menu_mouse_latch[0];
    *x = atomic_load(&pointer_lx), *y = atomic_load(&pointer_ly);
    return l && l != 0xff && l != LATCH_MAP;
}
static uint64_t menu_mouse_bits(void) {
    uint64_t b = 0, now = plat_now_ns();
    for (int i = 0; i < 3; i++) {
        uint8_t *l = &menu_mouse_latch[i];
        if (!held_key(k_menu_mouse[i].code)) {
            if (*l == LATCH_MAP) {  // let go on the map: a click warps; the end of a drag does nothing
                float dx = atomic_load(&pointer_lx) - map_press_x, dy = atomic_load(&pointer_ly) - map_press_y;
                LOG("[input] map click: %s (held %llu ms, moved %.0f)\n", map_dragging ? "a drag - the map moved" : "travel (A)",
                    (unsigned long long)((now - map_press_ns) / 1000000), sqrtf(dx * dx + dy * dy));
                if (!map_dragging) atomic_store(&map_tap_until_ns, now + MAP_TAP_HOLD_NS);
                map_dragging = false;
                atomic_store(&map_drag_lx, 0), atomic_store(&map_drag_ly, 0);
            }
            *l = 0;
        }
        else if (!*l) {
            bool focus_click = now - atomic_load(&window_focus_ns) < 300000000ull;
            extern bool odyssey_map_open(void);  // (runtime/hle/odyssey_pointer.c)
            *l = focus_click || !in_game_menu() ? 0xff : i == 0 && odyssey_map_open() ? LATCH_MAP : (uint8_t)(k_menu_mouse[i].bit + 1);
            if (getenv("ODYSSEY_LOG_MOUSE") || (i == 0 && odyssey_map_open()))  // (the map: always - what a click did)
                LOG("[input] menu mouse %d down: %s (map %d)\n", i, *l == 0xff ? (focus_click ? "the window's focus click: ignored" :
                    "not a menu") : *l == LATCH_MAP ? "the map's click or drag" : "a menu button", odyssey_map_open());
            if (*l == LATCH_MAP) {
                map_press_ns = now, map_dragging = false;
                map_press_x = atomic_load(&pointer_lx), map_press_y = atomic_load(&pointer_ly);
            }
        }
        if (*l && *l != 0xff && *l != LATCH_MAP) b |= 1ull << (*l - 1);
    }
    if (now < atomic_load(&map_tap_until_ns)) b |= 1ull << BIND_A;
    static bool test_wheel[2];  // (a test's "key:Wheel Up": a notch when it starts)
    for (int d = 0; d < 2; d++) {
        bool t = test_keys[d ? BIND_WHEEL_DOWN : BIND_WHEEL_UP];
        if (t && !test_wheel[d]) menu_wheel_notch(d);
        test_wheel[d] = t;
    }
    return b | atomic_load(&menu_wheel_bit);
}
static bool menu_mouse_owns(int sc) {
    if (sc == SDL_SCANCODE_RETURN || sc == SDL_SCANCODE_KP_ENTER) return menu_enter_latch == 1;
    for (int i = 0; i < 3; i++)
        if (k_menu_mouse[i].code == sc) return menu_mouse_latch[i] && menu_mouse_latch[i] != 0xff;
    return false;
}
static void recompute_keyboard(void);
// Every frame: the wheel's queued steps, one at a time (each a press the game sees, however fast the wheel turned)
static void map_drag_frame(uint64_t now);
static void menu_mouse_frame(void) {
    static uint64_t until;  // the step's end: held until until - MENU_WHEEL_HOLD_NS, then released until until
    uint64_t now = plat_now_ns();
    {   // the map's tap: its A let go when its time is up
        static bool tap_was;
        bool tap = now < atomic_load(&map_tap_until_ns);
        if (tap != tap_was) recompute_keyboard();
        tap_was = tap;
    }
    pthread_mutex_lock(&keyboard_lock);  // (the drag's end, on the event thread, isn't overwritten by a last tilt)
    map_drag_frame(now);
    pthread_mutex_unlock(&keyboard_lock);
    static int log = -1, was = -1;
    if (log < 0) log = getenv("ODYSSEY_LOG_MOUSE") != NULL;
    if (log) {
        int m = in_game_menu();
        if (m != was) LOG("[input] mouse in menus: %s\n", m ? "menu (clicks and wheel are menu buttons)" : "playing");
        was = m;
    }
    // (let go as soon as its time is up, however late this frame comes: it used to be only in a frame between the hold's
    // end and the step's, so a 100 ms hitch on a wheel notch left Down pressed for good - the Moon list ran to its end
    // by itself and the pause menu didn't follow the controller, #290)
    if (until) {
        if ((atomic_load(&menu_wheel_bit) || atomic_load(&menu_map_zoom)) && now >= until - MENU_WHEEL_HOLD_NS) {
            atomic_store(&menu_wheel_bit, 0);
            atomic_store(&menu_map_zoom, 0);
            recompute_keyboard();
        }
        if (now < until) return;
    }
    until = 0;
    for (int d = 0; d < 2; d++) {
        int n = atomic_load(&menu_wheel_steps[d]);
        if (n > 0 && atomic_compare_exchange_strong(&menu_wheel_steps[d], &n, n - 1)) {
            if (!in_game_menu()) { atomic_store(&menu_wheel_steps[d], 0); continue; }  // (the menu closed meanwhile)
            extern bool odyssey_map_open(void);  // (hle/odyssey_pointer.c)
            // On the map the wheel zooms (#82, #106): the game zooms it with the right stick, up closer
            if (odyssey_map_open()) atomic_store(&menu_map_zoom, d ? -32767 : 32767);
            else atomic_store(&menu_wheel_bit, 1ull << (d ? BIND_DOWN : BIND_UP));
            until = now + 2 * MENU_WHEEL_HOLD_NS;
            recompute_keyboard();
            return;
        }
    }
}

// The map dragged (#130): while the left button is held on the map past a tap, the pointer's speed (layout units a
// second) is the left stick, the other way round - the map moves with the hand, the cursor over it the other way -,
// MAP_DRAG_FULL a full tilt (ODYSSEY_MAP_DRAG_FULL overrides). Eased a little, so a hand's jitter doesn't shake it.
#define MAP_DRAG_FULL 380.0f
static void map_drag_frame(uint64_t now) {
    static uint64_t last;
    static float lx, ly, vx, vy;
    static float full;
    if (!full) {
        const char *f = getenv("ODYSSEY_MAP_DRAG_FULL");
        full = f && atof(f) > 0 ? (float)atof(f) : MAP_DRAG_FULL;
    }
    float x = atomic_load(&pointer_lx), y = atomic_load(&pointer_ly);
    if (menu_mouse_latch[0] != LATCH_MAP) {
        last = 0, vx = vy = 0;
        return;
    }
    if (!map_dragging) {
        float dx = x - map_press_x, dy = y - map_press_y;
        if (dx * dx + dy * dy > MAP_TAP_MOVE * MAP_TAP_MOVE) map_dragging = true, last = 0;
        if (!map_dragging) return;
    }
    if (!last || now - last > 200000000ull) { last = now, lx = x, ly = y; return; }
    float dt = (float)((now - last) / 1e9);
    if (dt < 0.004f) return;
    float k = fminf(dt / 0.05f, 1);  // (eased over about 50 ms)
    vx += ((x - lx) / dt - vx) * k, vy += ((y - ly) / dt - vy) * k;
    last = now, lx = x, ly = y;
    float tx = -vx / full, ty = -vy / full, r = sqrtf(tx * tx + ty * ty);
    if (r > 1) tx /= r, ty /= r;
    atomic_store(&map_drag_lx, (int32_t)lroundf(tx * 32767)), atomic_store(&map_drag_ly, (int32_t)lroundf(ty * 32767));
    static int lm = -1, n;
    if (lm < 0) lm = getenv("ODYSSEY_LOG_MOUSE") != NULL;
    if (lm && n++ % 10 == 0) LOG("[input] map drag: pointer %.0f %.0f, stick %.2f %.2f\n", x, y, tx, ty);
}
// The game's menus are on the mouse and keys' own controls now (#130): the prompts show them (nvn/kbprompts.c)
bool input_menu_controls(void) { return in_game_menu(); }

// The mouse as a stick now (y up): its tilt, up to MOUSE_OVER (several readers in a frame see the same sample)
static void mouse_tilt(float *ox, float *oy) {
    static float full = 0, mn = -1, over = 0;
    if (mn < 0) {
        const char *f = getenv("ODYSSEY_MOUSE_FULL"), *m = getenv("ODYSSEY_MOUSE_MIN"), *o = getenv("ODYSSEY_MOUSE_OVER");
        full = f && atof(f) > 0 ? (float)atof(f) : MOUSE_FULL;
        mn = m ? fminf(fmaxf((float)atof(m), 0), 0.9f) : MOUSE_MIN;
        over = o ? fminf(fmaxf((float)atof(o), 1), 40) : MOUSE_OVER;
    }
    static uint64_t last;
    static float sx, sy;  // the last sample's tilt
    uint64_t now = plat_now_ns();
    double dt = last ? (now - last) / 1e9 : 0;
    *ox = *oy = 0;
    if (!last || dt > 0.25) { last = now; mouse_forget(); sx = sy = 0; return; }  // (first read, or after a pause)
    if (dt >= 0.012) {
        float dx = atomic_exchange(&mouse_acc_x, 0) / 16.0f, dy = atomic_exchange(&mouse_acc_y, 0) / 16.0f;
        last = now;
        float k = 1.0f / 100.0f / full / (float)dt;  // counts -> tilt
        float vx = dx * k * g_settings.mouse_sensitivity * (g_settings.mouse_invert_x ? -1 : 1);
        float vy = -dy * k * g_settings.mouse_sensitivity_y * (g_settings.mouse_invert_y ? -1 : 1);  // screen y is down
        float r = sqrtf(vx * vx + vy * vy);
        if (r > 0) {  // the direction kept, the size from MOUSE_MIN up (past 1: as fast as it moved, to MOUSE_OVER)
            float t = r <= 1 ? mn + (1 - mn) * r : fminf(r, over);
            vx *= t / r, vy *= t / r;
        }
        sx = vx, sy = vy;
    }
    *ox = sx, *oy = sy;
}

// The mouse's share of the right stick (nn::hid units), when the game's camera isn't taking it itself
static void mouse_stick(int32_t *rx, int32_t *ry) {
    if (plat_now_ns() - atomic_load(&g_camera_asked_ns) < 100000000ull) return;  // (the camera has it: below)
    extern _Atomic uint64_t g_mouse_direct_ns;
    if (plat_now_ns() - atomic_load(&g_mouse_direct_ns) < 100000000ull) return;  // (the follow camera takes it directly)
    float x, y;
    mouse_tilt(&x, &y);
    float r = sqrtf(x * x + y * y);
    if (r > 1) x /= r, y /= r;  // (a stick's reach)
    *rx += (int32_t)lroundf(x * 32767), *ry += (int32_t)lroundf(y * 32767);
}

// The mouse for the game's camera, once per camera update (its several reads in one update come within a moment of
// each other and get the same): exactly the movement since the last update, as the tilt that turns the camera that
// far at 60 updates a second - no smoothing over time and no minimum, so a sideways movement stays sideways and the
// camera goes as far as the mouse did. The camera ignores a tilt under its threshold (0.3, the game's
// CameraPoserFollowLimitFunction::getRotateStickThreshold): a smaller movement is kept and given with the next ones
// once they add up past it (and forgotten after a pause), so slow movements turn the camera too.
#define CAMERA_THRESHOLD 0.32f
// The follow camera turned by the mouse directly (odyssey_120.c follow_update, #52): each camera update takes the
// horizontal movement since the last as degrees (MOUSE_DEG_PER_COUNT at 100% speed), added to that update's turn as it
// is - no easing, no threshold. While it does, the stick path below leaves the horizontal movement alone.
#define MOUSE_DEG_PER_COUNT 0.2f
_Atomic uint64_t g_mouse_direct_ns;  // the follow camera last took the mouse
bool input_mouse_direct(float *dh, float *dv) {
    *dh = *dv = 0;
    extern bool menu_input_captured(void);
    if (!(atomic_load(&mouse_held) || (host_test && g_settings.mouse_camera)) || menu_input_captured()) return false;
    uint64_t now = plat_now_ns();
    static uint64_t last;
    bool stale = now - last > 250000000ull;  // (after a pause: what piled up meanwhile is old)
    last = now;
    float cx = atomic_exchange(&mouse_acc_x, 0) / 16.0f, cy = atomic_exchange(&mouse_acc_y, 0) / 16.0f;
    atomic_store(&g_mouse_direct_ns, now);
    // Mouse smoothing (Controls, #123): each update's movement blended with the ones before (an exponential average:
    // the camera still turns as far in total, the steps between updates are evened out, later by a few updates)
    static float sx, sy;
    if (stale) { sx = sy = 0; return true; }
    float sm = g_settings.mouse_smoothing / 100.0f;
    if (sm > 0) {
        sx = sx * sm + cx * (1 - sm), sy = sy * sm + cy * (1 - sm);
        cx = sx, cy = sy;
    } else sx = sy = 0;
    float k = MOUSE_DEG_PER_COUNT * g_settings.mouse_sensitivity / 100.0f;
    *dh = -cx * k * (g_settings.mouse_invert_x ? -1 : 1);  // (the game's angle grows to the left)
    *dv = cy * MOUSE_DEG_PER_COUNT * g_settings.mouse_sensitivity_y / 100.0f * (g_settings.mouse_invert_y ? -1 : 1);
    return true;
}
// The mouse is turning the camera (held in the window, playing) and nothing else is: the right stick and its keys rest
bool input_mouse_has_camera(void) {
    extern bool menu_input_captured(void);
    if (!(atomic_load(&mouse_held) || (host_test && g_settings.mouse_camera)) || menu_input_captured()) return false;
    return abs(pad_rx) < 2000 && abs(pad_ry) < 2000 && !key_rx && !key_ry;
}
static void mouse_camera_frame(float *ox, float *oy) {
    static uint64_t last;
    static float fx, fy, cx, cy;  // this update's tilt; the counts not given yet
    uint64_t now = plat_now_ns();
    if (now - last > 6000000ull) {  // (a new update: more than 6 ms since the last read)
        if (now - last > 250000000ull) cx = cy = 0;  // (after a pause: what was left over is old)
        last = now;
        bool direct = now - atomic_load(&g_mouse_direct_ns) < 100000000ull;  // (horizontal: the follow camera's own)
        if (direct) cx = cy = 0;
        else cx += atomic_exchange(&mouse_acc_x, 0) / 16.0f, cy += atomic_exchange(&mouse_acc_y, 0) / 16.0f;
        static float full = 0;
        if (!full) { const char *f = getenv("ODYSSEY_MOUSE_FULL"); full = f && atof(f) > 0 ? (float)atof(f) : MOUSE_FULL; }
        float k = 60.0f / 100.0f / full;  // counts in a 60th of a second -> tilt
        float vx = cx * k * g_settings.mouse_sensitivity * (g_settings.mouse_invert_x ? -1 : 1);
        float vy = -cy * k * g_settings.mouse_sensitivity_y * (g_settings.mouse_invert_y ? -1 : 1);
        float r = sqrtf(vx * vx + vy * vy);
        static float over = 0;
        if (!over) { const char *o = getenv("ODYSSEY_MOUSE_OVER"); over = o && atof(o) >= 1 && atof(o) <= 40 ? (float)atof(o) : MOUSE_OVER; }
        if (r >= CAMERA_THRESHOLD) {
            if (r > over) {
                float rest = r - over < MOUSE_CARRY ? r - over : MOUSE_CARRY;  // (tilts carried to the next updates)
                cx *= rest / r, cy *= rest / r;
                vx *= over / r, vy *= over / r;
            } else cx = cy = 0;
            fx = vx, fy = vy;
        } else fx = fy = 0;  // (kept for the next update)
    }
    *ox = fx, *oy = fy;
}

// Sherm's aim speed per axis (#165): tools/odyssey_patches.py _sherm_aim calls it from TankStateHack::updateCamera with
// axis 0 (horizontal) or 1 (vertical); the factor scales the aim's velocity before it is added to the aim's angles.
float odyssey_sherm_aim(int axis) {
    int p = axis ? g_settings.sherm_aim_y : g_settings.sherm_aim_x;
    return (p < 25 ? 25 : p > 400 ? 400 : p) / 100.0f;
}

// ProjectCameraInput::calcInputStick(this, sead::Vector2f *out) (Odyssey; runtime/hle/hle_symbols.txt): the game's
// camera reads its stick here - the right stick as the player's camera functions make it
// (PlayerCameraFunction::calcCameraMoveInput(out, this->actor), what the game's own body does), and the mouse on top,
// with no stick's limit (mouse_camera_frame). (The poser's options - inverted axes - apply after it, as to the stick.)
extern bool odyssey_snapshot_mode(void);  // (odyssey_warp.c)
void hle__ZNK18ProjectCameraInput14calcInputStickEPN4sead7Vector2IfEE(Cpu *c) {
    uint64_t self = c->x[0], out = c->x[1];
    c->x[0] = out;
    c->x[1] = *(uint64_t *)(uintptr_t)(self + 8);  // (its actor)
    guest_call(c, guest_sym("_ZN20PlayerCameraFunction19calcCameraMoveInputEPN4sead7Vector2IfEEPKN2al9LiveActorE"));
    atomic_store(&g_camera_asked_ns, plat_now_ns());
    extern bool menu_input_captured(void);  // (runtime/ui/menu.mm: a menu has the controls)
    if (!out || menu_input_captured()) return;
    float x, y;
    mouse_camera_frame(&x, &y);
    float snap = odyssey_snapshot_mode() ? g_settings.snapshot_camera / 100.0f : 1;  // (#124)
    x *= snap, y *= snap;
    float *v = (float *)(uintptr_t)out;
    float stick_x = v[0], stick_y = v[1];
    // Stick speed (#111): the game's camera ignores the stick below 0.30 of its reach and turns in proportion to the
    // part above it, up to its top speed at full tilt (measured: 0.35 -> 11 deg in 2 s, 0.5 -> 43, 0.7 -> 86, 1.0 -> 151;
    // ODYSSEY_LOG_CAMERA_YAW). Scaling the whole value put 25% under that line (no turning at all) and 150% past full
    // tilt (no faster). The speed scales the part above 0.30 instead: below 100% the camera turns that much slower at
    // any tilt; above it, part tilts turn faster (full tilt stays the game's top speed).
    {
        const float dz = 0.30f;
        float m = sqrtf(v[0] * v[0] + v[1] * v[1]);
        if (m > dz) {
            float sx = snap * g_settings.stick_camera_x / 100.0f, sy = snap * g_settings.stick_camera_y / 100.0f;
            float ax = v[0] / m * (dz + sx * (m - dz)), ay = v[1] / m * (dz + sy * (m - dz));
            float n = sqrtf(ax * ax + ay * ay);
            if (n > 1.0f) ax /= n, ay /= n;  // (the game's own top speed)
            v[0] = ax, v[1] = ay;
        }
        if (g_settings.stick_camera_invert_x) v[0] = -v[0];
        if (g_settings.stick_camera_invert_y) v[1] = -v[1];
    }
    v[0] += x, v[1] += y;
    static int lm = -1, n;
    if (lm < 0) lm = getenv("ODYSSEY_LOG_MOUSE") != NULL;
    if (lm && (x || y) && n++ % 20 == 0) LOG("[input] mouse camera: camera stick %.2f %.2f\n", v[0], v[1]);
    static int camera_trace = -1;
    static unsigned camera_samples;
    if (camera_trace < 0) camera_trace = getenv("ODYSSEY_LOG_CAMERA") != NULL;
    if (camera_trace && (stick_x || stick_y || x || y) && camera_samples++ % 20 == 0)
        LOG("[camera-input] stick %.4f %.4f mouse %.4f %.4f result %.4f %.4f\n", stick_x, stick_y, x, y, v[0], v[1]);
}

// Main thread, every pass of the window's event loop: the pointer is held while the game has it (the window in front,
// no menu / name entry / installer up, the setting on); otherwise it is free and shown as usual.
extern bool menu_input_captured(void);  // runtime/ui/menu.mm: overlay menu or name entry up (it has the keys / pad)
void input_mouse_window(SDL_Window *w) {
#ifdef _WIN32
    haptics_apply_pending();
#endif
    input_cappy_service(input_primary_id());
    bool want = w && g_settings.mouse_camera && !host_test && !menu_input_captured() && SDL_GetKeyboardFocus() == w &&
                !in_game_menu();  // (in the game's menus the pointer is free: it points at their items)
    if (want == SDL_GetWindowRelativeMouseMode(w)) { mouse_held = want; return; }
    if (!SDL_SetWindowRelativeMouseMode(w, want)) {
        static int nlog;
        if (nlog++ < 3) LOG("[input] mouse camera: relative mode %s failed: %s\n", want ? "on" : "off", SDL_GetError());
        return;
    }
    mouse_held = want;
    mouse_forget();
    atomic_store(&pointer_mode_ns, plat_now_ns());
    static int nlog;
    if (nlog++ < 8) LOG("[input] mouse camera: pointer %s\n", want ? "held (moves the camera)" : "free");
}

// Forget held keys (the menu took focus) and the controller's buttons as the game last had them: a button let go while
// a menu had the controller never told the game (its release went to the menu). Owner on the Steam Deck, 2026-12-11:
// back out of Options > PC Settings and it opened again - the A press that opened it was still "held" for the game,
// and came back as a new press on the PC Settings row when the page closed. What is still held now stays away from
// the game until it is let go.
void input_reset(void) {
    memset(keys_down, 0, sizeof keys_down);
    recompute_keyboard();
    pad_held_back = read_pad_host();
    atomic_store(&pad_buttons, 0);
    recompute_pad();
    atomic_store(&pending_presses, 0);
    atomic_store(&shake_pad_down, false);
    atomic_store(&walk_pad_down, false);
    input_cappy_reset_presses();
    mouse_forget();
}

volatile int g_debug_frame_request;  // F9: dump the next frame's passes (build/pass_*.png) + draw log

// Events a test pushes (ODYSSEY_HOST_INPUT type: / sdlkey: / sdlpad:) carry this device id: they go the whole way, menu first.
#define TEST_DEVICE 0x7E57u
static bool test_event(const SDL_Event *e) {
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: return e->key.which == TEST_DEVICE;
    case SDL_EVENT_TEXT_INPUT: return e->text.windowID == TEST_DEVICE;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
        return e->gbutton.which == TEST_DEVICE || input_cappy_test_device(e->gbutton.which);
    case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_REMOVED: return input_cappy_test_device(e->gdevice.which);
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: return input_cappy_test_device(e->gaxis.which);
    case SDL_EVENT_MOUSE_MOTION: return e->motion.which == TEST_DEVICE;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: return e->button.which == TEST_DEVICE;
    default: return false;
    }
}

// Scripted test runs ignore the user's own input (a key or stick touched while a test drives Link spoils it):
// ODYSSEY_NO_USER_INPUT=1, on by default whenever ODYSSEY_INPUT / ODYSSEY_DOORJUMP_TEST / ODYSSEY_PLACE is set
// (or ODYSSEY_HOST_INPUT / ODYSSEY_BIND_TEST; ODYSSEY_NO_USER_INPUT=0 lets it through again).
bool input_user_blocked(const SDL_Event *e) {
    static int on = -1;
    if (on < 0) {
        const char *v = getenv("ODYSSEY_NO_USER_INPUT");
        on = v ? atoi(v) != 0 : (getenv("ODYSSEY_INPUT") || getenv("ODYSSEY_DOORJUMP_TEST") || getenv("ODYSSEY_PLACE") ||
                                 getenv("ODYSSEY_HOST_INPUT") || getenv("ODYSSEY_BIND_TEST"));
        if (on) LOG("[input] scripted run: keyboard, mouse and controllers ignored\n");
    }
    if (!on) return false;
    if (test_event(e)) return false;  // (ODYSSEY_HOST_INPUT type: / sdlkey: / sdlpad: - the test's own presses)
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: case SDL_EVENT_TEXT_INPUT: case SDL_EVENT_TEXT_EDITING:
    case SDL_EVENT_MOUSE_MOTION: case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
    case SDL_EVENT_MOUSE_WHEEL:
    case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_AXIS_MOTION: case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: case SDL_EVENT_JOYSTICK_ADDED: case SDL_EVENT_JOYSTICK_AXIS_MOTION:
    case SDL_EVENT_JOYSTICK_BUTTON_DOWN: case SDL_EVENT_JOYSTICK_BUTTON_UP:
        return true;
    default:
        return false;
    }
}

// Controller family for the button prompts (runtime/nvn/texpatch.c): 0 Nintendo / other / none, 1 Xbox, 2 PlayStation.
// ODYSSEY_PAD_TYPE=xbox|playstation|nintendo pretends one is attached (tests).
static _Atomic int pad_family;
// The style the game is told player 1 holds: a Pro Controller (FullKey, 1) - unless the active controller is a pair
// of Joy-Cons (SDL combines them into one gamepad): then JoyDual (4), so the game's own text and motion are a Joy-Con
// pair's. A single Joy-Con stays FullKey (SDL turns it sideways into a small full controller). The game hears of a
// change through its style set update event. ODYSSEY_PAD_STYLE=dual|fullkey forces one (tests).
static _Atomic uint32_t pad_style = 1;
static void note_style(void) {
    static int env = -2;
    if (env == -2) {
        const char *e = getenv("ODYSSEY_PAD_STYLE");
        env = !e ? -1 : !strcmp(e, "dual") ? 4 : 1;
    }
    // (Controls > Controller type, #145: Two Joy-Cons for the down throw and the Joy-Con pictures with any controller)
    uint32_t st = env >= 0 ? (uint32_t)env : g_settings.controller_style == 2 ? 4u : g_settings.controller_style == 1 ? 1u
                : pad && SDL_GetGamepadType(pad) == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR ? 4u : 1u;
    if (st == atomic_exchange(&pad_style, st)) return;
    LOG("[input] the game sees %s\n", st == 4 ? "a pair of Joy-Cons" : "a Pro Controller");
    input_cappy_style_changed();
}
void input_controller_style_changed(void) { note_style(); }  // (the menu, Controller type)
static _Atomic int pad_hint;  // HINT_PAD_*: whose name the game's lines say (hle/odyssey_hints.c, #149)
static void note_family(void) {
    int f = input_controller_family(pad);
    if (f != pad_family) LOG("[input] button prompts: %s controller\n", f == 1 ? "Xbox" : f == 2 ? "PlayStation" : "Nintendo / other");
    pad_family = f;
    SDL_GamepadType t = pad ? SDL_GetGamepadType(pad) : SDL_GAMEPAD_TYPE_UNKNOWN;
    pad_hint = t == SDL_GAMEPAD_TYPE_PS5 ? HINT_PAD_DUALSENSE : t == SDL_GAMEPAD_TYPE_PS4 ? HINT_PAD_DUALSHOCK
             : t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT ||
               t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR ? HINT_PAD_NINTENDO
             : pad && SDL_GetGamepadVendor(pad) == 0x28DE && SDL_GetGamepadProduct(pad) == 0x1205 ? HINT_PAD_DECK : HINT_PAD_OTHER;
    note_style();
}
int input_pad_family(void) {
    static int env = -2;
    if (env == -2) {
        const char *e = getenv("ODYSSEY_PAD_TYPE");
        env = !e ? -1 : !strcmp(e, "xbox") ? 1 : !strcmp(e, "playstation") || !strcmp(e, "ps") ? 2 : 0;
    }
    return env >= 0 ? env : pad_family;
}

// ---------------------------------------------------------------- motion (the game's six-axis sensor)
// Odyssey reads the controller's motion for its motion moves (a shake throws the cap at a homing target, spins,
// tilting): nn::hid GetSixAxisSensorStates. It comes from the active controller's gyro and accelerometer (SDL),
// turned into the Switch's axes and units (as Switch emulators do: acceleration in G, rotation in turns a second,
// the angle and orientation integrated from it). Controls tab "Motion controls" (`motion` in settings.ini).
static pthread_mutex_t motion_lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct {
    bool on;              // the active pad has a gyro or an accelerometer
    float accel[3], gyro[3], angle[3], dir[9];
    uint64_t gyro_ns;     // the last gyro sample's time (sensor clock)
    int64_t sampling;
    uint64_t last_read_ns;
    MotionGate gate;
    MotionBias bias;
    uint64_t calibrate_until_ns;  // (Calibrate gyro: learning the offset at rest until then)
    bool calibrated;
    bool has_gyro;
    float err_i[3];               // (the orientation filter's integral term)
    // The Switch's sensor history: the hid service samples the controller every 5 ms (200 Hz) and the game reads
    // the last 16 states each frame (Odyssey asks for 16), each with its sampling number - a flick between two frames
    // is in it. Filled at the sensor's own clock while it sends (motion_event), else at the game's (hid_sixaxis_states).
    struct { float f[18]; int64_t sampling; } hist[32];
    int hist_n, hist_head;
    uint64_t tick_sensor_ns, last_push_ns;
    unsigned shake_ticks;
} Motion;
#define MOTION_REST {.dir = {1, 0, 0, 0, 1, 0, 0, 0, 1}, .gate.last = {[2] = -1, [9] = 1, [13] = 1, [17] = 1}}
// One for each hand that moves by itself (#299): a pair of Joy-Cons has two sensors, and the game tells a throw with one
// hand from one with both by them; player two's Cappy has his own. (While both hands got the right Joy-Con's motion, the
// left one did nothing and every throw was one with both hands: never a plain one.)
enum { M_MARIO, M_MARIO_LEFT, M_CAPPY, M_CAPPY_LEFT, M_COUNT };
static Motion g_mots[M_COUNT] = {MOTION_REST, MOTION_REST, MOTION_REST, MOTION_REST};
static _Thread_local Motion *g_mot = &g_mots[M_MARIO];  // (the one this thread works on: set back to Mario's after)
#define mot (*g_mot)
static bool mot_cappy(void) { return g_mot >= &g_mots[M_CAPPY]; }

#define MOTION_TICK_NS 5000000ull  // (200 Hz, as the Switch's)
// The Shake button / key shaking now (or a homing throw's short shake). While it does, the motion states come from the
// game's clock alone, 200 a second as without a gyro: with a gyro controller they came at the sensor's clock, in its
// Bluetooth bursts, mixed with the game's clock whenever the sensor went quiet for 20 ms - one counter flipped the shake
// every third state of either, so the 15 ms rhythm the game takes for a spin came out uneven (#204: the spin 20% of the
// time; #168: holding it rolled less and less). Without a gyro (the clock that worked) nothing changes.
static _Atomic uint64_t flick_inject_until_ns;  // (the spin throw button: a sideways flick until then - motion_push)
static _Atomic uint64_t upflick_inject_until_ns;  // (the up throw button: an upward flick until then)
static _Atomic uint64_t downflick_inject_until_ns;  // (the down throw button: a downward flick until then)
static bool shake_held(uint64_t now) {
    if (mot_cappy()) return input_cappy_shake() && !g_settings.shake_homing;
    return (!g_settings.shake_homing && (atomic_load(&shake_pad_down) || bound_key(g_settings.motion_shake_key))) ||
           now < atomic_load(&shake_inject_until_ns) || now < atomic_load(&flick_inject_until_ns) ||
           now < atomic_load(&upflick_inject_until_ns) || now < atomic_load(&downflick_inject_until_ns);
}
// One 5 ms state into the history (motion_lock held): the readings now, through the menu gate, or the shake
static void motion_push(uint64_t now) {
    float f[18] = {0};
    bool live = mot.on && g_settings.motion && !menu_input_captured();
    if (live) {
        memcpy(f, mot.accel, 12);
        // Shake threshold (Controls, #107): the controller's own rumble (hidden moons) shook it hard enough for the game
        // to throw Cappy. The jolt - what the accelerometer reads beyond gravity, where the orientation puts it - is
        // passed on only past the threshold, less the threshold (a soft step, no jump at the edge).
        float th = g_settings.motion_shake_threshold / 10.0f;
        if (th > 0) {
            float gv[3] = {-mot.dir[6], -mot.dir[7], -mot.dir[8]}, d[3], dn = 0;
            for (int i = 0; i < 3; i++) d[i] = f[i] - gv[i], dn += d[i] * d[i];
            dn = sqrtf(dn);
            float k = dn > th ? (dn - th) / dn : 0;
            for (int i = 0; i < 3; i++) f[i] = gv[i] + d[i] * k;
        }
        memcpy(f + 3, mot.gyro, 12);
        memcpy(f + 6, mot.angle, 12);
        // The direction as nn::hid has it: its rows the controller's X, Y and Z axes in the world - the transpose of
        // mot.dir (controller -> world: its columns are those axes, as rotate_dir turns it and the gravity correction
        // reads it). It was handed over as it is, the opposite rotation: through binoculars the view turned left when
        // the controller turned right (#53). Savage Wind Recomp (MIT; BOTW's motion aiming through the same nn::hid
        // states, motion.c fill: dir[i][k] = m[k][i]) hands it over transposed, and its aiming works.
        // ODYSSEY_MOTION_DIR_ROWS=0: as before (untransposed).
        static int rows = -1;
        if (rows < 0) { const char *e = getenv("ODYSSEY_MOTION_DIR_ROWS"); rows = !e || atoi(e) != 0; }
        if (rows) {
            for (int i = 0; i < 3; i++)
                for (int k = 0; k < 3; k++) f[9 + i * 3 + k] = mot.dir[k * 3 + i];
        } else memcpy(f + 9, mot.dir, 36);
        // (an identity direction means "no data" to the game - Savage Wind: lying exactly flat and facing ahead, turn it
        // a hair)
        if (f[9] == 1 && f[13] == 1 && f[17] == 1 && !f[10] && !f[11] && !f[12] && !f[14] && !f[15] && !f[16])
            f[10] = 1e-6f, f[12] = -1e-6f;
        // Left and right the other way round, as one consistent mirror (#53): looking around through binoculars turned
        // the view left when the controller turned right - up and down were right (the owner's Steam Deck 2026-11-19,
        // and the reporter's DualSense and Direwolf 3). Invert gyro Y fixed the direction but felt jerky: flipping one
        // turn rate alone isn't a rotation, and the gravity correction fought it. Here the whole frame the game gets is
        // mirrored across its y axis: the accelerometer's y, the turn rates and angles about x and z, and the
        // orientation conjugated (M R M, M = diag(1, -1, 1)) - still a rotation, so nothing fights. (Across x instead -
        // the first try on the Deck - fixed left / right but turned up / down the other way and tilted the view while
        // turning: the binoculars look along the game's x axis.)
        // ODYSSEY_MOTION_MIRROR=0: as before.
        // (Mirrors were tried first on the Deck: across x - up / down reversed, turning tilted the view; across y -
        // turning wobbled up and down, and the flipped accelerometer made every movement throw Cappy.) Now only the
        // orientation is converted, the way Switch emulators hand it to games (yuzu MotionInput::GetOrientation: its
        // orientation starts turned half a turn about z; the quaternion's parts reordered x' = -y, y' = -x, z' = -w,
        // w' = -z; its matrix taken by columns; the z cross terms negated). Worked through, that is the transpose
        // mirrored across y: D = My R^T My, My = diag(1, -1, 1) - turning about the controller's long axis (left /
        // right with it held up, as through binoculars) the other way, the rest unchanged, at rest the identity as
        // before. The accelerometer and the turn rates stay as they were.
        // NOT SOLVED - off by default, the motion the game gets is as before. On the owner's Deck (2026-11-19), with
        // the binoculars, the tries gave: x mirror (accel x, rates y z, dir M R M) - up/down reversed, turning tilted;
        // y mirror (accel y, rates x z, dir) - left/right right but wobbling, and every move threw Cappy; dir only
        // My R^T My - as before (left/right reversed, smooth); Mz R^T Mz - left/right right, up/down reversed;
        // My R My - up/down right, left/right jumpy; rate about y only (try 6) - the two directions swapped and a
        // throw at the start. ODYSSEY_MOTION_MIRROR=1 with ODYSSEY_MOTION_TRY=6/7/8 for the next round.
        static int conv = -1;
        if (conv < 0) { const char *e = getenv("ODYSSEY_MOTION_MIRROR"); conv = e && atoi(e) != 0; }
        if (conv) {
            static int mode = -1;  // (ODYSSEY_MOTION_TRY=<n>: which flip, while it is tested on the Deck)
            if (mode < 0) mode = getenv("ODYSSEY_MOTION_TRY") ? atoi(getenv("ODYSSEY_MOTION_TRY")) : 6;
            if (mode == 6) f[4] = -f[4];  // the turn rate about the long axis only
            else if (mode == 7) f[5] = -f[5];  // the turn rate about the face's axis only
            else if (mode == 8) f[4] = -f[4], f[7] = -f[7];  // ... and its angle
        }
    } else {
        f[2] = -1;  // (no motion: a controller lying still, so the game sees no shake)
        f[9] = f[13] = f[17] = 1;
    }
    // Preserve the last pose rather than injecting a sudden gravity/orientation change when the menu takes control;
    // discard menu movement on resume.
    motion_gate_sample(&mot.gate, f, !live, now);
    // The shake button / key (Controls: Shake button, Shake key - #39, #27): while held, the controller is shaken hard
    // up and down (+-3.5 G, the direction flipping every 15 ms) - the game's motion cap throw, spin and shake moves -
    // with or without a gyro, and with Motion controls off.
    // (Homing throw - Controls, shake_homing, #137: the button and key don't shake by themselves; fill_state throws
    // Cappy and then asks for a short shake here, which with Cappy out is the homing attack)
    bool held = shake_held(now);
    if (held && !menu_input_captured()) {
        // The game's motion (al::JoyPadAccelPoseAnalyzer, 1.0.0 0x8656e0): a swing is the acceleration's rise, gravity
        // taken out through the controller's pose; its direction - which throw it is - is the turn rate averaged over
        // six states, (-y, -x) turned by the pose's roll (calcHistory 0x864b80, PlayerInput::getSwingThrowDir /
        // isThrowTypeLeftRight / isThrowTypeRolling): a turn about y is sideways (the spin throw), about x up / down,
        // none at all a plain throw. The shake turned about z only, its sign flipping every 15 ms - a direction of zero:
        // mostly plain throws, a spin only when the real gyro's noise tipped it (#204, #145), and the real pose (how the
        // controller was held) turned it into an up throw. Now the pose is held at rest while it shakes, and the spin
        // throw button flicks: the same shake (the swing), turning steadily about y.
        // (the Shake button: a shake again - up and down, turning about z, no direction - as before 1.0.10. 1.0.10-1.2.0
        // gave it the spin throw's sideways turn, and held, that turn read as one long swing: one roll or one throw per
        // press instead of a roll after roll while held (#168), and it did what the Spin throw button does (#145, #204).
        // The spin throw is the Spin throw button's. ODYSSEY_SHAKE_FLICK=1: the Shake button turns sideways, as 1.0.10.)
        static int shake_flick = -1;
        if (shake_flick < 0) shake_flick = getenv("ODYSSEY_SHAKE_FLICK") && atoi(getenv("ODYSSEY_SHAKE_FLICK"));
        bool flick = now < atomic_load(&flick_inject_until_ns) || shake_flick;
        // (the up throw button, #145: the same swing turning about x - up / down; ODYSSEY_UP_TURN=<rate>: its rate, tests)
        static float up_turn = 0;
        if (up_turn == 0) up_turn = getenv("ODYSSEY_UP_TURN") ? (float)atof(getenv("ODYSSEY_UP_TURN")) : 4.0f;  // (tested: +4 Cappy straight up; -4 a spin)
        // (the down throw button: the other way about x - the game's down throw, from two Joy-Cons only: tested,
        // -4 with ODYSSEY_PAD_STYLE=dual threw Cappy down to roll on the ground; as a Pro Controller, a spin)
        bool downflick = now < atomic_load(&downflick_inject_until_ns);
        bool upflick = !downflick && now < atomic_load(&upflick_inject_until_ns);
        // (1.2.5's shake, kept: a 30 ms turn before the shake's rise, then stillness - tried for #204 on 2026-12-06 -
        // left in-air presses with no throw at all, keyboard and gyro alike; the game reads a turn before the rise as
        // the swing's end. Measure any change here with 3+ runs of the spin test: see the motion-swing notes.)
        // Held, the Shake button shakes in bursts, 100 ms on and 100 ms still, as a hand does (#168): the game takes a
        // swing from the rise of the acceleration's size - its average over six updates against the six before
        // (calcHistory's last part, 0x864ed0; update, 0x86594c: above a threshold, until it stops rising). Shaken at one
        // strength, up or down alike, it rises once, as the button goes down: one roll, one throw per press. (A real
        // pad's pose, or a late frame, now and then made a second one: rolls that came and went with each load.)
        // ODYSSEY_SHAKE_STEADY=1: at one strength, as before.
        static int steady = -1;
        if (steady < 0) steady = getenv("ODYSSEY_SHAKE_STEADY") && atoi(getenv("ODYSSEY_SHAKE_STEADY")) != 0;
        unsigned tick = mot.shake_ticks++;
        bool still = !steady && !flick && !upflick && !downflick && now >= atomic_load(&shake_inject_until_ns) && tick / 20 % 2;
        bool flip = (tick / 3) & 1;
        f[0] = 0, f[1] = still ? 0 : flip ? 3.5f : -3.5f, f[2] = -1;
        f[3] = upflick ? up_turn : downflick ? -up_turn : 0, f[4] = upflick || downflick ? 0 : flick ? 4.0f : 0,
        f[5] = upflick || downflick || flick || still ? 0 : flip ? 1.5f : -1.5f;
        // (Tests for #204 / #168 - the Spin throw button with a gyro controller gives fewer spins than the keyboard:
        // ODYSSEY_SHAKE_KEEP_POSE=1 keeps the controller's real pose while it shakes, where the level one below replaces
        // it - a flat controller reads (-1, -1, 1) as the game has it, so the pose turns half a turn as the swing begins -
        // with the turn angles at 0 (ODYSSEY_SHAKE_ZERO_ANGLE=0: the angles kept). Not on by default: measured
        // 2026-12-04 with ODYSSEY_MOTION_TEST's flat pad, the Spin throw key 10 times at 60 FPS, single runs vary too much
        // to tell - the real pose 3, 3, 3, 7 and 8 spins, the level one 3 and 6, the keyboard 8 to 9; at 120 FPS 9 either
        // way. The motion the game got was the same in good and bad runs (ODYSSEY_LOG_SIXAXIS=1); what differed was frame
        // pacing - frames of 33 ms that hand the game 7 states at once.)
        static int keep_pose = -1;
        if (keep_pose < 0) keep_pose = getenv("ODYSSEY_SHAKE_KEEP_POSE") && atoi(getenv("ODYSSEY_SHAKE_KEEP_POSE")) != 0;
        bool keep = keep_pose != 0;
        static int zero_angle = -1;
        if (zero_angle < 0) zero_angle = !getenv("ODYSSEY_SHAKE_ZERO_ANGLE") || atoi(getenv("ODYSSEY_SHAKE_ZERO_ANGLE")) != 0;
        if (keep && zero_angle) f[6] = f[7] = f[8] = 0;
        if (!keep) {
            f[6] = f[7] = f[8] = 0;
            for (int i = 0; i < 9; i++) f[9 + i] = i % 4 == 0 ? 1.0f : 0.0f;
            f[10] = 1e-6f, f[12] = -1e-6f;  // (exactly the identity reads as "no data": see above)
        }
    } else mot.shake_ticks = 0;
    mot.hist_head = (mot.hist_head + 1) % 32;
    memcpy(mot.hist[mot.hist_head].f, f, sizeof f);
    mot.hist[mot.hist_head].sampling = ++mot.sampling;
    if (mot.hist_n < 32) mot.hist_n++;
    mot.last_push_ns = now;
}

void input_motion_settle(void) {
    pthread_mutex_lock(&motion_lock);
    for (int i = 0; i < M_COUNT; i++) motion_gate_settle(&g_mots[i].gate, plat_now_ns()), g_mots[i].gyro_ns = 0;
    pthread_mutex_unlock(&motion_lock);
}

// Calibrate gyro (Controls tab, #53): the controller lies still for 2 s; the offset its gyro reports at rest is learned
// (as at every settle, motion_bias_sample) from scratch, then kept in settings.ini (motion_gyro_bias).
// input_motion_calibration: 0 none, 1 running, 2 done, -1 this controller has no gyro.
void input_motion_calibrate(void) {
    pthread_mutex_lock(&motion_lock);
    uint64_t now = plat_now_ns();
    for (g_mot = &g_mots[M_MARIO_LEFT]; g_mot >= g_mots; g_mot--) {  // (the left Joy-Con's too, for this session)
        memset(&mot.bias, 0, sizeof mot.bias);
        motion_gate_settle(&mot.gate, now);
        mot.gate.settle_until_ns = now + 2000000000ull;
        mot.calibrate_until_ns = now + 2000000000ull;
        mot.calibrated = false;
    }
    g_mot = &g_mots[M_MARIO];
    pthread_mutex_unlock(&motion_lock);
}
int input_motion_calibration(void) {
    pthread_mutex_lock(&motion_lock);
    int r = !mot.on ? -1 : mot.calibrate_until_ns ? 1 : mot.calibrated ? 2 : 0;
    pthread_mutex_unlock(&motion_lock);
    return r;
}

// A hand's motion from the start (motion_lock held)
static void motion_begin(int which, bool accel, bool gyro) {
    g_mot = &g_mots[which];
    mot.on = accel || gyro;
    memset(mot.accel, 0, sizeof mot.accel);
    mot.accel[2] = -1;  // (at rest, lying flat)
    memset(mot.gyro, 0, sizeof mot.gyro);
    memset(mot.angle, 0, sizeof mot.angle);
    static const float id[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    memcpy(mot.dir, id, sizeof id);
    mot.gyro_ns = 0;
    motion_gate_init(&mot.gate);
    memset(&mot.bias, 0, sizeof mot.bias);
    if (which == M_MARIO) memcpy(mot.bias.bias, g_settings.motion_gyro_bias, sizeof mot.bias.bias);  // (a saved calibration, else 0)
    motion_gate_settle(&mot.gate, plat_now_ns());
    mot.has_gyro = gyro;
    memset(mot.err_i, 0, sizeof mot.err_i);
    mot.tick_sensor_ns = 0;
    g_mot = &g_mots[M_MARIO];
}
static bool sensor_on(SDL_Gamepad *p, SDL_SensorType t) { return p && SDL_GamepadHasSensor(p, t) && SDL_SetGamepadSensorEnabled(p, t, true); }
// Player two's controller (hle/input_players.c, the event thread); NULL: none
void input_cappy_motion(SDL_Gamepad *p) {
    bool a = sensor_on(p, SDL_SENSOR_ACCEL), g = sensor_on(p, SDL_SENSOR_GYRO);
    bool la = sensor_on(p, SDL_SENSOR_ACCEL_L), lg = sensor_on(p, SDL_SENSOR_GYRO_L);
    pthread_mutex_lock(&motion_lock);
    motion_begin(M_CAPPY, a, g);
    motion_begin(M_CAPPY_LEFT, la, lg);
    pthread_mutex_unlock(&motion_lock);
    if (p) LOG("[cappy] motion: %s%s\n", g ? "gyro" : a ? "accelerometer" : "none on this controller", lg ? ", both Joy-Cons" : "");
}

static void motion_open(void) {
    if (motion_src_id == DSU_JOYSTICK_ID) return;  // don't clobber an active DSU motion stream on pad events (#156)
    bool a = false, g = false;
    SDL_Gamepad *src = pad;
    // (Steam's virtual controller: it lists a gyro and an accelerometer but sends zeros - the owner's Deck 2026-11-19)
    bool virt = pad && SDL_GetGamepadSteamHandle(pad) != 0;
    if (pad && (virt || !SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO)) && steam_motion_unhidden) {
        int n = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&n);
        for (int i = 0; i < n; i++)
            if (motion_only_id(ids[i])) {
                SDL_Gamepad *d = SDL_GetGamepadFromID(ids[i]);
                if (!d) d = SDL_OpenGamepad(ids[i]);
                if (d && SDL_GamepadHasSensor(d, SDL_SENSOR_GYRO)) { src = d; break; }
            }
        SDL_free(ids);
    }
    if (src) {
        a = sensor_on(src, SDL_SENSOR_ACCEL), g = sensor_on(src, SDL_SENSOR_GYRO);
    }
    bool la = sensor_on(src, SDL_SENSOR_ACCEL_L), lg = sensor_on(src, SDL_SENSOR_GYRO_L);  // (a pair: the right one is the plain sensor)
    motion_src_id = src ? SDL_GetGamepadID(src) : 0;
    if (src && src != pad) pad_hint = HINT_PAD_DECK;
    if (src && src != pad) LOG("[input] motion: from %s (the Steam Deck's own controller; Steam Input's has no gyro)\n",
                               SDL_GetGamepadName(src));
    pthread_mutex_lock(&motion_lock);
    motion_begin(M_MARIO, a, g);
    motion_begin(M_MARIO_LEFT, la, lg);
    pthread_mutex_unlock(&motion_lock);
    if (pad) LOG("[input] motion: %s%s%s%s\n", a ? "accelerometer" : "", a && g ? " and " : "", g ? "gyro" : a ? "" : "none on this controller",
                 la || lg ? ", both Joy-Cons" : "");
}

// ODYSSEY_HINT_PAD=dualsense|dualshock|deck|pro|other: as with that controller, with a gyro; xbox: without one (tests)
int input_hint_pad(bool *motion, bool *keys, bool *game) {
    static int env = -2;
    if (env == -2) {
        static const char *const names[] = {"other", "pro", "dualsense", "dualshock", "deck", "xbox"};
        const char *e = getenv("ODYSSEY_HINT_PAD");
        env = -1;
        for (int i = 0; e && i < 6; i++) if (!strcmp(e, names[i])) env = i;
    }
    int p = g_settings.prompts;
    *motion = env >= 0 ? env < 5 : mot.on && g_settings.motion;
    *keys = env < 0 && (p == PROMPTS_KEYBOARD || ((p == PROMPTS_AUTO) && (kbprompts_on_keyboard() || !motion_src_id)));
    *game = p == PROMPTS_SWITCH || pad_style != 1;
    return env >= 0 ? env % 5 : pad_hint;
}

// A rotation of the orientation by w (radians) about each axis: R' = R * exp([w]x) (Rodrigues), kept orthonormal
static void rotate_dir(float *R, const float w[3]) {
    float th = sqrtf(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    if (th < 1e-9f) return;
    float k[3] = {w[0] / th, w[1] / th, w[2] / th}, c = cosf(th), s = sinf(th), t = 1 - c;
    float M[9] = {t * k[0] * k[0] + c,        t * k[0] * k[1] - s * k[2], t * k[0] * k[2] + s * k[1],
                  t * k[0] * k[1] + s * k[2], t * k[1] * k[1] + c,        t * k[1] * k[2] - s * k[0],
                  t * k[0] * k[2] - s * k[1], t * k[1] * k[2] + s * k[0], t * k[2] * k[2] + c};
    float o[9];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) o[i * 3 + j] = R[i * 3] * M[j] + R[i * 3 + 1] * M[3 + j] + R[i * 3 + 2] * M[6 + j];
    for (int i = 0; i < 3; i++) {  // (Gram-Schmidt on the rows)
        float *a = o + i * 3;
        for (int j = 0; j < i; j++) {
            float *b = o + j * 3, d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
            for (int q = 0; q < 3; q++) a[q] -= d * b[q];
        }
        float n = sqrtf(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
        if (n > 1e-6f) for (int q = 0; q < 3; q++) a[q] /= n;
    }
    memcpy(R, o, sizeof o);
}

// Motion from a DSU server (#156, hle/dsu.c): its samples arrive as sensor events from DSU_JOYSTICK_ID. The first one
// makes it the motion source (the controller's own sensors switched off); SDL_SENSOR_INVALID from it (the server quiet
// for a second, or the setting off) gives the controller's own back (motion_open).
static void motion_use_dsu(void) {
    if (motion_src_id && motion_src_id != DSU_JOYSTICK_ID) {
        SDL_Gamepad *g = SDL_GetGamepadFromID(motion_src_id);
        if (g) SDL_SetGamepadSensorEnabled(g, SDL_SENSOR_ACCEL, false), SDL_SetGamepadSensorEnabled(g, SDL_SENSOR_GYRO, false);
    }
    motion_src_id = DSU_JOYSTICK_ID;
    pthread_mutex_lock(&motion_lock);
    motion_begin(M_MARIO, true, true);
    motion_begin(M_MARIO_LEFT, false, false);  // (both hands get the server's)
    pthread_mutex_unlock(&motion_lock);
    LOG("[input] motion: from the DSU server\n");
}

static void motion_event(const SDL_GamepadSensorEvent *e) {
    bool dsu = e->which == DSU_JOYSTICK_ID, left = e->sensor == SDL_SENSOR_ACCEL_L || e->sensor == SDL_SENSOR_GYRO_L;
    bool cappy = !dsu && e->which && e->which == input_cappy_id() && e->which != motion_src_id;
    if (!cappy && ((!pad && !dsu) || !motion_src_id || motion_src_id != e->which)) return;
    int sensor = e->sensor == SDL_SENSOR_ACCEL_L ? SDL_SENSOR_ACCEL : e->sensor == SDL_SENSOR_GYRO_L ? SDL_SENSOR_GYRO : e->sensor;
    if (!dsu && !cappy && e->sensor == SDL_SENSOR_ACCEL && motion_src_id != SDL_GetGamepadID(pad) && !e->data[0] && !e->data[1] && !e->data[2])
        steam_deck_imu_on();  // (the Deck's own controller under Steam Input, its sensor switched off by Steam)
    const float G = SDL_STANDARD_GRAVITY, TURN = 6.28318531f;
    pthread_mutex_lock(&motion_lock);
    g_mot = &g_mots[(cappy ? M_CAPPY : M_MARIO) + left];
    // SDL: x right, y up, z toward the player (m/s^2, rad/s). The Switch: x = -x, y = z, z = -y (a mirror: the
    // rotation's axes the other way round)
    if (menu_input_captured()) mot.gate.blocked = true;
    if (sensor == SDL_SENSOR_ACCEL) {
        mot.accel[0] = -e->data[0] / G, mot.accel[1] = e->data[2] / G, mot.accel[2] = -e->data[1] / G;
        for (int i = 0; i < 3; i++) mot.accel[i] = fmaxf(-7.0f, fminf(7.0f, mot.accel[i]));  // (the sensor's range)
    } else if (sensor == SDL_SENSOR_GYRO) {
        float g[3] = {e->data[0], -e->data[2], e->data[1]};  // rad/s
        for (int i = 0; i < 3; i++) mot.gyro[i] = fmaxf(-5.0f, fminf(5.0f, g[i] / TURN));
        uint64_t host_now = plat_now_ns();
        motion_bias_sample(&mot.bias, mot.accel, mot.gyro, host_now < mot.gate.settle_until_ns, host_now);
        if (mot.calibrate_until_ns && host_now >= mot.calibrate_until_ns) {  // (Calibrate gyro: the learned offset kept)
            mot.calibrate_until_ns = 0;
            if (g_mot == &g_mots[M_MARIO]) memcpy(g_settings.motion_gyro_bias, mot.bias.bias, sizeof mot.bias.bias);
            mot.calibrated = true;
            LOG("[input] motion: gyro calibrated, offset %.4f %.4f %.4f turns/s\n", mot.bias.bias[0], mot.bias.bias[1],
                mot.bias.bias[2]);
        }
        // (#53) Invert gyro X / Y: pitch (tilting forward / back: the Switch's x) and yaw (turning: its z) the other way
        if (g_settings.motion_invert_x) mot.gyro[0] = -mot.gyro[0];
        if (g_settings.motion_invert_y) mot.gyro[2] = -mot.gyro[2];
        // a controller at rest reports 0 (the noise left after the offset, under 0.007 turns/s: as Switch emulators)
        if (mot.gyro[0] * mot.gyro[0] + mot.gyro[1] * mot.gyro[1] + mot.gyro[2] * mot.gyro[2] < 0.007f * 0.007f)
            memset(mot.gyro, 0, sizeof mot.gyro);
        // Gyro sensitivity (Controls, #107): the turn rates the game gets, so aiming with motion turns more or less
        if (g_settings.motion_gyro_sens != 100)
            for (int i = 0; i < 3; i++) mot.gyro[i] = fmaxf(-5.0f, fminf(5.0f, mot.gyro[i] * g_settings.motion_gyro_sens / 100.0f));
        uint64_t t = e->sensor_timestamp;
        bool integrate = g_settings.motion && !menu_input_captured() && !mot.gate.blocked &&
                         (!mot.gate.resume_ns || plat_now_ns() - mot.gate.resume_ns >= 250000000ull);
        if (integrate && mot.gyro_ns && t > mot.gyro_ns && t - mot.gyro_ns < 100000000ull) {
            float dt = (float)(t - mot.gyro_ns) / 1e9f;
            float w[3] = {mot.gyro[0] * TURN, mot.gyro[1] * TURN, mot.gyro[2] * TURN};  // rad/s
            for (int i = 0; i < 3; i++) mot.angle[i] += mot.gyro[i] * dt;
            // Orientation drift corrected by gravity (a Mahony filter): where the orientation says gravity is, in the
            // controller's axes (R^T (0, 0, -1): -the third row), against where the accelerometer feels it; their cross
            // product turns the orientation towards it (gains 0.3 / 0.005 - the Switch emulators'). Only while the
            // accelerometer reads about 1 G (not during a shake).
            float an = sqrtf(mot.accel[0] * mot.accel[0] + mot.accel[1] * mot.accel[1] + mot.accel[2] * mot.accel[2]);
            if (an > 0.75f && an < 1.25f) {
                float a[3] = {mot.accel[0] / an, mot.accel[1] / an, mot.accel[2] / an};
                float v[3] = {-mot.dir[6], -mot.dir[7], -mot.dir[8]};
                float err[3] = {a[1] * v[2] - a[2] * v[1], a[2] * v[0] - a[0] * v[2], a[0] * v[1] - a[1] * v[0]};
                float en = err[0] * err[0] + err[1] * err[1] + err[2] * err[2];
                for (int i = 0; i < 3; i++) {
                    if (en > 0.05f * 0.05f) mot.err_i[i] += err[i]; else mot.err_i[i] = 0;
                    w[i] += 0.3f * err[i] + 0.005f * mot.err_i[i];
                }
            }
            for (int i = 0; i < 3; i++) w[i] *= dt;
            rotate_dir(mot.dir, w);
        }
        mot.gyro_ns = t;
        // the 200 Hz history at the sensor's clock: the states due up to this sample, with what it reads
        if (!mot.tick_sensor_ns || t < mot.tick_sensor_ns - MOTION_TICK_NS || t - mot.tick_sensor_ns > 100000000ull)
            mot.tick_sensor_ns = t;
        // (while the Shake button / key shakes, the states come from the game's clock alone - hid_sixaxis_states, as
        // without a gyro: see shake_held)
        if (shake_held(host_now)) mot.tick_sensor_ns = t;
        else for (int n = 0; mot.tick_sensor_ns <= t && n < 32; n++, mot.tick_sensor_ns += MOTION_TICK_NS) motion_push(host_now);
    }
    static int log = -1;  // ODYSSEY_LOG_MOTION=1: the readings once a second
    static uint64_t logged;
    if (log < 0) log = getenv("ODYSSEY_LOG_MOTION") != NULL;
    if (log && plat_now_ns() - logged > 1000000000ull) {
        logged = plat_now_ns();
        LOG("[input] motion: accel %.2f %.2f %.2f G, gyro %.3f %.3f %.3f turns/s; sticks raw L %d %d R %d %d -> game L %d %d R %d %d (%s)\n",
            mot.accel[0], mot.accel[1], mot.accel[2], mot.gyro[0], mot.gyro[1], mot.gyro[2],
            pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTX) : 0, pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFTY) : 0,
            pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTX) : 0, pad ? SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHTY) : 0,
            (int)pad_lx, (int)pad_ly, (int)pad_rx, (int)pad_ry, pad ? SDL_GetGamepadName(pad) : "no controller");
    }
    g_mot = &g_mots[M_MARIO];
    pthread_mutex_unlock(&motion_lock);
}

// GetSixAxisSensorHandles(SixAxisSensorHandle *out, int count, const NpadIdType &id, NpadStyleSet) -> how many:
// one (a Pro Controller's), two for a pair of Joy-Cons. The handle: style index, player, device index.
HLE_FUNC("_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE",
         hid_sixaxis_handles) {
    uint32_t *out = (uint32_t *)(uintptr_t)c->x[0];
    int count = (int)c->x[1];
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[2], style = (uint32_t)c->x[3];
    int n = style & 4 ? 2 : 1;  // (JoyDual: left and right)
    if (n > count) n = count < 0 ? 0 : count;
    for (int i = 0; i < n; i++) out[i] = (style & 4 ? 5u : style & 2 ? 4u : 3u) | (id & 0xFF) << 8 | (uint32_t)i << 16;
    static int nlog;
    if (nlog++ < 4) LOG("[input] six-axis handles for player %u, style %#x: %d\n", id, style, n);
    c->x[0] = (uint64_t)n;
}
HLE_FUNC("_ZN2nn3hid18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE", hid_sixaxis_start) {
    if (((*(uint32_t *)(uintptr_t)c->x[0] >> 8) & 0xff) == 0) input_motion_settle();
    static int nlog;
    if (nlog++ < 4) LOG("[input] six-axis sensor %#x started\n", *(uint32_t *)(uintptr_t)c->x[0]);
}

// GetSixAxisSensorStates(SixAxisSensorState *out, int count, const SixAxisSensorHandle &) -> how many, newest first.
// SixAxisSensorState (0x60): s64 delta time (ns), s64 sampling number, float acceleration[3], angular velocity[3],
// angle[3], direction[3][3], u32 attributes (1: connected), u32 reserved.
HLE_FUNC("_ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE", hid_sixaxis_states) {
    uint8_t *s = (uint8_t *)(uintptr_t)c->x[0];
    if ((int)c->x[1] < 1) { c->x[0] = 0; return; }
    memset(s, 0, 0x60);
    uint32_t player = (*(uint32_t *)(uintptr_t)c->x[2] >> 8) & 0xff;
    if (player > 1 || (player == 1 && !input_cappy_id())) {
        static _Atomic int64_t secondary_sample;
        *(int64_t *)s = 5000000;
        *(int64_t *)(s + 8) = ++secondary_sample;
        float *f = (float *)(s + 0x10);
        f[2] = -1; f[9] = f[13] = f[17] = 1;
        c->x[0] = 1;
        return;
    }
    uint64_t now = plat_now_ns();
    pthread_mutex_lock(&motion_lock);
    int hand = player == 1 ? M_CAPPY : M_MARIO;  // (the handle's device: 0 the left Joy-Con of a pair, 1 the right)
    if ((*(uint32_t *)(uintptr_t)c->x[2] & 0xff) == 5 && !(*(uint32_t *)(uintptr_t)c->x[2] >> 16 & 0xff) && g_mots[hand + 1].on) hand++;
    g_mot = &g_mots[hand];
    uint32_t src_id = player == 1 ? input_cappy_id() : motion_src_id;
    bool live = mot.on && g_settings.motion && !menu_input_captured();
    if (!mot.last_read_ns || (now > mot.last_read_ns && now - mot.last_read_ns > 500000000ull)) {
        motion_gate_settle(&mot.gate, now);
        mot.gyro_ns = 0;
    }
    mot.last_read_ns = now;
    // No sensor sending (no gyro, the motion setting off, a still controller's quiet sensor): the 5 ms states at the
    // game's own clock since the last one (at most the 16 it reads)
    // (A Switch 2 controller over Bluetooth sends a report every 8-30 ms, by the link Windows gives it, often a few
    // in one burst: within 20 ms these states were filled at the game's clock between its reports, a repeat of the
    // last reading, and aiming with it stuttered. Its reports carry their own times, so it gets 60 ms.)
    uint64_t live_ns = src_id && switch2_owns(src_id) ? 60000000ull : 20000000ull;
    bool shaking = shake_held(now);
    bool sensor_live = live && mot.has_gyro && mot.last_push_ns && now - mot.last_push_ns < live_ns && !shaking;
    if (!sensor_live) {
        uint64_t prev = mot.last_push_ns;
        uint64_t due = prev && now > prev ? (now - prev) / MOTION_TICK_NS : 1;
        bool gap = due > 16;
        if (due > 16) due = 16;
        if (shaking && due > 3) due = 3;  // cap synthetic shake batch to one half-phase so 33 ms frames don't self-cancel (#168/#204)
        if (!due && !mot.hist_n) due = 1;
        for (uint64_t i = 0; i < due; i++) motion_push(now);
        // (the rest of a 5 ms step carried to the next read: #185 - set to now, it was dropped at every read, and the
        // states came at 180 a second at 60 FPS, 144 at 144 FPS and fewer still above: the shake key's 15 ms flips
        // (motion_push) slowed with the frame rate until the game no longer took them for a spin throw - reliable only
        // capped at 30 FPS. Now 200 a second at any frame rate, as the Switch's.)
        if (prev && due && !gap && now > prev) mot.last_push_ns = prev + due * MOTION_TICK_NS;
        static int lr = -1;  // ODYSSEY_LOG_MOTION_RATE=1: the states made a second (200: the Switch's rate)
        static uint64_t lr_t0, lr_n;
        if (lr < 0) lr = getenv("ODYSSEY_LOG_MOTION_RATE") != NULL;
        if (lr) {
            lr_n += due;
            if (!lr_t0) lr_t0 = now;
            else if (now - lr_t0 >= 2000000000ull) {
                LOG("[input] motion states without a sensor: %.0f a second\n", lr_n * 1e9 / (double)(now - lr_t0));
                lr_t0 = now, lr_n = 0;
            }
        }
    }
    // newest first, as many as asked for and kept
    int want = (int)c->x[1], n = want < mot.hist_n ? want : mot.hist_n;
    {   // ODYSSEY_LOG_SIXAXIS=1 (tests): the motion states the game gets, from 300 ms before a Spin throw flick to after it
        static int lg = -1;
        static uint64_t last_s;
        if (lg < 0) lg = getenv("ODYSSEY_LOG_SIXAXIS") != NULL;
        uint64_t fl = atomic_load(&flick_inject_until_ns);
        if (lg && fl && now + 300000000ull > fl && now < fl + 300000000ull) {
            for (int i = n - 1; i >= 0; i--) {
                int k = (mot.hist_head - i + 32) % 32;
                if (mot.hist[k].sampling <= last_s) continue;
                last_s = mot.hist[k].sampling;
                const float *f = mot.hist[k].f;
                LOG("[sixaxis] t%+.0f s%llu a %.2f %.2f %.2f w %.2f %.2f %.2f dir %.2f %.2f %.2f live %d\n",
                    ((double)now - (double)fl) / 1e6, (unsigned long long)mot.hist[k].sampling, f[0], f[1], f[2], f[3], f[4], f[5],
                    f[9], f[13], f[17], (int)sensor_live);
            }
        }
    }
    for (int i = 0; i < n; i++) {
        uint8_t *o = s + 0x60 * i;
        int k = (mot.hist_head - i + 32) % 32;
        memset(o, 0, 0x60);
        *(int64_t *)o = (int64_t)MOTION_TICK_NS;
        *(int64_t *)(o + 8) = mot.hist[k].sampling;
        memcpy(o + 0x10, mot.hist[k].f, sizeof mot.hist[k].f);
        *(uint32_t *)(o + 0x58) = 1;
    }
    float *f = (float *)(s + 0x10);
    {   // ODYSSEY_LOG_MOTION=1: what the game reads, once a second (how many samples it asks for, the values)
        static int log = -1;
        static uint64_t logged;
        if (log < 0) log = getenv("ODYSSEY_LOG_MOTION") ? atoi(getenv("ODYSSEY_LOG_MOTION")) : 0;  // (2: every read that moves)
        static int64_t seen;
        float peak = 0;
        int fresh = 0;
        for (int i = 0; i < n; i++) {
            int k = (mot.hist_head - i + 32) % 32;
            if (mot.hist[k].sampling <= seen) break;
            fresh++;
            const float *h = mot.hist[k].f;
            float m = sqrtf(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
            if (m > peak) peak = m;
        }
        seen = mot.hist[mot.hist_head].sampling;
        if (log && (now - logged > 1000000000ull || (log >= 2 && (peak > 1.5f || fabsf(f[5]) > 0.05f)))) {
            logged = now;
            LOG("[input] game reads motion (asks %d, %d new, peak %.2f G, handle %#x, %s): accel %.2f %.2f %.2f gyro %.3f %.3f %.3f "
                "angle %.3f %.3f %.3f\n", (int)c->x[1], fresh, peak, *(uint32_t *)(uintptr_t)c->x[2], live ? "live" : "at rest",
                f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8]);
        }
    }
    g_mot = &g_mots[M_MARIO];
    pthread_mutex_unlock(&motion_lock);
    c->x[0] = (uint64_t)(n > 0 ? n : 1);
}

// The active controller: the first one found, then whichever one a button was last pressed on (a second controller
// takes over at its first press; its icons and motion follow)
static void use_pad(SDL_Gamepad *p) {
    if (!p || p == pad || SDL_GetGamepadID(p) == input_cappy_id() || input_cappy_waits_for(SDL_GetGamepadID(p)) ||
        motion_only_id(SDL_GetGamepadID(p))) return;
    SDL_GamepadType gt = SDL_GetGamepadType(p);
    bool fine = gt == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO || gt == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT ||
                gt == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT || gt == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR ||
                gt == SDL_GAMEPAD_TYPE_PS5;
    pthread_mutex_lock(&pad_rumble_lock);
#ifdef _WIN32
    if (!haptics_shutdown) dualsense_haptics_set_pad(p);
#endif
    pad = p;
    atomic_store(&pad_is_fine, fine);
    atomic_store(&primary_id, SDL_GetGamepadID(p));
    pthread_mutex_unlock(&pad_rumble_lock);
    LOG("[input] gamepad: %s (%04x:%04x%s)\n", SDL_GetGamepadName(pad), SDL_GetGamepadVendor(pad), SDL_GetGamepadProduct(pad),
        SDL_GetGamepadSteamHandle(pad) ? ", Steam Input" : "");
    if (steam_motion_unhidden) {  // (what SDL lists: Steam's virtual controller and the Deck's own)
        int n = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&n);
        for (int i = 0; i < n; i++)
            LOG("[input]   listed: %s (%04x:%04x)%s%s\n", SDL_GetGamepadNameForID(ids[i]), SDL_GetGamepadVendorForID(ids[i]),
                SDL_GetGamepadProductForID(ids[i]), steam_virtual_id(ids[i]) ? " Steam Input" : "", motion_only_id(ids[i]) ? " - gyro only" : "");
        SDL_free(ids);
    }
    note_family();
    motion_open();
}

void input_take_pad(uint32_t id) { use_pad(SDL_GetGamepadFromID(id)); }

// (input_players.c, event thread) The controller Cappy gets when the game starts two players and none was picked in
// Controls: one Mario isn't using, or Mario's own while Mario plays on the keyboard. The only controller, in use, stays
// Mario's (a Steam Deck has no keyboard to fall back on).
uint32_t input_pick_cappy_pad(void) {
    uint32_t mario = input_primary_id(), found = 0;
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; i < n && !found; i++) if (ids[i] != mario && !motion_only_id(ids[i])) found = ids[i];
    SDL_free(ids);
    return found ? found : kbprompts_on_keyboard() ? mario : 0;
}

// (input_players.c, event thread) Mario's controller given to Cappy: Mario plays on the keyboard, or on another
// controller if one is connected (#286: one player on the keyboard, the other on the only controller). The SDL handle
// stays open: Cappy opens its own.
void input_release_pad_for_cappy(uint32_t id) {
    if (!pad || SDL_GetGamepadID(pad) != id) return;
    pthread_mutex_lock(&pad_rumble_lock);
#ifdef _WIN32
    dualsense_haptics_set_pad(NULL);
#endif
    SDL_RumbleGamepad(pad, 0, 0, 0);
    pad = NULL;
    atomic_store(&pad_is_fine, false);
    atomic_store(&primary_id, 0);
    pthread_mutex_unlock(&pad_rumble_lock);
    atomic_store(&shake_pad_down, false);
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; i < n && !pad; i++) if (ids[i] != id) use_pad(SDL_GetGamepadFromID(ids[i]));
    SDL_free(ids);
    LOG("[input] Mario's controller goes to Cappy: Mario plays on %s\n", pad ? SDL_GetGamepadName(pad) : "the keyboard");
    if (!pad) { note_family(); motion_open(); }
    recompute_pad();
}

void input_handle_event(const SDL_Event *e) {
    dsu_start();  // (the DSU client's thread, once: it waits while the setting is off)
    if (input_cappy_event(e)) return;
    static bool scanned;  // pads present at startup: their ADDED event may have gone to the start screen's loop
    if (!scanned) {
        scanned = true;
        switch2_start();  // Switch 2 controllers over Bluetooth (settings.ini `switch2`): virtual gamepads, from their own thread
        xinput_fallback_start();  // (Windows: an XInput controller SDL doesn't list - a streaming host's virtual one)
        int n = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&n);
        for (int i = 0; i < n; i++) {
            SDL_Gamepad *p = SDL_OpenGamepad(ids[i]);
            if (!pad) use_pad(p);
        }
        SDL_free(ids);
    }
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
        // (a key that plays: not Alt / Ctrl / Shift / Windows or an F key - Alt+Tab, F11 and the like leave a
        // controller player's icons alone)
        if (e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat &&
            !(e->key.scancode >= SDL_SCANCODE_LCTRL && e->key.scancode <= SDL_SCANCODE_RGUI) &&
            !(e->key.scancode >= SDL_SCANCODE_F1 && e->key.scancode <= SDL_SCANCODE_F12))
            kbprompts_note_device(true), pointer_note_device(true);
        if (e->type == SDL_EVENT_KEY_DOWN && e->key.scancode == SDL_SCANCODE_F9 && !e->key.repeat) g_debug_frame_request = 1;
        if (e->key.scancode < SDL_SCANCODE_COUNT) keys_down[e->key.scancode] = e->type == SDL_EVENT_KEY_DOWN;
        recompute_keyboard();
        break;
    case SDL_EVENT_GAMEPAD_ADDED:
        {
            SDL_Gamepad *p = SDL_GetGamepadFromID(e->gdevice.which);
            if (!p) p = SDL_OpenGamepad(e->gdevice.which);
            if (!pad) use_pad(p);
            else if (steam_motion_unhidden) {
                // (the order SDL lists them in varies: the Deck's own controller taken first gives way to Steam's)
                if (motion_only_id(SDL_GetGamepadID(pad))) { pad = NULL; use_pad(p); }
                else motion_open();
            }
        }
        break;
    case SDL_EVENT_GAMEPAD_REMOVED:
        if (pad && SDL_GetGamepadID(pad) == e->gdevice.which) {
            pthread_mutex_lock(&pad_rumble_lock);
#ifdef _WIN32
            dualsense_haptics_set_pad(NULL);
#endif
            SDL_CloseGamepad(pad);
            pad = NULL;
            atomic_store(&pad_is_fine, false);
            atomic_store(&primary_id, 0);
            pthread_mutex_unlock(&pad_rumble_lock);
            atomic_store(&shake_pad_down, false);  // (its Shake button held as it went: no release comes - shook on)
            int n = 0;  // (another one still connected takes over)
            SDL_JoystickID *ids = SDL_GetGamepads(&n);
            for (int i = 0; i < n && !pad; i++) if (ids[i] != e->gdevice.which) use_pad(SDL_GetGamepadFromID(ids[i]));
            SDL_free(ids);
            if (!pad) { note_family(); motion_open(); }
        } else {
            pthread_mutex_lock(&pad_rumble_lock);
            SDL_Gamepad *p = SDL_GetGamepadFromID(e->gdevice.which);
            if (p) SDL_CloseGamepad(p);
            pthread_mutex_unlock(&pad_rumble_lock);
            if (e->gdevice.which == motion_src_id) motion_open();
        }
        recompute_pad();
        break;
    case SDL_EVENT_GAMEPAD_SENSOR_UPDATE:
        if (e->gsensor.which == DSU_JOYSTICK_ID) {  // (hle/dsu.c)
            if (e->gsensor.sensor == SDL_SENSOR_INVALID) { if (motion_src_id == DSU_JOYSTICK_ID) { motion_src_id = 0; motion_open(); } break; }
            if (motion_src_id != DSU_JOYSTICK_ID) motion_use_dsu();
        }
        motion_event(&e->gsensor);
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        if ((!pad || SDL_GetGamepadID(pad) != e->gbutton.which) && !input_cappy_assigned())
            use_pad(SDL_GetGamepadFromID(e->gbutton.which));
        kbprompts_note_device(false);
        pointer_note_device(true);
        // SDL's live state may already contain the release when its queued press is handled.
        if (pad && SDL_GetGamepadID(pad) == e->gbutton.which) {
            uint64_t buttons = 0;
            for (int i = 0; i < BIND_PAD_COUNT; i++)
                if (g_bind_pad[i] == e->gbutton.button && !bind_action_owns_pad(e->gbutton.button)) buttons |= 1ull << i;
            latch_presses(buttons);
            // (an extra action's button: its press, caught even if released before the game's next read)
            if (e->gbutton.button == g_settings.spin_pad) atomic_store(&spin_pad_pressed, true);
            if (e->gbutton.button == g_settings.shot_pad) atomic_store(&shot_pad_pressed, true);
            if (e->gbutton.button == g_settings.up_pad) atomic_store(&up_pad_pressed, true);
            if (e->gbutton.button == g_settings.down_pad) atomic_store(&down_pad_pressed, true);
        }
        // Fall through to refresh the live state and sticks.
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: case SDL_EVENT_GAMEPAD_BUTTON_UP:
        if (e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION && abs(e->gaxis.value) > 16000)
            kbprompts_note_device(false), pointer_note_device(true);
        recompute_pad();
        if (pad) {
            // Rising-edge detection for triggers bound to Spin / Up / Down / Screenshot actions (20413c8 miss)
            static bool prev_lt, prev_rt;
            bool lt = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000;
            bool rt = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000;
            if (lt && !prev_lt) {
                if (g_settings.spin_pad == PADB_LTRIGGER) atomic_store(&spin_pad_pressed, true);
                if (g_settings.shot_pad == PADB_LTRIGGER) atomic_store(&shot_pad_pressed, true);
                if (g_settings.up_pad == PADB_LTRIGGER) atomic_store(&up_pad_pressed, true);
                if (g_settings.down_pad == PADB_LTRIGGER) atomic_store(&down_pad_pressed, true);
            }
            if (rt && !prev_rt) {
                if (g_settings.spin_pad == PADB_RTRIGGER) atomic_store(&spin_pad_pressed, true);
                if (g_settings.shot_pad == PADB_RTRIGGER) atomic_store(&shot_pad_pressed, true);
                if (g_settings.up_pad == PADB_RTRIGGER) atomic_store(&up_pad_pressed, true);
                if (g_settings.down_pad == PADB_RTRIGGER) atomic_store(&down_pad_pressed, true);
            }
            prev_lt = lt; prev_rt = rt;
        }
        {   // the shake button (Controls: "Shake button"): held -> the game sees a shaken controller (hid_sixaxis_states)
            int b = g_settings.motion_shake_pad;
            bool down = false;
            if (pad && b >= 0) {
                if (b == PADB_LTRIGGER) down = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000;
                else if (b == PADB_RTRIGGER) down = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000;
                else if (b < SDL_GAMEPAD_BUTTON_COUNT) down = SDL_GetGamepadButton(pad, (SDL_GamepadButton)b);
            }
            atomic_store(&shake_pad_down, down);
        }
        {   // the walk modifier's button (Controls: "Walk (hold)"), the same way: a trigger counts past a half pull
            int b = g_settings.walk_pad;
            bool down = false;
            if (pad && b >= 0) {
                if (b == PADB_LTRIGGER) down = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000;
                else if (b == PADB_RTRIGGER) down = SDL_GetGamepadAxis(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000;
                else if (b < SDL_GAMEPAD_BUTTON_COUNT) down = SDL_GetGamepadButton(pad, (SDL_GamepadButton)b);
            }
            atomic_store(&walk_pad_down, down);
        }
        break;
    case SDL_EVENT_MOUSE_MOTION:
        if (!mouse_held) {
            // a real move (not a jitter, nor SDL putting the pointer back when it was freed): the mouse is in use
            bool real = fabsf(e->motion.xrel) + fabsf(e->motion.yrel) > 2 &&
                        plat_now_ns() - atomic_load(&pointer_mode_ns) > 150000000ull;
            if (real) pointer_note_device(false);  // (first: the pointer is then the device in use as it moves)
            // ... and in the game's menus the prompts are the mouse's (#130: a Deck touchpad moving the pointer on the
            // map showed the controller's Warp button, not the click's; a click or a pad button changes them as before)
            if (real && in_game_menu()) kbprompts_note_device(true);
            pointer_motion(SDL_GetWindowFromID(e->motion.windowID), e->motion.x, e->motion.y, real);
        }
        if (mouse_held) {
            mouse_add(e->motion.xrel, e->motion.yrel);
            if (fabsf(e->motion.xrel) + fabsf(e->motion.yrel) > 2) kbprompts_note_device(true);  // (not a jitter)
        }
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:  // (bound like keys: input_bind.h)
        if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN) kbprompts_note_device(true), pointer_note_device(false);
        if (e->button.button >= SDL_BUTTON_LEFT && e->button.button <= SDL_BUTTON_X2) {
            keys_down[BIND_MOUSE_LEFT + e->button.button - SDL_BUTTON_LEFT] = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            recompute_keyboard();
        }
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        if (e->wheel.y != 0) {
            int up = (e->wheel.y > 0) != (e->wheel.direction == SDL_MOUSEWHEEL_FLIPPED);
            keys_down[up ? BIND_WHEEL_UP : BIND_WHEEL_DOWN] = 1;
            atomic_store(&wheel_release_ns[!up], plat_now_ns() + WHEEL_PRESS_NS);
            menu_wheel_notch(!up);
            recompute_keyboard();
            kbprompts_note_device(true);
            pointer_note_device(false);
        }
        break;
    case SDL_EVENT_WINDOW_FOCUS_LOST: case SDL_EVENT_WINDOW_FOCUS_GAINED: {
        static int nlog;  // (a focus change drops held keys and makes the next click a focus click: logged, it explains a lost press)
        if (nlog++ < 40) LOG("[input] window focus %s\n", e->type == SDL_EVENT_WINDOW_FOCUS_LOST ? "lost" : "gained");
        if (e->type == SDL_EVENT_WINDOW_FOCUS_LOST) input_reset();
        else atomic_store(&window_focus_ns, plat_now_ns());  // (the click that brings the window to the front isn't a menu press)
        break;
    }
    }
}

// Scripted input for testing: ODYSSEY_INPUT="frame:BUTTON:frames,..." (BUTTON = A,B,X,Y,L,R,ZL,ZR,PLUS,
// MINUS,LEFT,UP,RIGHT,DOWN, or STICK_UP/DOWN/LEFT/RIGHT, RSTICK_UP/DOWN/LEFT/RIGHT, STICK_<degrees>: full tilt at
// that angle, 0 = right, 90 = up).
static _Atomic uint64_t script_buttons;
static _Atomic int32_t script_lx, script_ly, script_rx, script_ry;

// Tests of the bindings, through them like a real player:
// ODYSSEY_HOST_INPUT="frame:key:<SDL key name>:frames,frame:pad:<button>:frames,..." holds a host key / controller
//   button (names as in settings.ini's bind_* lines: "Z", "Keypad 0", "south", "ltrigger"...);
//   "frame:lstick:<x>/<y>:frames" holds the controller's left stick there (raw SDL units, y up: a drifting stick);
//   "frame:mouse:<dx>/<dy>:frames" moves the mouse by that many counts each frame (screen y down: the mouse camera).
// "frame:type:<text>" types <text> as real key events (down, text, up per character), through the overlay menu / name
//   entry first like a player's typing; "{Escape}" (any SDL key name) presses that key. No ',' or ':' in <text>.
// "frame:sdlpad:<button>:frames" / "frame:sdlkey:<key>:frames" hold a controller button / key as real events (down
//   at frame, up `frames` later): they reach menus and the on-screen keyboard first, as a player's would.
// "frame:sdldrag:<x0>/<y0>/<x1>/<y1>:frames" holds the left mouse button from window point x0, y0 and moves the
//   pointer to x1, y1 over `frames`, letting go there (the map dragged, #130); "sdlmove" the same without the button.
// "frame:shot:<name>" saves the window (game + menus) to build/<name>.png.
// "frame:sdlclick:<x>/<y>:frames" moves the pointer to window point x, y and holds the left mouse button there (down at
//   frame, up `frames` later) as real events - a player's click on the overlay menu (#108).
// ODYSSEY_BIND_TEST="frame:pad|key:<input>:<host>,..." starts a rebind capture of <input> (bind_* name: a, zl,
//   ls_up...) at that frame (the Controls tab shows it waiting) and presses <host> 90 frames later ("esc" cancels,
//   "wait" lets it time out); "frame:reset:pad|key" resets to the defaults.
static void push_key(SDL_Scancode sc, SDL_Keymod mod, bool down) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.which = TEST_DEVICE, e.key.scancode = sc, e.key.mod = mod, e.key.down = down;
    e.key.key = SDL_GetKeyFromScancode(sc, mod, false);
    SDL_PushEvent(&e);
}
char g_window_shot_request[256];  // test script "shot": a path for the next presented frame
static void test_push(uint64_t frame, unsigned long start, unsigned long len, const char *dev, const char *arg) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    if (!strcmp(dev, "shot")) {
        extern char g_window_shot_request[256];  // (the macOS renderer saves the next frame there)
        if (frame == start) snprintf(g_window_shot_request, sizeof g_window_shot_request, "build/%s.png", arg);
        return;
    }
    if (!strcmp(dev, "quit")) {  // (tests: the window's close button - the exit path players take, e.g. issue #70)
        if (frame == start) { e.type = SDL_EVENT_QUIT; SDL_PushEvent(&e); }
        return;
    }
    if (!strcmp(dev, "sdlkey")) {
        if (frame == start || frame == start + len) push_key(SDL_GetScancodeFromName(arg), SDL_KMOD_NONE, frame == start);
        return;
    }
    if (!strcmp(dev, "sdlclick")) {
        float x = 0, y = 0;
        if (sscanf(arg, "%f/%f", &x, &y) != 2 || (frame != start && frame != start + len)) return;
        extern SDL_Window *ui_window(void);
        SDL_WindowID wid = ui_window() ? SDL_GetWindowID(ui_window()) : 0;
        if (frame == start) {
            e.type = SDL_EVENT_MOUSE_MOTION;
            e.motion.which = TEST_DEVICE, e.motion.windowID = wid, e.motion.x = x, e.motion.y = y;
            SDL_PushEvent(&e);
            memset(&e, 0, sizeof e);
        }
        e.type = frame == start ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        e.button.which = TEST_DEVICE, e.button.windowID = wid, e.button.button = SDL_BUTTON_LEFT, e.button.down = frame == start;
        e.button.clicks = 1, e.button.x = x, e.button.y = y;
        SDL_PushEvent(&e);
        return;
    }
    if (!strcmp(dev, "sdldrag") || !strcmp(dev, "sdlmove")) {  // (x0/y0/x1/y1: from the first point to the second; sdldrag with the left button held)
        float x0, y0, x1, y1;
        if (sscanf(arg, "%f/%f/%f/%f", &x0, &y0, &x1, &y1) != 4 || frame < start || frame > start + len) return;
        extern SDL_Window *ui_window(void);
        SDL_WindowID wid = ui_window() ? SDL_GetWindowID(ui_window()) : 0;
        float t = len ? (float)(frame - start) / len : 1, x = x0 + (x1 - x0) * t, y = y0 + (y1 - y0) * t;
        e.type = SDL_EVENT_MOUSE_MOTION;
        e.motion.which = TEST_DEVICE, e.motion.windowID = wid, e.motion.x = x, e.motion.y = y;
        e.motion.xrel = len ? (x1 - x0) / len : 0, e.motion.yrel = len ? (y1 - y0) / len : 0;
        SDL_PushEvent(&e);
        if ((frame != start && frame != start + len) || !strcmp(dev, "sdlmove")) return;
        memset(&e, 0, sizeof e);
        e.type = frame == start ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        e.button.which = TEST_DEVICE, e.button.windowID = wid, e.button.button = SDL_BUTTON_LEFT, e.button.down = frame == start;
        e.button.clicks = 1, e.button.x = x, e.button.y = y;
        SDL_PushEvent(&e);
        return;
    }
    if (!strcmp(dev, "sdlpad")) {
        int b = bind_pad_from_name(arg);
        if (b < 0 || b >= SDL_GAMEPAD_BUTTON_COUNT || (frame != start && frame != start + len)) return;
        e.type = frame == start ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
        e.gbutton.which = TEST_DEVICE, e.gbutton.button = (Uint8)b, e.gbutton.down = frame == start;
        SDL_PushEvent(&e);
        return;
    }
    if (frame != start) return;
    LOG("[input] test: typing \"%s\"\n", arg);
    static char ascii[128][2];  // (a text event keeps a pointer to its text: these live on)
    for (const char *p = arg; *p; p++) {
        if (*p == '{' && strchr(p, '}')) {  // a named key
            char nm[32];
            size_t n = (size_t)(strchr(p, '}') - p - 1);
            snprintf(nm, sizeof nm, "%.*s", (int)(n < sizeof nm ? n : sizeof nm - 1), p + 1);
            SDL_Scancode sc = SDL_GetScancodeFromName(nm);
            push_key(sc, SDL_KMOD_NONE, true), push_key(sc, SDL_KMOD_NONE, false);
            p += n + 1;
            continue;
        }
        SDL_Keymod mod = SDL_KMOD_NONE;
        SDL_Scancode sc = SDL_GetScancodeFromKey((SDL_Keycode)tolower((unsigned char)*p), &mod);
        if (isupper((unsigned char)*p)) mod |= SDL_KMOD_LSHIFT;
        push_key(sc, mod, true);
        int c = *p & 0x7f;
        ascii[c][0] = (char)c;
        memset(&e, 0, sizeof e);
        e.type = SDL_EVENT_TEXT_INPUT, e.text.windowID = TEST_DEVICE, e.text.text = ascii[c];
        SDL_PushEvent(&e);
        push_key(sc, mod, false);
    }
}

static void host_test_frame(uint64_t frame) {
    static const char *hspec, *bspec;
    static int init;
    if (!init) { init = 1; hspec = getenv("ODYSSEY_HOST_INPUT"); bspec = getenv("ODYSSEY_BIND_TEST"); host_test = hspec; }
    static char *buf;  // (the whole list: a 2 KB copy dropped every entry after about the hundredth)
    static size_t cap;
    if (hspec) {
        uint8_t keys[BIND_KEY_CODE_COUNT] = {0};
        uint32_t padm = 0;
        int32_t sx = 0, sy = 0;
        size_t need = strlen(hspec) + 1;
        if (need > cap) { free(buf); buf = malloc(need); cap = buf ? need : 0; }
        if (!buf) return;
        memcpy(buf, hspec, need);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            unsigned long start = 0, len = 10;
            char dev[12] = "", name[400] = "";
            if (sscanf(tok, "%lu:%11[a-z]:%399[^:]:%lu", &start, dev, name, &len) < 3) continue;
            if (!strcmp(dev, "type") || !strcmp(dev, "sdlpad") || !strcmp(dev, "sdlkey") || !strcmp(dev, "shot") ||
                !strcmp(dev, "quit") || !strcmp(dev, "sdlclick") || !strcmp(dev, "sdldrag") ||
                !strcmp(dev, "sdlmove")) {
                test_push(frame, start, len, dev, name);
                continue;
            }
            if (frame < start || frame >= start + len) continue;
            if (!strcmp(dev, "key")) {  // a key, or a mouse button by its binding name ("Mouse Left", "Wheel Up")
                int sc = SDL_GetScancodeFromName(name);
                for (int m = BIND_MOUSE_LEFT; !sc && m < BIND_KEY_CODE_COUNT; m++)
                    if (!strcmp(name, bind_key_label(m))) sc = m;
                if (sc) keys[sc] = 1;
            }
            else if (!strcmp(dev, "lstick")) sscanf(name, "%d/%d", &sx, &sy);
            else if (!strcmp(dev, "pointer")) {  // the pointer at <x>/<y> in layout coordinates (the menus' pointer)
                float px, py;
                if (sscanf(name, "%f/%f", &px, &py) == 2) {
                    pointer_note_device(false);  // (a mouse use, as a real move is)
                    atomic_store(&pointer_lx, px), atomic_store(&pointer_ly, py);
                    atomic_store(&pointer_moved_ns, plat_now_ns());
                }
            }
            else if (!strcmp(dev, "mouse")) {  // the mouse moved by <dx>/<dy> counts each frame (the mouse camera)
                float mx, my;
                if (sscanf(name, "%f/%f", &mx, &my) == 2) mouse_add(mx, my);
            }
            else { int h = bind_pad_from_name(name); if (h >= 0) padm |= 1u << h; }
        }
        bool kch = memcmp(keys, test_keys, sizeof keys) != 0, pch = padm != test_pad || sx != test_lx || sy != test_ly;
        memcpy(test_keys, keys, sizeof keys);
        test_pad = padm;
        test_lx = sx, test_ly = sy;
        if (kch) recompute_keyboard();
        if (pch) recompute_pad();
    }
    if (bspec) {
        char bbuf[2048];
        snprintf(bbuf, sizeof bbuf, "%s", bspec);
        char *save = NULL;
        for (char *tok = strtok_r(bbuf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
            unsigned long start = 0;
            char dev[8] = "", in[16] = "", host[40] = "";
            if (sscanf(tok, "%lu:%7[a-z]:%15[a-z_]:%39[^:]", &start, dev, in, host) < 3) continue;
            if (!strcmp(dev, "reset")) { if (frame == start) bind_reset(!strcmp(in, "key") ? BIND_DEV_KEY : BIND_DEV_PAD); continue; }
            int d = !strcmp(dev, "key") ? BIND_DEV_KEY : BIND_DEV_PAD;
            if (frame == start) {
                LOG("[input] test: capture %s %s\n", dev, in);
                bind_capture_begin(d, bind_slot_from_name(in));
            }
            if (frame == start + 90 && strcmp(host, "wait")) {
                SDL_Event e;
                memset(&e, 0, sizeof e);
                if (!strcmp(host, "esc") || d == BIND_DEV_KEY) {
                    e.type = SDL_EVENT_KEY_DOWN;
                    e.key.scancode = !strcmp(host, "esc") ? SDL_SCANCODE_ESCAPE : SDL_GetScancodeFromName(host);
                } else {
                    int h = bind_pad_from_name(host);
                    if (h >= PADB_LTRIGGER) {
                        e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
                        e.gaxis.axis = h == PADB_LTRIGGER ? SDL_GAMEPAD_AXIS_LEFT_TRIGGER : SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
                        e.gaxis.value = 32767;
                    } else {
                        e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                        e.gbutton.button = (Uint8)h;
                    }
                }
                bind_capture_event(&e);
            }
        }
    }
}

static uint64_t g_pad_obj;
volatile int g_inject_plus;  // frames to hold Plus for the game (movie.c: A/B skip the opening on rando seeds)
RT_ON_RESET(input_reboot_reset) {
    g_pad_obj = 0; g_inject_plus = 0;
    pthread_mutex_lock(&g_klock);
    memset(style_events, 0, sizeof style_events);
    pthread_mutex_unlock(&g_klock);
} // (reboot: the controller object and style-event handles were guest-owned)
// ODYSSEY_MOTION_TEST=<frame> (tests): a virtual controller with an accelerometer and a gyro appears at that frame,
// lies still 2 s, then is shaken (up / down +-3 G at 8 Hz, 0.5 s), lies still 2 s, then turns (yaw, half a turn a
// second, 1 s) - its samples at 200 Hz on its own clock, as a real one's
// ODYSSEY_MOTION_TEST_HAND=left|right|both: a pair of Joy-Cons instead (with ODYSSEY_PAD_STYLE=dual), that hand flicked
// up and down once every 2 s; ODYSSEY_MOTION_TEST_CAPPY=1: player two's controller (#299)
static void motion_test_frame(uint64_t frame) {
    static long at = -2;
    if (at == -2) at = getenv("ODYSSEY_MOTION_TEST") ? atol(getenv("ODYSSEY_MOTION_TEST")) : -1;
    if (at < 0 || (long)frame < at) return;
    static SDL_Joystick *vj;
    static uint64_t t0, sent;
    static int hands;
    if (!vj) {
        static const SDL_VirtualJoystickSensorDesc sensors[4] = {{SDL_SENSOR_ACCEL, 200.0f}, {SDL_SENSOR_GYRO, 200.0f},
                                                                 {SDL_SENSOR_ACCEL_L, 200.0f}, {SDL_SENSOR_GYRO_L, 200.0f}};
        const char *h = getenv("ODYSSEY_MOTION_TEST_HAND");
        hands = !h ? 0 : !strcmp(h, "left") ? 1 : !strcmp(h, "right") ? 2 : 3;
        SDL_VirtualJoystickDesc d;
        SDL_INIT_INTERFACE(&d);
        d.type = SDL_JOYSTICK_TYPE_GAMEPAD, d.naxes = 6, d.nbuttons = SDL_GAMEPAD_BUTTON_COUNT, d.name = "motion test pad";
        d.nsensors = hands ? 4 : 2, d.sensors = sensors;
        SDL_JoystickID id = SDL_AttachVirtualJoystick(&d);
        vj = id ? SDL_OpenJoystick(id) : NULL;
        SDL_Gamepad *gp = id ? SDL_OpenGamepad(id) : NULL;
        LOG("[input] motion test controller %s\n", vj && gp ? "attached" : SDL_GetError());
        if (gp && getenv("ODYSSEY_MOTION_TEST_CAPPY")) input_cappy_assign(id);
        else if (gp) use_pad(gp);
        t0 = SDL_GetTicksNS();
        return;
    }
    uint64_t now = SDL_GetTicksNS();
    for (; t0 + sent * 5000000ull <= now; sent++) {
        double t = sent * 0.005;
        float a[3] = {0, 9.80665f, 0}, g[3] = {0, 0, 0};  // (SDL axes: lying flat, gravity felt along +y)
        if (hands) {
            float rest[3] = {0, 9.80665f, 0}, none[3] = {0, 0, 0};
            double u = fmod(t, 2.0);
            if (t >= 2.0 && u < 0.25) a[1] += 3.0f * 9.80665f * (float)sin(2 * 3.14159265 * 8 * u);
            for (int k = 0; k < 2; k++) {  // (the left hand's sensors, then the right's)
                SDL_SendJoystickVirtualSensorData(vj, k ? SDL_SENSOR_ACCEL : SDL_SENSOR_ACCEL_L, t0 + sent * 5000000ull, hands >> k & 1 ? a : rest, 3);
                SDL_SendJoystickVirtualSensorData(vj, k ? SDL_SENSOR_GYRO : SDL_SENSOR_GYRO_L, t0 + sent * 5000000ull, none, 3);
            }
            continue;
        }
        if (t >= 2.0 && t < 2.5) a[1] += 3.0f * 9.80665f * (float)sin(2 * 3.14159265 * 8 * (t - 2.0)), g[0] = 6.0f * (float)sin(2 * 3.14159265 * 8 * (t - 2.0));
        if (t >= 4.5 && t < 5.5) g[1] = 3.14159265f;  // (yaw: half a turn a second)
        SDL_SendJoystickVirtualSensorData(vj, SDL_SENSOR_ACCEL, t0 + sent * 5000000ull, a, 3);
        SDL_SendJoystickVirtualSensorData(vj, SDL_SENSOR_GYRO, t0 + sent * 5000000ull, g, 3);
    }
}

void input_frame(uint64_t frame) {
    motion_test_frame(frame);
    menu_mouse_frame();
    for (int i = 0; i < 2; i++) {  // a wheel turn's press ends
        uint64_t at = atomic_load(&wheel_release_ns[i]);
        if (at && plat_now_ns() >= at && atomic_compare_exchange_strong(&wheel_release_ns[i], &at, 0)) {
            keys_down[i ? BIND_WHEEL_DOWN : BIND_WHEEL_UP] = 0;
            recompute_keyboard();
        }
    }
    if (g_pad_obj && getenv("ODYSSEY_DUMP_PAD") && frame % 600 == 0) {
        const uint8_t *m = (const uint8_t *)(uintptr_t)(g_pad_obj - 0x98);
        LOG("[pad] mgr %llx 4e0=%u 4e4=%u 4e8=%u 548=%#x 54c..=%02x %02x %02x 56c=%02x\n", g_pad_obj - 0x98,
            *(uint32_t *)(m + 0x4e0), *(uint32_t *)(m + 0x4e4), *(uint32_t *)(m + 0x4e8), *(uint32_t *)(m + 0x548),
            m[0x54c], m[0x54d], m[0x54e], m[0x56c]);
        for (int i = 0; i < 9; i++) {
            const uint8_t *o = m + 0x98 + 0x48 * i;
            uint64_t player = *(uint64_t *)(m + 0x10 * i);
            LOG("[pad]  ctl%d id %#x style %#x btn %#x conn %d %d | player %llx [8]=%u\n", i, *(uint32_t *)(o + 8),
                *(uint32_t *)(o + 0xc), *(uint32_t *)(o + 0x14), o[0x44], o[0x45], player,
                player ? *(uint32_t *)(uintptr_t)(player + 8) : 0);
        }
    }
    extern void watch_arm(void);
    watch_arm();
    host_test_frame(frame);
    const char *spec = getenv("ODYSSEY_INPUT");
    if (!spec) return;
    static const char *const names[] = {"A", "B", "X", "Y", "LSTICK", "RSTICK", "L", "R", "ZL", "ZR", "PLUS",
                                        "MINUS", "LEFT", "UP", "RIGHT", "DOWN"};
    uint64_t b = 0;
    int32_t lx = 0, ly = 0, rx = 0, ry = 0;
    static char buf[16384];  // (long scripted sessions: the perf walk is ~4 KB)
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        unsigned long start = 0, len = 10;
        char name[32] = "";
        if (sscanf(tok, "%lu:%31[A-Z_0-9]:%lu", &start, name, &len) < 2) continue;
        if (frame < start || frame >= start + len) continue;
        if (!strcmp(name, "STICK_UP")) ly = 32767;
        else if (!strcmp(name, "STICK_DOWN")) ly = -32767;
        else if (!strcmp(name, "STICK_LEFT")) lx = -32767;
        else if (!strcmp(name, "STICK_RIGHT")) lx = 32767;
        else if (!strcmp(name, "RSTICK_UP")) ry = 32767;
        else if (!strcmp(name, "RSTICK_DOWN")) ry = -32767;
        else if (!strcmp(name, "RSTICK_LEFT")) rx = -32767;
        else if (!strcmp(name, "RSTICK_RIGHT")) rx = 32767;
        else if (!strncmp(name, "STICK_", 6) && name[6] >= '0' && name[6] <= '9') {
            double r = atoi(name + 6) * 3.14159265358979 / 180;
            lx = (int32_t)lround(cos(r) * 32767), ly = (int32_t)lround(sin(r) * 32767);
        }
        for (int i = 0; i < 16; i++) if (!strcmp(name, names[i])) b |= 1ull << i;
    }
    script_buttons = b;
    script_lx = lx;
    script_ly = ly;
    script_rx = rx;
    script_ry = ry;
}

extern bool menu_input_captured(void);  // runtime/ui/menu.mm: overlay menu or name entry up (it has the keys / pad)

// Buttons held right now (keyboard, gamepad, test script), independent of whether the game polls (movies).
uint64_t input_buttons_now(void) { return (menu_input_captured() ? 0 : key_buttons | pad_buttons) | script_buttons; }

// Keep a press visible for one gameplay update, even if it came and went between two polls.
void input_native_tick_begin(void) {
    input_cappy_tick_begin();
    uint64_t pressed = atomic_exchange(&pending_presses, 0);
    tick_buttons = menu_input_captured() ? 0 : key_buttons | pad_buttons | pressed;
    tick_input_active = true;
}

void input_native_tick_end(void) { tick_input_active = false; input_cappy_tick_end(); }

static int32_t clamp_axis(int32_t v) { return v > 32767 ? 32767 : v < -32767 ? -32767 : v; }

// The walk modifier (#196, Controls "Walk (hold)"): while its key or button is held the left stick may reach only
// walk_speed percent of a full tilt - a key is all or nothing, so without it Mario can only run. The cap is on the
// stick's length, not on each axis: a keyboard's diagonal (both axes at full tilt, length 1.41) then walks as slowly as
// a straight line, and a controller's stick keeps its direction and its finer steps below the cap.
static void walk_cap(int32_t *x, int32_t *y) {
    float cap = (float)g_settings.walk_speed / 100.0f * 32767.0f, len = hypotf((float)*x, (float)*y);
    if (len <= cap) return;
    *x = (int32_t)lroundf((float)*x * cap / len), *y = (int32_t)lroundf((float)*y * cap / len);
}

// A ride recorded once and replayed by scripts (docs/perf-plan-heavy-views.md): ODYSSEY_INPUT_RECORD=<file> writes
// what the game is given at each poll of player 1's pad - buttons and both sticks as the game gets them (keyboard,
// mouse camera and controller already combined) - keyed to the stage's gameplay tick (odyssey_stage_ticks) and the
// poll's number within it; ODYSSEY_INPUT_REPLAY=<file> gives the game exactly that instead, from the first stage tick
// on (before it - the title screen - the usual input applies), and ends the game 2 s after the recording's last tick.
// Both log Mario's position once a second ("[ride] tick N pos x y z"): a replay that follows the ride shows the same
// positions. Not recorded: motion, player 2.
typedef struct { uint32_t tick, poll; uint64_t buttons; int32_t ax[4]; } RideRec;
static void ride_io(uint64_t *b, int32_t ax[4]) {
    static int mode = -1;  // 0 none, 1 record, 2 replay
    static FILE *out;
    static RideRec *recs;
    static size_t nrec, cur;
    static uint64_t last_tick, poll, end_tick;
    extern uint64_t odyssey_stage_ticks(void);
    extern bool odyssey_player_position(float p[3]);
    if (mode < 0) {
        const char *r = getenv("ODYSSEY_INPUT_RECORD"), *p = getenv("ODYSSEY_INPUT_REPLAY");
        mode = 0;
        if (p && *p) {
            FILE *f = fopen(p, "rb");
            if (f) {
                fseek(f, 0, SEEK_END);
                long sz = ftell(f);
                fseek(f, 0, SEEK_SET);
                nrec = sz > 0 ? (size_t)sz / sizeof *recs : 0;
                recs = malloc(nrec * sizeof *recs + 1);
                if (recs && fread(recs, sizeof *recs, nrec, f) == nrec && nrec) mode = 2, end_tick = recs[nrec - 1].tick;
                fclose(f);
            }
            LOG("[ride] replay %s: %s (%zu polls, %llu ticks)\n", p, mode == 2 ? "loaded" : "could not be read", nrec, (unsigned long long)end_tick);
        } else if (r && *r) {
            out = fopen(r, "wb");
            if (out) mode = 1;
            LOG("[ride] recording to %s%s\n", r, out ? "" : ": could not be opened");
        }
    }
    if (!mode) return;
    uint64_t tick = odyssey_stage_ticks();
    if (!tick) return;
    if (tick != last_tick) {
        last_tick = tick, poll = 0;
        float pos[3];
        if (tick % 60 == 0 && odyssey_player_position(pos)) LOG("[ride] tick %llu pos %.0f %.0f %.0f\n", (unsigned long long)tick, pos[0], pos[1], pos[2]);
        if (mode == 1 && tick % 30 == 0) fflush(out);
        if (mode == 2 && tick == end_tick + 1) LOG("[ride] the recording ended at tick %llu\n", (unsigned long long)end_tick);
        if (mode == 2 && tick > end_tick + 120) { extern void vk_exit_now(void); LOG("[ride] replay done\n"); vk_exit_now(); }
    } else poll++;
    if (mode == 1) {
        RideRec rec = {(uint32_t)tick, (uint32_t)poll, *b, {ax[0], ax[1], ax[2], ax[3]}};
        fwrite(&rec, sizeof rec, 1, out);
        return;
    }
    while (cur < nrec && recs[cur].tick < tick) cur++;
    *b = 0, ax[0] = ax[1] = ax[2] = ax[3] = 0;
    if (cur >= nrec || recs[cur].tick != tick) return;  // (a tick without polls in the recording, or past its end)
    size_t i = cur;
    while (i + 1 < nrec && recs[i + 1].tick == tick && recs[i].poll < poll) i++;
    *b = recs[i].buttons;
    memcpy(ax, recs[i].ax, sizeof recs[i].ax);
}

// Screenshot (Controls: "Screenshot"): the window's next picture (game, HUD and anything over it) saved as
// screenshots/Super Odyssey <date> <time>.png in the game's folder. The present saves it (nvn/vulkan/device.c).
void input_screenshot(void) {
    extern char g_window_shot_request[256];
    if (g_window_shot_request[0]) return;  // (one waiting already)
    SDL_CreateDirectory("screenshots");
    time_t t = time(NULL);
    struct tm tm;
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char path[256];
    snprintf(path, sizeof path, "screenshots/Super Odyssey %04d-%02d-%02d %02d-%02d-%02d.png", tm.tm_year + 1900,
             tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    for (int n = 2; n < 100 && SDL_GetPathInfo(path, NULL); n++)  // (two in one second)
        snprintf(path, sizeof path, "screenshots/Super Odyssey %04d-%02d-%02d %02d-%02d-%02d (%d).png", tm.tm_year + 1900,
                 tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, n);
    snprintf(g_window_shot_request, sizeof g_window_shot_request, "%s", path);
    LOG("[input] screenshot: %s\n", path);
}

// NpadFullKeyState / NpadHandheldState / NpadJoy*State share this layout (0x28 bytes):
// {int64 sampling, u64 buttons, AnalogStick L {x,y}, AnalogStick R {x,y}, u32 attributes}
static void fill_state(Cpu *c) {
    uint8_t *s = (uint8_t *)(uintptr_t)c->x[0];
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[1];
    memset(s, 0, 0x28);
    *(int64_t *)s = ++sampling;
    static int nlog;
    if (nlog < 6 && (sampling % 600) == 1) { nlog++; LOG("[input] GetNpadState id %#x lr %llx\n", id, c->x[30]); }
    if (id == 1) { input_cappy_state(s, menu_input_captured()); return; }
    if (id != 0) return;  // Handheld and other players stay disconnected
    extern uint64_t g_watch_lo, g_watch_hi;
    if (id == 0 && !g_pad_obj) g_pad_obj = c->x[1] - 8;
    if (id == 0 && !g_watch_lo && getenv("ODYSSEY_WATCH_PAD")) {
        unsigned lo = 0x98 + 0x10, hi = 0x98 + 0x48;  // offsets from the controller manager
        sscanf(getenv("ODYSSEY_WATCH_PAD"), "%x,%x", &lo, &hi);
        g_watch_lo = c->x[1] - 8 - 0x98 + lo;
        g_watch_hi = c->x[1] - 8 - 0x98 + hi;
        LOG("[input] watching controller object %llx\n", c->x[1] - 8);
    }
    bool menu = menu_input_captured();  // the overlay menu / name entry has the controls (typing there isn't for the game)
    uint64_t b = (menu ? 0 : tick_input_active ? tick_buttons : key_buttons | pad_buttons) | script_buttons;
    {   // injected Plus: held for ~10 presented frames (the game polls several times per frame)
        extern uint64_t renderer_present_count(void);
        static uint64_t until;
        if (g_inject_plus > 0) { until = renderer_present_count() + 10; g_inject_plus = 0; }
        if (renderer_present_count() < until) b |= 1ull << BTN_PLUS;
    }
    // The spin throw (Controls: "Spin throw", #73): the left stick turned two full circles in 0.3 s and the throw (Y)
    // pressed for its last part - the game's spin throw, for a keyboard, or a controller whose stick can't turn that fast.
    // The screenshot (Controls: "Screenshot", #123): the window's next picture as a PNG.
    // Counted in the game's own updates (odyssey_stage_ticks), not time: a slow frame rate must not skip steps.
    bool spin_now = false;
    float spin_angle = 0;
    {
        extern uint64_t odyssey_stage_ticks(void);
        static uint64_t spin_at;  // (the update it started at, + 1)
        uint64_t tick = odyssey_stage_ticks();
        bool spin_pad = atomic_exchange(&spin_pad_pressed, false);
        bool spin_key = atomic_exchange(&spin_key_pressed, false);
        bool spin_press = spin_pad || spin_key;
        // (#154: turning the left stick moved and turned Mario - he drifted right - and the throw pressed near its end
        // could come out as a plain throw before the spin. A shake with Cappy on Mario's head is the game's own spin
        // throw, as the controller's motion gives it: the press shakes for 250 ms instead, the stick untouched.
        // ODYSSEY_SPIN_STICK=1: the stick's two circles and the throw, as before.)
        static int spin_stick = -1;
        if (spin_stick < 0) spin_stick = getenv("ODYSSEY_SPIN_STICK") && atoi(getenv("ODYSSEY_SPIN_STICK"));
        if (spin_press && !menu && !spin_stick) {
            // (a sideways flick, not a shake: see motion_push. ODYSSEY_SPIN_SHAKE=1: the shake, as 1.0.9)
            static int spin_shake = -1;
            if (spin_shake < 0) spin_shake = getenv("ODYSSEY_SPIN_SHAKE") && atoi(getenv("ODYSSEY_SPIN_SHAKE"));
            atomic_store(spin_shake ? &shake_inject_until_ns : &flick_inject_until_ns, plat_now_ns() + 250000000ull);
            spin_press = false;
        }
        if (spin_press && !menu && (!spin_at || tick + 1 - spin_at > 24)) spin_at = tick + 1;
        uint64_t dt = spin_at ? tick + 1 - spin_at : UINT64_MAX;
        if (dt < 18 && !menu) {  // two full turns, 45 degrees an update, then two updates more
            spin_now = true;
            spin_angle = (float)dt * 0.78539816f;
            if (dt >= 10) b |= 1ull << BTN_Y;
        }
        bool shot_pad = atomic_exchange(&shot_pad_pressed, false), shot_key = atomic_exchange(&shot_key_pressed, false);
        if (shot_pad || shot_key) input_screenshot();
        bool up_pad = atomic_exchange(&up_pad_pressed, false), up_key = atomic_exchange(&up_key_pressed, false);
        if ((up_pad || up_key) && !menu)
            atomic_store(&upflick_inject_until_ns, plat_now_ns() + 250000000ull);
        bool down_pad = atomic_exchange(&down_pad_pressed, false), down_key = atomic_exchange(&down_key_pressed, false);
        if ((down_pad || down_key) && !menu)
            atomic_store(&downflick_inject_until_ns, plat_now_ns() + 250000000ull);
        // Homing throw (Controls "Shake button and key", #137): a press throws Cappy (Y for 5 updates) and, 16 updates
        // later with Cappy out, shakes the controller for 250 ms - the homing attack. A shake while Cappy sits on
        // Mario's head is the game's spin throw, which the key gave whenever pressed before (tested: any axis, with or
        // without a turn). Tested in Cap Kingdom: 16 updates / 250 ms sent the hovering Cappy off and back; 12 / 150
        // left it hovering. With Cappy already out, the throw does nothing and the shake homes.
        static uint64_t homing_at;
        static bool homing_was;
        bool homing_down = g_settings.shake_homing && (atomic_load(&shake_pad_down) || bound_key(g_settings.motion_shake_key));
        if (homing_down && !homing_was && !menu && (!homing_at || tick + 1 - homing_at > 20)) homing_at = tick + 1;
        homing_was = homing_down;
        uint64_t ht = homing_at ? tick + 1 - homing_at : UINT64_MAX;
        if (ht < 5 && !menu) b |= 1ull << BTN_Y;
        if (ht == 16 && !menu) atomic_store(&shake_inject_until_ns, plat_now_ns() + 250000000ull);
    }
    // The map (Minus) snaps to a flag and takes A only while the left stick is exactly at rest (StageSceneStateStageMap:
    // al::isNearZero, 0.001): a controller whose stick rests a little past the deadzone slid the map on by itself, and
    // warps did nothing (#252). There a controller's small tilts count as none; elsewhere Mario ignores them himself.
    int32_t plx = pad_lx, ply = pad_ly, prx = pad_rx, pry = pad_ry;
    extern bool odyssey_map_open(void);  // (hle/odyssey_pointer.c)
    if ((plx || ply || prx || pry) && odyssey_map_open()) {
        const float rest = 0.15f * 32767;
        if (hypotf((float)plx, (float)ply) < rest) plx = ply = 0;
        if (hypotf((float)prx, (float)pry) < rest) prx = pry = 0;
    }
    int32_t lx = clamp_axis((menu ? 0 : key_lx + plx + atomic_load(&map_drag_lx)) + script_lx);
    int32_t ly = clamp_axis((menu ? 0 : key_ly + ply + atomic_load(&map_drag_ly)) + script_ly);
    // The walk modifier (Controls, "Walk modifier"). Hold to walk: the limit applies while its key or button is held. Hold
    // to run: it applies unless that is held - and only once a key or button is set, or nothing could lift it. The
    // stick-direction buttons below (the game's menus read them) still see the stick as it was pushed, so a limit never
    // locks the menus.
    int32_t dir_lx = lx, dir_ly = ly;
    {
        bool held = bound_key(g_settings.walk_key) || atomic_load(&walk_pad_down);
        bool set = g_settings.walk_key > 0 || g_settings.walk_pad >= 0;
        if (!menu && (g_settings.walk_mode ? set && !held : held)) walk_cap(&lx, &ly);
    }
    if (spin_now) {  // (the spin throw is not walked)
        lx = (int32_t)(sinf(spin_angle) * 32767), ly = (int32_t)(cosf(spin_angle) * 32767);
        dir_lx = lx, dir_ly = ly;
    }
    int32_t mrx = 0, mry = 0;
    mouse_stick(&mrx, &mry);  // (sampled even under a menu: its movement there is dropped, not saved up)
    {   // ODYSSEY_LOG_MOUSE=1: the mouse's right stick as the game reads it
        static int lm = -1, n;
        if (lm < 0) lm = getenv("ODYSSEY_LOG_MOUSE") != NULL;
        if (lm && (mrx || mry) && n++ % 20 == 0) LOG("[input] mouse camera: right stick %d %d%s\n", mrx, mry, menu ? " (menu up: dropped)" : "");
    }
    int32_t rx = clamp_axis((menu ? 0 : key_rx + prx + mrx) + script_rx);
    int32_t ry = clamp_axis((menu ? 0 : key_ry + pry + mry + atomic_load(&menu_map_zoom)) + script_ry);
    // stick directions also appear as buttons (bits 16-23)
    if (dir_lx < -16000) b |= 1ull << 16;
    if (dir_ly > 16000) b |= 1ull << 17;
    if (dir_lx > 16000) b |= 1ull << 18;
    if (dir_ly < -16000) b |= 1ull << 19;
    if (rx < -16000) b |= 1ull << 20;
    if (ry > 16000) b |= 1ull << 21;
    if (rx > 16000) b |= 1ull << 22;
    if (ry < -16000) b |= 1ull << 23;
    {   int32_t ax[4] = {lx, ly, rx, ry};
        ride_io(&b, ax);
        lx = ax[0], ly = ax[1], rx = ax[2], ry = ax[3];
    }
    *(uint64_t *)(s + 8) = b;
    static uint64_t last_b;
    if (b != last_b && (getenv("ODYSSEY_INPUT") || getenv("ODYSSEY_HOST_INPUT")))
        LOG("[input] id %#x buttons %#llx (sampling %lld, lr %llx)\n", id, (unsigned long long)b, (long long)sampling, c->x[30]);
    last_b = b;
    *(int32_t *)(s + 16) = lx;
    *(int32_t *)(s + 20) = ly;
    *(int32_t *)(s + 24) = rx;
    *(int32_t *)(s + 28) = ry;
    // IsConnected; a pair of Joy-Cons also both halves (IsLeftConnected, IsRightConnected)
    *(uint32_t *)(s + 32) = atomic_load(&pad_style) == 4 ? 1u | 4u | 16u : 1u;
}

HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj", hid_state_fullkey) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyDualStateERKj", hid_state_dual) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyLeftStateERKj", hid_state_left) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj", hid_state_handheld) { fill_state(c); }
HLE_FUNC("_ZN2nn3hid12GetNpadStateEPNS0_17NpadJoyRightStateERKj", hid_state_right) { fill_state(c); }

// GetNpadStates(State *out, int count, const NpadIdType &id) -> how many it wrote, newest first (Odyssey): the newest
// state only - each call has a new sampling number, so the game sees a fresh sample every poll.
static void fill_states(Cpu *c) {
    if ((int32_t)c->x[1] < 1) { c->x[0] = 0; return; }
    c->x[1] = c->x[2];
    fill_state(c);
    c->x[0] = 1;
}
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj", hid_states_fullkey) { fill_states(c); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyDualStateEiRKj", hid_states_dual) { fill_states(c); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj", hid_states_left) { fill_states(c); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj", hid_states_handheld) { fill_states(c); }
HLE_FUNC("_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj", hid_states_right) { fill_states(c); }

// ShowControllerSupport(ControllerSupportResultInfo *out, const ControllerSupportArg &) -> Result (Odyssey, at boot):
// the system's "connect a controller" applet, which our am service doesn't have (the game waited for it forever).
// Respect the requested player limit; assigning Cappy must not turn boot/single-player prompts into co-op.
HLE_FUNC("_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE",
         hid_show_controller_support) {
    uint8_t *out = (uint8_t *)(uintptr_t)c->x[0];
    const uint8_t *arg = (const uint8_t *)(uintptr_t)c->x[1];
    bool asks_two = arg && (int8_t)arg[1] >= 2 && !arg[5];
    input_cappy_two_players(asks_two);
    bool two = input_cappy_id() && asks_two;
    if (out) {
        memset(out, 0, 8);
        out[0] = two ? 2 : 1;
    }
    static int nlog;
    if (nlog++ < 8) LOG("[input] ShowControllerSupport: %d player(s), requested %d..%d, single %d\n",
        two ? 2 : 1, arg ? (int8_t)arg[0] : 0, arg ? (int8_t)arg[1] : 0, arg ? arg[5] : 0);
    c->x[0] = RES_OK;
}

// Mario: a Pro Controller or a pair of Joy-Cons (note_style); the assigned Cappy controller: FullKey; no Handheld style.
HLE_FUNC("_ZN2nn3hid15GetNpadStyleSetERKj", hid_style_set) {
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[0];
    static int nlog;
    if (nlog++ < 4) LOG("[input] GetNpadStyleSet id %#x\n", id);
    if (nlog == 1) note_style();  // (a forced style with no controller yet)
    c->x[0] = id == 0 ? atomic_load(&pad_style) : (id == 1 && input_cappy_id()) ? (input_cappy_pair() ? 4 : 1) : 0; // no handheld controller
}

// BindNpadStyleSetUpdateEvent(id, SystemEventType*, clear mode): signaled once so the game sees a
// controller connected.
HLE_FUNC("_ZN2nn3hid27BindNpadStyleSetUpdateEventERKjPNS_2os15SystemEventTypeENS3_14EventClearModeE", hid_bind_style_event) {
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[0];
    uint32_t w, r;
    KEvent *ev = kernel_create_event_pair(&w, &r);
    pthread_mutex_lock(&g_klock);
    kernel_signal(ev);
    if (id == 1) for (unsigned i = 0; i < sizeof style_events / sizeof *style_events; i++)
        if (!style_events[i] || !handle_get(style_events[i])) { style_events[i] = w; break; }
    pthread_mutex_unlock(&g_klock);
    uint64_t clear_mode = c->x[2];
    c->x[0] = c->x[1];
    c->x[1] = r;
    c->x[2] = 0;
    c->x[3] = clear_mode;
    guest_call(c, guest_sym("_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE"));
    LOG("[input] style set update event bound\n");
}

static void vibration_hd_sample(float out[4], const float value[4], float strength) {
    for (int b = 0; b < 2; b++) {
        float amp = value[2 * b], freq = value[2 * b + 1];
        out[2 * b] = isfinite(amp) ? fminf(fmaxf(amp, 0), 1) * strength : 0;
        out[2 * b + 1] = isfinite(freq) && freq > 0 ? freq : (b ? 320 : 160);
    }
}

// Vibration: the SDK's recompiled vibration thread sends the game's HD rumble -
// a low and a high band's amplitude and frequency for each side of the controller -
// through the hid service (services/hid_set.c: SendVibrationValue(s)) to here: onto the gamepad's two motors, the
// stronger side per band (low band: the low-frequency motor). Sent again while it lasts, so a value runs 250 ms at most:
// a game that stops sending stops the rumble. Controls tab "Vibration" (`vibration` in settings.ini).
// Switch 2 controllers over Bluetooth and the primary DualSense with RenHDrum take both bands per side,
// before the two-motor mix. The VibrationValue is low amplitude, low frequency, high amplitude, high frequency.
void input_vibration(uint32_t handle, const float value[4]) {
    static float lo[2][2], hi[2][2];
    static float hd[2][2][4] = {{{0, 160, 0, 320}, {0, 160, 0, 320}}, {{0, 160, 0, 320}, {0, 160, 0, 320}}};
    static uint16_t last_l[2], last_h[2];
    static uint64_t last_ns[2];
    static int log = -1;  // ODYSSEY_LOG_RUMBLE=1: each change sent to the gamepad
    if (log < 0) log = getenv("ODYSSEY_LOG_RUMBLE") != NULL;
    int side = handle & 1;
    unsigned player = (handle >> 8) & 0xff;
    if (player > 1) return;
    float amp_low = value[0], amp_high = value[2];
    lo[player][side] = isfinite(amp_low) ? amp_low : 0, hi[player][side] = isfinite(amp_high) ? amp_high : 0;
    float strength = g_settings.rumble_strength > 0 && g_settings.rumble_strength <= 100 ? g_settings.rumble_strength / 100.0f : 1.0f;
    {   // (a Switch 2 controller over Bluetooth: the game's own values, both sides, as they come)
        uint32_t id = player == 1 ? input_cappy_id() : input_primary_id();
        if (id && switch2_owns(id)) {
            float *o = hd[player][side];
            vibration_hd_sample(o, value, g_settings.rumble ? strength : 0);
            if (log) LOG("[input] rumble player %u side %d: %.2f @ %.0f Hz, %.2f @ %.0f Hz (Switch 2 controller)\n", player + 1,
                         side, o[0], o[1], o[2], o[3]);
            switch2_rumble_hd(id, (const float (*)[4])hd[player]);
            return;
        }
    }
#ifdef _WIN32
    if (player == 0 && dualsense_haptics_has_pad()) {
        float sample[4];
        vibration_hd_sample(sample, value, g_settings.rumble ? strength : 0);
        pthread_mutex_lock(&pad_rumble_lock);
        bool handled = dualsense_haptics_vibration(side, sample);
        if (handled && (last_l[0] || last_h[0])) {
            SDL_RumbleGamepad(pad, 0, 0, 0);
            last_l[0] = last_h[0] = 0;
        }
        pthread_mutex_unlock(&pad_rumble_lock);
        if (handled) {
            if (log) LOG("[haptics] side %d: %.2f @ %.0f Hz, %.2f @ %.0f Hz\n",
                         side, sample[0], sample[1], sample[2], sample[3]);
            return;
        }
    }
#endif
    float l = fmaxf(lo[player][0], lo[player][1]), h = fmaxf(hi[player][0], hi[player][1]);
    if (!g_settings.rumble) l = h = 0;
    // (the Joy-Cons' actuators are strong: the game's amplitudes are mostly 0.02-0.2, which an Xbox-style gamepad's
    // motors barely turn at - small ones get a boost there, (a + a^0.4) / 2: 0.04 -> 0.2, 0.17 -> 0.37, 1 -> 1; below
    // 0.015, nothing. Not on controllers with HD rumble or voice coils - Switch Pro, Joy-Con, DualSense: they take the
    // game's amplitudes as on the Switch. Boosted there, the game's steady footstep rumble (~0.1 while walking) became
    // a constant strong buzz on a Pro Controller - owner, 2026-11-15)
    bool fine = atomic_load(&pad_is_fine);
    if (fine) {
        l = l < 0.015f ? 0 : fminf(l, 1);
        h = h < 0.015f ? 0 : fminf(h, 1);
    } else {
        l = l < 0.015f ? 0 : (fminf(l, 1) + powf(fminf(l, 1), 0.4f)) * 0.5f;
        h = h < 0.015f ? 0 : (fminf(h, 1) + powf(fminf(h, 1), 0.4f)) * 0.5f;
    }
    l *= strength, h *= strength;
    uint16_t L = (uint16_t)(l * 65535.0f), H = (uint16_t)(h * 65535.0f);
    uint64_t now = plat_now_ns();
    if (L == last_l[player] && H == last_h[player] && (!(L | H) || now - last_ns[player] < 100000000ull)) return;
    last_l[player] = L, last_h[player] = H, last_ns[player] = now;
    if (log) LOG("[input] rumble player %u %.2f %.2f\n", player + 1, L / 65535.0, H / 65535.0);
    if (player == 1) { input_cappy_rumble(L / 65535.0f, H / 65535.0f); return; }
    // (held under pad_rumble_lock so SDL_CloseGamepad on the event thread cannot race with SDL_RumbleGamepad)
    pthread_mutex_lock(&pad_rumble_lock);
    if (pad) SDL_RumbleGamepad(pad, L, H, (L | H) ? 250 : 0);
    pthread_mutex_unlock(&pad_rumble_lock);
}

HLE_FUNC("_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", hid_init_vibration) { (void)c; }
HLE_FUNC("_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", hid_vibration_handles) {
    uint32_t *out = (uint32_t *)(uintptr_t)c->x[0];
    int n = (int)c->x[1] < 2 ? (int)c->x[1] : 2;
    uint32_t id = *(uint32_t *)(uintptr_t)c->x[2];
    for (int i = 0; i < n; i++) out[i] = (id & 0xFF) << 8 | (uint32_t)i | 0x03000000u;  // type, player, position
    c->x[0] = (uint64_t)n;
}
HLE_FUNC("_ZN2nn3hid22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE", hid_vibration_info) {
    uint32_t *info = (uint32_t *)(uintptr_t)c->x[0];
    uint32_t h = *(uint32_t *)(uintptr_t)c->x[1];
    info[0] = 1;        // VibrationDeviceType_LinearResonantActuator
    info[1] = h & 1;    // position: left / right
}
