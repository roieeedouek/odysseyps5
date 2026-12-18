// In-game overlay menu built with Dear ImGui (Metal renderer on macOS, Vulkan elsewhere; input fed from SDL events).
//
// Threads: SDL events arrive on the main thread and are queued; the menu is laid out and drawn on the
// render thread inside backend_present, after the game image, into the same drawable.
#ifdef __APPLE__
#import <Metal/Metal.h>
#endif
#include <string>
#include "../hle/dsu.h"
extern "C" void input_controller_style_changed(void);  // (hle/input.c: Controls > Controller type)
#ifdef _WIN32
extern "C" void input_haptics_refresh(void);           // (hle/input.c: Controls > DualSense HD haptics)
extern "C" const char *dualsense_haptics_status(void); // (hle/dualsense_haptics.c: live RenHDrum status)
#endif
#include <SDL3/SDL.h>
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <atomic>
#include <algorithm>
#include <vector>

#include "imgui.h"
#include "option_rows.h"
#include "option_notes.h"
#include "game_page.h"
#include "performance.h"
#include "steam_shortcut.h"
#include "imgui_internal.h"  // (NavCursorVisible)
#include "osk.h"
#include "../game_font.h"
#include "theme.h"
#include "ui_anim.h"
#include "i18n.h"
#ifdef __APPLE__
#include "imgui_impl_metal.h"
#else
#include "imgui_impl_vulkan.h"
extern "C" bool vk_imgui_backend_init(void);  // runtime/nvn/vulkan/imgui_glue.cpp
#endif
extern "C" void controls_actions_draw(void);   // runtime/ui/controls_ui.mm: shake, spin throw, screenshot bindings
extern "C" int nfp_figure_count(void);         // runtime/hle/nfp.c: the virtual amiibo's figures
extern "C" const char *nfp_figure_name(int i);

extern "C" {
#include "../hle.h"
#include "../mods.h"
#include "../code_patches.h"
#include "../localization.h"
#include "../version.h"  // (APP_VERSION beside the name)
#include "../ptbr_install.h"
#include "../smoo_install.h"
#include "../diagnostics.h"
#include "../platform.h"
#include "../settings.h"
#include "../smooit.h"
#include "../updater.h"
#include "menu.h"
#include "setup.h"
void input_reset(void);
void controls_bindings_draw(float scale);  // controls_ui.mm
void controls_feed(void);  // controls_ui.mm: both tables as rows, for the game's own page
#include "../input_bind.h"
#include "../paths.h"
}

// ------------------------------------------------------------------ state shared with the main thread
static std::atomic<bool> g_open{false};
static std::atomic<bool> g_quit_prompt{false};
static bool g_restore_prompt, g_restore_ok;  // (Quit tab: Restore defaults - restore_dialog_ingame)
static char g_restore_note[640];
static std::atomic<bool> g_setup{false};  // the first-start setup page (setup.mm) instead of the menu
// The live picture (option_rows.mm opt_end): the rectangle of the menu left open onto the game, this frame's and the
// last one's (the menu is painted before the page says where it is)
static float g_hole[4], g_hole_prev[4];
static bool g_hole_set, g_hole_prev_set;
static std::atomic<bool> g_text_busy{false};  // a text field / the on-screen keyboard has the keys (render thread: ui_text_busy)
static std::atomic<bool> g_want_window_apply{false};
static std::atomic<bool> g_draw_mouse_cursor{false};
static std::atomic<int> g_last_fullscreen{BORDERLESS};
struct DisplayChoice { SDL_DisplayID id; char label[160]; };
static std::vector<DisplayChoice> g_displays;
static pthread_mutex_t g_displays_mutex = PTHREAD_MUTEX_INITIALIZER;
static std::atomic<bool> g_displays_dirty{true};

// SDL display queries and window changes stay on the event thread. The renderer
// only consumes this snapshot to draw the settings row.
static void refresh_displays(void) {
    if (!g_displays_dirty.exchange(false)) return;
    int count = 0;
    SDL_DisplayID *ids = SDL_GetDisplays(&count);
    std::vector<DisplayChoice> choices;
    DisplayChoice automatic = {};
    snprintf(automatic.label, sizeof automatic.label, "Current display");
    choices.push_back(automatic);
    for (int i = 0; ids && i < count && i < 64; i++) {
        DisplayChoice d = {}; d.id = ids[i];
        const char *name = SDL_GetDisplayName(d.id);
        const SDL_DisplayMode *mode = SDL_GetDesktopDisplayMode(d.id);
        snprintf(d.label, sizeof d.label, "%d: %s (%d x %d)", i + 1, name ? name : "Display", mode ? mode->w : 0, mode ? mode->h : 0);
        choices.push_back(d);
    }
    SDL_free(ids);
    pthread_mutex_lock(&g_displays_mutex);
    g_displays.swap(choices);
    pthread_mutex_unlock(&g_displays_mutex);
}
extern "C" bool menu_stats_visible(void) {
    return g_settings.show_fps || g_settings.performance_overlay;
}

struct QEvent {
    enum { KEY, ANALOG, MOUSE_POS, MOUSE_BUTTON, WHEEL, TEXT, RESET } kind;
    ImGuiKey key;
    bool down;
    float value, x, y;
    int button;
    char text[32];
};
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<QEvent> q_events;
float g_pixel_density = 1;

static void push(const QEvent &e) {
    pthread_mutex_lock(&q_lock);
    q_events.push_back(e);
    pthread_mutex_unlock(&q_lock);
}

// ---- Menu recorder (Quit tab, Diagnostics: "Record menu input"; off until chosen, not saved): every input the window
// gets - each controller button and stick direction with the controller it came from, mouse buttons with their click
// count and source, touches, keys - whether or not the menu is open, and what the menu did with it: the events it took
// per frame, the row the cursor is on, each row a press changed and how, tabs, opening and closing. One text line each,
// with the time and the menu's frame, to menu-recording.txt beside the log (the game's folder when there is none).
// For problems such as one press acting twice: two controllers sending the same press, a click and a touch together.
static std::atomic<FILE *> g_rec{nullptr};
static pthread_mutex_t g_rec_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_rec_path[1024];
static uint64_t g_rec_t0;
static std::atomic<int> g_rec_frame{0};
extern "C" void menu_rec(const char *fmt, ...) {
    FILE *f = g_rec.load();
    if (!f) return;
    char line[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_rec_lock);
    if ((f = g_rec.load())) {
        fprintf(f, "%9.3f s  frame %-7d %s\n", (SDL_GetTicksNS() - g_rec_t0) / 1e9, g_rec_frame.load(), line);
        fflush(f);  // (a crash or a forced quit keeps every line)
    }
    pthread_mutex_unlock(&g_rec_lock);
}
static void rec_start(void) {
    if (g_rec.load()) return;
    const char *log = plat_log_path();
    char dir[1024] = ".";
    if (log && *log) {
        strlcpy(dir, log, sizeof dir);
        char *s = strrchr(dir, '/'), *b = strrchr(dir, '\\');
        if (b > s) s = b;
        if (s) *s = 0;
        else strlcpy(dir, ".", sizeof dir);
    }
    snprintf(g_rec_path, sizeof g_rec_path, "%s/menu-recording.txt", dir);
    FILE *f = fopen(g_rec_path, "w");
    if (!f) { LOG("[menu] recording: could not open %s\n", g_rec_path); g_rec_path[0] = 0; return; }
    g_rec_t0 = SDL_GetTicksNS();
    fprintf(f, "Menu recording, %s %s\n", RT_APP_NAME, APP_VERSION);
    int n = 0;
    SDL_JoystickID *pads = SDL_GetGamepads(&n);
    fprintf(f, "Controllers connected: %d\n", n);
    for (int i = 0; pads && i < n; i++)
        fprintf(f, "  pad %u \"%s\" %04x:%04x%s\n", (unsigned)pads[i], SDL_GetGamepadNameForID(pads[i]) ? SDL_GetGamepadNameForID(pads[i]) : "?",
                SDL_GetGamepadVendorForID(pads[i]), SDL_GetGamepadProductForID(pads[i]),
                SDL_IsJoystickVirtual(pads[i]) ? " (virtual)" : "");
    SDL_free(pads);
    fprintf(f, "\n");
    g_rec.store(f);
    LOG("[menu] recording menu input to %s\n", g_rec_path);
}
static void rec_stop(void) {
    pthread_mutex_lock(&g_rec_lock);
    FILE *f = g_rec.exchange(nullptr);
    if (f) { fprintf(f, "(recording stopped)\n"); fclose(f); }
    pthread_mutex_unlock(&g_rec_lock);
    if (f) LOG("[menu] menu recording stopped: %s\n", g_rec_path);
}
static const char *rec_pad_button(int b) {
    static const char *const n[] = {"A(south)", "B(east)", "X(west)", "Y(north)", "Back", "Guide", "Start", "LStick",
                                    "RStick", "L", "R", "DpadUp", "DpadDown", "DpadLeft", "DpadRight", "Misc1",
                                    "RPaddle1", "LPaddle1", "RPaddle2", "LPaddle2", "Touchpad"};
    return b >= 0 && b < (int)(sizeof n / sizeof *n) ? n[b] : "?";
}
// the raw event, before the menu decides anything (menu_handle_event's first line)
static void rec_event(const SDL_Event *e) {
    static bool env_checked;  // ODYSSEY_MENU_RECORD=1 (e.g. Steam's launch options): recording from the start
    if (!env_checked) {
        env_checked = true;
        const char *v = getenv("ODYSSEY_MENU_RECORD");
        if (v && atoi(v)) rec_start();
    }
    if (!g_rec.load()) return;
    const unsigned long long ms = (unsigned long long)(e->common.timestamp / 1000000);
    switch (e->type) {
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP:
        menu_rec("pad %u %-9s %s  (event time %llu ms)", (unsigned)e->gbutton.which, rec_pad_button(e->gbutton.button),
                 e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ? "down" : "up", ms);
        break;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {  // (only crossing the menu's stick thresholds, not every movement)
        static int8_t zone[64][6];
        int a = e->gaxis.axis, w = (int)(e->gaxis.which & 63);
        if (a < 0 || a > 5) break;
        float v = e->gaxis.value / 32767.0f;
        int z = v > 0.55f ? 1 : v < -0.55f ? -1 : 0;
        if (z != zone[w][a]) {
            zone[w][a] = (int8_t)z;
            static const char *const an[] = {"LeftX", "LeftY", "RightX", "RightY", "LTrigger", "RTrigger"};
            menu_rec("pad %u axis %s %s (%.2f)  (event time %llu ms)", (unsigned)e->gaxis.which, an[a],
                     z > 0 ? "+" : z < 0 ? "-" : "centre", v, ms);
        }
        break;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        menu_rec("mouse %s button %d %s, clicks %d at %.0f,%.0f%s  (event time %llu ms)",
                 e->button.which == SDL_TOUCH_MOUSEID ? "(from touch)" : e->button.which == SDL_PEN_MOUSEID ? "(from pen)" : "",
                 e->button.button, e->type == SDL_EVENT_MOUSE_BUTTON_DOWN ? "down" : "up", e->button.clicks, e->button.x,
                 e->button.y, "", ms);
        break;
    case SDL_EVENT_MOUSE_WHEEL:
        menu_rec("mouse wheel %.1f,%.1f  (event time %llu ms)", e->wheel.x, e->wheel.y, ms);
        break;
    case SDL_EVENT_FINGER_DOWN: case SDL_EVENT_FINGER_UP:
        menu_rec("touch %s at %.3f,%.3f  (event time %llu ms)", e->type == SDL_EVENT_FINGER_DOWN ? "down" : "up", e->tfinger.x,
                 e->tfinger.y, ms);
        break;
    case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
        menu_rec("key %s %s%s  (event time %llu ms)", SDL_GetScancodeName(e->key.scancode),
                 e->type == SDL_EVENT_KEY_DOWN ? "down" : "up", e->key.repeat ? " (repeat)" : "", ms);
        break;
    case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_REMOVED:
        menu_rec("pad %u %s", (unsigned)e->gdevice.which, e->type == SDL_EVENT_GAMEPAD_ADDED ? "connected" : "disconnected");
        break;
    case SDL_EVENT_WINDOW_FOCUS_GAINED: case SDL_EVENT_WINDOW_FOCUS_LOST:
        menu_rec("window focus %s", e->type == SDL_EVENT_WINDOW_FOCUS_GAINED ? "gained" : "lost");
        break;
    default: break;
    }
}

static void reset_menu_events(void) {
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    QEvent reset = {};
    reset.kind = QEvent::RESET;
    q_events.push_back(reset);
    pthread_mutex_unlock(&q_lock);
}

bool menu_is_open(void) { return g_open.load(); }
void menu_setup_mode(bool on) { g_setup.store(on); }
// (render thread, before the menu's frame) last frame's rectangle, in the window's pixels
extern "C" bool menu_live_picture_px(float r[4]) {
    if (g_setup.load() || !g_open.load() || !g_hole_set) return false;
    ImVec2 fb = ImGui::GetIO().DisplayFramebufferScale;
    float sx = fb.x > 0 ? fb.x : 1, sy = fb.y > 0 ? fb.y : 1;
    r[0] = g_hole[0] * sx, r[1] = g_hole[1] * sy, r[2] = g_hole[2] * sx, r[3] = g_hole[3] * sy;
    return true;
}
bool menu_live_picture(float x0, float y0, float x1, float y1) {
    if (g_setup.load() || !g_open.load()) return false;  // (the start page: no game behind it)
    g_hole[0] = x0, g_hole[1] = y0, g_hole[2] = x1, g_hole[3] = y1;
    g_hole_set = true;
    return true;
}
static void set_open(bool open);
extern "C" void menu_test_open(void) {
    set_open(true);
    if (getenv("ODYSSEY_MENU_TAB")) { extern int g_tab_request_ext; g_tab_request_ext = atoi(getenv("ODYSSEY_MENU_TAB")); }
}

// Opened from the game's own Options (#130): first a page as the game's own (native_page), with the game's sounds
// until the menu closes; F1 or its All settings row there opens the whole menu. (The menu has the game's look always.)
static std::atomic<bool> g_game_look{false}, g_native_page{false};
// Exit Game in the game's title / pause menu (hle/odyssey_exit_row.c): only the "Quit game?" question, over the game
static std::atomic<bool> g_quit_only{false};
static int native_cat_tab(int cat);
enum { CAT_SYSTEM = 7 };  // (k_native_cats)
static std::atomic<int> g_native_cat{-1};  // (native_page: the category open, -1 the list)

enum { SOUND_CURSOR = 1, SOUND_DECIDE = 2, SOUND_CANCEL = 4 };
extern "C" void odyssey_options_sound(int which);  // hle/odyssey_options.c

void menu_tabs_focus(bool first_tab);
static void set_open(bool open) {
    if (open == g_open.load()) return;
    g_open.store(open);
    // (the live picture's place is the whole menu's alone, set by its page each frame: kept from its last frame it
    // made the renderer draw the game small in that old place under the next PC Settings page or Exit Game question -
    // a ghost of the menu's preview on the right, Deck 2026-12-12)
    g_hole_set = g_hole_prev_set = false;
    if (!open && g_game_look.exchange(false)) odyssey_options_sound(SOUND_CANCEL);
    if (!open) g_native_page = false, g_quit_only = false;
    menu_rec("menu %s", open ? "OPENED" : "CLOSED");
    reset_menu_events();
    input_reset();  // nothing held while the menu had focus leaks into the game
    bind_capture_cancel();
    if (open) {
        static bool opened;  // the controller's cursor: the first tab (Controls) the first time this session, later the
        menu_tabs_focus(!opened);  // selected one
        opened = true;
    }
    else { settings_save(); osk_cancel(); g_text_busy = false; }
}

static ImGuiKey key_from_scancode(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_ESCAPE: return ImGuiKey_Escape;
    case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
    case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
    case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
    case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
    case SDL_SCANCODE_RETURN: return ImGuiKey_Enter;
    case SDL_SCANCODE_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
    case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
    case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
    case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;
    case SDL_SCANCODE_HOME: return ImGuiKey_Home;
    case SDL_SCANCODE_END: return ImGuiKey_End;
    case SDL_SCANCODE_PAGEUP: return ImGuiKey_PageUp;
    case SDL_SCANCODE_PAGEDOWN: return ImGuiKey_PageDown;
    case SDL_SCANCODE_LSHIFT: return ImGuiKey_LeftShift;
    case SDL_SCANCODE_RSHIFT: return ImGuiKey_RightShift;
    case SDL_SCANCODE_LCTRL: return ImGuiKey_LeftCtrl;
    case SDL_SCANCODE_RCTRL: return ImGuiKey_RightCtrl;
    case SDL_SCANCODE_LGUI: return ImGuiKey_LeftSuper;
    case SDL_SCANCODE_RGUI: return ImGuiKey_RightSuper;
    case SDL_SCANCODE_A: return ImGuiKey_A;
    case SDL_SCANCODE_C: return ImGuiKey_C;
    case SDL_SCANCODE_V: return ImGuiKey_V;
    case SDL_SCANCODE_X: return ImGuiKey_X;
    case SDL_SCANCODE_Z: return ImGuiKey_Z;
    case SDL_SCANCODE_Q: return ImGuiKey_Q;  // previous tab
    case SDL_SCANCODE_E: return ImGuiKey_E;  // next tab
    default: return ImGuiKey_None;
    }
}

// By the button's label: A (Xbox, Steam Deck, Switch) or Cross (PlayStation) confirms, B or Circle goes back - the
// bottom button on Xbox / PlayStation / Steam Deck controllers, the right one on Nintendo's (owner 2026-11-16: it was
// the Nintendo layout on every controller, so B / Circle confirmed there).
static ImGuiKey key_from_pad(SDL_JoystickID pad, Uint8 b) {
    // The game's own pages (native_page, opened from its Options): its buttons, by place - the game's A confirms and its
    // B goes back, as on the Options screen under them (owner on the Steam Deck, 2026-12-11: B didn't go back there).
    // By place also because the Deck sends each press twice, from its own controller and from Steam's virtual one,
    // and a label each way made one press both confirm and back: on the list, confirm won and reopened the page.
    if ((g_native_page.load() || g_quit_only.load()) && (b == SDL_GAMEPAD_BUTTON_SOUTH || b == SDL_GAMEPAD_BUTTON_EAST)) {
        if (b == g_bind_pad[BIND_A]) return ImGuiKey_GamepadFaceDown;
        if (b == g_bind_pad[BIND_B]) return ImGuiKey_GamepadFaceRight;
        return b == SDL_GAMEPAD_BUTTON_EAST ? ImGuiKey_GamepadFaceDown : ImGuiKey_GamepadFaceRight;  // (the game's places)
    }
    if (b == SDL_GAMEPAD_BUTTON_SOUTH || b == SDL_GAMEPAD_BUTTON_EAST) {
        SDL_Gamepad *gp = SDL_GetGamepadFromID(pad);
        SDL_GamepadButtonLabel l = gp ? SDL_GetGamepadButtonLabel(gp, (SDL_GamepadButton)b) : SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
        if (l == SDL_GAMEPAD_BUTTON_LABEL_A || l == SDL_GAMEPAD_BUTTON_LABEL_CROSS) return ImGuiKey_GamepadFaceDown;   // activate
        if (l == SDL_GAMEPAD_BUTTON_LABEL_B || l == SDL_GAMEPAD_BUTTON_LABEL_CIRCLE) return ImGuiKey_GamepadFaceRight; // back
        return b == SDL_GAMEPAD_BUTTON_SOUTH ? ImGuiKey_GamepadFaceDown : ImGuiKey_GamepadFaceRight;  // (unknown: bottom)
    }
    switch (b) {
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

// ---- software keyboard (runtime/hle/swkbd.c: the game's name entry etc.) --------------------------------------
// The game thread waits in menu_keyboard_run (re-presenting the last frame); this dialog takes the text: typed
// directly when the player last used a keyboard, an on-screen keyboard (d-pad + A, B deletes, Start / + OK) when
// they last used a controller.
static std::atomic<int> g_kbd{0};  // 1 open, 2 confirmed, 3 cancelled
static std::atomic<bool> g_last_pad{false};
static char g_kbd_text[96], g_kbd_title[128];
static std::atomic<unsigned> g_kbd_asked{0};  // which question this is: the next one may follow before a frame without any
static int g_kbd_max = 8;
// A notice the game thread waits on in menu_notice_run, like the name entry (runtime/hle/applets.c: a system applet
// this version has nothing to show for)
static std::atomic<int> g_note{0};  // 1 shown, 2 closed
static char g_note_title[128], g_note_text[800];
static bool page_waiting() { return game_page_up() && bind_capture_active(NULL, NULL, NULL); }  // (a binding, on the game's page)
static bool capturing() { return g_open.load() || g_kbd.load() == 1 || g_note.load() == 1 || g_setup.load(); }
extern "C" bool input_pointer_visible(void);  // (runtime/hle/input.c: the game's menus, the pointer free)
// Draw the settings pointer in the overlay so it also appears in fullscreen.
static void sync_mouse_cursor(bool ui_active) {
    SDL_Window *mouse_window = SDL_GetMouseFocus();
    bool focused = mouse_window && mouse_window == SDL_GetKeyboardFocus();
    bool draw_cursor = focused && g_open.load() && !g_setup.load();
    if (draw_cursor && !g_draw_mouse_cursor.load()) {
        float x, y;
        SDL_GetMouseState(&x, &y);
        QEvent q = {};
        q.kind = QEvent::MOUSE_POS;
        q.x = x * g_pixel_density;
        q.y = y * g_pixel_density;
        push(q);
    }
    g_draw_mouse_cursor.store(draw_cursor);
    bool game_ptr = input_pointer_visible();  // (asked every frame: its ODYSSEY_LOG_MOUSE line in unfocused tests too)
    bool show = !focused || (ui_active && !draw_cursor) || (!ui_active && game_ptr);
    static int log_cursor = -1;
    if (log_cursor < 0) log_cursor = getenv("ODYSSEY_LOG_CURSOR") != NULL;
    static int last = -1;
    int state = (mouse_window != NULL) | focused << 1 | draw_cursor << 2 | show << 3 | ui_active << 4 |
                (mouse_window && SDL_GetWindowRelativeMouseMode(mouse_window)) << 5;
    if (log_cursor && state != last) {
        LOG("[cursor] mouse focus %d, focused %d, drawn %d, system %d, ui %d, relative %d\n", mouse_window != NULL, focused,
            draw_cursor, show, ui_active, mouse_window ? SDL_GetWindowRelativeMouseMode(mouse_window) : -1);
        last = state;
    }
    if (show == SDL_CursorVisible()) return;
    if (show) SDL_ShowCursor();
    else SDL_HideCursor();
}
// (frame interpolation's presenter, runtime/nvn/vulkan/device.c, draws the overlay without the render lock) nothing open
// that takes input or runs the menu's actions, and the overlay drawn once (ImGui uploads its fonts on the first frame)
static std::atomic<bool> g_drawn;
extern "C" bool menu_overlay_lockfree(void) { return !capturing() && !game_page_up() && (!menu_stats_visible() || g_drawn.load()); }
// The game gets no input while this is true (runtime/hle/input.c): menu or name entry up.
extern "C" bool menu_input_captured(void) { return capturing() || page_waiting(); }

bool menu_handle_event(const SDL_Event *e) {
    rec_event(e);
    if (e->type == SDL_EVENT_DISPLAY_ADDED || e->type == SDL_EVENT_DISPLAY_REMOVED) {
        g_displays_dirty.store(true);
        g_want_window_apply.store(true);
    }
    static SDL_JoystickID back_pad, start_pad;
    static bool stick_down[4];
    if (e->type == SDL_EVENT_WINDOW_FOCUS_GAINED) g_app_unfocused = false;
    if (e->type == SDL_EVENT_WINDOW_FOCUS_LOST) {
        g_app_unfocused = true;  // (the audio's Mute in background)
        back_pad = start_pad = 0;
        for (bool &held : stick_down) held = false;
        if (capturing()) reset_menu_events();
        return false;  // also clear the game's input
    }
    if (e->type == SDL_EVENT_GAMEPAD_REMOVED) {
        if (back_pad == e->gdevice.which) back_pad = 0;
        if (start_pad == e->gdevice.which) start_pad = 0;
        if (capturing()) reset_menu_events();
        return false;
    }
    // SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS delivers controller input even while an overlay (SteamOS,
    // Xbox Game Bar) or another window has focus: ignore it here so navigating SteamOS never changes settings (#251).
    if (g_app_unfocused && (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || e->type == SDL_EVENT_GAMEPAD_BUTTON_UP ||
                            e->type == SDL_EVENT_GAMEPAD_AXIS_MOTION)) {
        back_pad = start_pad = 0;
        for (bool &held : stick_down) held = false;
        return false;
    }
    // Controls tab waiting for a new binding: it takes the press - in the menu and on the configuration page before the
    // game (g_setup: there the prompt waited for ever, it never got a key or a click - #40)
    if ((g_open.load() || g_setup.load()) && bind_capture_event(e)) return true;
    if (page_waiting()) {  // (the same on the game's own page; what was pressed reaches the game at its next press)
        bool took = bind_capture_event(e);
        if (!page_waiting()) input_reset();
        if (took) return true;
    }
    if (e->type == SDL_EVENT_KEY_DOWN) g_last_pad = false;
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) g_last_pad = true;
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {  // Enter confirms, Esc cancels
        if (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER) { g_kbd = 2; return true; }
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) { g_kbd = 3; return true; }
    }
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button == SDL_GAMEPAD_BUTTON_START) {
        g_kbd = 2;
        return true;
    }
    if (g_note.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat &&  // Enter / Space / Esc: OK
        (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER ||
         e->key.scancode == SDL_SCANCODE_SPACE || e->key.scancode == SDL_SCANCODE_ESCAPE)) {
        g_note = 2;
        return true;
    }
    // typing (a text field, the on-screen keyboard, the name entry): keys are text, not menu shortcuts
    bool typing = g_kbd.load() == 1 || (g_open.load() && g_text_busy.load());
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        // F1, F8 or Ctrl+Esc (Windows keeps Ctrl+Esc for its Start menu); Esc alone pauses the game like a native PC
        // game - it is the game's + (hle/input.c) - and its Options > PC Settings opens this menu in the game's look
        if (!e->key.repeat && !g_setup.load() && (e->key.scancode == SDL_SCANCODE_F1 || e->key.scancode == SDL_SCANCODE_F8 ||
                                                  (e->key.scancode == SDL_SCANCODE_ESCAPE && (e->key.mod & SDL_KMOD_CTRL) &&
                                                   !g_open.load()))) {
            if (typing || g_quit_prompt.load()) return true;
            if (g_open.load() && g_native_page.load() && e->key.scancode != SDL_SCANCODE_ESCAPE) {  // (the game's page: all)
                extern int g_tab_request_ext;
                if (int c = g_native_cat.load(); c >= 0) g_tab_request_ext = native_cat_tab(c);
                g_native_page = false;
                menu_tabs_focus(false);
            } else set_open(!g_open.load());
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F11 ||
                               (e->key.scancode == SDL_SCANCODE_RETURN && (e->key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) ||
                               (e->key.scancode == SDL_SCANCODE_F && (e->key.mod & SDL_KMOD_GUI) && (e->key.mod & SDL_KMOD_CTRL)))) {
            g_settings.window_mode = g_settings.window_mode == WINDOWED ? g_last_fullscreen.load() : WINDOWED;
            g_want_window_apply.store(true);
            settings_save();
            return true;
        }
        /* fallthrough */
    case SDL_EVENT_KEY_UP: {
        if (!capturing()) return false;
        bool down = e->type == SDL_EVENT_KEY_DOWN;
        if (down && e->key.repeat) return true;  // ImGui owns key repeat and text has its own events.
        ImGuiKey k = key_from_scancode(e->key.scancode);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::TEXT; strlcpy(q.text, e->text.text, sizeof q.text); push(q); }
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        bool chord = back_pad && back_pad == start_pad;
        SDL_JoystickID pad = e->gbutton.which;
        {   // (diagnosis 2026-11-21, the Steam Deck: L / R stepped twice now and then, the menu opened on its last option)
            // the first few hundred button events while a menu is open or opening, with the controller they came from
            static int nlog;
            if (nlog < 400 && (capturing() || e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK || e->gbutton.button == SDL_GAMEPAD_BUTTON_START ||
                               e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE)) {
                nlog++;
                LOG("[menukey] %s button %d pad %u \"%s\" %04x:%04x t=%llu ms\n", down ? "down" : "up", e->gbutton.button, (unsigned)pad,
                    SDL_GetGamepadNameForID(pad) ? SDL_GetGamepadNameForID(pad) : "?", SDL_GetGamepadVendorForID(pad),
                    SDL_GetGamepadProductForID(pad), (unsigned long long)(e->gbutton.timestamp / 1000000));
            }
        }
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK && (down || back_pad == pad)) back_pad = down ? pad : 0;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_START && (down || start_pad == pad)) start_pad = down ? pad : 0;
        if (down && !typing && !g_setup.load() &&
            ((!chord && back_pad && back_pad == start_pad) ||
             (g_settings.menu_guide_button && e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE))) {
            if (!g_quit_prompt.load()) set_open(!g_open.load());
            return true;
        }
        if (!capturing()) return false;
        ImGuiKey k = key_from_pad(e->gbutton.which, e->gbutton.button);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        float v = e->gaxis.value / 32767.0f;
        QEvent q = {};
        q.kind = QEvent::ANALOG;
        bool active = capturing();
        auto direction = [&](int i, ImGuiKey key, float amount) {
            stick_down[i] = amount > (stick_down[i] ? 0.35f : 0.55f);
            if (active) { q.key = key; q.value = stick_down[i] ? amount : 0; push(q); }
        };
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX:
            direction(0, ImGuiKey_GamepadLStickLeft, -v);
            direction(1, ImGuiKey_GamepadLStickRight, v);
            break;
        case SDL_GAMEPAD_AXIS_LEFTY:
            direction(2, ImGuiKey_GamepadLStickUp, -v);
            direction(3, ImGuiKey_GamepadLStickDown, v);
            break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: if (active) { q.key = ImGuiKey_GamepadL2; q.value = v; push(q); } break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: if (active) { q.key = ImGuiKey_GamepadR2; q.value = v; push(q); } break;
        default: break;
        }
        return active;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        bool ui_active = capturing();
        sync_mouse_cursor(ui_active);
        if (!ui_active) return false;
        { QEvent q = {}; q.kind = QEvent::MOUSE_POS; q.x = e->motion.x * g_pixel_density; q.y = e->motion.y * g_pixel_density; push(q); }
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (!capturing()) return false;
        {
            QEvent q = {};
            q.kind = QEvent::MOUSE_BUTTON;
            q.button = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 : 2;
            q.down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            push(q);
        }
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::WHEEL; q.x = e->wheel.x; q.y = e->wheel.y; push(q); }
        return true;
    default:
        return false;
    }
}

void menu_request_window_apply(void) { g_want_window_apply.store(true); }
static std::atomic<bool> g_want_open{false};
void menu_request_open(void) { g_want_open.store(true); }
static std::atomic<int> g_native_single{-1};  // (native_page: opened on this category alone, from the game's own list)
extern "C" void menu_request_open_cat(int cat) { g_native_single = cat, g_want_open.store(true); }
static std::atomic<bool> g_want_quit{false};
void menu_request_quit(void) { g_want_quit.store(true); }

// The window's display's own modes (event thread; the Display tab lists them): sizes (largest first) and refresh rates
struct ModeSize { int w, h; };
static std::vector<ModeSize> g_mode_sizes;
static std::vector<int> g_mode_rates;
static ModeSize g_desktop_size;
static int g_desktop_rate;
static void refresh_modes(SDL_Window *w) {
    static SDL_DisplayID last;
    SDL_DisplayID d = SDL_GetDisplayForWindow(w);
    if (!d || (d == last && !g_mode_sizes.empty())) return;
    last = d;
    int n = 0;
    SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes(d, &n);
    std::vector<ModeSize> sizes;
    std::vector<int> rates;
    for (int i = 0; modes && i < n; i++) {
        bool have = false;
        for (const ModeSize &m : sizes) have = have || (m.w == modes[i]->w && m.h == modes[i]->h);
        if (!have && modes[i]->w >= 640 && modes[i]->h >= 480) sizes.push_back({modes[i]->w, modes[i]->h});
        int r = (int)(modes[i]->refresh_rate + 0.5f);
        if (r >= 24 && std::find(rates.begin(), rates.end(), r) == rates.end()) rates.push_back(r);
    }
    SDL_free(modes);
    std::sort(rates.begin(), rates.end());
    const SDL_DisplayMode *dm = SDL_GetDesktopDisplayMode(d);
    pthread_mutex_lock(&g_displays_mutex);
    g_mode_sizes.swap(sizes);
    g_mode_rates.swap(rates);
    g_desktop_size = dm ? ModeSize{dm->w, dm->h} : ModeSize{0, 0};
    g_desktop_rate = dm ? (int)(dm->refresh_rate + 0.5f) : 0;
    pthread_mutex_unlock(&g_displays_mutex);
}

// Auto refresh rate (exclusive fullscreen): the highest rate this size offers that is a whole multiple of the frame
// rate (60 FPS: 60 / 120 / 180 / 240 Hz; 90: 90 / 180), so every frame stays on screen equally long; the desktop's when
// there is none. 60 FPS on the desktop's 144 Hz alternated 2 and 3 refreshes a frame, and with On / Adaptive VSync (FIFO)
// that judder held the game back (owner's PC, 2026-11-15: 102 images held in ~85 s at 144 Hz).
static float smooth_rate(SDL_DisplayID d, int w, int h, float desktop_hz) {
    int fps = settings_game_hz();
    int n = 0;
    float best = 0;
    SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes(d, &n);
    for (int i = 0; modes && i < n; i++) {
        if (modes[i]->w != w || modes[i]->h != h) continue;
        float r = modes[i]->refresh_rate;
        int k = (int)(r / fps + 0.5f);
        if (k >= 1 && fabsf(r - (float)(k * fps)) < 0.6f && r > best) best = r;
    }
    SDL_free(modes);
    return best > 0 ? best : desktop_hz;
}

static void sync_window_inputs_and_displays(SDL_Window *w) {
    refresh_displays();
    refresh_modes(w);
    g_pixel_density = SDL_GetWindowPixelDensity(w);
    static bool text_input;
    // Text input only while a text field is being typed into (ui_text_busy) - not whenever the menu is open: in Steam's
    // Gaming Mode turning it on pops up Steam's keyboard over the game (at the start, with the configuration page open).
    // Never on a Steam Deck: the game's own on-screen keyboard (osk.mm) types there.
    extern bool ui_text_busy(void);
    bool want_text = ui_text_busy() && !plat_is_steam_deck();
    sync_mouse_cursor(capturing());
    if (want_text != text_input) {
        if (want_text) SDL_StartTextInput(w);
        else SDL_StopTextInput(w);
        text_input = want_text;
    }
}

// Standalone --configure mode keeps its own 1280x800 window geometry while still refreshing displays,
// monitor modes, DPI pixel density, and SDL text input every frame.
extern "C" void menu_sync_configure_window(void *win) {
    if (win) sync_window_inputs_and_displays((SDL_Window *)win);
}

void menu_apply_window_requests(void *win) {
    SDL_Window *w = (SDL_Window *)win;
    sync_window_inputs_and_displays(w);
    if (g_want_open.exchange(false) && !g_open.load() && !g_setup.load() && !g_quit_prompt.load())
        g_game_look = true, g_native_page = true, set_open(true);
    if (g_want_quit.exchange(false) && !g_open.load() && !g_setup.load() && !g_quit_prompt.load())
        g_quit_only = true, g_quit_prompt = true, set_open(true);
    static bool first = true;
    bool apply = g_want_window_apply.exchange(false) ||
                 (first && !getenv("ODYSSEY_WINDOW") && !getenv("ODYSSEY_HIDDEN"));
    first = false;
    if (!apply) return;

    int mode = g_settings.window_mode;
    int height = g_settings.display_h, width_set = g_settings.display_w;
    SDL_DisplayID display = SDL_GetDisplayForWindow(w);
    SDL_DisplayID target = 0;
    pthread_mutex_lock(&g_displays_mutex);
    if (g_settings.monitor > 0) {
        target = g_settings.monitor < (int)g_displays.size() ? g_displays[g_settings.monitor].id : SDL_GetPrimaryDisplay();
    }
    pthread_mutex_unlock(&g_displays_mutex);
    if (target && target != display) {
        if (!SDL_SetWindowFullscreen(w, false) || !SDL_SetWindowFullscreenMode(w, NULL) || !SDL_SyncWindow(w) ||
            !SDL_SetWindowPosition(w, SDL_WINDOWPOS_CENTERED_DISPLAY(target), SDL_WINDOWPOS_CENTERED_DISPLAY(target)) ||
            !SDL_SyncWindow(w)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "Could not move the game to the selected display: %s", SDL_GetError());
            return;
        }
        display = SDL_GetDisplayForWindow(w);
        SDL_Log("Game display: %s", SDL_GetDisplayName(display));
    }
    const SDL_DisplayMode *desktop = SDL_GetDesktopDisplayMode(display);
    bool applied;
    if (mode == WINDOWED) {
        applied = SDL_SetWindowFullscreen(w, false) && SDL_SetWindowFullscreenMode(w, NULL);
        if (applied && height) applied = SDL_SetWindowSize(w, width_set, height);
    } else {
        g_last_fullscreen.store(mode);
        SDL_DisplayMode selected;
        const SDL_DisplayMode *exclusive = NULL;
        if (mode == EXCLUSIVE_FULLSCREEN && desktop) {
            int width = height ? width_set : desktop->w;
            int lines = height ? height : desktop->h;
            float hz = g_settings.refresh_rate > 0 ? (float)g_settings.refresh_rate : desktop->refresh_rate;
            if (g_settings.refresh_rate == 0) hz = smooth_rate(display, width, lines, desktop->refresh_rate);
            if (SDL_GetClosestFullscreenDisplayMode(display, width, lines, hz, true, &selected)) exclusive = &selected;
        }
        applied = (mode != EXCLUSIVE_FULLSCREEN || exclusive) &&
                  SDL_SetWindowFullscreenMode(w, exclusive) && SDL_SetWindowFullscreen(w, true);
        if (!applied && mode == EXCLUSIVE_FULLSCREEN) {
            SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "Exclusive fullscreen unavailable: %s. Using borderless.", SDL_GetError());
            applied = SDL_SetWindowFullscreenMode(w, NULL) && SDL_SetWindowFullscreen(w, true);
            if (applied) {
                g_last_fullscreen.store(BORDERLESS);
                g_settings.window_mode = BORDERLESS;
                settings_save();
            }
        }
    }
    if (!applied) SDL_LogWarn(SDL_LOG_CATEGORY_VIDEO, "Could not apply display settings: %s", SDL_GetError());
}

// ------------------------------------------------------------------ render thread
static bool g_inited;
static ImGuiContext *g_ctx;  // ours (another UI would have its own context)
static ImFont *g_font, *g_font_big;
static ImFont *g_menu_font, *g_menu_font_big;  // the menu window (Roboto Medium); everything else keeps g_font
static int g_tab, g_tab_request = -2;  // (-2: no request; -1 is the Prelaunch tab)
static int g_focus_tab = -99;  // put the nav cursor on this tab next frame (-100: the selected one; -99: none)
static int g_focus_frames;
static bool g_sidebar_focused;  // the controller / keyboard cursor is on the sidebar (B there closes the menu)
static bool g_sidebar_was;      // ... the frame before (B / Esc: ImGui's own cancel drops the focus before the menu looks)

// The menu opening: the controller's cursor starts on the first tab the first time in a session,
// later on the tab that's selected
void menu_tabs_focus(bool first_tab) { g_focus_tab = first_tab ? -1 : -100, g_focus_frames = 0; }
int g_tab_request_ext = -1;

// The look (theme.h): deep sky blue, white text, pipe green as the accent, gold for changed values; rounded corners as
// the installer's card; tabs are plain words with a green line under the selected one (tabs_body draws it).
static void style_colors(ImGuiStyle &s);
static void style_init(void) {
    ImGuiStyle &s = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    s.WindowRounding = 16; s.FrameRounding = 8; s.GrabRounding = 8; s.TabRounding = 0; s.ChildRounding = 10;
    s.PopupRounding = 12; s.ScrollbarRounding = 8;
    s.WindowPadding = ImVec2(28, 24); s.FramePadding = ImVec2(16, 9); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 1; s.ScrollbarSize = 12; s.TabBarBorderSize = 0;
    style_colors(s);
    s.FrameRounding *= kRound, s.GrabRounding *= kRound, s.PopupRounding *= kRound, s.ChildRounding *= kRound;
}
static ImVec4 glass(float a) { ImVec4 c = g_theme->glass; c.w = a; return c; }
static void style_colors(ImGuiStyle &s) {  // (again when the look changes: theme.h)
    ImVec4 *c = s.Colors, none(0, 0, 0, 0);
    // (the menu window: nearly opaque charcoal - see-through, the game's own menu showed through behind the rows, its
    // white plates reading as text running into them)
    c[ImGuiCol_WindowBg] = kPanelV;
    c[ImGuiCol_ChildBg] = none;
    c[ImGuiCol_PopupBg] = ImVec4(kPanelV.x, kPanelV.y, kPanelV.z, 0.99f);
    c[ImGuiCol_Border] = kLineV;
    c[ImGuiCol_Text] = kTextV;
    c[ImGuiCol_TextDisabled] = kTextDimV;
    c[ImGuiCol_FrameBg] = c[ImGuiCol_Button] = c[ImGuiCol_Header] = c[ImGuiCol_TableHeaderBg] = kSurfaceV;
    c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_ButtonHovered] = c[ImGuiCol_HeaderHovered] = kSurfaceHoverV;
    c[ImGuiCol_FrameBgActive] = c[ImGuiCol_ButtonActive] = c[ImGuiCol_HeaderActive] = kAccentDeepV;
    c[ImGuiCol_PlotHistogram] = kAccentV;  // (progress bars)
    c[ImGuiCol_Tab] = c[ImGuiCol_TabSelected] = c[ImGuiCol_TabSelectedOverline] = none;
    c[ImGuiCol_TabDimmed] = c[ImGuiCol_TabDimmedSelected] = c[ImGuiCol_TabDimmedSelectedOverline] = none;
    c[ImGuiCol_TabHovered] = glass(0.06f);
    c[ImGuiCol_CheckMark] = c[ImGuiCol_SliderGrabActive] = c[ImGuiCol_ScrollbarGrabActive] = kTextV;
    c[ImGuiCol_NavCursor] = kGoldV;  // (the controller / keyboard cursor: a coin-gold outline)
    c[ImGuiCol_SliderGrab] = glass(0.75f);
    c[ImGuiCol_Separator] = kLineV;
    c[ImGuiCol_TableRowBg] = none;
    c[ImGuiCol_TableRowBgAlt] = glass(0.03f);
    c[ImGuiCol_ScrollbarBg] = none;
    c[ImGuiCol_ScrollbarGrab] = glass(0.14f);
    c[ImGuiCol_ScrollbarGrabHovered] = glass(0.22f);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgActive] = c[ImGuiCol_WindowBg];
    c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0.45f);
}

// The game's message font for the game's look (game_font.h): the menu's own faces again, with every character the game's
// font has drawn over theirs - at the same cap height, so rows and boxes keep their fit; what it lacks stays Roboto's.
// The whole menu (F1) draws it smaller than the game's own pages do (about half its built size on a Steam Deck), where
// its strokes thinned to grey: it has a heavier cut of it, each glyph's ink grown by kBold of the game's pixels.
static ImFont *g_game_font, *g_game_font_big, *g_game_bold, *g_game_bold_big;
static float game_bold_px(void) {
    const char *e = getenv("ODYSSEY_MENU_BOLD");  // (test: another weight; 0 the game's own)
    return e ? fmaxf(0, fminf(4, (float)atof(e))) : 1.0f;  // (1: a semi-bold; 1.5 a bold)
}
template <class Merge>
static void game_font_init(ImGuiIO &io, const char *face, const ImFontConfig &cfg, const ImWchar *more, Merge merge) {
    uint64_t t0 = SDL_GetTicksNS();
    GameFont gf;
    if (!g_menu_font || !g_menu_font_big || !game_font_load(&gf, i18n_lang())) return;
    // (of the language's own characters only those the game's font lacks: all of them again doubled the atlas)
    static ImVector<ImWchar> lacks;
    GameGlyph have;
    ImFontGlyphRangesBuilder b;
    for (const ImWchar *r = more; r && r[0]; r += 2)
        for (unsigned ch = r[0]; ch <= r[1]; ch++)
            if (!game_font_glyph(&gf, ch, &have)) b.AddChar((ImWchar)ch);
    lacks.clear();
    b.BuildRanges(&lacks);
    g_game_font = io.Fonts->AddFontFromFileTTF(face, 36, &cfg);
    if (g_game_font && lacks[0]) merge(36, lacks.Data);
    g_game_font_big = io.Fonts->AddFontFromFileTTF(face, 58, &cfg);
    if (g_game_font_big && lacks[0]) merge(58, lacks.Data);
    float bold = game_bold_px();
    int pad = (int)ceilf(bold);
    if (bold > 0) {
        g_game_bold = io.Fonts->AddFontFromFileTTF(face, 36, &cfg);
        if (g_game_bold && lacks[0]) merge(36, lacks.Data);
        g_game_bold_big = io.Fonts->AddFontFromFileTTF(face, 58, &cfg);
        if (g_game_bold_big && lacks[0]) merge(58, lacks.Data);
    }
    struct Placed { ImWchar ch; GameGlyph g; int rect, brect; };
    std::vector<Placed> placed;
    for (const ImWchar *r : {more ? more : io.Fonts->GetGlyphRangesDefault()})
        for (; r[0]; r += 2)
            for (unsigned ch = r[0]; ch <= r[1]; ch++) {
                Placed p = {(ImWchar)ch, {}, -1, -1};
                if (!game_font_glyph(&gf, ch, &p.g)) continue;
                if (p.g.w > 0) p.rect = io.Fonts->AddCustomRectRegular(p.g.w, p.g.h);
                if (p.g.w > 0 && g_game_bold) p.brect = io.Fonts->AddCustomRectRegular(p.g.w + 2 * pad, p.g.h + 2 * pad);
                placed.push_back(p);
            }
    GameGlyph cap;
    int top = 0;  // (the first row of 'H' with ink: its cap height)
    if (g_game_font && g_game_font_big && io.Fonts->Build() && io.Fonts->TexPixelsAlpha8 && game_font_glyph(&gf, 'H', &cap)) {
        auto pixel = [&](const GameGlyph &g, int x, int y) {
            return gf.pixels[((size_t)g.sheet * gf.sheet_h + g.y + y) * gf.sheet_w + g.x + x];
        };
        for (bool ink = false; top < gf.baseline && !ink; top += !ink)
            for (int x = 0; x < cap.w; x++) ink |= pixel(cap, x, top) > 127;
        // the heavier cut: each pixel the strongest of those within `bold` of it (a round pen), its edge pixel by
        // how far into it the pen reaches - smooth, as the game's own coverage is
        std::vector<std::pair<int, int>> pen;
        std::vector<float> pen_w;
        for (int dy = -pad; dy <= pad; dy++)
            for (int dx = -pad; dx <= pad; dx++) {
                float d = sqrtf((float)(dx * dx + dy * dy)), w = fminf(1, fmaxf(0, bold + 0.5f - d));
                if (w > 0) pen.push_back({dx, dy}), pen_w.push_back(w);
            }
        for (const Placed &p : placed) {
            if (p.rect >= 0) {
                const ImFontAtlasCustomRect *r = io.Fonts->GetCustomRectByIndex(p.rect);
                for (int y = 0; y < p.g.h; y++)
                    for (int x = 0; x < p.g.w; x++)
                        io.Fonts->TexPixelsAlpha8[(r->Y + y) * io.Fonts->TexWidth + r->X + x] = pixel(p.g, x, y);
            }
            if (p.brect >= 0) {
                const ImFontAtlasCustomRect *r = io.Fonts->GetCustomRectByIndex(p.brect);
                for (int y = 0; y < p.g.h + 2 * pad; y++)
                    for (int x = 0; x < p.g.w + 2 * pad; x++) {
                        float v = 0;
                        for (size_t i = 0; i < pen.size(); i++) {
                            int sx = x - pad + pen[i].first, sy = y - pad + pen[i].second;
                            if (sx >= 0 && sy >= 0 && sx < p.g.w && sy < p.g.h) v = fmaxf(v, pixel(p.g, sx, sy) * pen_w[i]);
                        }
                        io.Fonts->TexPixelsAlpha8[(r->Y + y) * io.Fonts->TexWidth + r->X + x] = (unsigned char)(v + 0.5f);
                    }
            }
        }
        for (ImFont *f : {g_game_font, g_game_font_big, g_game_bold, g_game_bold_big}) {
            if (!f) continue;
            bool heavy = f == g_game_bold || f == g_game_bold_big;
            const ImFontGlyph *h = f->FindGlyph('H');
            float k = top < gf.baseline ? (h->Y1 - h->Y0) / (gf.baseline - top) : f->FontSize / 47, base = h->Y1;
            for (const Placed &p : placed) {
                ImVec2 a(0, 0), z(0, 0);
                int rect = heavy ? p.brect : p.rect, m = heavy ? pad : 0;
                if (rect >= 0) io.Fonts->CalcCustomRectUV(io.Fonts->GetCustomRectByIndex(rect), &a, &z);
                float x0 = (p.g.left - m) * k, y0 = base - (gf.baseline + m) * k;
                // (a heavier letter takes a little more room: its pen's width, so the gaps between letters stay)
                f->AddGlyph(NULL, p.ch, x0, y0, x0 + (p.g.w + 2 * m) * k, y0 + (p.g.h + 2 * m) * k, a.x, a.y, z.x, z.y,
                            (p.g.advance + (heavy ? bold : 0)) * k);
            }
            f->BuildLookupTable();
        }
        LOG("[menu] the game's font: %d characters, %d x %d atlas, %.0f ms\n", (int)placed.size(), io.Fonts->TexWidth,
            io.Fonts->TexHeight, (SDL_GetTicksNS() - t0) / 1e6);
    } else g_game_font = g_game_font_big = g_game_bold = g_game_bold_big = NULL;
    if (!g_game_bold || !g_game_bold_big) g_game_bold = g_game_font, g_game_bold_big = g_game_font_big;
    game_font_free(&gf);
}

#ifdef __APPLE__
static void init(id<MTLDevice> dev) {
#else
static void init(void) {
#endif
    IMGUI_CHECKVERSION();
    g_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.KeyRepeatDelay = 0.45f;
    io.KeyRepeatRate = 0.10f;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.IniFilename = NULL;
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    // The menu in another language (runtime/ui/i18n.h): its script merged into each font right after that font (ImGui
    // merges into the last one added) - only the characters its translation uses (a few hundred Hangul syllables, not
    // all 11,172: the atlas stays small). Malgun Gothic on Windows; Steam's Go Noto Kurrent on a Steam Deck / Linux.
    static ImVector<ImWchar> xranges;
    static char xfont[600];
    if (const char *all = (strcmp(i18n_lang(), "pt-BR") && strcmp(i18n_lang(), "es-419") && strcmp(i18n_lang(), "es")) ? i18n_all_text() : NULL) {  // (Portuguese & Spanish: Latin-1, already in the fonts)
        ImFontGlyphRangesBuilder b;
        b.AddRanges(io.Fonts->GetGlyphRangesDefault());
        b.AddText(all);
        b.AddText("\xed\x95\x9c\xea\xb5\xad\xec\x96\xb4");  // (the language's own name in the menu)
        b.BuildRanges(&xranges);
        char steam1[600] = "", steam2[600] = "";
        if (const char *home = getenv("HOME")) {
            snprintf(steam1, sizeof steam1, "%s/.local/share/Steam/clientui/fonts/GoNotoKurrent-Regular.ttf", home);
            snprintf(steam2, sizeof steam2, "%s/.steam/steam/clientui/fonts/GoNotoKurrent-Regular.ttf", home);
        }
        // CJK translation fonts follow the menu language (Chinese needs a Han font, Hangul fonts lack the glyphs)
        const char *cands[8];
        int nc = 0;
        if (!strcmp(i18n_lang(), "zh-CN")) {
            cands[nc++] = "C:/Windows/Fonts/msyh.ttc";
            cands[nc++] = "C:/Windows/Fonts/simhei.ttf";
            cands[nc++] = steam1;
            cands[nc++] = steam2;
            cands[nc++] = "/usr/share/fonts/noto/NotoSansCJK-Regular.ttc";
            cands[nc++] = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc";
        } else {
            cands[nc++] = "C:/Windows/Fonts/malgun.ttf";
            cands[nc++] = steam1;
            cands[nc++] = steam2;
            cands[nc++] = "/usr/share/fonts/nanum/NanumGothic.ttf";
            cands[nc++] = "/usr/share/fonts/truetype/nanum/NanumGothic.ttf";
            cands[nc++] = "/System/Library/Fonts/AppleSDGothicNeo.ttc";
        }
        for (int ci = 0; ci < nc; ci++) {
            const char *p = cands[ci];
            if (!p || !*p) continue;
            if (FILE *f = fopen(p, "rb")) { fclose(f); snprintf(xfont, sizeof xfont, "%s", p); break; }
        }
        if (xfont[0]) LOG("[i18n] menu font for %s: %s\n", i18n_lang(), xfont);
    }
    auto merge = [&](float px, const ImWchar *only = NULL) {  // (only: just these of them)
        if (!xfont[0]) return;
        ImFontConfig m = cfg;
        m.MergeMode = true;
        m.OversampleH = 1;
        io.Fonts->AddFontFromFileTTF(xfont, px, &m, only ? only : xranges.Data);
    };
    const char *paths[] = {"/System/Library/Fonts/Avenir Next.ttc", "/System/Library/Fonts/Helvetica.ttc",
                           "C:/Windows/Fonts/segoeui.ttf", "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                           "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf"};
    for (const char *p : paths) {
        if (FILE *f = fopen(p, "rb")) fclose(f);  // a missing file is an assertion in ImGui, not a NULL return
        else continue;
        if (!g_font) { g_font = io.Fonts->AddFontFromFileTTF(p, 34, &cfg); if (g_font) merge(34); }
        if (g_font && !g_font_big) {
            ImFontConfig b = cfg; b.FontNo = 0;
            g_font_big = io.Fonts->AddFontFromFileTTF(p, 56, &b);
            if (g_font_big) merge(56);
        }
    }
    // the menu window itself: Roboto Medium (third_party/imgui/misc/fonts, Apache 2.0); the FPS counter, overlays and
    // on-screen keyboard keep the fonts above
    char menu_font[1024];
    if (const char *f = getenv("ODYSSEY_MENU_FONT")) strlcpy(menu_font, f, sizeof menu_font);  // (test) another face
    if (getenv("ODYSSEY_MENU_FONT") ||
        rt_resource("Roboto-Medium.ttf", "third_party/imgui/misc/fonts/Roboto-Medium.ttf", menu_font, sizeof menu_font)) {
        g_menu_font = io.Fonts->AddFontFromFileTTF(menu_font, 36, &cfg);
        if (g_menu_font) merge(36);
        g_menu_font_big = io.Fonts->AddFontFromFileTTF(menu_font, 58, &cfg);
        if (g_menu_font_big) merge(58);
    }
    game_font_init(io, menu_font, cfg, xranges.Data, merge);
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_font_big) g_font_big = g_font;
    if (!g_menu_font || !g_menu_font_big) g_menu_font = g_font, g_menu_font_big = g_font_big;
    style_init();
#ifdef __APPLE__
    ImGui_ImplMetal_Init(dev);
#else
    vk_imgui_backend_init();
#endif
    g_inited = true;
}

static void drain_events(ImGuiIO &io) {
    pthread_mutex_lock(&q_lock);
    std::vector<QEvent> ev;
    ev.swap(q_events);
    pthread_mutex_unlock(&q_lock);
    g_rec_frame.store(ImGui::GetFrameCount());
    for (const QEvent &q : ev) {
        if (g_rec.load()) switch (q.kind) {  // (the menu recorder: what reached the menu this frame)
        case QEvent::KEY: menu_rec("  menu gets %s %s", ImGui::GetKeyName(q.key), q.down ? "down" : "up"); break;
        case QEvent::ANALOG: menu_rec("  menu gets %s %.2f", ImGui::GetKeyName(q.key), q.value); break;
        case QEvent::MOUSE_BUTTON: menu_rec("  menu gets mouse button %d %s", q.button, q.down ? "down" : "up"); break;
        case QEvent::WHEEL: menu_rec("  menu gets wheel %.1f,%.1f", q.x, q.y); break;
        case QEvent::RESET: menu_rec("  menu input reset"); break;
        default: break;
        }
        switch (q.kind) {
        case QEvent::KEY: io.AddKeyEvent(q.key, q.down); break;
        case QEvent::ANALOG: io.AddKeyAnalogEvent(q.key, q.value > 0.1f, q.value); break;
        case QEvent::MOUSE_POS: io.AddMousePosEvent(q.x, q.y); break;
        case QEvent::MOUSE_BUTTON: io.AddMouseButtonEvent(q.button, q.down); break;
        case QEvent::WHEEL: io.AddMouseWheelEvent(q.x, q.y); break;
        case QEvent::TEXT: io.AddInputCharactersUTF8(q.text); break;
        case QEvent::RESET: io.ClearEventsQueue(); io.ClearInputKeys(); io.ClearInputMouse(); break;
        }
    }
}

extern "C" void renderer_get_scale(float *sx, float *sy);
#ifndef __APPLE__
extern "C" void vk_request_swapchain_remake(void);
#endif
extern "C" void output_scale_preview(double dw, double dh, double want, int mode, double *w, double *h);
extern "C" float odyssey_wide_shape(void);
extern "C" int input_pad_family(void);  // runtime/hle/input.c
extern "C" bool kbprompts_active(void);  // runtime/nvn/kbprompts.c (keyboard / mouse icons shown now)
extern "C" void input_stick_now(int right, float *x, float *y);  // runtime/hle/input.c
extern "C" void input_motion_calibrate(void);
extern "C" int input_motion_calibration(void);
extern "C" double output_scale_dynamic_factor(void);
extern "C" double output_game_w(void), output_game_h(void);  // runtime/nvn/output_scale.c (1600 x 900 docked, 1280 x 720 handheld)
extern "C" bool vk_prepare_requested(void);       // runtime/nvn/vulkan/device.c (the menu's Compile shaders)
extern "C" void vk_prepare_request(bool on);
#ifndef __APPLE__
extern "C" bool vk_gpu_is_nvidia(void);     // runtime/nvn/vulkan/device.c
extern "C" bool vk_gpu_is_amd(void);
extern "C" bool vk_temporal_enabled(void);  // runtime/nvn/vulkan/dlss_probe.c
extern "C" double vk_temporal_scale(void);
extern "C" void vk_temporal_render_size(double vw, double vh, double scale, double *rw, double *rh);
extern "C" bool vk_temporal_active_info(uint32_t *in_w, uint32_t *in_h, uint32_t *out_w, uint32_t *out_h);
extern "C" bool vk_fsr2_available(void);    // runtime/nvn/vulkan/fsr2.c
#endif
#ifdef _WIN32
extern "C" bool vk_fsr3_available(void);
extern "C" bool vk_fsr4_available(void);
extern "C" bool vk_xess_available(void);
extern "C" bool vk_dlss_available(void);   // runtime/nvn/vulkan/dlss_probe.c
#endif

#ifndef __APPLE__
#define VK_NAME_MAX 256  // (VK_MAX_PHYSICAL_DEVICE_NAME_SIZE)
extern "C" int vk_gpu_list(const char *names[8]);   // runtime/nvn/vulkan/device.c
extern "C" const char *vk_gpu_in_use(void);
extern "C" int vk_hdr_state(void);  // (device.c: 0 no HDR10 from the display, 1 offered, 2 the window is HDR10)
extern "C" void vk_tex_memory(uint64_t out[3]);  // (textures.c: the game's textures' bytes by kind)
#endif

#ifndef __APPLE__
// Memory at the top of the Display and Graphics pages: what the game uses of the graphics card's memory and of the
// PC's, live (the performance overlay's numbers), green, red near the limit - past it the game
// stutters or stops ("out of memory"). Drawn, not a row: the cursor passes over it.
static void memory_bars(float scale) {
    if (feed_on()) return;
    VulkanOverlayStats s = vk_overlay_stats();
    if (!s.vram_budget_mib && !s.ram_total_mib) return;
    if (g_native_page.load()) return;  // (not on the game's page: rows only)
    ImDrawList *dl = ImGui::GetWindowDrawList();
    // (laid out as the rows under them - owner 2026-11-23: the label on its band, the bar in the value boxes' column,
    // a row's height and gap - green, red near the limit)
    float w = ImGui::GetContentRegionAvail().x, fs = ImGui::GetFontSize(), h = fs * 1.9f, gap = fs * 0.35f;
    float r = 5 * scale, pad = 18 * scale, split = floorf(w * 0.54f), gapx = 6 * scale;
    struct { const char *label; float used, part, total; } bars[2] = {
        {tr("Graphics memory"), (float)s.vram_mib, 0, (float)s.vram_budget_mib},
        {tr("System memory"), (float)s.ram_used_mib, (float)s.game_ram_mib, (float)s.ram_total_mib},
    };
    bool warn = false;
    for (int i = 0; i < 2; i++) {
        if (bars[i].total <= 0) continue;
        ImVec2 p = ImGui::GetCursorScreenPos();
        float target_f = fminf(bars[i].used / bars[i].total, 1);
        float f = ui_anim_float(0x9000u + (ImGuiID)i, target_f, 10.0f, target_f);
        ImU32 col = f < 0.88f ? (g_theme->dark ? IM_COL32(44, 122, 58, 255) : IM_COL32(76, 175, 90, 255)) : theme_u32(kAccentV);  // green; Mario Red near limit
        warn |= target_f >= 0.9f;
        char txt[96];
        snprintf(txt, sizeof txt, "%.1f / %.1f GB", bars[i].used / 1024, bars[i].total / 1024);
        dl->AddRectFilled(p, ImVec2(p.x + split, p.y + h), theme_u32(kSurfaceV), r);
        dl->AddText(ImVec2(p.x + pad, p.y + (h - fs) * 0.5f), theme_u32(kTextV), bars[i].label);
        ImVec2 v0(p.x + split + gapx, p.y), v1(p.x + w, p.y + h);
        dl->AddRectFilled(v0, v1, theme_u32(kBoxV), r);
        dl->AddRect(v0, v1, theme_u32(kRimV), r, 0, fmaxf(1.0f, scale));
        ImVec2 b0(v0.x + fs * 0.5f, p.y + h * 0.22f), b1(v1.x - fs * 0.5f, p.y + h * 0.78f);
        dl->AddRectFilled(b0, b1, theme_u32(kSidebarV), 4 * scale);
        dl->AddRectFilled(b0, ImVec2(b0.x + (b1.x - b0.x) * f, b1.y), col, 4 * scale);
        if (bars[i].part > 0)  // (the game's own share of the PC's memory, darker inside)
            dl->AddRectFilled(b0, ImVec2(b0.x + (b1.x - b0.x) * fminf(bars[i].part / bars[i].total, f), b1.y),
                              IM_COL32(0, 0, 0, 70), 4 * scale);
        ImVec2 ts = ImGui::CalcTextSize(txt), tp((b0.x + b1.x - ts.x) * 0.5f, p.y + (h - fs) * 0.5f);
        if (!g_theme->game) dl->AddText(ImVec2(tp.x + 1.5f * scale, tp.y + 1.5f * scale), IM_COL32(0, 0, 0, 220), txt);  // (readable on any fill)
        dl->AddText(tp, g_theme->game ? kText : IM_COL32(255, 255, 255, 255), txt);
        ImGui::Dummy(ImVec2(w, h));
        ImGui::Dummy(ImVec2(w, 4 * scale));  // (the rows' gap)
    }
    if (warn) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
        ImGui::TextWrapped("%s", tr("Near the limit: the game may stutter or stop. Lower Internal resolution, Shadow quality, "
                                    "the upscaler or frame generation, or set Memory use to Low."));
        ImGui::PopStyleColor();
    }
    ImGui::Dummy(ImVec2(w, gap));
}

// The memory a choice takes, worked out from what the game holds now (textures.c vk_tex_memory: its targets at the
// internal resolution and its shadow maps) and, for what isn't the game's (the upscalers, frame generation), from the
// pixels they work on. "About": drivers round and keep their own.
static std::string mem_mb(double bytes) {
    char b[32];
    double mb = bytes / 1048576.0;
    if (mb >= 1024) snprintf(b, sizeof b, "%.1f GB", mb / 1024);
    else snprintf(b, sizeof b, "%.0f MB", mb < 1 ? 1 : mb);
    return b;
}
static void mem_note_resolution(void) {
    VulkanOverlayStats s = vk_overlay_stats();
    uint64_t t[3];
    vk_tex_memory(t);
    double px = (double)s.render_w * s.render_h, out = (double)s.out_w * s.out_h;
    if (px <= 0 || out <= 0 || !t[0]) return;
    double per = t[0] / px;
    std::string n = std::string(tr("Graphics memory for the picture:")) + " " + mem_mb(t[0]) + " " + tr("now") + " (" +
                    std::to_string(s.render_w) + " x " + std::to_string(s.render_h) + "). 75%: ~" + mem_mb(per * out * 0.5625) +
                    ", 100%: ~" + mem_mb(per * out) + ", 2x: ~" + mem_mb(per * out * 4) + ", 4x: ~" + mem_mb(per * out * 16) + ".";
    opt_next_note(n.c_str());
}
static void mem_note_shadows(void) {
    uint64_t t[3];
    vk_tex_memory(t);
    int q = g_settings.shadow_quality;
    double f2 = q == 2 ? 16 : q == 1 ? 4 : q == 3 ? 0.25 : 1;
    double base = t[1] ? t[1] / f2 : 20.0 * 1048576;  // (Switch: not told apart from the other textures - about 20 MB)
    std::string n = std::string(tr("Graphics memory for the shadow maps:")) + " Switch ~" + mem_mb(base) + ", " +
                    tr("High") + " ~" + mem_mb(base * 4) + ", " + tr("Ultra") + " ~" + mem_mb(base * 16) + ".";
    opt_next_note(n.c_str());
}
static void mem_note_pixels(const char *what, double bytes_per_px, bool output) {
    VulkanOverlayStats s = vk_overlay_stats();
    double px = output ? (double)s.out_w * s.out_h : (double)s.render_w * s.render_h;
    if (px <= 0) return;
    std::string n = std::string(tr(what)) + " ~" + mem_mb(px * bytes_per_px) + " " + tr("at this resolution") + ".";
    opt_next_note(n.c_str());
}
static void mem_note_ram(void) {
    VulkanOverlayStats s = vk_overlay_stats();
    if (!s.game_ram_mib || !s.ram_total_mib) return;
    char b[160];
    static const char *const k = "The game uses %.1f GB of this PC's %.1f GB.";
    const char *f = tr_fmt(k);  // (a language without the whole sentence yet: its two fragments, as before)
    if (f != k) snprintf(b, sizeof b, f, s.game_ram_mib / 1024.0, s.ram_total_mib / 1024.0);
    else snprintf(b, sizeof b, "%s %.1f GB %s %.1f GB.", tr("The game uses"), s.game_ram_mib / 1024.0, tr("of this PC's"),
                  s.ram_total_mib / 1024.0);
    opt_next_note(b);
}
#else
// macOS: the Metal backend has no Vulkan memory stats (vk_overlay_stats / vk_tex_memory), so the memory bars and
// notes are skipped. The tabs below call them unconditionally (main builds only Linux/Windows).
static void memory_bars(float scale) { (void)scale; }
static void mem_note_resolution(void) {}
static void mem_note_shadows(void) {}
static void mem_note_pixels(const char *what, double bytes_per_px, bool output) { (void)what, (void)bytes_per_px, (void)output; }
static void mem_note_ram(void) {}
#endif

// A choice whose stored value may be "Auto" (auto_v): the list holds only real values (vals / names), and Auto shows as
// the one it stands for now (resolved_v) - a pick stores that value. Two values: a switch; more: a dropdown (option_rows).
static bool opt_choice_resolved(const char *label, int *v, int auto_v, const int *vals, const char *const *names, int n,
                                int resolved_v, const char *desc) {
    int now = *v == auto_v ? resolved_v : *v, idx = 0, def = 0;
    for (int i = 0; i < n; i++) {
        if (vals[i] == now) idx = i;
        if (vals[i] == resolved_v) def = i;
    }
    if (!opt_choice(label, &idx, names, n, def, desc, false)) return false;
    *v = vals[idx];
    return true;
}

// the game's language Auto stands for now: the language code it serves (settings_language) as an index
static int language_resolved(void) {
    const char *c = settings_language();
    for (int i = 1; i < N_LANGUAGES; i++)
        if (!strcmp(c, g_language_codes[i])) return i;
    for (int i = 1; i < N_LANGUAGES; i++)  // ("en" -> the first English)
        if (!strncmp(c, g_language_codes[i], 2)) return i;
    return 1;
}

// Compact status pill text drawn over the live game preview (option_rows.mm opt_end)
void menu_live_status_text(char *out, size_t cap, float fps) {
#ifndef __APPLE__
    VulkanOverlayStats s = vk_overlay_stats();
    const char *up = "";
    if (vk_temporal_enabled()) {
        int b = g_settings.temporal_backend;
        up = b == TEMPORAL_XESS ? " | XeSS" : b == TEMPORAL_FSR4 ? " | FSR 4" :
             b == TEMPORAL_FSR3 ? " | FSR 3.1" : b == TEMPORAL_FSR2 ? " | FSR 2" : " | DLSS";
    } else if (g_settings.upscaler == UPSCALE_FSR1 && g_settings.res_mode != RES_DISPLAY && g_settings.res_mode != RES_MATCH) {
        up = " | FSR 1";
    }
    if (s.render_w && s.render_h)
        snprintf(out, cap, "%.0f fps | %ux%u%s", fps, s.render_w, s.render_h, up);
    else
        snprintf(out, cap, "%.0f fps%s", fps, up);
#else
    snprintf(out, cap, "%.0f fps", fps);
#endif
}

static void tab_display(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin("##video", scale);
    memory_bars(scale);
    opt_section("Display");
    pthread_mutex_lock(&g_displays_mutex);
    if (!g_displays.empty()) {
        std::vector<const char *> labels;
        for (const DisplayChoice &d : g_displays) labels.push_back(d.label);
        int selected = g_settings.monitor >= 0 && g_settings.monitor < (int)labels.size() ? g_settings.monitor : 0;
        opt_next_dropdown();
        if (opt_choice("Monitor", &selected, labels.data(), (int)labels.size(), 0,
                       "Moves the game to the selected display. Works in windowed, borderless and exclusive fullscreen. "
                       "Current display leaves window placement to you. Display numbers follow the connected display list; "
                       "select again if that list changes. An unavailable display falls back to the primary display.")) {
            g_settings.monitor = selected;
            menu_request_window_apply();
        }
    }
    pthread_mutex_unlock(&g_displays_mutex);
#ifndef __APPLE__
    {   // the graphics card, by its name (device.c gpu_score; read at start)
        const char *gpus[8];
        int ng = vk_gpu_list(gpus);
        if (ng > 1 || g_settings.gpu[0]) {
            static char gl[9][VK_NAME_MAX + 16];
            const char *gp[9];
            static const char *in_use = vk_gpu_in_use();  // (the one this start picked)
            // (the cards only: with none picked, the one this start uses - the dedicated card over integrated)
            int sel = 0, n = 0, def = 0;
            for (int i = 0; i < ng; i++, n++) {
                snprintf(gl[n], sizeof gl[n], "%s", gpus[i]);
                gp[n] = gl[n];
                if (!strcmp(in_use, gpus[i])) def = n;
            }
            sel = def;
            for (int i = 0; i < n; i++) if (g_settings.gpu[0] && !strcmp(g_settings.gpu, gp[i])) sel = i;
            bool pending = strcmp(g_settings.gpu[0] ? g_settings.gpu : in_use, in_use) != 0;
            char d[600];
            snprintf(d, sizeof d, tr_fmt("Which graphics card draws the game. Until you pick one, a dedicated card is used over "
                                         "integrated graphics. Choose another for a laptop that starts on the wrong one, or to "
                                         "compare. In use: %s.%s"), in_use,
                     pending ? tr("\n\nApplies when the game starts again.") : "");
            opt_next_dropdown();
            if (pending && !g_setup.load()) opt_next_restart();
            if (n && opt_choice("Graphics card", &sel, gp, n, def, d, false))
                snprintf(g_settings.gpu, sizeof g_settings.gpu, "%s", gp[sel]);
        }
    }
#endif
    static const char *window_modes[] = {"Windowed", "Borderless", "Exclusive fullscreen"};
    if (opt_choice("Display mode", &g_settings.window_mode, window_modes, WINDOW_MODE_COUNT, BORDERLESS,
                   "Borderless uses the desktop's resolution. Exclusive fullscreen requests a monitor display mode. "
                   "F11 and Alt+Enter toggle between the window and your last fullscreen mode."))
        g_want_window_apply.store(true);
    {   // the monitor's own modes, by their exact sizes and rates (refresh_modes)
        pthread_mutex_lock(&g_displays_mutex);
        std::vector<ModeSize> sizes = g_mode_sizes;
        std::vector<int> rates = g_mode_rates;
        ModeSize desk = g_desktop_size;
        int desk_rate = g_desktop_rate;
        pthread_mutex_unlock(&g_displays_mutex);
        static char labels[66][48];
        const char *lp[66];
        int n = 0, sel = 0;
        snprintf(labels[n], sizeof labels[n], desk.w ? tr_fmt("Desktop (%d x %d)") : tr("Desktop"), desk.w, desk.h);
        lp[n] = labels[n], n++;
        for (const ModeSize &m : sizes) {
            if (n >= 66) break;
            snprintf(labels[n], sizeof labels[n], "%d x %d", m.w, m.h);
            if (m.w == g_settings.display_w && m.h == g_settings.display_h) sel = n;
            lp[n] = labels[n], n++;
        }
        bool borderless = g_settings.window_mode == BORDERLESS;
        if (borderless) opt_disable_next();
        opt_next_dropdown();
        if (opt_choice("Display resolution", &sel, lp, n, 0,
                       "The window's size, or in exclusive fullscreen the monitor's mode - the sizes your monitor offers. "
                       "Desktop: the current window size, or the desktop's resolution in exclusive fullscreen. Borderless "
                       "always uses the desktop resolution.")) {
            if (sel == 0) g_settings.display_w = g_settings.display_h = 0;
            else g_settings.display_w = sizes[sel - 1].w, g_settings.display_h = sizes[sel - 1].h;
            g_settings.display_resolution = DISPLAY_AUTO;
            g_want_window_apply.store(true);
        }
        static char rlabels[35][48];
        const char *rp[35];
        int rn = 0, rsel = 0;
        (void)desk_rate;
        int fps = settings_fps_hz(g_settings.frame_rate), best = -1, top = -1;
        for (size_t i = 0; i < rates.size() && i < 34; i++) {
            if (top < 0 || rates[i] > rates[top]) top = (int)i;
            if (fps > 0 && (rates[i] % fps <= 1 || rates[i] % fps >= fps - 1) && (best < 0 || rates[i] > rates[best])) best = (int)i;
        }
        int auto_hz = best >= 0 ? rates[best] : top >= 0 ? rates[top] : 0;
        if (auto_hz > 0) snprintf(rlabels[0], sizeof rlabels[0], "Auto (%d Hz)", auto_hz);
        else snprintf(rlabels[0], sizeof rlabels[0], "%s", tr("Auto"));
        rp[0] = rlabels[0], rn = 1;
        for (int r : rates) {
            if (rn >= 35) break;
            snprintf(rlabels[rn], sizeof rlabels[rn], "%d Hz", r);
            if (g_settings.refresh_rate && r == g_settings.refresh_rate) rsel = rn;
            rp[rn] = rlabels[rn], rn++;
        }
        if (g_settings.window_mode != EXCLUSIVE_FULLSCREEN) opt_disable_next();
        opt_next_dropdown();
        if (opt_choice("Refresh rate", &rsel, rp, rn, 0,
                       "The monitor's refresh rate in exclusive fullscreen (windowed and borderless use the desktop's: change "
                       "it in your system's display settings). Auto picks the highest rate your monitor offers that "
                       "is a multiple of the frame rate (120 Hz on a 144 Hz monitor at 60 FPS), so every frame is shown for the same time - "
                       "the smoothest picture. Other rates (144 Hz at 60 FPS) show frames for uneven times: judder.")) {
            g_settings.refresh_rate = rsel == 0 ? 0 : (rsel - 1 < (int)rates.size() ? rates[rsel - 1] : 0);
            g_want_window_apply.store(true);
        }
    }
#ifndef __APPLE__
    {
        // (Savage Wind Recomp's names and order - owner 2026-11-16; the setting keeps its numbers: settings.h VSYNC_*)
        static const char *vs[] = {"On", "Fast (Mailbox)", "Adaptive (Relaxed)", "Off"};
        static const int vs_mode[] = {VSYNC_ON, VSYNC_FAST, VSYNC_ADAPTIVE, VSYNC_OFF};
        int vi = 3;
        for (int i = 0; i < 4; i++) if (vs_mode[i] == g_settings.vsync) vi = i;
        if (opt_choice("VSync", &vi, vs, 4, 3,  /* (the default, Off: settings.c) */
                       "On: classic vsync - each frame waits for the screen's next refresh, no tearing (a late frame waits "
                       "a whole refresh; with G-Sync / FreeSync the screen follows the game instead). Fast (Mailbox): no "
                       "tearing and no waiting - the screen shows the newest finished frame at each refresh. Adaptive "
                       "(Relaxed): as On, but a late frame goes out at once (tearing only then). Off (the default): frames "
                       "go out the moment they're done - the lowest input delay, with tearing. Where the GPU or driver "
                       "lacks one, the closest it has is used.")) {
            g_settings.vsync = vs_mode[vi];
            vk_request_swapchain_remake();
        }
    }
#endif
#ifndef __APPLE__  // (Vulkan: runtime/hle/odyssey_wide.c)
    opt_section("Screen shape");
    {
        static const char *asp[] = {"16:9", "Fill window", "16:10", "21:9", "32:9", "4:3"};
        opt_choice("Aspect ratio", &g_settings.aspect, asp, ASPECT_COUNT, ASPECT_16_9,
                   "The picture's shape, on any screen. 16:9: the Switch's picture. Fill window: the screen's own shape. "
                   "16:10, 21:9, 32:9, 4:3: that shape - where the screen's is different, black bars fill the rest (21:9 "
                   "on a 16:9 TV: bars above and below; 16:9 on an ultrawide: bars at the sides). A wider shape shows more "
                   "of the world at the sides, a narrower one a little less; the HUD keeps its shape and stays in the "
                   "corners of the picture.");
    }
    {
        static const char *nv[] = {"Cropped sides", "Full width"};
        bool can_narrow = g_settings.aspect == ASPECT_16_10 || g_settings.aspect == ASPECT_4_3 || g_settings.aspect == ASPECT_FILL;
        if (!can_narrow) opt_disable_next();
        opt_choice("Narrow picture view", &g_settings.narrow_full, nv, 2, 0,
                   "In a picture narrower than 16:9 (16:10, 4:3, Fill on a Steam Deck). Cropped sides: the 16:9 view's "
                   "height, a little cut off at the left and right. Full width: everything the 16:9 view shows, and more "
                   "above and below.");
    }
    opt_int_slider("Field of view", &g_settings.fov, 70, 150, 5, 100, "%d%%",
                   "How much of the world the camera shows. 100%: as on the Switch. Lower: Mario bigger on a small screen (a phone, #218). Higher: a wider view (the camera "
                   "itself stays where it is), which can help on large or ultrawide screens and with motion sickness. "
                   "Every camera - play, cutscenes, Snapshot Mode. Changes at once.");
    {
        static const char *pos[] = {"Centered (16:9)", "Edges"};
        bool can_wide = g_settings.aspect == ASPECT_21_9 || g_settings.aspect == ASPECT_32_9 || g_settings.aspect == ASPECT_FILL;
        if (!can_wide) opt_disable_next();
        opt_choice("HUD position (wide)", &g_settings.hud_edges, pos, 2, 1,
                   "In a picture wider than 16:9 (21:9, 32:9, Fill on an ultrawide). Edges: the coin and moon counters, "
                   "the life gauge, the button guides and the mini map go to the picture's corners, as on a 16:9 screen. "
                   "Centered: the whole HUD in a 16:9 box in the middle. Menus and messages stay in the middle either way.");
    }
    opt_toggle("Clean Snapshot Mode", &g_settings.snapshot_clean, false,
               "Hides Snapshot Mode's white frame and its button guide, for screenshots without any HUD. Its controls "
               "(filters, zoom, tilt) still work. Changes at once.");
    opt_int_slider("Snapshot Mode camera speed", &g_settings.snapshot_camera, 10, 200, 5, 100, "%d%%",
                   "How fast the right stick and the mouse turn the camera in Snapshot Mode, on top of their own speeds: "
                   "the game's camera sensitivity doesn't count there. Lower to line up a picture. Changes at once.");
    {
        static const char *modes[] = {"Docked (TV)", "Handheld"};
        if (!g_setup.load() && (g_settings.console_mode == CONSOLE_HANDHELD) != settings_handheld()) opt_next_restart();
        opt_choice("Console mode", &g_settings.console_mode, modes, 2, CONSOLE_DOCKED,  /* (the Deck too since 2026-11-16) */
                   "What the game is told it runs as. Docked: its TV rendering (1600 x 900 before scaling, docked effects). "
                   "Handheld: its own handheld rendering (1280 x 720, lighter effects), as on a Switch Lite - much less "
                   "work for the GPU, for handhelds and low-power PCs. Applies at the next start.");
    }
    if (!g_setup.load() && g_settings.game_dynres != settings_game_dynres()) opt_next_restart();
    opt_toggle("Dynamic resolution", &g_settings.game_dynres, false,
               "On: as on the Switch - the game lowers its resolution when frames take long. Off: always its full "
               "resolution (sharper; needs a fast enough GPU or a higher power limit). Applies at the next start.");
#endif
#ifndef __APPLE__
    // HDR (nvn/vulkan/device.c: an HDR10 window; maxwell/translate.c comp_main: the game's highlights kept above its
    // white, native - not an expansion of the finished picture) and the scene's colour grading (the same pass: the 3D
    // picture only, the HUD after it; SDR too). Settings as RenoDX names them.
    opt_section("HDR");
    {
        int st = vk_hdr_state();  // (0: no HDR10 from this display, 1: offered, 2: the window is HDR10)
        std::string desc = tr("Shows the game in HDR on an HDR display: the sun, lava, glowing coins and lit clouds go "
                              "brighter than the game's white, as the game's own lighting has them, instead of being "
                              "flattened into it. Below the highlights the picture stays the game's. Changes at once.");
        if (st == 0) desc += std::string("\n\n") + tr("This display offers no HDR right now: turn HDR on in the system's "
                            "display settings (Windows: Settings > Display > Use HDR), then here.");
        mem_note_pixels("Graphics memory for HDR:", 16, false);
        if (opt_toggle("HDR", &g_settings.hdr, false, desc.c_str())) vk_request_swapchain_remake();
    }
    {
        static const char *tm[] = {"Vanilla", "HDR"};
        if (!g_settings.hdr) opt_disable_next();
        opt_choice("Tone mapper", &g_settings.hdr_tonemap, tm, 2, 1,
                   "HDR: the game's tone curve up to its highlights, then on up to Peak brightness - the highlights "
                   "the Switch flattens into white keep their detail and colour. Vanilla: the game's own curve, nothing "
                   "above its white (the SDR picture shown on an HDR display).", false);
    }
    if (!g_settings.hdr) opt_disable_next();
    opt_int_slider("Peak brightness", &g_settings.hdr_peak, 400, 10000, 50, 1000, "%d nits",
            "Your display's brightest, in nits (its HDR peak; Windows' HDR Calibration app measures it). The "
            "brightest highlights roll off to it instead of clipping.");
    if (!g_settings.hdr) opt_disable_next();
    opt_int_slider("Game brightness", &g_settings.hdr_game_white, 80, 500, 1, 203, "%d nits",
            "How bright the game's white is in the 3D picture (\"paper white\"). 203: the HDR reference; higher for a "
            "bright room.");
    if (!g_settings.hdr) opt_disable_next();
    opt_int_slider("UI brightness", &g_settings.hdr_ui_white, 80, 500, 1, 203, "%d nits",
            "How bright the HUD, the game's menus and this menu are. Lower it if they glare next to the scene.");
    if (!g_settings.hdr) opt_disable_next();
    opt_toggle("SDR gamma emulation", &g_settings.hdr_eotf22, true,
               "On: the game's colours as an SDR display shows them (gamma 2.2) - its intended contrast, deeper "
               "shadows. Off: the sRGB curve - lifted, greyer shadows.");
    opt_section("Colour grading");
    opt_int_slider("Exposure", &g_settings.grade_exposure, 0, 200, 5, 100, "%d%%",
            "The scene's light before the game's tone curve, as a camera's exposure. 100%: as the game. Changes the "
            "3D picture only (the HUD stays), in SDR and HDR.");
    opt_int_slider("Highlights", &g_settings.grade_highlights, 0, 100, 1, 50, "%d",
            "Brighter (higher) or softer (lower) bright parts. 50: as the game.");
    opt_int_slider("Shadows", &g_settings.grade_shadows, 0, 100, 1, 50, "%d",
            "Lifts (higher) or deepens (lower) the dark parts. 50: as the game.");
    opt_int_slider("Contrast", &g_settings.grade_contrast, 0, 100, 1, 50, "%d",
            "Steeper (higher) or flatter (lower) around mid grey. 50: as the game.");
    opt_int_slider("Saturation", &g_settings.grade_saturation, 0, 100, 1, 50, "%d",
            "How colourful the scene is: 0 black and white, 100 twice as vivid. 50: as the game.");
    opt_int_slider("Highlight saturation", &g_settings.grade_highlight_sat, 0, 100, 1, 50, "%d",
            "HDR: the colour of the restored highlights - higher keeps more of the light's own colour, lower turns "
            "them toward white. 50: as the game's curve has them.");
    opt_int_slider("Blowout", &g_settings.grade_blowout, 0, 100, 1, 0, "%d",
            "HDR: the brightest colours fade to white, as overexposed film. 0: off.");
    opt_int_slider("Flare", &g_settings.grade_flare, 0, 100, 1, 0, "%d",
            "Deepens the darkest shades toward black, against a washed-out look. 0: off.");
    opt_int_slider("Bloom", &g_settings.grade_bloom, 0, 100, 1, 50, "%d",
            "The game's glow around bright things: 0 none, 100 twice as strong. 50: as the game.");
    if (opt_button("Reset colour grading", "Every colour grading setting back to the game's own picture.")) {
        g_settings.grade_exposure = 100;
        g_settings.grade_highlights = g_settings.grade_shadows = g_settings.grade_contrast = 50;
        g_settings.grade_saturation = g_settings.grade_highlight_sat = g_settings.grade_bloom = 50;
        g_settings.grade_blowout = g_settings.grade_flare = 0;
        settings_save();
    }
#endif
    opt_end();
}

// Graphics: how sharp and clean the 3D image is (resolution, upscaling, anti-aliasing, DLSS, textures)
// (#227) Under the upscaler's mode: with a fixed Resolution the mode doesn't set the render size (device.c: only
// Match display and 100% let it) - said where the mode is chosen, not only in Resolution's description.
static void temporal_fixed_res_note(void) {
    if (g_settings.res_mode == RES_MATCH || g_settings.res_mode == RES_DISPLAY || settings_handheld()) return;
#ifndef __APPLE__
    VulkanOverlayStats s = vk_overlay_stats();
    if (s.out_w && s.out_h) {
        double rw = 0, rh = 0;
        output_scale_preview(s.out_w, s.out_h, odyssey_wide_shape(), g_settings.res_mode, &rw, &rh);
        if (fabs(rw - s.out_w) <= 2.0 && fabs(rh - s.out_h) <= 2.0) return;  // (fixed twin matching display: scales normally)
    }
#endif
    opt_disable_next();
    opt_action("Mode's render size", "Not used: Resolution is fixed",
               "Quality, Balanced and Performance pick the render size only with Graphics > Resolution set to 100% or "
               "Match display. With a fixed resolution the game renders at that size whatever the mode (and at or above "
               "the display's size the upscaler only anti-aliases), so the modes perform the same.");
}

static void temporal_live_status_row(const char *backend_name) {
#ifndef __APPLE__
    uint32_t iw = 0, ih = 0, ow = 0, oh = 0;
    char buf[128];
    if (vk_temporal_active_info(&iw, &ih, &ow, &oh)) {
        double pct = ow ? 100.0 * iw / ow : 0.0;
        snprintf(buf, sizeof buf, "%s: %ux%u -> %ux%u (%.1f%%)", backend_name, iw, ih, ow, oh, pct);
    } else if (*settings_temporal_mode() == DLSS_OFF) {
        snprintf(buf, sizeof buf, "Off");
    } else if (settings_handheld()) {
        snprintf(buf, sizeof buf, "Inactive in Handheld mode");
    } else {
        VulkanOverlayStats s = vk_overlay_stats();
        double sc = vk_temporal_scale();
        if (sc > 0 && s.out_w && s.out_h) {
            double rw = 0, rh = 0;
            vk_temporal_render_size(s.out_w, s.out_h, sc, &rw, &rh);
            snprintf(buf, sizeof buf, "%s ready: %.0fx%.0f -> %ux%u (%.1f%%)", backend_name, rw, rh, s.out_w, s.out_h,
                     100.0 * rw / s.out_w);
        } else {
            snprintf(buf, sizeof buf, "%s", backend_name);
        }
    }
    opt_disable_next();
    opt_action("Upscaler status", buf,
               "The active temporal upscaling path and per-axis render scale. Shown live while a 3D scene is running.");
#else
    (void)backend_name;
#endif
}

static void tab_graphics(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin("##graphics", scale);
    memory_bars(scale);
    opt_section("Resolution");
    // display order -> RES_* (the ini / enum order predates the menu order)
    // (up to 4x: 7680 x 4320, 8K - more only ran out of GPU memory, and sat next to 75% in the list)
    // (Match display in the middle: left from it 75% / 50% / 25%, right Dynamic then 1x-4x; user 2026-10-11)
    static const char *res_base[] = {"25%", "50%", "75%", "100%", "Match display", "Dynamic", "1x", "1440p", "2x", "3x", "4x"};
    static const int res_mode[] = {RES_Q25, RES_Q50, RES_Q75, RES_DISPLAY, RES_MATCH, RES_DYNAMIC, 1, RES_1440, 2, 3, 4};
    // each with the exact size it renders at in this window and picture shape ("Match display (2560 x 1440)")
    static char res_lab[11][48];
    const char *res[11];
    double res_w[11] = {0}, res_h[11] = {0};
    {
        ImGuiIO &io = ImGui::GetIO();
        double dw = io.DisplaySize.x * io.DisplayFramebufferScale.x, dh = io.DisplaySize.y * io.DisplayFramebufferScale.y;
#ifdef __APPLE__
        double shape = 1.0;
#else
        double shape = odyssey_wide_shape();
#endif
        // (the start page and the configuration program: no game yet - the sizes the game will render at, on the
        // display and in the picture shape it will use (as device.c), not this page's window and 16:9. #161: a 3840 x 1600
        // screen saw 3840 x 2160 here and 3840 x 1600 in the game for the same choice; the configuration program's
        // 1280 x 800 window would show sizes for that window.)
        if (g_setup.load()) {
            SDL_Window *w = SDL_GetKeyboardFocus();
            SDL_DisplayID did = w ? SDL_GetDisplayForWindow(w) : SDL_GetPrimaryDisplay();
            const SDL_DisplayMode *m = did ? SDL_GetDesktopDisplayMode(did) : NULL;
            if (m && m->w > 0 && m->h > 0) {
                dw = m->w * (m->pixel_density > 0 ? m->pixel_density : 1.0f), dh = m->h * (m->pixel_density > 0 ? m->pixel_density : 1.0f);
#ifndef __APPLE__
                double win = (dw / dh) / (16.0 / 9.0);
                int a = g_settings.aspect >= 0 && g_settings.aspect < ASPECT_COUNT ? g_settings.aspect : ASPECT_16_9;
                shape = a == ASPECT_FILL ? (fabs(win - 1.0) > 0.005 ? win : 1.0) : ASPECT_K[a];
                if (a != ASPECT_FILL && fabs(shape / win - 1.0) < 0.03) shape = fabs(win - 1.0) > 0.005 ? win : 1.0;
#endif
            }
        }
        for (int i = 0; i < 11; i++) {
            double rw = 0, rh = 0;
            if (dw > 0 && dh > 0) output_scale_preview(dw, dh, shape, res_mode[i], &rw, &rh);
            res_w[i] = rw, res_h[i] = rh;
            if (rw <= 0) snprintf(res_lab[i], sizeof res_lab[i], "%s", res_base[i]);
            else if (res_mode[i] == RES_MATCH) snprintf(res_lab[i], sizeof res_lab[i], "%.0f x %.0f", rw, rh);  // (the
            // screen's resolution, as it is - "Match display (2560 x 1440)" was cut off in the row; owner 2026-11-16)
            else if (res_mode[i] == RES_DYNAMIC) snprintf(res_lab[i], sizeof res_lab[i], "Dynamic (up to %.0f x %.0f)", rw, rh);
            else if (i < 5) snprintf(res_lab[i], sizeof res_lab[i], "%s (%.0f x %.0f)", res_base[i], rw, rh);
            else snprintf(res_lab[i], sizeof res_lab[i], "%.0f x %.0f", rw, rh);
            res[i] = res_lab[i];
        }
    }
    enum { RES_DISPLAY_AT = 3, RES_MATCH_AT = 4 };  // (100%: the default since 2026-11-20)
    enum { NRES = sizeof res_mode / sizeof res_mode[0] };
    {
        int ri = RES_MATCH_AT;
        for (int i = 0; i < NRES; i++) if (res_mode[i] == g_settings.res_mode) ri = i;
        float sx, sy;
        renderer_get_scale(&sx, &sy);
        char d[1024];  // (400 cut the text off mid-sentence - and the Dynamic line below then wrote past the end)
        // (translated in parts - the text, then the size it renders at: tr() finds whole texts only)
        char at[160];
        snprintf(at, sizeof at, tr_fmt("Rendering at %.0f x %.0f."), output_game_w() * sx, output_game_h() * sy);  // (handheld: 1280 x 720 base)
        int n = snprintf(d, sizeof d, "%s\n\n%s", tr("How sharp the 3D image is - each choice shows the size it renders at in this window "
                                      "and picture shape. Shown as your screen's resolution: that resolution (at least the "
                                      "Switch's 1600 x 900). 100% (the default): exactly your screen's pixels (Steam Deck: 1280 x 800). "
                                      "75% / 50% / 25%: a share of "
                                      "the display, for slower machines; the fixed sizes render at exactly that, above the "
                                      "screen's for a sharper picture (supersampling)."), at);
        if (g_settings.res_mode == RES_DYNAMIC && n >= 0 && (size_t)n < sizeof d)
            snprintf(d + n, sizeof d - n, tr_fmt(" Dynamic: %.0f%% of the display right now."), output_scale_dynamic_factor() * 100);
#ifndef __APPLE__  // (temporal upscaling: Windows, and FSR 2 on Linux)
        if (vk_temporal_enabled()) {
            snprintf(d, sizeof d, "%s\n\n%s", tr("Your screen's resolution lets the temporal upscaler choose its usual input size. A fixed resolution overrides that "
                     "size. At or above the display resolution, upscaling is bypassed. Native AA/DLAA applies at equal sizes."), at);
        }
#endif
        // (each size once: a choice that renders at the same size as one before it in the list - Match display beside
        // 100%, 1x or 1440p on a screen that size - is left out; a setting on one of those shows as its twin)
        const char *shown[11];
        int shown_mode[11], ns = 0, si = 0, sdef = 0;
        for (int i = 0; i < NRES; i++) {
            // (Dynamic: out of the list - owner 2026-11-23; shown only while it is the setting, to move away from)
            if (res_mode[i] == RES_DYNAMIC && i != ri) continue;
            int twin = -1;
            for (int k = 0; k < ns && res_mode[i] != RES_DYNAMIC; k++)
                if (res_w[i] > 0 && shown_mode[k] != RES_DYNAMIC) {
                    int j = 0;
                    while (res_mode[j] != shown_mode[k]) j++;
                    if (res_w[j] == res_w[i] && res_h[j] == res_h[i]) twin = k;
                }
            if (twin < 0) shown[ns] = res[i], shown_mode[ns] = res_mode[i], twin = ns++;
            if (i == ri) si = twin;
            if (i == RES_DISPLAY_AT) sdef = twin;
        }
        opt_next_dropdown();
        mem_note_resolution();
        if (opt_choice("Internal resolution", &si, shown, ns, sdef, d, false)) g_settings.res_mode = shown_mode[si];
    }
#ifdef __APPLE__
    {   // macOS's own upscaler next to bilinear (Windows / Linux: AMD FSR 1 is in the Upscaling list below)
        static const char *ups[] = {"Bilinear", "MetalFX"};
        const char *ud = "How the image is scaled up to the window when it renders at a lower resolution. MetalFX: Apple's "
                         "upscaler, sharper. Bilinear: plain and soft.";
        int ui = g_settings.upscaler == UPSCALE_BILINEAR ? 0 : 1;
        char udm[512];
        if (g_settings.res_mode == RES_MATCH) {  // (renders at the window's size: nothing to scale up)
            snprintf(udm, sizeof udm, "%s\n\nNot used at your screen's resolution (the default): the game already renders at your display's resolution.", ud);
            ud = udm;
            opt_disable_next();
        }
        opt_next_dropdown();
        if (opt_choice("Spatial upscaler", &ui, ups, 2, 1, ud)) g_settings.upscaler = ui ? UPSCALE_SHARP : UPSCALE_BILINEAR;
    }
#endif
    opt_section("Anti-aliasing");
    static const char *aa[AA_COUNT] = {"Off", "SMAA", "FXAA"};
#ifndef __APPLE__
    if (vk_temporal_enabled()) {
        opt_disable_next();
        opt_next_note(tr("Handled by the active temporal upscaler (DLSS / FSR / XeSS)."));
    }
#endif
    opt_choice("Anti-aliasing", &g_settings.antialias, aa, AA_COUNT, AA_OFF,
               "Smooths jagged edges of the game image before it is scaled to the window. SMAA: finds the edges and "
               "blends only along them, so textures stay sharp (the better look). FXAA: one quick pass that softens every "
               "high-contrast edge - the lightest on the GPU, a little softer. Most useful at a lower internal resolution. "
               "(MSAA isn't offered: the game lights its scene in several full-screen passes after the geometry, where "
               "MSAA has nothing to work on - a higher internal resolution, 2x and up, is the supersampling that works.)");
#ifdef _WIN32
    opt_section("Upscaling");
    {   // Off first, off by default (settings: temporal_off). AMD FSR 1 (spatial: settings upscaler) sits in this list
        // too (it was a row of its own under Internal resolution); the temporal ones follow in TEMPORAL_* order.
        // Those this PC can't run are skipped and named (opt_choice_avail).
        static const char *methods[] = {"Off", "AMD FSR 1", "NVIDIA DLSS", "AMD FSR 3.1", "AMD FSR 4 (Beta)", "Intel XeSS (Beta)", "AMD FSR 2"};
        bool avail[] = {true, true, vk_dlss_available(), vk_fsr3_available(), vk_fsr4_available(), vk_xess_available(), vk_fsr2_available()};
        int m = !g_settings.temporal_off ? g_settings.temporal_backend + 2 : g_settings.upscaler == UPSCALE_FSR1 ? 1 : 0;
        opt_next_dropdown();
        mem_note_pixels("Graphics memory for a temporal upscaler (DLSS, FSR, XeSS):", 40, true);
        if (opt_choice_avail("Upscale method", &m, methods, TEMPORAL_BACKEND_COUNT + 2, 0,
                             "How the picture is upscaled to the window. Off: the game renders plainly at the internal "
                             "resolution and is scaled with plain bilinear filtering. AMD FSR 1: edge-aware upscaling and "
                             "sharpening of each frame - set Internal resolution below your screen's (75% for example); at your "
                             "screen's resolution there is nothing to scale. NVIDIA DLSS, AMD FSR 2 / 3.1 / 4 and Intel XeSS: "
                             "temporal upscaling and anti-aliasing from several frames - sharper at a lower internal resolution, "
                             "needing the GPU and driver for it. Each keeps its own mode and sharpening settings. Changes during play.",
                             avail)) {
            g_settings.temporal_off = m <= 1;
            g_settings.upscaler = m == 1 ? UPSCALE_FSR1 : UPSCALE_BILINEAR;
            if (m >= 2) {
                g_settings.temporal_backend = m - 2;
                if (*settings_temporal_mode() == DLSS_OFF)
                    *settings_temporal_mode() = DLSS_QUALITY;
                if (g_settings.res_mode == RES_Q75 || g_settings.res_mode == RES_Q50 || g_settings.res_mode == RES_Q25)
                    g_settings.res_mode = RES_DISPLAY;
            }
            if (g_settings.frame_gen == FG_FSR) vk_request_swapchain_remake();  // (frame generation needs an upscaler)
        }
        if (!g_settings.temporal_off && settings_handheld()) {
            opt_disable_next();
            opt_action("Temporal upscaling status", "Inactive in Handheld mode",
                       "Temporal upscalers (DLSS / FSR / XeSS) require Docked console mode (Display > Console mode).");
        }
    }
    if (!g_settings.temporal_off) {  // frame generation (fsr3_sdk.c: AMD FSR; sl_glue.cpp: NVIDIA DLSS), with any upscaler
        static const char *fgn[FG_COUNT] = {"Off", "AMD FSR", "NVIDIA DLSS (Beta)"};
        bool fg_avail[FG_COUNT] = {true, vk_fsr3_available(), vk_gpu_is_nvidia() && vk_dlss_available()};
        int was = g_settings.frame_gen;
        opt_next_dropdown();
        mem_note_pixels("Graphics memory for frame generation:", 32, true);
        if (opt_choice_avail("Frame generation", &g_settings.frame_gen, fgn, FG_COUNT, FG_OFF,
                       "A generated frame between each two the game renders: 120 FPS shown from the game's 60 - smoother "
                       "motion on a 120 Hz or faster display, a little more input delay (Performance > Low latency takes most of it "
                       "back). AMD FSR: any GPU; changes during play. NVIDIA DLSS: GeForce RTX 40 series or newer, with "
                       "Reflex; applies the next time the game starts. Intel XeSS frame generation exists only for "
                       "DirectX 12, not for this Vulkan renderer. Needs Frame rate 60 FPS. "
                       "The HUD can shimmer slightly on generated frames.", fg_avail)) {
            if (was == FG_FSR || g_settings.frame_gen == FG_FSR) vk_request_swapchain_remake();
        }
        if (g_settings.frame_gen == FG_FSR && g_settings.low_latency > 0) {
            opt_disable_next();
            opt_action("Frame generation note", "Reflex + AMD FSR FG",
                       "NVIDIA Reflex is active alongside AMD FSR Frame Generation. If pacing feels uneven, turn Low latency off or use DLSS Frame Generation.");
        }
        if (g_settings.frame_gen && settings_game_hz() != 60) {
            opt_disable_next();
            opt_action("Frame generation status", "Off: set Frame rate 60 FPS",
                       "Frame generation waits until the game renders 60 FPS without its own extra frames (Performance > "
                       "Frame rate).");
        }
    }
    int backend = g_settings.temporal_backend;
    bool fsr = backend == TEMPORAL_FSR3 || backend == TEMPORAL_FSR4 || backend == TEMPORAL_FSR2;
    if (g_settings.temporal_off) {
        // (nothing more to set: the method's own rows show when one is chosen)
    } else if (backend != TEMPORAL_DLSS) {
        static const char *modes[] = {"Off", "Native AA", "Quality", "Balanced", "Performance"};
        const char *help = backend == TEMPORAL_XESS ?
            "Experimental Intel XeSS-SR. Native AA (100%), Quality (58.8% / 1.7x), Balanced (50% / 2x) and Performance (43.5% / 2.3x). Requires a compatible Vulkan driver and Intel's runtime. Changes during play." :
            "AMD temporal reconstruction. Native AA (100%), Quality (66.7% / 1.5x), Balanced (58.8% / 1.7x) and Performance (50% / 2x) per axis. Changes during play.";
        if (backend == TEMPORAL_FSR4 && !vk_fsr4_available()) help =
            "FSR 4 ML is unavailable on this GPU/runtime. FSR 3.1 is used when supported; otherwise the game uses regular rendering. The status below shows the active path.";
        opt_next_dropdown();
        opt_choice(backend == TEMPORAL_XESS ? "XeSS mode" : backend == TEMPORAL_FSR4 ? "FSR 4 mode" :
                   backend == TEMPORAL_FSR2 ? "FSR 2 mode" : "FSR 3.1 mode",
                   settings_temporal_mode(), modes, DLSS_MODE_COUNT, DLSS_QUALITY, help);
        temporal_fixed_res_note();
        const char *status = *settings_temporal_mode() == DLSS_OFF ? "Off" : backend == TEMPORAL_FSR2 ?
            (vk_fsr2_available() ? "FSR 2" : "Regular rendering") : backend == TEMPORAL_XESS ?
            (vk_xess_available() ? "XeSS" : "Regular rendering") : backend == TEMPORAL_FSR4 && vk_fsr4_available() ? "FSR 4 ML" :
            vk_fsr3_available() ? (backend == TEMPORAL_FSR4 ? "FSR 3.1 fallback" : "FSR 3.1") : "Regular rendering";
        temporal_live_status_row(status);
    } else {
        static const char *modes[] = {"Off", "DLAA", "Quality", "Balanced", "Performance"};
        static const char *presets[] = {"Default", "K", "L", "M"};
        opt_next_dropdown();
        opt_choice("DLSS mode", &g_settings.dlss_mode, modes, DLSS_MODE_COUNT, DLSS_QUALITY,
                   "DLAA anti-aliases at 100% display resolution. Quality (66.7% / 1.5x), Balanced (58.8% / 1.7x) and "
                   "Performance (50% / 2x) render at lower per-axis resolutions and reconstruct to display resolution. "
                   "Changes apply during play; history resets while the new mode is prepared.");
        temporal_fixed_res_note();
        temporal_live_status_row(vk_dlss_available() ? "DLSS" : "Regular rendering");
        opt_next_dropdown();
        opt_choice("DLSS preset", &g_settings.dlss_preset, presets, DLSS_PRESET_COUNT, DLSS_PRESET_DEFAULT,
                   "Model hint for NVIDIA DLSS. Default uses K for DLAA/Quality/Balanced and M for Performance. Changes during play.");
    }
    if (!g_settings.temporal_off && *settings_temporal_mode() != DLSS_OFF) {
        float strength = (float)*settings_temporal_sharpness();
        if (opt_slider(fsr ? "FSR sharpness" : backend == TEMPORAL_XESS ? "XeSS sharpness (RCAS)" : "DLSS sharpness (RCAS)",
                       &strength, 0, 100, 10, 20, "%g%%", "Reconstruction sharpening. 0% bypasses it. Saved independently for each technique; changes at once."))
            *settings_temporal_sharpness() = (int)strength;
        opt_toggle("CAS sharpening", settings_temporal_cas(), false, "Optional CAS after reconstruction, independent of the sharpening above.");
        if (!*settings_temporal_cas()) opt_disable_next();
        float amount = (float)*settings_temporal_cas_sharpness();
        if (opt_slider("CAS sharpness", &amount, 0, 100, 10, 20, "%g%%", "Optional CAS strength, saved separately for each technique. 0% bypasses the pass."))
            *settings_temporal_cas_sharpness() = (int)amount;
    } else if (g_settings.upscaler == UPSCALE_FSR1) {
        float amount = (float)g_settings.fsr1_sharpness;
        if (opt_slider("Sharpness", &amount, 0, 100, 10, 90, "%g%%", "FSR 1 RCAS sharpening. 0% bypasses the pass."))
            g_settings.fsr1_sharpness = (int)amount;
    }
#elif !defined(__APPLE__)
    // Linux / Steam Deck: AMD FSR 2, run by our own code (runtime/nvn/vulkan/fsr2.c) - the vendors' other runtimes are
    // Windows DLLs. It shares FSR 3.1's mode and sharpness settings.
    opt_section("Upscaling");
    {   // Off, AMD FSR 1 (spatial: settings upscaler), AMD FSR 2 (temporal)
        static const char *methods[] = {"Off", "AMD FSR 1", "AMD FSR 2"};
        bool avail[] = {true, true, vk_fsr2_available()};
        int m = !g_settings.temporal_off && g_settings.temporal_backend == TEMPORAL_FSR2 ? 2 : g_settings.upscaler == UPSCALE_FSR1 ? 1 : 0;
        opt_next_dropdown();
        if (opt_choice_avail("Upscale method", &m, methods, 3, 0,
                             "How the picture is upscaled to the window. Off: the game renders plainly at the internal "
                             "resolution and is scaled with plain bilinear filtering. AMD FSR 1: edge-aware upscaling and "
                             "sharpening of each frame - set Internal resolution below your screen's (75% for example). AMD FSR 2: "
                             "temporal upscaling and anti-aliasing - the game renders fewer pixels and FSR 2 rebuilds the picture "
                             "at the display resolution from several frames, sharper than a plain upscale. Changes during play.",
                             avail)) {
            g_settings.temporal_off = m != 2;
            g_settings.upscaler = m == 1 ? UPSCALE_FSR1 : UPSCALE_BILINEAR;
            if (m == 2) {
                g_settings.temporal_backend = TEMPORAL_FSR2;
                if (g_settings.fsr3_mode == DLSS_OFF) g_settings.fsr3_mode = DLSS_QUALITY;
                if (g_settings.res_mode == RES_Q75 || g_settings.res_mode == RES_Q50 || g_settings.res_mode == RES_Q25)
                    g_settings.res_mode = RES_DISPLAY;
            }
        }
    }
    if (!g_settings.temporal_off && g_settings.temporal_backend == TEMPORAL_FSR2) {
        static const char *modes[] = {"Off", "Native AA", "Quality", "Balanced", "Performance"};
        opt_next_dropdown();
        opt_choice("FSR 2 mode", &g_settings.fsr3_mode, modes, DLSS_MODE_COUNT, DLSS_QUALITY,
                   "Native AA (100%), Quality (66.7% / 1.5x), Balanced (58.8% / 1.7x) and Performance (50% / 2x) per "
                   "axis. Changes during play.");
        temporal_fixed_res_note();
        temporal_live_status_row(vk_fsr2_available() ? "FSR 2" : "Regular rendering");
        float strength = (float)g_settings.fsr3_sharpness;
        if (opt_slider("FSR sharpness", &strength, 0, 100, 10, 20, "%g%%", "Reconstruction sharpening (RCAS). 0% bypasses it."))
            g_settings.fsr3_sharpness = (int)strength;
    } else if (g_settings.upscaler == UPSCALE_FSR1) {
        float amount = (float)g_settings.fsr1_sharpness;
        if (opt_slider("Sharpness", &amount, 0, 100, 10, 90, "%g%%", "FSR 1 RCAS sharpening. 0% bypasses the pass."))
            g_settings.fsr1_sharpness = (int)amount;
    }
#endif
#ifndef __APPLE__  // (Vulkan: nvn/vulkan/textures.c vk_sampler, "Banding")
    opt_section("Image");
    {
        static const char *an[] = {"Game", "2x", "4x", "8x", "16x"};
        static const int an_v[] = {ANISO_GAME, 2, 4, 8, 16};
        int ai = 0;
        for (int i = 0; i < 5; i++) if (an_v[i] == g_settings.aniso) ai = i;
        char ad[400];
        bool aniso_pend = !g_setup.load() && settings_aniso_at_start() != g_settings.aniso;
        if (aniso_pend) opt_next_restart();
        snprintf(ad, sizeof ad, "Keeps ground, roads and walls seen at a shallow angle sharp into the distance. Only surface "
                                "textures are raised; shadows and screen effects keep the game's setting. Game: the level "
                                "the game asks for, as on the Switch.%s",
                 aniso_pend ? "\n\nApplies when the game starts again." : "");
        if (opt_choice("Anisotropic filtering", &ai, an, 5, 0, ad, false)) g_settings.aniso = an_v[ai];
    }
    {
        bool td_pend = !g_setup.load() && settings_texture_detail_at_start() != g_settings.texture_detail;
        static const char *td[] = {"Switch", "High", "Ultra"};
        char d[400];
        if (td_pend) opt_next_restart();
        snprintf(d, sizeof d, "Surface textures use a sharper level of detail: crisper ground, walls and clothing at a "
                              "distance and at high resolutions. High: half a level sharper, Ultra: a full level. Fine "
                              "patterns can shimmer a little more without anti-aliasing. Switch: as on the Switch.%s",
                 td_pend ? "\n\nApplies when the game starts again." : "");
        opt_choice("Texture detail", &g_settings.texture_detail, td, 3, 0, d, false);
    }
    {
        static const char *sq[] = {"Low (0.5x)", "Switch", "High (2x)", "Ultra (4x)"};
        static const int sq_value[] = {3, 0, 1, 2};
        int sq_shown = g_settings.shadow_quality == 3 ? 0 : g_settings.shadow_quality == 1 ? 2 : g_settings.shadow_quality == 2 ? 3 : 1;
        mem_note_shadows();
        if (opt_choice("Shadow quality", &sq_shown, sq, 4, 1,
                   "Draws the game's shadow maps at half, 2x or 4x their size. Low: less GPU time for integrated and "
                   "older graphics, with rougher shadow edges. High / Ultra: sharper, steadier shadow edges without the "
                   "stair steps, for some GPU time and video memory (Ultra: about 300 MB more). Switch: as on the "
                   "Switch. Applies from the next area loaded.", false))
            g_settings.shadow_quality = sq_value[sq_shown];
    }
    {
        static const char *sd[] = {"Switch", "High (2x)", "Very high (4x)"};
        opt_choice("Shadow distance", &g_settings.shadow_distance, sd, 3, 0,
                   "How far from the camera the sun's shadows are drawn: farther objects keep their shadows. The same "
                   "shadow map then covers more ground, so shadows near Mario get softer - raise Shadow quality with "
                   "it. Switch: as on the Switch. Changes at once.", false);
        static const char *se[] = {"Switch", "Soft"};
        opt_choice("Shadow edges", &g_settings.shadow_soft, se, 2, 0,
                   "Soft: shadow edges fade over a short distance instead of stepping from light to dark, which also "
                   "hides the shadow maps' stair steps. The softness stays the same at every Shadow quality. Costs a "
                   "little GPU time. Switch: as on the Switch. Changes at once (its shaders are made as they're first "
                   "drawn).", false);
        // (shown Switch / Off / High - the owner's order; stored as before: 0 Switch, 1 High, 2 Off)
        static const char *bq[] = {"Switch", "Off", "High"};
        static const int bq_value[] = {0, 2, 1};
        int bq_shown = g_settings.bloom_quality == 2 ? 1 : g_settings.bloom_quality == 1 ? 2 : 0;
        if (opt_choice("Bloom quality", &bq_shown, bq, 3, 0,
                   "The game draws its glow (bloom, light shafts) as a small image, a quarter or an eighth of its "
                   "picture's width, and stretches it over the screen; its edges along bright sky and lights then show "
                   "small steps, more visible next to a sharp high-resolution picture. High: the glow is drawn at the "
                   "picture's resolution, keeping the game's shape and strength, and stretched with a smoother filter, "
                   "so its edges fade evenly. High also smooths the hazy far horizon behind the kingdoms (a small "
                   "picture stretched over the sky, whose texels show as blocks and blobs). Costs a little GPU time. "
                   "Off: no glow at all (not as the game looks). Switch: as on the Switch. The glow's resolution "
                   "changes from the next area loaded, the rest at once.", false))
            g_settings.bloom_quality = bq_value[bq_shown];
        static const char *ao[] = {"Off", "Medium", "High"};
        mem_note_pixels("Graphics memory for ambient occlusion:", 12, false);
        opt_choice("Ambient occlusion", &g_settings.ambient_occlusion, ao, 3, 0,
                   "Darkens the places light reaches less: the corners between steps and walls, the ground under "
                   "Mario, enemies and objects, folds and gaps. It gives the scene more depth. Not in the Switch "
                   "version: an addition (GTAO, worked out from the scene's depth each frame). High: at full "
                   "resolution, about 1 ms a frame at 1440p on a fast graphics card. Medium: worked out at half the "
                   "resolution each way, a little softer, about a quarter of the cost. Less with an Upscale method. "
                   "Off: as on the Switch. Changes at once.", false);
        static const char *dd[] = {"Switch", "High", "Very high"};
        opt_choice("Draw distance", &g_settings.draw_distance, dd, 3, 0,
                   "Enemies, coins, characters and other objects appear from farther away, and models switch to their "
                   "simpler versions and fade out farther away. High: twice the Switch's distances, Very high: four "
                   "times. Faraway objects then also keep moving, as they do near you. Costs CPU and GPU time in "
                   "large kingdoms. Very high is heavy: in New Donk City it halved the frame rate on a fast PC (120 "
                   "to about 60 FPS); High costs nothing there. The landscape itself is unchanged. Switch: as on the Switch. Changes "
                   "at once.",
                   false);
    }
    opt_toggle("Motion blur", &g_settings.motion_blur, true,
               "The game blurs the picture a little while the camera turns. Off: the picture stays sharp while it turns. "
               "On: as on the Switch. Changes at once.");
    opt_toggle("Snapshot Mode at full frame rate", &g_settings.snapshot_full_rate, false,
               "The game holds Snapshot Mode (D-pad Down) to 30 FPS. On: it runs at 60 FPS like the rest of the game. "
               "Off: as on the Switch. Changes at once.");
    opt_toggle("Smooth color gradients", &g_settings.deband, true,
               "Fixes color banding: in night skies, fog, water and dark rooms the game's colors change in visible steps "
               "(bands or rings) instead of a smooth fade - on the Switch too. On: the game's picture is kept in more "
               "precise colors until it reaches the screen, with a fine, invisible grain there that hides the steps. "
               "Costs almost nothing. Off: the picture exactly as on the Switch.");
    {
        static const char *hq[] = {"Switch", "High"};
        opt_choice("HUD and menu quality", &g_settings.hud_quality, hq, 2, 0,
                   "The game's HUD, text and menus are drawn from pictures made for the Switch's 720 lines; "
                   "stretched over a bigger screen they turn soft and their curves wobble. High: they are enlarged "
                   "with a filter that follows their edges - round shapes stay round and edges become crisp, without "
                   "jagged steps, outlines or halos. It works on any screen larger than the Switch's and more the "
                   "bigger the screen; a Steam Deck's own screen is too close to the Switch's to change. The "
                   "pictures keep their detail (nothing is redrawn). Costs a little GPU time while a menu covers the "
                   "screen. Switch: as the game draws them. Changes at once (the HUD may blink the first time).", false);
    }
#endif
    opt_end();
}

// Helper for the Performance tab's Quick Presets strip
static void draw_preset_strip(float scale) {
    if (opt_filter_active() || feed_on()) return;
    opt_section("Quick presets");
    struct Preset { const char *name; const char *toast; };
    static const Preset presets[] = {
        {"Switch", "Switch Accurate preset applied"},
        {"Balanced", "Balanced PC preset applied"},
        {"Steam Deck", "Steam Deck preset applied"},
        {"Low-End", "Low-End PC preset applied"},
        {"High-FPS", "High-FPS preset applied"},
    };
    float avail = ImGui::GetContentRegionAvail().x;
    float gap = 6 * scale;
    float bw = (avail - gap * 4) / 5.0f;
    float bh = ImGui::GetFontSize() * 1.65f;
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6 * scale);
    ImGui::PushStyleColor(ImGuiCol_Button, kSurfaceV);
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kSurfaceHoverV);
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, kAccentDeepV);
    for (int i = 0; i < 5; i++) {
        if (i > 0) ImGui::SameLine(0, gap);
        ImGui::PushID(i + 500);
        if (ImGui::Button(tr(presets[i].name), ImVec2(bw, bh))) {
            if (i == 0) {  // Switch Accurate
                g_settings.res_mode = RES_DISPLAY; g_settings.console_mode = CONSOLE_DOCKED;
                g_settings.game_dynres = false; g_settings.frame_rate = FPS_60;
                g_settings.antialias = AA_OFF; g_settings.temporal_off = true;
                g_settings.upscaler = UPSCALE_BILINEAR; g_settings.frame_gen = FG_OFF;
                g_settings.shadow_quality = 0; g_settings.shadow_distance = 0; g_settings.shadow_soft = 0;
                g_settings.texture_detail = 0; g_settings.draw_distance = 0; g_settings.aniso = ANISO_GAME;
                g_settings.bloom_quality = 0; g_settings.ambient_occlusion = 0; g_settings.hud_quality = 0;
                g_settings.motion_blur = true; g_settings.deband = false;
            } else if (i == 1) {  // Balanced
                g_settings.res_mode = RES_DISPLAY; g_settings.console_mode = CONSOLE_DOCKED;
                g_settings.game_dynres = false; g_settings.frame_rate = FPS_60;
                g_settings.antialias = AA_SMAA; g_settings.temporal_off = true;
                g_settings.upscaler = UPSCALE_BILINEAR; g_settings.frame_gen = FG_OFF;
                g_settings.shadow_quality = 1; g_settings.shadow_soft = 1; g_settings.aniso = 16;
                g_settings.bloom_quality = 1; g_settings.ambient_occlusion = 1; g_settings.draw_distance = 1;
                g_settings.hud_quality = 1; g_settings.deband = true; g_settings.early_fences = 1;
                g_settings.fast_arrival = true;
            } else if (i == 2) {  // Steam Deck
                g_settings.res_mode = RES_DISPLAY; g_settings.aspect = ASPECT_FILL; g_settings.hud_edges = 1;
                g_settings.console_mode = CONSOLE_DOCKED; g_settings.game_dynres = false;
                g_settings.frame_rate = FPS_60; g_settings.antialias = AA_OFF;
                g_settings.temporal_off = true; g_settings.upscaler = UPSCALE_BILINEAR; g_settings.frame_gen = FG_OFF;
                g_settings.shadow_quality = 0; g_settings.ambient_occlusion = 0; g_settings.draw_distance = 0;
                g_settings.record_thread = 0; g_settings.early_fences = 1; g_settings.fast_arrival = true;
                g_settings.deband = true;
            } else if (i == 3) {  // Low-End PC
                // (Docked at 50%: sharper than Handheld's 640x720 scene and lighter - settings.c settings_low_end)
                g_settings.res_mode = RES_Q50; g_settings.game_dynres = true; g_settings.console_mode = CONSOLE_DOCKED;
                g_settings.memory = MEMORY_LOW; g_settings.frame_rate = FPS_60; g_settings.antialias = AA_OFF;
                g_settings.temporal_off = true; g_settings.upscaler = UPSCALE_BILINEAR; g_settings.frame_gen = FG_OFF;
                g_settings.shadow_quality = 0; g_settings.texture_detail = 0; g_settings.draw_distance = 0;
                g_settings.aniso = ANISO_GAME; g_settings.bloom_quality = 0; g_settings.ambient_occlusion = 0;
                g_settings.deband = false; g_settings.early_fences = 1; g_settings.fast_arrival = true;
            } else {  // High-FPS
                g_settings.res_mode = RES_DISPLAY; g_settings.console_mode = CONSOLE_DOCKED;
                g_settings.game_dynres = false; g_settings.frame_rate = FPS_AUTO;
                g_settings.antialias = AA_OFF; g_settings.shadow_quality = 1; g_settings.aniso = 16;
                g_settings.draw_distance = 1; g_settings.ambient_occlusion = 0;
                g_settings.early_fences = 1; g_settings.fast_arrival = true; g_settings.deband = true;
            }
            settings_save();
#ifndef __APPLE__
            vk_request_swapchain_remake();
#endif
            ui_toast_push(tr(presets[i].toast));
            LOG("[menu] preset applied: %s\n", presets[i].name);
        }
        ImGui::PopID();
    }
    ImGui::PopStyleColor(3);
    ImGui::PopStyleVar();
    ImGui::Dummy(ImVec2(0, 6 * scale));
}

// Performance: presets, frame rate, overlay, and shader caching
static void tab_performance(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin("##performance", scale);
    draw_preset_strip(scale);
    // The speed-ups, on by default and first in the tab (owner 2026-11-16), each saying to turn it off on trouble
    opt_section("Optimizations");
    {
        bool on = g_settings.early_fences != 0;
        opt_toggle("Early frame hand-off", &on, true,
                   "The game starts its next frame as soon as this one is handed to the graphics card, instead of "
                   "waiting for the card to finish it - the game and the drawing run side by side. Busy places: about "
                   "10-15% more FPS on a PC (132 -> 148 at 240 FPS), and 45 -> 58-60 FPS on a Steam Deck. On by "
                   "default. If you see flickering or broken objects, turn it off.");
        g_settings.early_fences = on;
    }
#ifdef _WIN32
    {   // NVIDIA Reflex (sl_glue.cpp): the CPU waits just before a frame instead of queuing ahead - less input delay
        static const char *lln[] = {"Off", "On", "On + Boost"};
        bool nv = vk_gpu_is_nvidia();
        if (!nv) opt_disable_next();
        opt_choice("Low latency (NVIDIA Reflex)", &g_settings.low_latency, lln, 3, 0,
                   nv ? "Less delay between your input and the picture: the game starts each frame as late as it can "
                        "instead of queuing frames ahead. Boost also keeps the GPU clocks up. Always on with DLSS frame "
                        "generation. Applies the next time the game starts."
                      : "NVIDIA graphics cards only: not available with this one.");
    }
#endif
#ifndef __APPLE__  // (Vulkan: runtime/hle/odyssey_120.c, nvn/interp.c)
    opt_section("Frame rate");
    {
        // (listed in order; the setting keeps its numbers: FPS_* in settings.h)
        static const int order[FPS_COUNT] = {FPS_30, FPS_40, FPS_45, FPS_60, FPS_72, FPS_80, FPS_90, FPS_100, FPS_120, FPS_144, FPS_165, FPS_180, FPS_240, FPS_AUTO};
        static char autolab[48];
        snprintf(autolab, sizeof autolab, "Match display (%d FPS)", settings_fps_hz(FPS_AUTO));
        static const char *fps[FPS_COUNT] = {"30 FPS", "40 FPS", "45 FPS", "60 FPS", "72 FPS", "80 FPS", "90 FPS", "100 FPS", "120 FPS", "144 FPS", "165 FPS",
                                             "180 FPS", "240 FPS", autolab};
        int pos = 3;  // default 60 FPS
        for (int i = 0; i < FPS_COUNT; i++) if (order[i] == g_settings.frame_rate) pos = i;
        static std::string fps_desc;
        fps_desc = std::string(tr("Experimental above 60: on game version 1.4.1 the extra frames repeat the game's 60 updates "
                                  "for now, so motion still looks like 60; on 1.0.0 Mario and the camera move in between."))
                   + "\n\n" + tr(
                   "Above 60, the game draws that many frames per second, each a real frame showing Mario, the camera and "
                   "the world where they are at that moment (no generated in-between images); gameplay itself - physics, "
                   "enemies, timers - keeps the game's own 60 steps a second, as it was made. 30 / 40 / 45 FPS caps save "
                   "battery on handhelds and keep gameplay at normal speed. Choose your display's refresh rate or a divisor "
                   "of it (a 144 Hz screen: 72 or 144), or Match display. 60 FPS matches the Switch. Changes at once.");
        int prev_fps = g_settings.frame_rate;
        if (opt_choice("Frame rate", &pos, fps, FPS_COUNT, 3, fps_desc.c_str(), false)) {
            g_settings.frame_rate = order[pos];
            if (g_settings.frame_gen == FG_FSR && prev_fps != g_settings.frame_rate) vk_request_swapchain_remake();
        }
    }
#endif
    opt_section("Performance overlay");
    opt_toggle("Show FPS", &g_settings.show_fps, false, "Shows the frame rate in the top right corner.");
    opt_toggle("Performance overlay", &g_settings.performance_overlay, false,
               "Shows the frame rate and frame times with a graph, GPU / CPU / memory use, temperatures and power where "
               "your PC reports them, the upscaler and resolution, and Mario's position. Hidden while this menu is open. "
               "Choose its parts below.");
    if (g_settings.performance_overlay) {
        static const char *const corners[OVERLAY_CORNER_COUNT] = {"Top right", "Top left", "Bottom right", "Bottom left"};
        static const char *const sizes[3] = {"Small", "Medium", "Large"};
        opt_choice("Overlay position", &g_settings.overlay_corner, corners, OVERLAY_CORNER_COUNT, OVERLAY_BOTTOM_LEFT,
                   "The corner of the picture the performance overlay sits in.");
        opt_choice("Overlay size", &g_settings.overlay_size, sizes, 3, 1, "The size of the performance overlay's text.");
        float opacity = (float)g_settings.overlay_opacity;
        if (opt_slider("Overlay background", &opacity, 0, 100, 10, 80, "%g%%",
                       "How solid the overlay's background is. 0% shows only the text."))
            g_settings.overlay_opacity = (int)(opacity + 0.5f);
        struct { const char *label; bool *on; const char *help; } parts[] = {
            {"Show GPU", &g_settings.overlay_gpu, "GPU use, temperature, power draw, video memory and clock speed. "
             "Temperature, power and clock need an NVIDIA card, or Linux with an AMD or Intel one."},
            {"Show CPU", &g_settings.overlay_cpu, "CPU use, the game's own share of it, and on Linux the CPU's temperature."},
            {"Show memory", &g_settings.overlay_ram, "The PC's memory in use, and the game's own."},
            {"Show frame time graph", &g_settings.overlay_graph, "A line of the last frames' times: flat when the game runs evenly, a spike at each hitch."},
            {"Show hardware names", &g_settings.overlay_hardware, "The names of the graphics card and the processor."},
            {"Show upscaler and resolution", &g_settings.overlay_render, "The upscaler and anti-aliasing in use, and the game's internal resolution next to its size on screen."},
            {"Show Mario's position", &g_settings.overlay_position, "Mario's position in the kingdom, in metres. Useful for bug reports."},
        };
        for (auto &part : parts) opt_toggle(part.label, part.on, true, part.help);
    }
    opt_section("Discord");
    opt_toggle("Discord activity", &g_settings.discord_presence, false,
               "Shows Super Odyssey PC Recomp, the kingdom you're in and the time played on your Discord profile, while "
               "the Discord app is open on this computer. Off: nothing is shown. Changes at once.");
#ifndef __APPLE__  // (Vulkan: nvn/vulkan/device.c vk_prepare_before_start)
    opt_section("Shaders");
    {
        bool on = vk_prepare_requested();
        if (opt_action("Compile shaders", on ? "At next start" : "", on
                       ? "The shader preparation pass will run the next time the game starts (a window shows the "
                         "progress; a few minutes). Quit and start the game again to do it now. Select again to cancel."
                       : "Compiles the game's shader archives and pipeline states recorded during play at the next "
                         "start. A progress window shows both passes. Use after a driver update or after visiting new areas."))
            vk_prepare_request(!on);
    }
    {
        bool async = !g_settings.shader_wait;
        if (opt_toggle("Asynchronous shader building", &async, true,
                       "On: when something is drawn before its shader is ready, the game keeps running and the object "
                       "appears a moment later (or the picture is held for a frame) - no stutter. Off: nothing is ever "
                       "missing, but the game pauses while the shader builds (a short hitch)."))
            g_settings.shader_wait = !async;  // (opt_toggle flipped it)
    }
    {
        static const int mv[] = {MEMORY_NORMAL, MEMORY_LOW};
        static const char *const mem[] = {"Normal", "Low"};
        mem_note_ram();
        opt_choice_resolved("Memory use", &g_settings.memory, MEMORY_AUTO, mv, mem, 2,
                            settings_low_memory() && g_settings.memory == MEMORY_AUTO ? MEMORY_LOW : MEMORY_NORMAL,
                   "Normal builds the shaders of everything an area loads ahead of time, for fewer stutters (about 9 GB of "
                   "RAM with an NVIDIA GPU; the default). Low builds each shader the first time it is drawn: a short stutter the first "
                   "time, about 6.5 GB. Until you pick one: Low on a PC with less than 12 GB of RAM. The game itself needs "
                   "about 3.5 GB, so 4 GB of RAM is not enough. Takes effect at the next start.");
    }
    opt_toggle("Low GPU memory mode", &g_settings.low_gpu_memory, false,
               "For PCs with integrated graphics and 8 GB of RAM where the game crashes with \"Out of graphics memory\" a "
               "few seconds in. On: only the parts of the game's memory the graphics need are made visible to the GPU, "
               "instead of all of it (about 3 GB). Off (the default): all of it, as before. Applies at the next start.");
    opt_section("Shaders - advanced");
    {
        static const char *wn[WARMUP_COUNT] = {"Short", "Normal", "Long"};
        opt_choice("Warm-up at start", &g_settings.warmup, wn, WARMUP_COUNT, WARMUP_AUTO,
                   "How long the game spends at start getting the pipelines it has seen ready, so effects don't stutter "
                   "the first time they appear. Each one keeps some graphics driver memory. Short (the default): up to "
                   "1 GB, the first scene's and the most recent - as smooth as more in our tests, with the least memory. "
                   "Normal: up to 15 s and 3 GB. Long: up to 30 s and 12 GB (at most half of this PC's memory). Applies "
                   "at the next start.", false);
    }
    opt_section("Experimental");
    {
        bool rt_pend = !g_setup.load() && settings_record_thread_at_start() != g_settings.record_thread;
        static const int rv[] = {1, 0};
        static const char *const rt[] = {"On", "Off"};
        char d[1100];
        if (vk_gpu_is_amd()) {  // (always off there: nvn/vulkan/exec.c dq_enabled, #260 / #282)
            static int off;
            off = 0;
            opt_disable_next();
            opt_choice_resolved("Multithreaded rendering", &off, -1, rv, rt, 2, 0,
                                tr("Off on AMD graphics cards: with it on, they lose the graphics card and the game closes."));
            goto rt_done;
        }
        if (rt_pend) opt_next_restart();
        snprintf(d, sizeof d, "%s%s", tr("A second CPU thread hands the drawing commands to the graphics driver while the first "
                                         "prepares the next ones: more FPS in busy places (148 -> 179 at 240 FPS on a fast PC). "
                                         "Uses one more CPU core. Off by default: it has caused rare crashes and, on the Steam Deck, a GPU reset. "
                                         "If you see flickering, missing objects, a frozen picture or crashes, set it to Off."),
                 rt_pend ? tr("\n\nApplies when the game starts again.") : "");
        opt_choice_resolved("Multithreaded rendering", &g_settings.record_thread, -1, rv, rt, 2, 0, d);
    rt_done:;
    }
    opt_toggle("Faster kingdom arrival", &g_settings.fast_arrival, true,
               "On: the lighting the game sets up on the first frame of a kingdom is built with less GPU work, for a "
               "shorter hitch as it appears. Turn it off if the lighting looks wrong right after arriving somewhere. "
               "settings.ini has a line for each of its four parts (arrival_mip_views, arrival_barriers, "
               "arrival_precreate, arrival_submit). Changes at once.");
    opt_toggle("Only set up shaders seen before", &g_settings.shader_known_only, false,
               "On: when an area loads, only the shaders the game has drawn before (in any session) are prepared ahead; "
               "the rest wait until they are first drawn. Frees CPU time after a kingdom loads (Steam Deck: about 5 FPS "
               "more in busy places), but a new area can stutter a little the first time things appear. Off (default): "
               "everything an area loads is prepared ahead. Applies to areas loaded from now on.");
    opt_toggle("Preload area shaders (more RAM)", &g_settings.shader_preload, false,
               "Builds the shaders of everything an area loads right away, to reduce stalls and objects popping in. "
               "Uses a lot of memory (the graphics driver keeps them), so it stops at a quarter of your RAM or 8 GB. "
               "Shaders the game has drawn before are built ahead either way. Applies to areas loaded from now on.");
#endif
    opt_end();
}

static void tab_audio(void) {
    opt_begin("##audio", ImGui::GetFontSize() / 34);
    opt_section("Sound");
    float pct = roundf(g_settings.volume * 100);
    if (opt_slider("Volume", &pct, 0, 200, 5, 100, "%g%%",
                   "The game's volume. 100% is the game's own level; above it, louder."))
        g_settings.volume = pct / 100.0f;
    {
        // (until one is picked: what the sound device has - 5.1 with 6 or more channels)
        static const int av[] = {AUDIO_OUT_STEREO, AUDIO_OUT_SURROUND};
        static const char *const names[] = {"Stereo", "5.1 surround"};
        SDL_AudioSpec dev;
        bool six = SDL_WasInit(SDL_INIT_AUDIO) && SDL_GetAudioDeviceFormat(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &dev, NULL) &&
                   dev.channels >= 6;
        opt_choice_resolved("Audio output", &g_settings.audio_output, AUDIO_OUT_AUTO, av, names, 2,
                            six ? AUDIO_OUT_SURROUND : AUDIO_OUT_STEREO,
                   "What the game mixes for. 5.1 surround: the game's own 5.1 mix (front, centre, subwoofer, rear) - "
                   "needs a 5.1 or 7.1 speaker setup in your system's sound settings. Stereo: two channels. Until you pick one: 5.1 when "
                   "your sound device is set up with 6 or more channels. Applies the next time the game starts.");
    }
    opt_toggle("Reverb", &g_settings.reverb, true,
               "The game's echo effect in caves and big rooms.");
    opt_toggle("Movie audio", &g_settings.movie_audio, true,
               "Sound in the game's videos (e.g. the control tips). Applies the next time a video starts.");
    opt_toggle("Mute in background", &g_settings.mute_unfocused, false,
               "No sound while the game's window isn't in front (another window is active). The sound comes back as "
               "soon as you switch back.");
    opt_end();
}

// The online mod's server (runtime/smooit.h, settings smoo_server): smoo.it's public list, one row that starts the
// download in the background and one refresh button. "Ask in the game" (the first choice, the empty setting) is
// today's behaviour: the mod's own keyboard asks for the address. Picking a server only sets what the keyboard is
// filled in with - the mod keeps its own copy in its save, so it is switched from the mod's menu, with this prefill.
static void online_server_rows(void) {
    const char *cur = g_settings.smoo_server;
    if (!g_settings.online) {
        opt_disable_next();
        opt_action("Server", cur[0] ? cur : "Ask in the game", "Turn Online multiplayer (SMOO-Plus) on to load the list.");
        return;
    }
    // (the menu calls this every frame; smooit_refresh_start's 5-minute limit makes the repeated calls free, and the
    // download itself runs on its own thread, so the menu never waits on the network)
    smooit_refresh_start(false);
    SmooServer srv[SMOOIT_MAX_SERVERS];
    int n = smooit_list(srv, SMOOIT_MAX_SERVERS);
    // Online ones first, then offline, then the list's unknown states; the file's order inside each (cheap and
    // stable, at most 64 entries).
    int order[SMOOIT_MAX_SERVERS], total = 0;
    for (int rank = 0; rank < 3; rank++)
        for (int i = 0; i < n; i++) {
            int r = srv[i].state == SMOO_STATE_ONLINE ? 0 : srv[i].state == SMOO_STATE_OFFLINE ? 1 : 2;
            if (r == rank) order[total++] = i;
        }
    static char labels[1 + SMOOIT_MAX_SERVERS][96];
    static const char *names[1 + SMOOIT_MAX_SERVERS];
    snprintf(labels[0], sizeof labels[0], "%s", "Ask in the game");
    names[0] = labels[0];
    int sel = 0;
    for (int k = 0; k < total; k++) {
        const SmooServer *s = &srv[order[k]];
        snprintf(labels[1 + k], sizeof labels[1 + k], "%s:%d - %s", s->host, s->port,
                 s->state == SMOO_STATE_ONLINE ? "online" : s->state == SMOO_STATE_OFFLINE ? "offline" : "unknown");
        names[1 + k] = labels[1 + k];
        char chosen[96];
        snprintf(chosen, sizeof chosen, "%s:%d", s->host, s->port);
        if (cur[0] && !strcmp(cur, chosen)) sel = 1 + k;
    }
    char status[256], extra[300] = "";
    smooit_refresh_status(status, sizeof status);
    if (smooit_refresh_busy()) snprintf(extra, sizeof extra, "\n\nRefreshing...");
    else if (status[0]) snprintf(extra, sizeof extra, "\n\n%s", status);
    char desc[1400];
    snprintf(desc, sizeof desc,
             "The list comes from smoo.it. The online mod asks for a server the first time and keeps it in its save. "
             "To switch later, pick one here and then use the mod's own menu (pause menu -> the mod's settings -> "
             "Change Server IP / Port): the keyboard comes filled in.%s%s",
             cur[0] && sel == 0 ? "\n\nThe server saved now isn't in the list." : "", extra);
    int choice = sel;
    opt_next_dropdown();
    if (opt_choice("Server", &choice, names, 1 + total, 0, desc, false)) {
        if (choice == 0) {
            g_settings.smoo_server[0] = 0;
        } else if (choice - 1 < total) {
            const SmooServer *s = &srv[order[choice - 1]];
            snprintf(g_settings.smoo_server, sizeof g_settings.smoo_server, "%s:%d", s->host, s->port);
        }
        settings_save();
    }
    {   // One's own server, not in smoo.it's list (#266): "host:port" (the mod's port 1027 when none is given). Only
        // something shaped like an address is kept: a stray word ended up as the mod's server name and crashed it (#270).
        static char typed[96];
        if (!opt_text_editing("Custom server")) snprintf(typed, sizeof typed, "%s", sel == 0 ? cur : "");
        if (opt_text("Custom server", typed, sizeof typed, "host:port",
                     "Your own server, or one that isn't in the list: its address and port, e.g. 192.168.1.20:1027 "
                     "(1027 when no port is given). Then, as with a picked server, the mod's keyboard comes filled in "
                     "with it. Empty: ask in the game.")) {
            char host[96];
            int port = 1027;
            const char *colon = strrchr(typed, ':');
            size_t hl = colon ? (size_t)(colon - typed) : strlen(typed);
            snprintf(host, sizeof host, "%.*s", (int)(hl < sizeof host ? hl : sizeof host - 1), typed);
            if (colon) port = atoi(colon + 1);
            bool ok = host[0] && strlen(host) < SMOOIT_HOST_MAX && port > 0 && port < 65536 && !strchr(host, ' ') &&
                      (strchr(host, '.') || !strcmp(host, "localhost"));
            if (!typed[0]) g_settings.smoo_server[0] = 0, settings_save();
            else if (ok) {
                snprintf(g_settings.smoo_server, sizeof g_settings.smoo_server, "%s:%d", host, port);
                settings_save();
            }  // (not an address: the saved one stays, and the row shows it again)
        }
    }
    if (smooit_refresh_busy()) {
        opt_disable_next();
        opt_action("Refresh list", "Refreshing...",
                   "Downloads the current list from smoo.it in the background, so the game doesn't pause. If it can't "
                   "be reached, the last saved list stays in use.");
    } else if (opt_action("Refresh list", "", "Downloads the current list from smoo.it in the background, so the game "
                            "doesn't pause. If it can't be reached, the last saved list stays in use.")) {
        smooit_refresh_start(true);
    }
}

// Online multiplayer (SMOO-Plus) (settings.c settings_online, settings_player_name; runtime/smoo_install.c: the app's
// own download of the release; hle/nifm.c, services/acc.c, and the code mods, runtime/mods.c): one switch for the network
// - as a Switch with a connection has it (off: the vanilla Switch's, no connection) - and for SMOO-Plus's code, the
// account nickname the other players see, and the server the mod connects to. All are read once a start, so a change is
// the next start's, and the section and rows say so while one is pending (as the mods' switches).
// The release can't ship with the app (its romfs/ holds the game's own layout files), so switching it on downloads it:
// the app's own copy in <data root>/online/ (runtime/mods.c mods_download_info), checked against the release's pinned
// SHA-256 before anything is used. A copy the player put in mods/ still works, and wins over this one.
static void online_section(void) {
    // Only compare against start-of-run latches while in-game (!g_setup): on the Start Screen
    // settings_reset_latched() runs when clicking Play so changes take effect immediately.
    const char *env = getenv("ODYSSEY_ONLINE");
    const char *name_env = getenv("ODYSSEY_PLAYER_NAME");
    bool online_pending = !g_setup.load() && !(env && *env) && g_settings.online != settings_online();
    bool name_pending = !g_setup.load() && !(name_env && *name_env) &&
                        strncmp(g_settings.player_name[0] ? g_settings.player_name : "Link", settings_player_name(), 32) != 0;
    char desc[1400];
    snprintf(desc, sizeof desc, "%s%s%s",
             tr("One switch for the network and for SMOO-Plus: on, the game can reach the internet, as a Switch with a "
                "connection, and SMOO-Plus runs - the copy this app downloads for you, or a release you put in mods/. Its "
                "game code is built at the next start (a few minutes, once), so players can meet on a server. Off (the "
                "default): as a Switch with no connection, and no SMOO-Plus at all. Applies the next time the game starts."),
             env && *env ? tr("\n\nODYSSEY_ONLINE is set in this session's environment: this run goes by it, whatever this "
                              "says.") : "",
             online_pending ? tr("\n\nRestart the game to apply.") : "");
    opt_section(online_pending || name_pending ? "Online - restart the game to apply" : "Online");
    if (online_pending) opt_next_restart();
    if (opt_toggle("Online multiplayer (SMOO-Plus)", &g_settings.online, false, desc)) {
        // (switched on: download it, unless the player already has a copy in mods/ that runs; nothing to do when it is
        // installed already. Switched off: a download this switch started stops here.)
        if (!g_settings.online) smoo_install_cancel();
        else if (!mods_own_code_mod()) smoo_install_retry(rt_data_root());
    }
    // (the app starts it by itself while the switch is on: the one download a run, then a failure waits for Retry)
    if (g_settings.online && !mods_own_code_mod()) smoo_install_auto(rt_data_root());
    SmooInstallStatus st;
    smoo_install_status(&st);
    bool busy = st.state >= SMOO_INSTALL_DOWNLOAD && st.state <= SMOO_INSTALL_PUBLISH;
    bool installed = smoo_install_installed(rt_data_root());
    const ModInfo *own = mods_own_code_mod();  // (a known copy in mods/, on: it wins over the downloaded one)
    // (what the code mods' rule makes of the downloaded copy: its subsdk4 is hashed, so only when it appeared or went)
    static bool dl_read, dl_was;
    static int dl_state;
    if (!dl_read || dl_was != installed) {
        ModInfo dl;
        dl_read = true, dl_was = installed;
        dl_state = installed && mods_download_info(&dl) ? dl.code_state : MOD_CODE_NONE;
    }
    char value[96], sdesc[1200];
    if (busy) {
        if (st.state == SMOO_INSTALL_DOWNLOAD)
            snprintf(value, sizeof value, tr("Downloading %.0f%%"), st.progress * 100);
        else if (st.state == SMOO_INSTALL_EXTRACT || st.state == SMOO_INSTALL_PUBLISH)
            snprintf(value, sizeof value, "%s", tr("Unpacking..."));
        else snprintf(value, sizeof value, "%s", tr("Checking..."));
    } else if (installed) {
        snprintf(value, sizeof value, "%s", tr("Installed"));
    } else if (st.state == SMOO_INSTALL_FAILED) {
        snprintf(value, sizeof value, "%s", tr("Didn't work"));
    } else {
        snprintf(value, sizeof value, "%s", tr("Not downloaded"));
    }
    const char *credit = tr("SMOO-Plus is by its authors, under the MIT licence. This copy comes from their GitHub "
                            "release (github.com/mitch030504/SMOO-Plus/releases); the zip and the code in it are checked "
                            "against the release's SHA-256 before anything is used.");
    if (busy) {
        snprintf(sdesc, sizeof sdesc, tr("Downloading SMOO-Plus (about 2.5 MB) from its authors' GitHub release, in the "
                                         "background, so the game doesn't pause. Nothing is installed until the whole "
                                         "download is checked.\n\n%s"), credit);
    } else if (st.state == SMOO_INSTALL_FAILED) {
        snprintf(sdesc, sizeof sdesc, "%s\n\n%s", st.error[0] ? st.error : "", credit);
    } else if (installed) {
        char which[600];
        if (!g_settings.online)
            snprintf(which, sizeof which, "%s", tr("Online multiplayer (SMOO-Plus) is off, so the game doesn't use it."));
        else if (own)
            snprintf(which, sizeof which, tr("Your copy in mods/ runs instead (%s)."), own->code_name);
        else if (dl_state == MOD_CODE_NEEDS_GAME)
            snprintf(which, sizeof which, "%s", tr("It needs game 1.0.0, and these game files are another version, so it "
                                                   "can't run."));
        else if (codemod_state()->downloaded)
            snprintf(which, sizeof which, "%s", tr("The downloaded copy runs with the game's own code at this start."));
        else if (dl_state == MOD_CODE_ACTIVE || dl_state == MOD_CODE_NEEDS_ONLINE)
            // (NEEDS_ONLINE: this run's switch was read before the setting was turned on - the next start runs it)
            snprintf(which, sizeof which, "%s", tr("The game uses the downloaded copy the next time it starts."));
        else
            snprintf(which, sizeof which, "%s", tr("The game can't run this copy; the log says why."));
        // (its name and version: the release runtime/codemod.h pins, the only one the app installs)
        snprintf(sdesc, sizeof sdesc, "%s %s\n\n%s", CODEMOD_SMOO_NAME ".", which, credit);
    } else {
        snprintf(sdesc, sizeof sdesc, tr("Not downloaded yet. With Online multiplayer (SMOO-Plus) on, the game downloads it "
                                         "(about 2.5 MB); you can also put a release in mods/ yourself.\n\n%s"), credit);
    }
    opt_disable_next();
    opt_action("SMOO-Plus", value, sdesc);
    if (!busy && st.state == SMOO_INSTALL_FAILED) {
        if (opt_action("Retry the download", "", tr("Downloads SMOO-Plus again from its authors' GitHub release, in the "
                                                     "background. Nothing is installed until the whole download is "
                                                     "checked.")))
            smoo_install_retry(rt_data_root());
    } else if (installed) {
        if (opt_action("Remove the downloaded SMOO-Plus", "",
                       tr("Removes the copy this app downloaded (not one in mods/). Turn Online multiplayer (SMOO-Plus) off "
                          "and on again to download it again.")))
            smoo_install_remove(rt_data_root());
    }
    char name_desc[900];
    snprintf(name_desc, sizeof name_desc, "%s%s%s",
             tr("Your name for other players on an online mod's server, as your Switch account's nickname. Up to 32 "
                "characters; empty: Link. Applies the next time the game starts."),
             g_settings.online ? "" : tr("\n\nNeeds Online multiplayer (SMOO-Plus) on."),
             name_pending ? tr("\n\nRestart the game to apply.") : "");
    if (!g_settings.online) opt_disable_next();
    if (name_pending) opt_next_restart();
    opt_text("Player name", g_settings.player_name, sizeof g_settings.player_name, "Link", name_desc);
    online_server_rows();
}

// Mods (runtime/mods.h): the folders in mods/ with game files, each on or off (applies the next time the game starts);
// a known code mod (runtime/codemod.h) runs as the game's fourth module - one at a time, 1.0.0 only, with Online
// multiplayer (SMOO-Plus) on. Online play itself is the Online section (online_section above): the app's downloaded copy isn't
// one of these.
static void tab_mods(float scale) {
    const char *how = "Put each mod in its own folder in here, with its romfs folder inside - as mods for the Switch "
                      "emulators come: mods/<Mod name>/romfs/...\n\nMods made for version 1.0.0 of the game work best. "
                      "If two mods change the same file, the one higher in the list wins.\n\nCode mods: IPS and pchtxt "
                      "patches in a mod's exefs folder work (mods/<Mod name>/exefs/...) - switching one on or off "
                      "rebuilds the patched parts of the game code at the next start. Of the mods that add their own "
                      "program (subsdk), the known SMOO-Plus builds for game 1.0.0 run with Online multiplayer "
                      "(SMOO-Plus) on: on Linux every known release; on Windows and macOS only the recomp fork's "
                      "SR-1.0.0 build. Online play is in the Online section below, which downloads that build for you - a "
                      "SMOO-Plus release put in this folder still works, and wins over the downloaded one. Other subsdk "
                      "mods can't be used, and while one of these runs, IPS / pchtxt patches are left out.";
    opt_begin("##mods", scale);
    int n = mods_count();
    opt_section(mods_changed() ? "Mods - restart the game to apply" : "Mods");
    if (!n) {
        opt_disable_next();
        opt_action("No mods found", "", how);
    }
    for (int i = 0; i < n; i++) {
        const ModInfo *m = mods_get(i);
        char d[1600];
        int k = snprintf(d, sizeof d, "mods/%s\n\n", m->id);
        bool code = m->code_state != MOD_CODE_NONE;
        if (code) {
            if (m->code_state == MOD_CODE_ACTIVE) {
                k += snprintf(d + k, sizeof d - k, "A code mod: %s, for game 1.0.0.\n\n", m->code_name);
                if (m->code_blocked)
                    k += snprintf(d + k, sizeof d - k, "Another code mod is on, and only one can run: while both are on, "
                                  "neither does. Switch one off.\n\n");
                else
                    k += snprintf(d + k, sizeof d - k, "%s%s\n\n", m->on ? "Its code runs with the game's." : "Its code is off.",
                                  // (a code mod that reaches a server: the Online setting lets it, off as the vanilla Switch)
                                  m->on && !g_settings.online ? " It needs Online multiplayer (SMOO-Plus) on (Settings > Online) to reach a server." : "");
            } else if (m->code_state == MOD_CODE_NEEDS_GAME) {
                k += snprintf(d + k, sizeof d - k, "A code mod: %s. It needs game 1.0.0, and these game files are "
                              "another version, so it can't run.\n\n", m->code_name);
            } else if (m->code_state == MOD_CODE_NEEDS_OS) {
                k += snprintf(d + k, sizeof d - k, tr_fmt("A code mod: %s. This build of it can't run on %s (its memory "
                              "mapping needs Linux); the recomp fork's build of the same release can.\n\n"), m->code_name,
                              mods_code_os() == CODEMOD_OS_WINDOWS ? "Windows" : "macOS");
            } else if (m->code_state == MOD_CODE_NEEDS_ONLINE) {
                k += snprintf(d + k, sizeof d - k, "A code mod: %s. It needs Online multiplayer (SMOO-Plus) on - Settings > "
                              "Online - so its code doesn't run; the game code is the original's, and this mod's own files "
                              "still apply.\n\n", m->code_name);
            } else if (m->code_state == MOD_CODE_OTHER) {
                k += snprintf(d + k, sizeof d - k, "A code mod, but not one this version can run (only subsdk4, as the "
                              "online mod's).\n\n");
            } else {
                k += snprintf(d + k, sizeof d - k, "A code mod this version doesn't know: its code can't be used, and "
                              "the game code is recompiled from the original game on your PC.\n\n");
            }
        }
        int pfiles = 0, pmine = 0, papplied = m->code ? code_patches_applied(m->id) : 0;
        if (m->code && !code) code_patches_count(m->id, &pfiles, &pmine);
        bool usable = m->romfs || pfiles > 0 || m->code_state == MOD_CODE_ACTIVE;
        if (!m->romfs) {
            if (!code && pfiles) {
                k += snprintf(d + k, sizeof d - k, "A code mod: %d patch file%s", pfiles, pfiles == 1 ? "" : "s");
                if (pmine >= 0) k += snprintf(d + k, sizeof d - k, ", %d for this version of the game", pmine);
                k += snprintf(d + k, sizeof d - k, "%s.", m->on && papplied ? " - in use" : "");
                snprintf(d + k, sizeof d - k, "\n\nSwitching it on or off rebuilds the patched parts of the game code "
                                              "at the next start (usually under a minute).");
            } else if (!code)
                snprintf(d + k, sizeof d - k, "A code patch (exefs) with no IPS or pchtxt patches: it can't be used "
                                              "here - the game code is recompiled from the original game on your PC.");
        } else {
            if (code) k += snprintf(d + k, sizeof d - k, "Its files:\n\n");
            k += snprintf(d + k, sizeof d - k, "%d file%s", m->files, m->files == 1 ? "" : "s");
            if (m->applied)
                k += snprintf(d + k, sizeof d - k, ": %d replace%s the game's, %d %s new.", m->replaced,
                              m->replaced == 1 ? "s" : "", m->added, m->added == 1 ? "is" : "are");
            else
                k += snprintf(d + k, sizeof d - k, ".");
            if (m->applied && m->shadowed)
                k += snprintf(d + k, sizeof d - k, " %d %s also in a mod higher in this list, which wins.", m->shadowed,
                              m->shadowed == 1 ? "is" : "are");
            if (m->applied && m->skipped)
                k += snprintf(d + k, sizeof d - k, " %d %s in %s the game doesn't have, left out.", m->skipped,
                              m->skipped == 1 ? "is" : "are", m->skipped == 1 ? "a folder" : "folders");
        }
        if (m->romfs && m->code && !code && pfiles)
            k += snprintf(d + k, sizeof d - k, "\n\n%d code patch file%s%s%s.", pfiles, pfiles == 1 ? "" : "s",
                          pmine >= 0 ? (pmine ? ", for this version of the game" : ", none for this version of the game") : "",
                          m->on && papplied ? " - in use" : "");
        if (m->romfs || usable)
            k += snprintf(d + k, sizeof d - k, "\n\nSwitching it on or off applies the next time the game starts%s.",
                          m->code && pfiles ? " (its code patches: the patched parts of the game code are rebuilt, usually under a minute)" : "");
        if (m->on && pfiles && pmine != 0 && code_patches_held_back() && codemod_state()->mod) {
            k += snprintf(d + k, sizeof d - k, "\n\n");
            snprintf(d + k, sizeof d - k, tr("Its patches are left out while %s runs (Online multiplayer)."),
                     codemod_state()->mod->name);
        }
        bool on = usable && m->on;
        if (!feed_on()) ImGui::PushID(i);  // (two mods may have the same name)
        if (!usable) opt_disable_next();
        if (opt_toggle(m->name, &on, true, d)) mods_set_on(i, on);
        if (!feed_on()) ImGui::PopID();
    }
#ifndef __APPLE__  // (macOS: its renderer keeps the game's memory to the Switch's size - platform/macos.c)
    // #279: HD texture packs' code patches give the game's heap ~6 GB (runtime/rt.h HEAP_MAX, kernel.c)
    opt_section("Texture packs");
    opt_toggle("Extended memory", &g_settings.extended_memory, false,
               "For HD texture packs. On: the game gets up to 8 GB of memory instead of the Switch's 3.25 GB (6 GB on a PC "
               "with less than 12 GB of RAM), and its models and textures get most of it - with or without the pack's own "
               "memory patch. Without it, a big pack stops the game with a memory error. Off (the default): as on the "
               "Switch. Applies at the next start.");
#endif
    online_section();
#ifndef __PROSPERO__  // (no file manager on the console to open the folder in)
    opt_section("Folder");
    char url[1600];
    if (opt_action("Open mods folder", "", how) && mods_dir_url(url, sizeof url)) SDL_OpenURL(url);
#endif
    opt_end();
}

static void ptbr_request(void);
static bool g_ptbr_saved;

// The Action Guide alone, from a game file (#157; runtime/ui/setup.mm setup_manual_add): a file dialog for the game
// file, then one for the keys when none are near it. SDL's dialogs are started on the main thread (macOS wants that);
// they answer on any thread.
static std::string g_man_pick;
static void SDLCALL man_picked_keys(void *, const char *const *files, int) {
    if (files && files[0]) setup_manual_add(g_man_pick.c_str(), files[0]);
}
static void SDLCALL man_ask_keys(void *) {
    static const SDL_DialogFileFilter f[] = {{"prod.keys", "keys"}};
    SDL_ShowOpenFileDialog(man_picked_keys, NULL, SDL_GetKeyboardFocus(), f, 1, NULL, false);
}
static void SDLCALL man_picked_game(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    g_man_pick = files[0];
    if (*setup_manual_find_keys(files[0])) setup_manual_add(files[0], NULL);
    else SDL_RunOnMainThread(man_ask_keys, NULL, false);
}
static void SDLCALL man_ask_game(void *) {
#ifdef __APPLE__
    static const SDL_DialogFileFilter f[] = {{"Switch game file (NSP, XCI)", "nsp;xci"}};
#else
    static const SDL_DialogFileFilter f[] = {{"Switch game file (NSP, XCI, NSZ, XCZ)", "nsp;xci;nsz;xcz"}};
#endif
    SDL_ShowOpenFileDialog(man_picked_game, NULL, SDL_GetKeyboardFocus(), f, 1, NULL, false);
}
static void action_guide_section(void) {
    char why[400];
    int st = setup_manual_status(why, sizeof why);
    bool have = setup_manual_installed();
    opt_section("Action Guide");
    const char *value = st == 1 ? "Adding..." : st == 2 ? "Added" : st == -1 ? "Failed" : have ? "Installed" : "Not installed";
    char desc[700];
    snprintf(desc, sizeof desc, "%s%s%s",
             st == -1 ? why : "", st == -1 ? "\n\n" : "",
             tr("The game's Action Guide (pause menu) opens in your web browser. It comes out of your game file: if it's "
                "missing, choose the base game's file here and only the guide is added - no setup, nothing else changes. "
                "Some copies of the game leave the guide out."));
    if (opt_action(have ? "Add the Action Guide again" : "Add the Action Guide", value, desc) && st != 1)
        SDL_RunOnMainThread(man_ask_game, NULL, false);
}

// System tab: consolidates Language, Interface, Updates, Diagnostics, Restore defaults, and Quit (7-tab layout).
static void tab_system(float scale) {
    static char report[1200];
    static char previous[1200];
    static bool checked_previous;
    static const char *result = "Create file";
    static char previous_reason[256];
    auto copy_result = []() { int s = diagnostics_copy_status(); return s > 0 ? "Text copied" : s == 0 ? "Copy pending" : "Saved"; };
    if (!strcmp(result, "Copy pending")) result = copy_result();

    opt_begin("##system", scale);
    if (!g_setup.load()) {
        opt_section("Session");
        if (opt_action("Quit to Desktop", "", "Closes " RT_APP_NAME " after confirmation.")) {
            if (feed_on()) menu_request_quit();
            else g_quit_prompt = true;
        }
    }

    opt_section("Language");
    {   // Game text language
        static int vals[N_LANGUAGES];
        const char *names[N_LANGUAGES];
        for (int i = 1; i < N_LANGUAGES; i++) vals[i - 1] = i, names[i - 1] = g_language_names[i];
        int previous_lang = g_settings.language;
        opt_next_dropdown();
        if (opt_choice_resolved("Language", &g_settings.language, LANG_AUTO, vals, names, N_LANGUAGES - 1,
                                language_resolved(),
                                "The game's text language. Until you pick one it follows your system's language. "
                                "Applies the next time the game starts.")) {
            if (g_settings.language == LANG_PT_BR && localization_ptbr_status() != PTBR_READY && !g_ptbr_saved) {
                g_settings.language = previous_lang;
                ptbr_request();
            } else settings_save();
        }
    }
    if (g_settings.language == LANG_PT_BR && localization_ptbr_status() != PTBR_READY && !g_ptbr_saved) {
        if (opt_button("Instalar tradu\xc3\xa7\xc3\xa3o brasileira...", localization_ptbr_message())) ptbr_request();
    } else if (g_settings.language == LANG_PT_BR && g_ptbr_saved) {
        opt_disable_next();
        opt_action("Brazilian translation", "Installed", "Translation installed. Restart to load Portuguese text.");
    }
    {   // Menu's own UI language
        static int vals[MENU_LANG_COUNT];
        const char *names[MENU_LANG_COUNT];
        for (int i = 1; i < MENU_LANG_COUNT; i++) vals[i - 1] = i, names[i - 1] = g_language_names[i];
        int now = 1;
        {
            const char *c = i18n_lang();
            for (int i = MENU_LANG_COUNT - 1; i >= 1; i--) if (!strncmp(c, g_language_codes[i], strlen(c))) now = i;
        }
        opt_next_dropdown();
        if (opt_choice_resolved("Menu language", &g_settings.menu_language, MENU_LANG_AUTO, vals, names, MENU_LANG_COUNT - 1,
                                now, "This menu's own language and the configuration screen's. Translations are available for "
                                     "Korean, Brazilian Portuguese, Chinese (Simplified) and Spanish; others "
                                     "show in English. Applies the next time the game starts."))
            settings_save();
    }

    action_guide_section();

    opt_section("Interface");
    if (opt_toggle("Dark mode", &g_settings.menu_dark, false,
                   "Shows this menu and the start page in dark colours. The PC Settings page in the game's own Options "
                   "stays light, like the game's pages. Changes at once."))
        settings_save();
    if (opt_toggle("Reduce menu animations", &g_settings.reduce_motion, false,
                   "Disables smooth easing, gliding tab pills, animated sliders, and pulsing focus effects in the UI. "
                   "Changes at once."))
        settings_save();

    opt_section("Updates");
    {
        UpdStatus s;
        updater_status(&s);
        char value[96];
        snprintf(value, sizeof value, "%s", s.current);
        opt_disable_next();
        opt_action("This version", value, "The version of " RT_APP_NAME " you're running.");
        const char *what = "";
        char desc[640];
        snprintf(desc, sizeof desc, "Looks for a newer release on the project's GitHub page.");
        switch (s.state) {
        case UPD_UNCONFIGURED: what = "Not set up"; snprintf(desc, sizeof desc, "This build has no update source."); break;
        case UPD_IDLE: what = "Check now"; break;
        case UPD_CHECKING: what = "Checking..."; break;
        case UPD_LATEST: what = "Up to date"; break;
        case UPD_AVAILABLE: snprintf(value, sizeof value, tr_fmt("%s available"), s.latest); what = value; break;
        case UPD_DOWNLOADING: snprintf(value, sizeof value, tr_fmt("Downloading %.0f%%"), s.progress * 100); what = value; break;
        case UPD_READY: snprintf(value, sizeof value, tr_fmt("%s installed"), s.latest); what = value; break;
        case UPD_FAILED: what = "Didn't work"; snprintf(desc, sizeof desc, "%s", s.error); break;
        }
        if (s.state == UPD_UNCONFIGURED || s.state == UPD_CHECKING || s.state == UPD_DOWNLOADING) opt_disable_next();
        if (opt_action("Check for updates", what, desc) && (s.state == UPD_IDLE || s.state == UPD_LATEST || s.state == UPD_FAILED))
            updater_check();
        if (s.can_install && (s.state == UPD_AVAILABLE || s.state == UPD_FAILED)) {
            snprintf(desc, sizeof desc, tr_fmt("Downloads %s from GitHub and puts it over this install's program files. Your game "
                                           "files, saves, settings and mods stay. After the restart the game code is rebuilt "
                                           "for the new version if it needs to be (a few minutes, once)."), s.latest);
            if (opt_action("Download and install", "", desc)) updater_install();
        }
        if (s.state == UPD_READY && opt_action("Restart now", "", "Starts the new version. Progress since your last save is lost."))
            updater_restart();
        if (s.page[0] && opt_action("What's new", "", "Opens the release's page on GitHub in your browser.")) SDL_OpenURL(s.page);
        if (s.state != UPD_UNCONFIGURED) {
            char repo[600];
            snprintf(repo, sizeof repo, "https://github.com/%s", updater_repo());
            if (opt_action("Project page", "", "Opens the project's GitHub page in your browser.")) SDL_OpenURL(repo);
            if (opt_toggle("Check at start", &g_settings.check_updates, true,
                           "Looks for a new release each time the game starts (in the background; only GitHub is contacted, "
                           "and nothing about you or your game is sent)."))
                settings_save();
        }
        steam_shortcut_draw(scale);
    }

    opt_section("Settings");
    static bool test_once;
    if (!test_once && getenv("ODYSSEY_TEST_RESTORE_AUTO")) test_once = true, g_restore_prompt = true;
    if (opt_action("Restore defaults", g_restore_note[0] ? "Done" : "",
                   g_restore_note[0] ? g_restore_note :
                   "Every setting goes back to the default: the game looks and runs as on the Switch, fullscreen at your "
                   "display's resolution. Kept: your controls, languages, graphics card and volume. Asks first.")) {
        g_restore_prompt = true;
        if (feed_on()) menu_request_open_cat(CAT_SYSTEM);  // (its question: over the game, on this page of the menu's)
    }
#if !defined(__APPLE__) && !defined(__PROSPERO__)  // (a title can't start itself again on the console)
    if (g_restore_note[0] && g_restore_ok &&
        opt_action("Restart now", "", "Starts the game again so every restored setting applies (some only take effect at a "
                                      "start). Progress since your last save is lost."))
        updater_restart();
#endif
    opt_section("Diagnostics");
    if (opt_action("Copy crash report", result,
                   "Creates one text file with the saved settings, log, hardware/driver and fault details, and copies its text: paste it into the bug report. Includes local paths; nothing is uploaded.")) {
        settings_save();
        if (diagnostics_write_report(report, sizeof report)) {
            result = diagnostics_copy_report(report) ? copy_result() : "Saved";
            ui_toast_push(tr("Crash report saved"));
        } else result = "Could not save";
    }
    if (report[0] && opt_action("Show report file", "", report)) diagnostics_show_report(report);
    if (opt_action("Record menu input", g_rec.load() ? "Recording" : "Off",
                   "For a problem with the menu (a press acting twice, the cursor jumping): records every press of the "
                   "controller, mouse, touch screen and keyboard, and what the menu did with it, to a text file. Choose "
                   "it, do what shows the problem, then choose it again to stop, and attach the file to the bug report. "
                   "It keeps recording with the menu closed, until you stop it or quit. Nothing is uploaded.")) {
        if (g_rec.load()) rec_stop();
        else rec_start();
    }
    if (g_rec_path[0] && opt_action("Show recording file", "", g_rec_path)) diagnostics_show_report(g_rec_path);
    if (!checked_previous) {
        diagnostics_last_crash_info(previous, sizeof previous, previous_reason, sizeof previous_reason, NULL);
        checked_previous = true;
    }
    if (previous[0]) {
        char note[400];
        snprintf(note, sizeof note, "The last crash: %s. Copies that crash report's text, including after restarting the game.",
                 previous_reason);
        if (opt_action("Copy last crash report", "", note)) {
            if (diagnostics_last_crash(report, sizeof report)) result = diagnostics_copy_report(report) ? copy_result() : "Saved";
            else { previous[0] = 0; result = "No saved crash"; }
        }
        if (previous[0] && opt_action("Show last crash report file", "", previous)) diagnostics_show_report(previous);
    }
    opt_end();
}

// Restore defaults in game (Quit tab): the start page's confirmation (setup.mm restore_dialog), its words and its
// settings.c settings_restore_switch - the old file kept as a backup beside settings.ini
static void restore_dialog_ingame(float scale) {
    if (!g_restore_prompt) return;
    char id[128];
    snprintf(id, sizeof id, "%s###restore-defaults", tr("Restore defaults?"));
    if (!ImGui::IsPopupOpen(id)) ImGui::OpenPopup(id);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ImGui::GetIO().DisplaySize.x * 0.9f, 900 * scale), 0), ImGuiCond_Always);
    if (!ImGui::BeginPopupModal(id, NULL, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::TextWrapped("%s", tr("Every setting goes back to the default: the game looks and runs as on the Switch, fullscreen at "
                                "your display's resolution."));
    ImGui::Spacing();
    ImGui::TextWrapped("%s", tr("Kept: your controls, languages, graphics card and volume. Your current settings are saved "
                                "as a backup file next to settings.ini."));
    ImGui::Spacing();
    if (ImGui::Button(tr("Cancel"), ImVec2(136 * scale, 0)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
        ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        g_restore_prompt = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::SetItemDefaultFocus();  // (Cancel first: a stray press doesn't reset everything)
    ImGui::SameLine();
    if (ImGui::Button(tr("Restore defaults")) || getenv("ODYSSEY_TEST_RESTORE_AUTO")) {
        char backup[600];
        g_restore_ok = settings_restore_switch(backup, sizeof backup);
        const char *base = backup + strlen(backup);
        while (base > backup && base[-1] != '/' && base[-1] != 92) base--;  // (92: a backslash)
        if (!g_restore_ok) snprintf(g_restore_note, sizeof g_restore_note, "%s", tr("The backup couldn't be written: nothing was changed."));
        else if (*base) snprintf(g_restore_note, sizeof g_restore_note, tr_fmt("Defaults restored. Your old settings: %s"), base);
        else snprintf(g_restore_note, sizeof g_restore_note, "%s", tr("Defaults restored."));
        if (g_restore_ok) {
            menu_request_window_apply();
#ifndef __APPLE__
            vk_request_swapchain_remake();
#endif
            ui_toast_push(tr("Defaults restored"));
        }
        LOG("[menu] restore defaults: %s\n", g_restore_note);
        g_restore_prompt = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

static void quit_dialog(float scale) {
    restore_dialog_ingame(scale);
    if (!g_quit_prompt.load()) return;
    // (#153: the title and text through tr(); the popup's id stays fixed - "##quit" - so it opens in any language)
    char id[128];
    snprintf(id, sizeof id, "%s##quit", tr("Quit game?"));
    if (!ImGui::IsPopupOpen(id)) ImGui::OpenPopup(id);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal(id, NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted(tr("Progress since your last save will be lost."));
        ImGui::Spacing();
        auto wide = [&](const char *t, float w) {  // (a longer word in this font or language widens its button)
            return fmaxf(w * scale, ImGui::CalcTextSize(t).x + 2 * ImGui::GetStyle().FramePadding.x);
        };
        if (ImGui::Button(tr("Cancel"), ImVec2(wide(tr("Cancel"), 136), 0)) ||
            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            g_quit_prompt = false;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        if (ImGui::Button(tr("Quit to Desktop"), ImVec2(wide(tr("Quit to Desktop"), 242), 0)) && g_quit_prompt.load()) {
            settings_save();
            SDL_Event q = {};
            q.type = SDL_EVENT_QUIT;
            if (SDL_PushEvent(&q)) {
                g_quit_prompt = false;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
}

enum { PTBR_DIALOG_NONE, PTBR_DIALOG_CONFIRM, PTBR_DIALOG_RUN, PTBR_DIALOG_READY, PTBR_DIALOG_ERROR };
static int g_ptbr_dialog;
static int g_ptbr_focus;
static bool g_ptbr_asked, g_ptbr_cancel;
static char g_ptbr_error[256];

static bool ptbr_save_preference(bool installed) {
    g_settings.language = LANG_PT_BR;
    if (installed) settings_set_mod_off("JumpManClub Brasil/romfs", false);
    settings_save();
    FILE *f = fopen(settings_current_file(), "rb");
    bool found = false, disabled = false;
    char line[700], key[64], value[600];
    while (f && fgets(line, sizeof line, f)) {
        if (sscanf(line, " %63[^= ] = %599[^\r\n]", key, value) != 2) continue;
        if (!strcmp(key, "language") && !strcmp(value, "pt-BR")) found = true;
        if (!strcmp(key, "mod_off") && !strcmp(value, "JumpManClub Brasil/romfs")) disabled = true;
    }
    if (f) { found = found && !ferror(f); fclose(f); }
    return found && (!installed || !disabled);
}

static void ptbr_request(void) {
    if (feed_on()) menu_request_open_cat(CAT_SYSTEM);  // (its question: over the game, on the menu's System page)
    g_ptbr_focus = PTBR_DIALOG_NONE;
    g_ptbr_asked = true;
    g_ptbr_saved = g_ptbr_cancel = false;
    int available = localization_ptbr_status();
    if (available == PTBR_DISABLED) {
        for (int i = 0; i < mods_count(); i++) {
            const ModInfo *m = mods_get(i);
            if (m->ptbr_matches == PTBR_ALL && !m->code) {
                bool was_on = m->on;
                mods_set_on(i, true);
                if (localization_ptbr_status() == PTBR_READY) {
                    bool saved = ptbr_save_preference(false);
                    g_ptbr_dialog = saved ? PTBR_DIALOG_READY : PTBR_DIALOG_ERROR;
                    snprintf(g_ptbr_error, sizeof g_ptbr_error, "Couldn't save the language preference. Check the settings file permissions.");
                    return;
                }
                mods_set_on(i, was_on);
            }
        }
    }
    if (available == PTBR_CONFLICT || available == PTBR_CODE || available == PTBR_DISABLED) {
        snprintf(g_ptbr_error, sizeof g_ptbr_error, "%s", localization_ptbr_message());
        g_ptbr_dialog = PTBR_DIALOG_ERROR;
    } else {
        for (int i = 0; i < mods_count(); i++) {
            const ModInfo *m = mods_get(i);
            if (m->on && m->ptbr_paths) {
                snprintf(g_ptbr_error, sizeof g_ptbr_error, "An enabled mod already replaces US English text or fonts. Check Mods before installing; other mods were left enabled.");
                g_ptbr_dialog = PTBR_DIALOG_ERROR;
                return;
            }
        }
        g_ptbr_dialog = PTBR_DIALOG_CONFIRM;
    }
}

static void ptbr_focus_first(void) {
    if (g_ptbr_focus == g_ptbr_dialog) return;
    ImGui::SetKeyboardFocusHere();
    ImGui::SetNavCursorVisible(true);
    g_ptbr_focus = g_ptbr_dialog;
}

static void ptbr_dialog(float scale) {
    if (!g_ptbr_dialog) return;
    const char *title = "Instalar tradu\xc3\xa7\xc3\xa3o brasileira?###ptbr-install";
    if (!ImGui::IsPopupOpen(title)) ImGui::OpenPopup(title);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ImGui::GetIO().DisplaySize.x * 0.9f, 1000 * scale), 0), ImGuiCond_Always);
    if (!ImGui::BeginPopupModal(title, NULL, ImGuiWindowFlags_AlwaysAutoResize)) return;
    if (g_ptbr_dialog == PTBR_DIALOG_RUN) {
        PtbrInstallStatus st;
        ptbr_install_status(&st);
        if (!ptbr_install_busy() && st.state == PTBR_INSTALL_READY) {
            g_ptbr_saved = ptbr_save_preference(true);
            g_ptbr_dialog = g_ptbr_saved ? PTBR_DIALOG_READY : PTBR_DIALOG_ERROR;
            if (!g_ptbr_saved) snprintf(g_ptbr_error, sizeof g_ptbr_error, "The mod was installed, but the language couldn't be saved. Check settings file permissions.");
        } else if (!ptbr_install_busy() && st.state == PTBR_INSTALL_FAILED) {
            snprintf(g_ptbr_error, sizeof g_ptbr_error, "%s", st.error);
            g_ptbr_dialog = PTBR_DIALOG_ERROR;
        } else if (!ptbr_install_busy() && st.state == PTBR_INSTALL_CANCELLED) {
            g_ptbr_dialog = PTBR_DIALOG_NONE;
            ImGui::CloseCurrentPopup();
        } else {
            const char *phase = st.state == PTBR_INSTALL_VERIFY ? "Verificando o pacote..." :
                                st.state == PTBR_INSTALL_EXTRACT ? "Extraindo a tradu\xc3\xa7\xc3\xa3o..." :
                                st.state == PTBR_INSTALL_PUBLISH ? "Instalando..." : "Baixando do link oficial...";
            ImGui::TextWrapped("%s", g_ptbr_cancel ? "Cancelando..." : phase);
            ImGui::ProgressBar(st.progress, ImVec2(-1, 0));
            ImGui::BeginDisabled(g_ptbr_cancel);
            ptbr_focus_first();
            if (ImGui::Button("Cancelar")) { ptbr_install_cancel(); g_ptbr_cancel = true; }
            ImGui::EndDisabled();
        }
    }
    if (g_ptbr_dialog == PTBR_DIALOG_CONFIRM) {
        ImGui::TextWrapped("Baixar e instalar a tradu\xc3\xa7\xc3\xa3o v1.1 da JumpManClub Brasil pelo link oficial do Google Drive? Requer internet.");
        ImGui::Spacing();
        ImGui::TextWrapped("O pacote ser\xc3\xa1 verificado antes da instala\xc3\xa7\xc3\xa3o. Saves e outros mods ser\xc3\xa3o preservados. Depois, reinicie o jogo para usar Portugu\xc3\xaas (Brasil).");
        ImGui::Spacing();
        ptbr_focus_first();
        if (ImGui::Button("Agora n\xc3\xa3o") || ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight)) {
            g_ptbr_dialog = PTBR_DIALOG_NONE;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        if (ImGui::Button("Instalar tradu\xc3\xa7\xc3\xa3o")) {
            g_ptbr_cancel = false;
            ptbr_install_start(rt_data_root());
            g_ptbr_dialog = PTBR_DIALOG_RUN;
        }
    } else if (g_ptbr_dialog == PTBR_DIALOG_READY) {
        ImGui::TextWrapped("Tradu\xc3\xa7\xc3\xa3o instalada e Portugu\xc3\xaas (Brasil) selecionado.");
        ImGui::Spacing();
        ImGui::TextWrapped("Reinicie para carregar os textos em portugu\xc3\xaas. Salve seu progresso antes de reiniciar; o progresso n\xc3\xa3o salvo ser\xc3\xa1 perdido.");
        ptbr_focus_first();
        if (ImGui::Button("Mais tarde") || ImGui::IsKeyPressed(ImGuiKey_Escape) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight)) {
            g_ptbr_dialog = PTBR_DIALOG_NONE; ImGui::CloseCurrentPopup();
        }
        ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        if (ImGui::Button("Reiniciar agora")) {
            updater_restart();
            snprintf(g_ptbr_error, sizeof g_ptbr_error, "The translation is installed and selected, but restarting failed. Close and open the game manually.");
            g_ptbr_dialog = PTBR_DIALOG_ERROR;
        }
    } else if (g_ptbr_dialog == PTBR_DIALOG_ERROR) {
        ImGui::TextWrapped("N\xc3\xa3o foi poss\xc3\xadvel concluir a instala\xc3\xa7\xc3\xa3o.");
        ImGui::Spacing();
        ImGui::TextWrapped("%s", g_ptbr_error);
        ptbr_focus_first();
        if (ImGui::Button("Fechar")) { g_ptbr_dialog = PTBR_DIALOG_NONE; ImGui::CloseCurrentPopup(); }
        ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        if (ImGui::Button("P\xc3\xa1gina da tradu\xc3\xa7\xc3\xa3o")) SDL_OpenURL("https://www.jumpmanclubbrasil.com.br/post/mario-odyssey");
    }
    ImGui::EndPopup();
}

// 2D live circular deadzone visualizer drawn beside Left/Right stick deadzone sliders
static void draw_stick_visualizer(float scale) {
    if (opt_filter_active() || feed_on()) return;
    float v[2][2];
    input_stick_now(0, &v[0][0], &v[0][1]);
    input_stick_now(1, &v[1][0], &v[1][1]);
    int dz[2] = {g_settings.stick_deadzone_l, g_settings.stick_deadzone_r};
    const char *lbl[2] = {tr("Left stick"), tr("Right stick")};
    float w = ImGui::GetContentRegionAvail().x;
    float rad = 44 * scale;
    float box_h = rad * 2 + 34 * scale;
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + box_h), theme_u32(kSidebarV), 6 * scale);
    dl->AddRect(p, ImVec2(p.x + w, p.y + box_h), theme_u32(kRimV), 6 * scale, 0, fmaxf(1.0f, scale));
    float fs = ImGui::GetFontSize() * 0.78f;
    for (int i = 0; i < 2; i++) {
        float cx = p.x + w * (i == 0 ? 0.28f : 0.72f);
        float cy = p.y + rad + 10 * scale;
        dl->AddCircleFilled(ImVec2(cx, cy), rad, theme_u32(kPanelV), 32);
        dl->AddCircle(ImVec2(cx, cy), rad, theme_u32(kLineV, 0.25f), 32, fmaxf(1.0f, scale));
        dl->AddLine(ImVec2(cx - rad, cy), ImVec2(cx + rad, cy), theme_u32(kLineV, 0.14f), 1.0f);
        dl->AddLine(ImVec2(cx, cy - rad), ImVec2(cx, cy + rad), theme_u32(kLineV, 0.14f), 1.0f);
        float dz_r = rad * (dz[i] / 100.0f);
        if (dz_r > 1.0f) {
            dl->AddCircleFilled(ImVec2(cx, cy), dz_r, theme_u32(kAccentV, 0.20f), 24);
            dl->AddCircle(ImVec2(cx, cy), dz_r, theme_u32(kAccentV, 0.75f), 24, fmaxf(1.0f, 1.3f * scale));
        }
        float mag = sqrtf(v[i][0] * v[i][0] + v[i][1] * v[i][1]);
        float sx = fminf(fmaxf(v[i][0], -1.0f), 1.0f), sy = fminf(fmaxf(v[i][1], -1.0f), 1.0f);
        bool active = mag * 100.0f > (float)dz[i];
        ImVec2 dot(cx + sx * rad, cy - sy * rad);
        dl->AddLine(ImVec2(cx, cy), dot, theme_u32(active ? kAccentV : kTextDimV, 0.65f), fmaxf(1.2f, 1.5f * scale));
        dl->AddCircleFilled(dot, 4.5f * scale, active ? kAccent : kTextDim);
        char cap[48];
        snprintf(cap, sizeof cap, "%s  %.0f%%", lbl[i], mag * 100.0f);
        ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, cap);
        dl->AddText(ImGui::GetFont(), fs, ImVec2(cx - ts.x * 0.5f, cy + rad + 5 * scale), kTextDim, cap);
    }
    ImGui::Dummy(ImVec2(w, box_h + 6 * scale));
}

static void tab_about(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin("##controls", scale);
    opt_section("Controller");
    opt_toggle("Motion controls", &g_settings.motion, true,
               "The controller's gyro and accelerometer for the game's motion moves: shake it to throw Cappy at a target, "
               "spin him, or tilt where the game asks. Needs a controller with motion sensors (PlayStation, Switch Pro, "
               "Steam Deck).");
    opt_toggle("Invert gyro X", &g_settings.motion_invert_x, false,
               "If a motion move goes the wrong way on your controller: X turns tilting forward / back the other way "
               "round.");
    opt_toggle("Invert gyro Y", &g_settings.motion_invert_y, false,
               "If a motion move goes the wrong way on your controller: Y turns turning left / right the other way round.");
    opt_int_slider("Gyro sensitivity", &g_settings.motion_gyro_sens, 25, 400, 5, 100, "%d%%",
                   "How far turning the controller turns what the game aims with motion (first-person views, aiming "
                   "Cappy). 100% is the controller's own movement.");
    {
        float g = g_settings.motion_shake_threshold / 10.0f;
        if (opt_slider("Shake threshold", &g, 0.0f, 2.0f, 0.1f, 0.0f, "%.1f G",
                       "Jolts smaller than this are not passed on to the game, so the controller's own rumble (hidden "
                       "moons nearby) or bumping it doesn't throw Cappy. Raise it until rumble no longer throws; real "
                       "shakes then need to be a little stronger. 0.0 G passes everything on, as the Switch does."))
            g_settings.motion_shake_threshold = (int)lroundf(g * 10.0f);
    }
    {   // Calibrate gyro (runtime/hle/input.c input_motion_calibrate)
        int st = input_motion_calibration();
        if (st == 1 || st < 0) opt_disable_next();
        if (opt_action("Gyro calibration", st == 1 ? "Calibrating..." : st == 2 ? "Done" : "Calibrate",
                       st < 0 ? "No controller with a gyro is connected." :
                       st == 1 ? "Calibrating: keep the controller still..." :
                       st == 2 ? "Done: the offset is saved and used from now on." :
                       "Lay the controller flat and still, then press it: its gyro's offset at rest is measured (2 "
                       "seconds) and saved. Use it if the game sees motion while the controller lies still."))
            input_motion_calibrate();
    }
    {   // Controller type (#145): what the game is told player 1 holds
        static const char *const names[] = {"Auto", "Pro Controller", "Two Joy-Cons"};
        int i = g_settings.controller_style;
        opt_next_dropdown();
        if (opt_choice("Controller type", &i, names, 3, 0,
                       "What the game is told you hold. Auto: two Joy-Cons when a Joy-Con pair is connected, otherwise a Pro "
                       "Controller. Two Joy-Cons, with any controller: the game's Joy-Con-only moves work - the down throw "
                       "(flick downward, or the Down throw button) - and its hints show Joy-Cons.", false)) {
            g_settings.controller_style = i;
            input_controller_style_changed();
            settings_save();
        }
    }
    {   // DSU motion (runtime/hle/dsu.c, #156)
        int st = dsu_status();
        opt_toggle("Motion from a DSU server", &g_settings.dsu, false,
                   st == 2 ? "Receiving motion from the DSU server." :
                   g_settings.dsu ? "Waiting for a DSU server on this PC (127.0.0.1, port 26760; settings.ini dsu_host, dsu_port, "
                                    "dsu_slot change it)." :
                   "Gyro and accelerometer from a DSU (cemuhook) server - DS4Windows, BetterJoy, SteamDeckGyroDSU, Handheld "
                   "Companion - instead of the controller: for controllers whose motion the game can't read itself, such "
                   "as with Steam Input on. When the server stops sending, the controller's own sensors are used again.");
    }
    {   // the virtual amiibo (runtime/hle/nfp.c, #48)
        static const char *names[32];
        int n = nfp_figure_count() < 32 ? nfp_figure_count() : 32;
        for (int i = 0; i < n; i++) names[i] = nfp_figure_name(i);
        int i = g_settings.amiibo >= 0 && g_settings.amiibo < n ? g_settings.amiibo : 0;
        opt_next_dropdown();
        if (opt_choice("amiibo", &i, names, n, 0,
                       "The amiibo figure the game sees when it asks for one: hold D-pad Right while playing (or answer "
                       "Uncle amiibo), and this figure is touched for you - no NFC reader or amiibo file needed. Mario "
                       "figures give a short invincibility, Peach a life-up heart, Bowser shows regional coins, any other "
                       "a Power Moon hint; the wedding figures also give their outfits early. None: no amiibo, as before. "
                       "A change applies at the next start of the game.", false))
            g_settings.amiibo = i;
    }
    {
        static const char *const names[] = {"Shake", "Homing throw"};
        int i = g_settings.shake_homing ? 1 : 0;
        if (opt_choice("Shake button and key", &i, names, 2, 0,
                       "What the shake button and key do. Shake: the controller shaken up and down while held, as on the "
                       "Switch - with Cappy on Mario's head a throw; with Cappy out, a homing attack; and the shake moves "
                       "(roll after roll while held, shaking a pole). The spin throw is the Spin throw button's. Homing throw: one press throws Cappy and sends it homing "
                       "at the nearest target (with Cappy already out: the homing attack alone) - never a spin; the Spin "
                       "throw button does that (#137)."))
            g_settings.shake_homing = i;
    }
    opt_toggle("Vibration", &g_settings.rumble, true,
               "The controller's rumble, as the game sends it (the Switch's HD rumble on the controller's motors). Off: "
               "no rumble at all. DualSense and Switch Pro controllers use their own motors through it.");
    {
        static const int pct[] = {25, 50, 75, 100};
        static const char *const names[] = {"25%", "50%", "75%", "100%"};
        int i = 3;
        for (int k = 0; k < 4; k++) if (pct[k] == g_settings.rumble_strength) i = k;
        if (!g_settings.rumble) opt_disable_next();
        opt_next_dropdown();
        if (opt_choice("Vibration strength", &i, names, 4, 3, "How strong the controller's rumble is.", false))
            g_settings.rumble_strength = pct[i];
    }
#ifdef _WIN32
    {
        if (!g_settings.rumble) opt_disable_next();
        opt_next_note(dualsense_haptics_status());
        if (opt_toggle("DualSense HD haptics (RenHDrum)", &g_settings.renhdrum, true,
                       "Play the Switch's HD rumble natively on a Sony DualSense or DualSense Edge controller through "
                       "RenHDrum (USB HD haptics or Bluetooth). Place renhdrum.dll next to SuperOdysseyRecomp.exe and "
                       "disable Steam Input for the controller. Off: standard two-motor rumble. Applies at once."))
            input_haptics_refresh();
    }
    {   // runtime/switch2*.c (settings.ini `switch2`; 2 also logs every Bluetooth device, kept as it is here)
        bool on = g_settings.switch2 != 0;
        if (opt_toggle("Switch 2 controllers (Bluetooth)", &on, false,
                       "The Switch 2 Pro Controller and Joy-Con 2 over Bluetooth, with their gyro and the game's HD rumble "
                       "- no other program needed. Applies at the next start. Then hold the small Sync button on the "
                       "controller until its lights sweep; after that any button reconnects it. Don't pair it in "
                       "Windows' Bluetooth settings: the game connects it."))
            g_settings.switch2 = on;
    }
#endif

    opt_section("Sticks");
    opt_int_slider("Left stick deadzone", &g_settings.stick_deadzone_l, 0, 50, 1, 5, "%d%%",
                   "How far the left stick moves before it counts. Raise it if Mario moves on his own. The default is 5%.");
    opt_int_slider("Right stick deadzone", &g_settings.stick_deadzone_r, 0, 50, 1, 5, "%d%%",
                   "How far the right stick moves before it counts. Raise it if the camera or the map pointer moves on "
                   "its own (the map's pointer drifting away from what you select is a sign of it). The default is 5%.");
    draw_stick_visualizer(scale);
    {
        float v[2][2];
        input_stick_now(0, &v[0][0], &v[0][1]);
        input_stick_now(1, &v[1][0], &v[1][1]);
        static char note[160];
        snprintf(note, sizeof note, tr_fmt("Now: left %3.0f%%, right %3.0f%% of a full tilt"),
                 100 * sqrtf(v[0][0] * v[0][0] + v[0][1] * v[0][1]), 100 * sqrtf(v[1][0] * v[1][0] + v[1][1] * v[1][1]));
        opt_next_note(note);
    }
    opt_int_slider("Left stick range", &g_settings.stick_range_l, 50, 150, 5, 100, "%d%%",
                   "How much of a full tilt the left stick's end gives. Above 100% a full tilt comes before the stick's "
                   "end (a worn or small stick that doesn't reach it); below 100% the stick's end gives less.");
    opt_int_slider("Right stick range", &g_settings.stick_range_r, 50, 150, 5, 100, "%d%%",
                   "How much of a full tilt the right stick's end gives. Above 100% a full tilt comes before the stick's "
                   "end; below 100% the stick's end gives less.");
    {
        static const char *const names[] = {"Hold to walk", "Hold to run"};
        int i = g_settings.walk_mode ? 1 : 0;
        if (opt_choice("Walk modifier mode", &i, names, 2, 0,
                       "Hold to walk: Mario walks at the Walk speed only while the Walk modifier is held. Hold to run: the "
                       "other way round - he always walks at that speed, and the Walk modifier lets him run at full speed. "
                       "Hold to run needs a key or button set in the Controls table, row Walk modifier."))
            g_settings.walk_mode = i;
    }
    opt_int_slider("Walk speed", &g_settings.walk_speed, 15, 90, 5, 30, "%d%%",
                   "How fast Mario goes when he is limited to walking, as a share of a full push of the left stick. A key "
                   "is all or nothing, so this lets a keyboard walk in small steps; on a controller it limits the stick. "
                   "Set the key (Left Shift by default) or button in the Controls table, row Walk modifier.");

    opt_section("Stick camera");
    opt_int_slider("Stick horizontal speed", &g_settings.stick_camera_x, 25, 400, 5, 100, "%d%%",
                   "How fast the right stick turns the main gameplay camera left and right. Mario's movement and menu "
                   "navigation keep their normal controls.");
    opt_int_slider("Stick vertical speed", &g_settings.stick_camera_y, 25, 400, 5, 100, "%d%%",
                   "How fast the right stick turns the main gameplay camera up and down.");
    opt_toggle("Invert stick horizontal", &g_settings.stick_camera_invert_x, false,
               "The main gameplay camera only. The game's own camera inversion options also apply.");
    opt_toggle("Invert stick vertical", &g_settings.stick_camera_invert_y, false,
               "The main gameplay camera only. The game's own camera inversion options also apply.");

    opt_section("Sherm aim");
    opt_int_slider("Sherm aim horizontal", &g_settings.sherm_aim_x, 25, 400, 5, 100, "%d%%",
                   "How fast a captured Sherm (the tank) aims left and right, and how quickly it gets up to speed. "
                   "100% is the game's own. Any stick tilt aims at full speed: only the direction counts.");
    opt_int_slider("Sherm aim vertical", &g_settings.sherm_aim_y, 25, 400, 5, 100, "%d%%",
                   "How fast a captured Sherm aims up and down, and how quickly it gets up to speed. 100% is the "
                   "game's own.");
    opt_toggle("First-person view faces Mario's way", &g_settings.first_person_mario, false,
               "The first-person view (press the right stick) starts looking the way Mario faces. Off: the way the "
               "camera was looking, as on the Switch.");

    opt_section("Mouse");
    opt_toggle("Mouse camera", &g_settings.mouse_camera, true,
               "Moving the mouse turns the camera. While you play, the pointer stays in the window; it is free again in "
               "this menu (F1) or when you switch to another window.");
    opt_int_slider("Mouse horizontal speed", &g_settings.mouse_sensitivity, 25, 400, 5, 100, "%d%%",
                   "How far the camera turns left and right for a mouse movement. The camera turns as far as the mouse "
                   "moves, at once - no easing as with a stick.");
    opt_int_slider("Mouse vertical speed", &g_settings.mouse_sensitivity_y, 25, 400, 5, 100, "%d%%",
                   "How far the camera turns up and down for a mouse movement.");
    opt_toggle("Mouse camera stays where you put it", &g_settings.mouse_no_recenter, false,
               "The camera normally swings behind Mario as he walks and levels itself. On: while the mouse has the "
               "camera, it only turns when you move the mouse. Off: as on the Switch.");
    opt_int_slider("Mouse smoothing", &g_settings.mouse_smoothing, 0, 90, 10, 0, "%d%%",
                   "Evens out the camera's steps when the mouse moves: each update blends in the ones before. The camera "
                   "still turns as far in total, slightly later. 0%: raw, as the mouse moves.");
    opt_toggle("Invert mouse left / right", &g_settings.mouse_invert_x, false,
               "Moving the mouse left turns the camera right instead.");
    opt_toggle("Invert mouse up / down", &g_settings.mouse_invert_y, false,
               "Moving the mouse up turns the camera down instead.");
    opt_toggle("Mouse in menus", &g_settings.mouse_menus, true,
               "In the game's own menus (title, file select, pause menu, shops, dialogue, the map): left click or Enter "
               "confirms (A), right click, Esc or the mouse's Back button goes back (B), the wheel moves up and down (on "
               "the map it zooms). These are the same whatever the buttons are bound to for play. On the map, click a "
               "place to travel there, or hold the left button and drag to move the map. Not while you play.");
    {   // (Auto shows as the icons in use now: the keyboard's after keyboard / mouse use, else the controller's kind)
        static const int vals[] = {PROMPTS_CONTROLLER, PROMPTS_KEYBOARD, PROMPTS_SWITCH, PROMPTS_XBOX, PROMPTS_PLAYSTATION};
        static const char *const names[] = {"Connected controller", "Keyboard and mouse", "Switch", "Xbox", "PlayStation"};
        int fam = input_pad_family();
        int resolved = kbprompts_active() ? PROMPTS_KEYBOARD : fam == 2 ? PROMPTS_PLAYSTATION : fam == 1 ? PROMPTS_XBOX
                                                                                                    : PROMPTS_SWITCH;
        opt_next_dropdown();
        opt_choice_resolved("Button prompts", &g_settings.prompts, PROMPTS_AUTO, vals, names, 5, resolved,
                            "The game's button icons. Until you pick one they switch as you play: the keys you bound "
                            "after you use the keyboard or mouse, the controller's own buttons after you use a "
                            "controller. Connected controller always shows the connected controller's; Switch, Xbox "
                            "and PlayStation always those.");
    }
    opt_toggle("Skip the start-up controller screen", &g_settings.skip_intro, true,
               "Leaves out the wait on the Joy-Con instructions screen before the title screen. Applies at the next "
               "start. The game's own tips while playing (\"You can also shake the controller\", the Joy-Con videos) "
               "stay, as on the Switch.");

    if (!feed_on()) {
    opt_section("Buttons for shake, spin throw and screenshot");
    controls_actions_draw();  // shake, spin throw, screenshot: any button and any key (controls_ui.mm, hle/bindings.c)
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", tr("Select a cell, then press any button, key or mouse button (Delete clears it). It then no "
                                 "longer presses the game button it was bound to."));
    ImGui::PopTextWrapPos();
    opt_section("Controls");
    controls_bindings_draw(ImGui::GetFontSize() / 34);
    }  // (the game's own page: page_buttons)
    opt_section("Menu");
    opt_toggle("Home / Guide button opens menu", &g_settings.menu_guide_button, !plat_is_steam_deck(),
               "Open or close this menu with the controller's Home / Guide / Steam / PlayStation / Xbox button. "
               "Turn off on Steam Deck so pressing the Steam button only opens SteamOS (Back + Start still opens this menu).");
    if (feed_on()) return;
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", g_settings.menu_guide_button
                                  ? tr("Open / close this menu:  F1, F8, the controller's Home / Xbox / PlayStation button, or Back + Start")
                                  : tr("Open / close this menu:  F1, F8, or Back + Start"));
    ImGui::TextDisabled("%s", tr("Select:  A / Cross  (Enter)        Back:  B / Circle  (Esc)        Switch tabs:  L / R  (Q / E)"));
    ImGui::TextDisabled("%s", tr("Fullscreen:  F11 / Alt+Enter"));
    ImGui::PopTextWrapPos();
    opt_end();
}

// Reboot (runtime/main.c): the game is gone - menu and name dialog close; the ImGui context stays.
RT_ON_RESET(menu_reset) {
    set_open(false);
    g_quit_prompt = false;
    g_kbd = 0;
    osk_cancel();
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    pthread_mutex_unlock(&q_lock);
}

static void keyboard_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 120));
    float w = fminf(io.DisplaySize.x * 0.9f, 1100 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##kbd", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_font_big);
    ImGui::TextUnformatted(g_kbd_title[0] ? g_kbd_title : tr("Enter your name"));
    ImGui::PopFont();
    static unsigned was_asked;
    static bool was_pad;
    unsigned asked = g_kbd_asked.load();
    bool pad = g_last_pad.load(), appearing = asked != was_asked || pad != was_pad;  // (switching device: focus the new one)
    was_asked = asked, was_pad = pad;
    if (!pad) {  // keyboard: type straight into the field
        if (appearing) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        ImGui::PushFont(g_font_big);
        // (a field of its own for each question: the one being typed in keeps its text, so a server's port, asked right
        // after its address, got the address again - "127.0" - and no server was reached: #288)
        ImGui::PushID((int)asked);
        ImGui::InputText("##name", g_kbd_text, (size_t)(g_kbd_max * 4 + 1 < (int)sizeof g_kbd_text ? g_kbd_max * 4 + 1 : sizeof g_kbd_text),
                         ImGuiInputTextFlags_CallbackCharFilter,
                         [](ImGuiInputTextCallbackData *d) -> int { return d->EventChar < 0x20 ? 1 : 0; });
        ImGui::PopID();
        ImGui::PopFont();
        if ((int)strlen(g_kbd_text) > g_kbd_max) g_kbd_text[g_kbd_max] = 0;
        ImGui::TextDisabled(tr_fmt("Enter  confirm      Esc  cancel      (%d / %d)"), (int)strlen(g_kbd_text), g_kbd_max);
    } else {  // controller: on-screen keyboard (osk.mm, shared with our menus' text fields)
        int r = osk_keys(g_kbd_text, sizeof g_kbd_text, g_kbd_max, appearing, scale, g_font_big);
        if (r) g_kbd = r > 0 ? 2 : 3;  // (Start / + confirms in menu_handle_event too)
    }
    ImGui::End();
}

static void notice_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 140));
    float w = fminf(io.DisplaySize.x * 0.9f, 1000 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##note", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                     ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_menu_font_big);
    ImGui::TextUnformatted(g_note_title);
    ImGui::PopFont();
    ImGui::PushFont(g_menu_font);
    ImGui::Spacing();
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(g_note_text);
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
    static bool was_open;
    if (!was_open) ImGui::SetKeyboardFocusHere(), ImGui::SetNavCursorVisible(true);  // (the controller's cursor on OK)
    was_open = true;
    // OK: clicked, A on it, or any face button / + (only one choice: whichever the player's layout calls A)
    if (ImGui::Button("OK", ImVec2(200 * scale, 0)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false))
        g_note = 2;
    ImGui::PopFont();
    ImGui::End();
    if (g_note.load() != 1) was_open = false;
}

// Game thread (runtime/hle/applets.c): the notice over the last frame until the player closes it.
extern "C" void menu_notice_run(const char *title, const char *text) {
    extern void backend_represent(void);
    snprintf(g_note_title, sizeof g_note_title, "%s", title);
    snprintf(g_note_text, sizeof g_note_text, "%s", text);
    input_reset();
    g_note = 1;
    while (g_note.load() == 1 && !g_rt_unwind) {  // ~60 Hz (a reboot closes it)
        uint64_t t0 = SDL_GetTicks();
        backend_represent();
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    g_note = 0;
    input_reset();  // (the button that closed it doesn't reach the game)
}

// (any thread) the notice closed without the player's OK: the guide's page did what it was open for
extern "C" void menu_notice_close(void) {
    int shown = 1;
    g_note.compare_exchange_strong(shown, 2);
}

// Game thread (runtime/hle/swkbd.c): show the dialog, re-present the last frame until it's answered.
// Returns 1 confirmed (out = text, UTF-8), 0 cancelled.
// `title`: what it asks for, or NULL for a name. The longest answer is the field itself: an online server's address is
// allowed 50 characters, and a limit past 23 used to be taken for a broken one and became 8 (#288: "127.0.0.").
extern "C" int menu_keyboard_run(const char *title, const char *initial, int max_len, char *out, int cap) {
    extern void backend_represent(void);
    snprintf(g_kbd_text, sizeof g_kbd_text, "%s", initial ? initial : "");
    snprintf(g_kbd_title, sizeof g_kbd_title, "%s", title ? title : "");
    g_kbd_max = max_len <= 0 ? 8 : max_len < (int)sizeof g_kbd_text ? max_len : (int)sizeof g_kbd_text - 1;
    input_reset();
    g_kbd_asked++;
    g_kbd = 1;
    // (test) ODYSSEY_KBD_AUTO=<text>: answer at once
    if (getenv("ODYSSEY_KBD_AUTO")) { snprintf(g_kbd_text, sizeof g_kbd_text, "%s", getenv("ODYSSEY_KBD_AUTO")); g_kbd = 2; }
    while (g_kbd.load() == 1 && !g_rt_unwind) {  // ~60 Hz (a reboot cancels)
        uint64_t t0 = SDL_GetTicks();
        backend_represent();
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    bool ok = g_kbd.load() == 2 && g_kbd_text[0];
    if (ok) snprintf(out, cap, "%s", g_kbd_text);
    g_kbd = 0;
    input_reset();
    return ok;
}

// Draw the settings tabs in the current window, with a Prelaunch tab when the launcher supplies one.
static float hint_icon(ImDrawList *dl, ImVec2 at, float h, const char *tok, bool pad, int fam, float scale);
static int hint_force(void);
static float g_tabbar_ends;  // (the room the L / R icons take at each end of the tab bar)
static void tabs_body(float scale, void (*prelaunch)(float)) {
    // (id: the page; -1 = Prelaunch)
    struct Tab { const char *name; int id; bool on; };
    Tab tabs[16];
    int ntabs = 0;
    if (prelaunch) tabs[ntabs++] = {"Prelaunch", -1, true};
    // 7 clean tabs: Display (0), Graphics (3), Performance (4), Audio (1), Controls (8), Mods & Online (2), System (9).
    // Legacy ODYSSEY_MENU_TAB IDs (10 Updates, 11 Language -> 9 System; 12 Overlay -> 4 Performance) map transparently below.
    static const char *names[] = {"Display", "Audio", "Mods & Online", "Graphics", "Performance", NULL, NULL, NULL, "Controls", "System"};
    static const int order[] = {0, 3, 4, 1, 8, 2, 9};
    for (int i : order) tabs[ntabs++] = {names[i], i, true};
    int cur = 0;  // g_tab / g_tab_request hold ids
    for (int i = 0; i < ntabs; i++) if (tabs[i].id == g_tab) cur = i;
    if (!tabs[cur].on) cur = 0;
    {   // (the menu recorder)
        static int rec_last = -1000;
        if (g_tab != rec_last) menu_rec("tab \"%s\"", tabs[cur].name ? tabs[cur].name : "?"), rec_last = g_tab;
    }
    // L/R (or Q/E) switch tabs, skipping greyed-out ones (not while typing: Q / E are letters then, and the on-screen
    // keyboard has the controller)
    if (g_tab_request_ext >= 0) {
        int mapped = g_tab_request_ext == 10 || g_tab_request_ext == 11 ? 9 : g_tab_request_ext == 12 ? 4 : g_tab_request_ext;
        g_tab_request = mapped;
        g_tab_request_ext = -1;
    }
    bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
    static int focused_tab = -99;  // the tab the controller's cursor is on (from the frame before; -99: none)
    bool lr_in_page = false;  // L / R with the cursor on a row of the page: it goes to the new page's first row
    if (!any_popup && !opt_dropdown_recent() && !typing) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1 : 0;
        if (step) {
            static int nlog;
            if (nlog++ < 200) LOG("[menutab] step %d from tab %d (ImGui frame %d)\n", step, tabs[cur].id, ImGui::GetFrameCount());
            int i = cur;
            do i = (i + step + ntabs) % ntabs; while (!tabs[i].on);
            g_tab_request = tabs[i].id;
            // the cursor on the tab bar goes along (left behind, A on it switched straight back; user 2026-10-11)
            if (focused_tab != -99) g_focus_tab = tabs[i].id, g_focus_frames = 0;
            // ... and from a row of the page, to the new page's first row. Left alone, the row it was on disappears
            // with its page, ImGui puts the cursor on the first item it finds - the Display tab - and the cursor
            // arriving on a tab shows that tab: L / R showed the next tab and then Display a frame later (owner's
            // menu recording, 2026-11-21: from Audio, Overlay then Display)
            else if (ImGui::GetCurrentContext()->NavCursorVisible) lr_in_page = true;
        }
    }
    bool down_from_tab = lr_in_page;  // (the sidebar: Down moves between categories; Right / A goes into the page)
    // ---- The sidebar (0.4.1, owner 2026-11-17: "modern, more controller and mouse and keyboard friendly"): the
    // categories in a column on the left, the page on the right. The controller's cursor on a category shows its page
    // at once; A / Enter / a click (or Right) goes into the page; B / Esc in a page comes back here (the menu window:
    // menu_sidebar_focused), B / Esc here closes. L / R (Q / E) switch categories from anywhere.
    // (branch menu-odyssey-look: the categories as tabs along the top, L / R (Q / E) drawn at its ends; the
    // controller's cursor on a tab shows its page, Down / A / a click goes into it, B / Esc in a page comes back up)
    g_sidebar_was = g_sidebar_focused;
    float fs0 = ImGui::GetFontSize(), item_h = fs0 * 1.85f, bar_pad = 7 * scale;
    int show = g_tab_request >= 0 || g_tab_request == -1 ? g_tab_request : tabs[cur].id;  // (the page drawn this frame)
    bool enter_page = down_from_tab;
    ImGui::PushStyleColor(ImGuiCol_ChildBg, kSidebarV);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 10 * scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(bar_pad, bar_pad));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, 0));
    ImGui::BeginChild("##nav", ImVec2(0, item_h + 2 * bar_pad), ImGuiChildFlags_AlwaysUseWindowPadding,
                      ImGuiWindowFlags_NavFlattened | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList *bdl = ImGui::GetWindowDrawList();
    ImVec2 bp = ImGui::GetCursorScreenPos();
    float bw = ImGui::GetContentRegionAvail().x;
    {   // L / R at the ends: the player's own buttons (as the hint bar)
        ImGuiContext *gc = ImGui::GetCurrentContext();
        bool padsrc = hint_force() >= 0 ? hint_force() < 3 : gc->NavInputSource == ImGuiInputSource_Gamepad;
        int fam = hint_force() >= 0 && hint_force() < 3 ? hint_force() : input_pad_family();
        const char *lk = padsrc ? (fam == 2 ? "L1" : fam == 1 ? "LB" : "L") : "Q";
        const char *rk = padsrc ? (fam == 2 ? "R1" : fam == 1 ? "RB" : "R") : "E";
        float ih = fs0 * 1.05f, iy = bp.y + (item_h - ih) * 0.5f;
        auto icon_w = [&](const char *tok) {  // (hint_icon's own widths, to place the right one)
            ImFont *f = ImGui::GetFont();
            if (padsrc) return fmaxf(f->CalcTextSizeA(ih * 0.6f, FLT_MAX, 0, tok).x + ih * 0.6f, ih * 1.25f);
            return fmaxf(f->CalcTextSizeA(ih * 0.62f, FLT_MAX, 0, tok).x + ih * 0.56f, ih);
        };
        float lw = hint_icon(bdl, ImVec2(bp.x + 6 * scale, iy), ih, lk, padsrc, fam, scale);
        float rw = icon_w(rk);
        hint_icon(bdl, ImVec2(bp.x + bw - 6 * scale - rw, iy), ih, rk, padsrc, fam, scale);
        g_tabbar_ends = fmaxf(lw, rw) + 18 * scale;
    }
    // the tabs centred between them, fitted: less padding first, then a smaller font (down to 70%)
    float lo = bp.x + g_tabbar_ends, hi = bp.x + bw - g_tabbar_ends, room = hi - lo;
    float textsum = 0;
    for (int k = 0; k < ntabs; k++) textsum += ImGui::CalcTextSize(tr(tabs[k].name)).x;
    // (a gap between the tabs, so a lit tab never touches the one beside it)
    float tpad = 18 * scale, fsc = 1, tgap = 8 * scale, gaps = tgap * (ntabs - 1);
    if (textsum + 2 * ntabs * tpad + gaps > room) tpad = fmaxf(5 * scale, (room - gaps - textsum) / (2 * ntabs));
    if (textsum + 2 * ntabs * tpad + gaps > room) fsc = fmaxf(0.7f, (room - gaps - 2 * ntabs * tpad) / textsum);
    float total = textsum * fsc + 2 * ntabs * tpad + gaps, tx = lo + fmaxf(0, (room - total) * 0.5f);
    // Compute tab positions upfront so the active gliding pill can animate smoothly behind all labels
    float tab_x[16], tab_w[16];
    for (int k = 0; k < ntabs; k++) {
        tab_w[k] = ImGui::CalcTextSize(tr(tabs[k].name)).x * fsc + 2 * tpad;
        tab_x[k] = tx;
        tx += tab_w[k] + tgap;
    }
    int sel_idx = 0;
    for (int k = 0; k < ntabs; k++) if (tabs[k].id == show) sel_idx = k;
    float pill_x = ui_anim_float(0x7AB1u, tab_x[sel_idx], 22.0f, tab_x[sel_idx]);
    float pill_w = ui_anim_float(0x7AB2u, tab_w[sel_idx], 22.0f, tab_w[sel_idx]);
    float pr = 7 * scale;
    bdl->AddRectFilled(ImVec2(pill_x, bp.y), ImVec2(pill_x + pill_w, bp.y + item_h), theme_u32(kBoxV), pr);
    bdl->AddRect(ImVec2(pill_x, bp.y), ImVec2(pill_x + pill_w, bp.y + item_h), theme_u32(kRimV, 0.16f), pr, 0, fmaxf(1.0f, scale));
    {
        float uw = pill_w * 0.55f, ly = bp.y + item_h - fmaxf(3.0f, 4.5f * scale);
        float ux0 = pill_x + (pill_w - uw) * 0.5f;
        bdl->AddRectFilled(ImVec2(ux0, ly), ImVec2(ux0 + uw, ly + fmaxf(2.5f, 3.0f * scale)), theme_u32(kAccentV), 2 * scale);
    }
    for (int k = 0; k < ntabs; k++) {
        const Tab &t = tabs[k];
        ImGui::PushID(t.id + 1000);
        float w = tab_w[k];
        ImVec2 p(tab_x[k], bp.y);
        ImGui::SetCursorScreenPos(p);
        ImGui::BeginDisabled(!t.on);
        ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
        bool clicked = ImGui::InvisibleButton("##cat", ImVec2(w, item_h), ImGuiButtonFlags_EnableNav);
        ImGui::PopStyleColor();
        if (g_focus_tab == -1 && !prelaunch) g_focus_tab = -100;
        bool focus_here = g_focus_tab == t.id || (g_focus_tab == -100 && t.id == show);
        if (focus_here && !any_popup) {
            ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
            ImGui::SetNavCursorVisible(true);
            if (++g_focus_frames >= 4) g_focus_tab = -99, g_focus_frames = 0;
            else g_focus_tab = t.id;
        }
        bool hov = ImGui::IsItemHovered(), foc = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;
        if (ImGui::IsItemFocused()) {
            static int rec_tab = -1000;
            if ((rec_tab != t.id || !g_sidebar_was) && foc) menu_rec("cursor on tab \"%s\"", t.name), rec_tab = t.id;
            focused_tab = t.id;
        }
        else if (focused_tab == t.id) focused_tab = -99;
        if (foc && !g_sidebar_was && t.id != show && g_focus_tab == -99) g_focus_tab = show, g_focus_frames = 0;
        else if (foc && t.on && t.id != show && g_focus_tab == -99) g_tab_request = show = t.id;
        if (foc && !any_popup && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickUp) ||
                                  ImGui::IsKeyPressed(ImGuiKey_UpArrow)))
            ImGui::NavMoveRequestCancel();
        if (clicked && t.on) {
            g_tab_request = show = t.id;
            if (ImGui::GetCurrentContext()->NavCursorVisible) enter_page = true;
        }
        if (foc && t.on && !any_popup && (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown, false) ||
                                          ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown, false) ||
                                          ImGui::IsKeyPressed(ImGuiKey_DownArrow, false)))
            enter_page = true;
        bool sel = t.id == show;
        float r = 7 * scale, fs = ImGui::GetFontSize() * fsc;
        ImVec2 q(p.x + w, p.y + item_h);
        if (!sel && (hov || foc)) bdl->AddRectFilled(p, q, theme_u32(kSurfaceHoverV, 0.75f), r);
        if (foc) bdl->AddRect(ImVec2(p.x + 1, p.y + 1), ImVec2(q.x - 1, q.y - 1), theme_u32(kAccentV, ui_focus_pulse()), r, 0, fmaxf(2, 2.5f * scale));
        ImVec2 ts = ImGui::GetFont()->CalcTextSizeA(fs, FLT_MAX, 0, tr(t.name));
        bdl->AddText(ImGui::GetFont(), fs, ImVec2(p.x + (w - ts.x) * 0.5f, p.y + (item_h - fs) * 0.5f),
                     !t.on ? kTextOff : sel || foc || hov ? kText : kTextDim, tr(t.name));
        ImGui::EndDisabled();
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
    g_sidebar_focused = focused_tab != -99;
    ImGui::Dummy(ImVec2(0, 6 * scale));

    // Global Amber Restart Banner (in-game only): surfaces all pending restart-only changes with a one-click Restart button
    if (!g_setup.load()) {
        char pend_summary[256] = "";
        int pend = settings_pending_restarts(pend_summary, sizeof pend_summary);
        if (mods_changed()) {
            pend++;
            size_t pl = strlen(pend_summary);
            if (pl + 10 < sizeof pend_summary) snprintf(pend_summary + pl, sizeof pend_summary - pl, "%sMods", pl ? ", " : "");
        }
        if (pend > 0) {
            // The message wraps onto as many lines as it needs and the banner grows to hold them (it was one line
            // clipped at the button: with a few settings changed the list ended mid-word, owner 2026-12-06).
            float fs = ImGui::GetFontSize(), line_h = fs * 1.8f, rw = ImGui::GetContentRegionAvail().x;
            float btn_h = fs * 1.3f, m = (line_h - btn_h) * 0.5f;  // (the button's margin: the same on every side)
            char msg[360];
            snprintf(msg, sizeof msg, pend == 1 ? tr_fmt("%d setting needs a restart to apply (%s)")
                                                : tr_fmt("%d settings need a restart to apply (%s)"), pend, pend_summary);
#ifndef __APPLE__
            float btn_w = fmaxf(155 * scale, ImGui::CalcTextSize(tr("Restart now")).x + 32 * scale);
#else
            float btn_w = 0;  // (no Restart now button on macOS)
            (void)btn_h;
#endif
            float tx = 16 * scale, text_w = fmaxf(80 * scale, rw - tx - (btn_w > 0 ? btn_w + m + tx : tx));
            float text_h = ImGui::CalcTextSize(msg, NULL, false, text_w).y;
            float bh = fmaxf(line_h, text_h + (line_h - fs));  // (the one-line banner's padding above and below)
            ImVec2 rp = ImGui::GetCursorScreenPos();
            ImDrawList *rdl = ImGui::GetWindowDrawList();
            rdl->AddRectFilled(rp, ImVec2(rp.x + rw, rp.y + bh), theme_u32(kRestartBgV), 7 * scale);
            rdl->AddRect(rp, ImVec2(rp.x + rw, rp.y + bh), theme_u32(kWarnV, 0.65f), 7 * scale, 0, fmaxf(1.0f, scale));
            rdl->AddText(ImGui::GetFont(), fs, ImVec2(rp.x + tx, rp.y + (bh - text_h) * 0.5f), theme_u32(kWarnV), msg,
                         NULL, text_w);
#ifndef __APPLE__
            ImGui::SetCursorScreenPos(ImVec2(rp.x + rw - btn_w - m, rp.y + (bh - btn_h) * 0.5f));
            ImGui::PushStyleColor(ImGuiCol_Button, kAccentV);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kAccentHotV);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, kAccentDeepV);
            if (ImGui::Button(tr("Restart now"), ImVec2(btn_w, btn_h))) {
                settings_save();
                updater_restart();
            }
            ImGui::PopStyleColor(3);
#endif
            ImGui::SetCursorScreenPos(ImVec2(rp.x, rp.y + bh + 6 * scale));
            ImGui::Dummy(ImVec2(0, 0));
        }
    }

    // ---- the page
    for (int k = 0; k < ntabs; k++) if (tabs[k].id == show) cur = k;
    g_tab = tabs[cur].id;
    opt_focus_first(enter_page);
    ImGui::BeginChild("##page", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened);
    // Only Prelaunch (-1) isn't option rows; Controls (8) uses option rows and needs opt_focus_first!
    if (enter_page && g_tab == -1) {
        opt_focus_first(false);
        ImGui::SetKeyboardFocusHere();
        ImGui::SetNavCursorVisible(true);
    }
    switch (g_tab) {
    case -1: prelaunch(scale); break;
    case 0: tab_display(); break;
    case 3: tab_graphics(); break;
    case 4: tab_performance(); break;
    case 1: tab_audio(); break;
    case 2: tab_mods(scale); break;
    case 8: tab_about(); break;
    case 9: tab_system(scale); break;
    }
    static const char *scroll_test = getenv("ODYSSEY_MENU_SCROLL");  // test hook: page scroll, 0..1
    if (scroll_test) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(scroll_test));
    ImGui::EndChild();
    g_tab_request = -2;
    opt_focus_first(false);  // (a page without option rows: nothing took it)
}

// ---- The hint bar (0.4.1): at the bottom of the menu, what each button does right now, with the player's own
// buttons - the controller's names when it was used last (Xbox A / B / LB / RB, PlayStation Cross / Circle / L1 / R1,
// Nintendo A / B / L / R), else the keyboard's - as small key caps.
extern "C" int input_pad_family(void);  // runtime/hle/input.c: 1 Xbox, 2 PlayStation, 0 Nintendo / other
// (the start page, setup.mm: its Settings view uses the sidebar too, with its own B / Esc and hint bar)
bool menu_sidebar_focused(void) { return g_sidebar_was; }
void menu_focus_sidebar(void) { g_focus_tab = -100, g_focus_frames = 0; }
float menu_hint_bar_height(float scale) { return ImGui::GetFontSize() * 0.8f + 30 * scale; }
static float hint_bar_height(float scale) { return menu_hint_bar_height(scale); }
// The hint bar's icons (0.4.5, owner 2026-11-18: "actual icons that match the controller or the thing being used"),
// drawn here - no artwork is shipped: a controller's face buttons as discs (Xbox: the letter in its colour;
// PlayStation: the cross / circle shapes; Switch: a light disc with the letter, as the game's own icons), its
// shoulder buttons as bumper shapes, Menu / Options / Plus; the keyboard's keys as key caps, the arrows as arrows.
// One token of a hint ("LB", "Cross", "Left", "Enter"...): draws it at `at` in a box `h` high, returns its width.
// ODYSSEY_MENU_HINTS=pad0 / pad1 / pad2 / keys: the bar as with a Switch / Xbox / PlayStation controller or the keyboard (tests).
static int hint_force(void) {
    static int v = -2;
    if (v == -2) {
        const char *e = getenv("ODYSSEY_MENU_HINTS");
        v = !e ? -1 : !strcmp(e, "keys") ? 3 : !strncmp(e, "pad", 3) && e[3] >= '0' && e[3] <= '2' ? e[3] - '0' : -1;
    }
    return v;
}
static float hint_icon(ImDrawList *dl, ImVec2 at, float h, const char *tok, bool pad, int fam, float scale) {
    ImFont *f = ImGui::GetFont();
    ImU32 dark = IM_COL32(22, 22, 26, 255), light = IM_COL32(236, 236, 240, 255), rim = IM_COL32(236, 236, 240, 90);
    const bool game = g_theme->game;  // (the game's look: its icons, gold with the letter in white, for any controller)
    if (game) dark = fam == 0 ? theme_u32(g_theme->footer) : theme_u32(g_theme->footer_ink),
              light = fam == 0 ? theme_u32(g_theme->footer_ink) : theme_u32(g_theme->footer), rim = 0;
    float r = h * 0.5f, th = fmaxf(1.5f, h * 0.085f);
    ImVec2 c(at.x + r, at.y + r);
    auto letter = [&](const char *t, ImVec2 mid, float size, ImU32 col) {
        ImVec2 ts = f->CalcTextSizeA(size, FLT_MAX, 0, t);
        dl->AddText(f, size, ImVec2(mid.x - ts.x * 0.5f, mid.y - size * 0.5f), col, t);
    };
    if (pad) {
        bool a = !strcmp(tok, "A") || !strcmp(tok, "Cross"), b = !strcmp(tok, "B") || !strcmp(tok, "Circle");
        if (a || b) {  // a face button
            if (fam == 2) {  // PlayStation: the shape, in its colour
                ImU32 col = game ? light : a ? IM_COL32(124, 178, 232, 255) : IM_COL32(255, 102, 102, 255);
                dl->AddCircleFilled(c, r, dark, 32);
                dl->AddCircle(c, r - th * 0.3f, rim, 32, fmaxf(1, th * 0.6f));
                float q = r * 0.42f;
                if (a) {
                    dl->AddLine(ImVec2(c.x - q, c.y - q), ImVec2(c.x + q, c.y + q), col, th);
                    dl->AddLine(ImVec2(c.x - q, c.y + q), ImVec2(c.x + q, c.y - q), col, th);
                } else {
                    dl->AddCircle(c, r * 0.5f, col, 24, th);
                }
            } else if (fam == 1) {  // Xbox: a dark disc, the letter in the button's colour
                ImU32 col = game ? light : a ? IM_COL32(120, 200, 80, 255) : IM_COL32(236, 80, 70, 255);
                dl->AddCircleFilled(c, r, dark, 32);
                dl->AddCircle(c, r - th * 0.3f, col, 32, fmaxf(1, th * 0.6f));
                letter(a ? "A" : "B", c, h * 0.68f, col);
            } else {  // Switch: a light disc, the letter dark
                dl->AddCircleFilled(c, r, light, 32);
                letter(a ? "A" : "B", c, h * 0.68f, dark);
            }
            return h;
        }
        if (!strcmp(tok, "Menu") || !strcmp(tok, "Options")) {  // three lines: in a disc (Xbox), in a pill (PlayStation)
            float w = fam == 2 ? h * 0.72f : h, x0 = at.x;
            if (fam == 2) {
                dl->AddRectFilled(ImVec2(x0, at.y), ImVec2(x0 + w, at.y + h), dark, w * 0.5f);
                dl->AddRect(ImVec2(x0, at.y), ImVec2(x0 + w, at.y + h), rim, w * 0.5f, 0, fmaxf(1, th * 0.6f));
            } else {
                dl->AddCircleFilled(c, r, dark, 32);
                dl->AddCircle(c, r - th * 0.3f, rim, 32, fmaxf(1, th * 0.6f));
            }
            float mx = x0 + w * 0.5f, q = w * 0.24f;
            for (int k = -1; k <= 1; k++)
                dl->AddLine(ImVec2(mx - q, c.y + k * h * 0.17f), ImVec2(mx + q, c.y + k * h * 0.17f), light, fmaxf(1, th * 0.8f));
            return w;
        }
        if (!strcmp(tok, "Plus")) {
            dl->AddCircleFilled(c, r, light, 32);
            float q = r * 0.5f;
            dl->AddLine(ImVec2(c.x - q, c.y), ImVec2(c.x + q, c.y), dark, th * 1.2f);
            dl->AddLine(ImVec2(c.x, c.y - q), ImVec2(c.x, c.y + q), dark, th * 1.2f);
            return h;
        }
        // a shoulder button: a bumper, rounder on its outer top corner
        bool left = tok[0] == 'L';
        ImDrawFlags outer = left ? ImDrawFlags_RoundCornersTopLeft : ImDrawFlags_RoundCornersTopRight;
        float fs = h * 0.6f, w = fmaxf(f->CalcTextSizeA(fs, FLT_MAX, 0, tok).x + h * 0.6f, h * 1.25f);
        ImU32 fill = fam == 0 ? light : dark, ink = fam == 0 ? dark : light;
        ImVec2 p0(at.x, at.y + h * 0.1f), p1(at.x + w, at.y + h * 0.9f);
        dl->AddRectFilled(p0, p1, fill, h * 0.14f);
        dl->AddRectFilled(p0, p1, fill, h * 0.4f, outer);
        if (fam != 0) dl->AddRect(p0, p1, rim, h * 0.4f, outer, fmaxf(1, th * 0.6f));
        letter(tok, ImVec2(at.x + w * 0.5f, c.y), fs, ink);
        return w;
    }
    if (game) {  // the game's look: its keyboard and mouse prompts - gold, the key's name or the pressed button in white
        ImU32 gold = theme_u32(g_theme->footer_ink), white = theme_u32(g_theme->footer);
        bool lmb = !strcmp(tok, "LMB"), rmb = !strcmp(tok, "RMB"), move = !strcmp(tok, "MouseMove");
        if (lmb || rmb || move) {
            float bh = move ? h * 0.62f : h * 0.96f, bw = bh * 0.64f, w = move ? h : bw + 2 * scale;
            ImVec2 m(at.x + w * 0.5f, at.y + h * 0.5f);
            float top = m.y - bh * 0.5f, split = top + bh * 0.42f, seam = fmaxf(1.2f, bw * 0.07f);
            dl->AddRectFilled(ImVec2(m.x - bw / 2, top), ImVec2(m.x + bw / 2, top + bh), gold, bw * 0.48f);
            if (lmb || rmb) {  // the button pressed: white inside its seams
                float in = seam * 1.6f;
                ImVec2 b0 = lmb ? ImVec2(m.x - bw / 2 + in, top + in) : ImVec2(m.x + seam, top + in);
                ImVec2 b1 = lmb ? ImVec2(m.x - seam, split - seam) : ImVec2(m.x + bw / 2 - in, split - seam);
                dl->AddRectFilled(b0, b1, white, bw * 0.3f, lmb ? ImDrawFlags_RoundCornersTopLeft : ImDrawFlags_RoundCornersTopRight);
            }
            dl->AddLine(ImVec2(m.x - bw / 2, split), ImVec2(m.x + bw / 2, split), white, seam);
            dl->AddLine(ImVec2(m.x, top), ImVec2(m.x, split), white, seam);
            if (move) {  // an arrow on each side
                float r = h * 0.11f, g = h * 0.05f;
                auto tri = [&](ImVec2 tip, float dx, float dy) {
                    dl->AddTriangleFilled(tip, ImVec2(tip.x - dx * r * 1.5f - dy * r, tip.y - dy * r * 1.5f - dx * r),
                                          ImVec2(tip.x - dx * r * 1.5f + dy * r, tip.y - dy * r * 1.5f + dx * r), gold);
                };
                tri(ImVec2(m.x, top - g - r * 1.5f), 0, -1), tri(ImVec2(m.x, top + bh + g + r * 1.5f), 0, 1);
                tri(ImVec2(m.x - bw / 2 - g - r * 1.5f, m.y), -1, 0), tri(ImVec2(m.x + bw / 2 + g + r * 1.5f, m.y), 1, 0);
            }
            return w;
        }
        // a key: a gold cap, its name (or arrow) in white
        int arrow = !strcmp(tok, "Left") ? 0 : !strcmp(tok, "Right") ? 1 : !strcmp(tok, "Up") ? 2 : !strcmp(tok, "Down") ? 3 : -1;
        float fs = h * 0.6f, tw = arrow >= 0 ? 0 : f->CalcTextSizeA(fs, FLT_MAX, 0, tok).x, w = arrow >= 0 ? h : fmaxf(tw + h * 0.5f, h);
        dl->AddRectFilled(at, ImVec2(at.x + w, at.y + h), gold, h * 0.22f);
        ImVec2 m(at.x + w * 0.5f, at.y + h * 0.5f);
        if (arrow >= 0) {
            float q = h * 0.22f, k = q * 0.7f;
            ImVec2 t0, t1, t2;
            if (arrow == 0) t0 = ImVec2(m.x - q, m.y), t1 = ImVec2(m.x + k, m.y - q), t2 = ImVec2(m.x + k, m.y + q);
            else if (arrow == 1) t0 = ImVec2(m.x + q, m.y), t1 = ImVec2(m.x - k, m.y + q), t2 = ImVec2(m.x - k, m.y - q);
            else if (arrow == 2) t0 = ImVec2(m.x, m.y - q), t1 = ImVec2(m.x + q, m.y + k), t2 = ImVec2(m.x - q, m.y + k);
            else t0 = ImVec2(m.x, m.y + q), t1 = ImVec2(m.x - q, m.y - k), t2 = ImVec2(m.x + q, m.y - k);
            dl->AddTriangleFilled(t0, t1, t2, white);
        } else
            dl->AddText(f, fs, ImVec2(m.x - tw * 0.5f, m.y - fs * 0.5f), white, tok);
        return w;
    }
    // the keyboard: a key cap; arrows and Enter as pictures
    int arrow = !strcmp(tok, "Left") ? 0 : !strcmp(tok, "Right") ? 1 : !strcmp(tok, "Up") ? 2 : !strcmp(tok, "Down") ? 3 : -1;
    bool enter = !strcmp(tok, "Enter");
    float fs = h * 0.62f, tw = arrow >= 0 ? 0 : f->CalcTextSizeA(fs, FLT_MAX, 0, tok).x;
    float w = arrow >= 0 ? h : fmaxf(tw + h * 0.56f + (enter ? h * 0.62f : 0), h);
    ImVec2 p1(at.x + w, at.y + h);
    dl->AddRectFilled(ImVec2(at.x, at.y + h * 0.08f), p1, IM_COL32(236, 236, 240, 70), h * 0.2f);  // (the cap's side, below)
    dl->AddRectFilled(at, ImVec2(p1.x, p1.y - h * 0.1f), theme_u32(kSurfaceHoverV), h * 0.2f);
    dl->AddRect(at, ImVec2(p1.x, p1.y - h * 0.1f), theme_u32(kTextV, 0.35f), h * 0.2f, 0, fmaxf(1, scale));
    ImVec2 m(at.x + w * 0.5f, at.y + h * 0.45f);
    if (arrow >= 0) {
        float q = h * 0.2f, k = q * 0.7f;
        ImVec2 t0, t1, t2;
        if (arrow == 0) t0 = ImVec2(m.x - q, m.y), t1 = ImVec2(m.x + k, m.y - q), t2 = ImVec2(m.x + k, m.y + q);
        else if (arrow == 1) t0 = ImVec2(m.x + q, m.y), t1 = ImVec2(m.x - k, m.y + q), t2 = ImVec2(m.x - k, m.y - q);
        else if (arrow == 2) t0 = ImVec2(m.x, m.y - q), t1 = ImVec2(m.x + q, m.y + k), t2 = ImVec2(m.x - q, m.y + k);
        else t0 = ImVec2(m.x, m.y + q), t1 = ImVec2(m.x - q, m.y - k), t2 = ImVec2(m.x + q, m.y - k);
        dl->AddTriangleFilled(t0, t1, t2, kText);
    } else {
        dl->AddText(f, fs, ImVec2(enter ? at.x + h * 0.28f : m.x - tw * 0.5f, m.y - fs * 0.5f), kText, tok);
        if (enter) {  // the return arrow: down, then left
            float x1 = p1.x - h * 0.3f, x0 = x1 - h * 0.34f, y0 = m.y - h * 0.18f, y1 = m.y + h * 0.1f, q = h * 0.11f;
            dl->AddLine(ImVec2(x1, y0), ImVec2(x1, y1), kText, th * 0.8f);
            dl->AddLine(ImVec2(x1, y1), ImVec2(x0, y1), kText, th * 0.8f);
            dl->AddTriangleFilled(ImVec2(x0 - q * 0.6f, y1), ImVec2(x0 + q, y1 - q), ImVec2(x0 + q, y1 + q), kText);
        }
    }
    return w;
}
// One hint: its icons (the key string's parts, "LB / RB" -> two icons), then what they do.
static void key_cap(ImDrawList *dl, ImVec2 &at, const char *key, const char *what, float scale) {
    ImGuiContext *g = ImGui::GetCurrentContext();
    bool pad = hint_force() >= 0 ? hint_force() < 3 : g->NavInputSource == ImGuiInputSource_Gamepad;
    int fam = !pad ? 0 : hint_force() >= 0 ? hint_force() : input_pad_family();
    ImFont *f = ImGui::GetFont();
    float fs = ImGui::GetFontSize() * 0.8f, h = fs + 10 * scale;
    char buf[64];
    snprintf(buf, sizeof buf, "%s", key);
    for (char *t = buf; t && *t;) {
        char *sep = strstr(t, " / ");
        if (sep) *sep = 0;
        at.x += hint_icon(dl, at, h, t, pad, fam, scale) + (sep ? 5 * scale : 0);
        t = sep ? sep + 3 : NULL;
    }
    ImVec2 ws = f->CalcTextSizeA(fs, FLT_MAX, 0, tr(what));
    dl->AddText(f, fs, ImVec2(at.x + 8 * scale, at.y + (h - fs) * 0.5f), g_theme->game ? theme_u32(g_theme->footer_ink) : kTextDim, tr(what));
    at.x += 8 * scale + ws.x + 26 * scale;
}
// mode: 0 the menu in game, 1 the start page's settings, 2 the start page's home (Play / Settings / Exit)
void menu_hint_bar(float scale, int mode);
static void hint_bar(float scale, bool in_game) { menu_hint_bar(scale, in_game ? 0 : 1); }
void menu_hint_bar(float scale, int mode) {
    ImGuiContext *g = ImGui::GetCurrentContext();
    bool pad = hint_force() >= 0 ? hint_force() < 3 : g->NavInputSource == ImGuiInputSource_Gamepad;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImVec2 at = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x;
    if (g_theme->game) {  // the game's footer: white to the screen's edges under a gold line, its hints on the right
        ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
        dl->AddRectFilled(ImVec2(wp.x, at.y + 2 * scale), ImVec2(wp.x + ws.x, wp.y + ws.y), theme_u32(g_theme->footer));
        dl->AddRectFilled(ImVec2(wp.x, at.y), ImVec2(wp.x + ws.x, at.y + fmaxf(2, 4 * scale)), theme_u32(g_theme->footer_ink));
    } else
        dl->AddLine(ImVec2(at.x, at.y + 4 * scale), ImVec2(at.x + w, at.y + 4 * scale), theme_u32(kLineV), fmaxf(1, scale));
    at.y += 14 * scale;
    const char *back = g_sidebar_focused || !g->NavCursorVisible ? (mode == 0 ? "Close" : "Back") : "Back";
    auto hints = [&](ImDrawList *to, ImVec2 &at) {
        if (mode == 2) {  // (home: the buttons only)
            int fam = hint_force() >= 0 && hint_force() < 3 ? hint_force() : input_pad_family();
            if (pad) key_cap(to, at, fam == 2 ? "Cross" : "A", "Select", scale), key_cap(to, at, fam == 2 ? "Options" : fam == 1 ? "Menu" : "Plus", "Play", scale);
            else key_cap(to, at, "Up / Down", "Move", scale), key_cap(to, at, "Enter", "Select", scale);
        } else if (pad) {
            int fam = hint_force() >= 0 && hint_force() < 3 ? hint_force() : input_pad_family();
            const char *ok = fam == 2 ? "Cross" : "A", *no = fam == 2 ? "Circle" : "B";
            const char *lr = fam == 2 ? "L1 / R1" : fam == 1 ? "LB / RB" : "L / R";
            key_cap(to, at, lr, "Category", scale);
            key_cap(to, at, ok, "Select", scale);
            key_cap(to, at, no, back, scale);
        } else {
            key_cap(to, at, "Q / E", "Category", scale);
            key_cap(to, at, "Enter", "Select", scale);
            key_cap(to, at, "Left / Right", "Change", scale);
            key_cap(to, at, "Esc", back, scale);
        }
    };
    if (g_theme->game) {  // (on the right: measured first - by the last frame's width the first frame's began off the edge)
        ImDrawList probe(ImGui::GetDrawListSharedData());
        probe._ResetForNewFrame();
        probe.PushClipRectFullScreen();
        probe.PushTextureID(ImGui::GetIO().Fonts->TexID);
        ImVec2 m(0, 0);
        hints(&probe, m);
        at.x += fmaxf(0, w - (m.x - 14 * scale));
    }
    hints(dl, at);
    ImGui::Dummy(ImVec2(w, hint_bar_height(scale)));
}

void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool, void (*prelaunch)(float)) {
    ImFont *f0 = g_font, *f1 = g_font_big;
    g_font = font, g_font_big = font_big;
    ImGuiStyle saved = ImGui::GetStyle();  // the menu's look (another UI may have its own style)
    style_init();
    ImGui::GetStyle().ScaleAllSizes(scale);
    tabs_body(scale, prelaunch);
    ptbr_dialog(scale);
    quit_dialog(scale);  // (the configuration page before the game shows the Quit tab too - #133)
    ImGui::GetStyle() = saved;
    g_font = f0, g_font_big = f1;
}

// ---- the performance overlay: rows of a coloured label and up to three values, the frame time graph, then the
// hardware's names, the upscaler and resolution, and Mario's position. Each part has its switch (Performance tab).
#ifdef _WIN32  // (the temporal upscalers are Windows only)
extern "C" bool vk_temporal_enabled(void);
extern "C" bool vk_fsr4_available(void);
#endif
extern "C" float vk_display_frame_ms(void);
#define PERF_COLS 18.6f  // the overlay's width in font heights

static void perf_row(const char *label, ImVec4 color, const char *a, const char *b, const char *c) {
    float em = ImGui::GetFontSize(), x0 = ImGui::GetCursorPosX();
    ImGui::TextColored(color, "%s", label);
    if (a) { ImGui::SameLine(x0 + em * 3.3f); ImGui::TextUnformatted(a); }
    if (b) { ImGui::SameLine(x0 + em * 7.5f); ImGui::TextUnformatted(b); }
    if (c) { ImGui::SameLine(x0 + em * 12.1f); ImGui::TextUnformatted(c); }
}

// "43%" / "40 C": the value with its unit, or "-" where this PC doesn't tell
static const char *perf_num(char *buf, size_t n, int v, const char *unit) {
    if (v < 0) return "-";
    snprintf(buf, n, "%d%s", v, unit);
    return buf;
}

static void draw_performance(void) {
    // (the menu's look, theme.h: the labels dim white, the values white)
    const ImVec4 green = kTextDimV, blue = kTextDimV, pink = kTextDimV, white = kTextDimV;
    const ImVec4 dim = kTextDimV;
    char a[48], b[48], c[48];
    float em = ImGui::GetFontSize();
    // frame times of the last 180 presents
    static float times[180];
    static int at, filled;
    float dt = ImGui::GetIO().DeltaTime * 1000.0f;
    float shown = vk_display_frame_ms();  // (the display's own spacing where the driver reports it: pacing.c)
    if (shown > 0) dt = shown;
    times[at] = dt, at = (at + 1) % 180;
    if (filled < 180) filled++;
    float worst = 0, sum = 0, recent = 0;
    int n_recent = 0;
    for (int i = 0; i < filled; i++) {
        float t = times[(at - 1 - i + 360) % 180];
        if (t > worst) worst = t;
        sum += t;
        if (recent < 500.0f) recent += t, n_recent++;  // (the average over the last half second)
    }
    float ms = n_recent ? recent / n_recent : 0;
#ifndef __APPLE__
    VulkanOverlayStats s = vk_overlay_stats();
    if (g_settings.overlay_gpu) {
        char t[16], w[16];
        perf_row("GPU", green, perf_num(a, sizeof a, s.gpu_usage, "%"), perf_num(t, sizeof t, s.gpu_temp_c, " C"),
                 perf_num(w, sizeof w, s.gpu_power_w, " W"));
        if (s.vram_budget_mib) {
            snprintf(a, sizeof a, "%.2f GB", s.vram_mib / 1024.0);
            snprintf(b, sizeof b, "/ %.1f GB", s.vram_budget_mib / 1024.0);
            perf_row("VRAM", green, a, b, s.gpu_clock_mhz > 0 ? perf_num(c, sizeof c, s.gpu_clock_mhz, " MHz") : NULL);
        }
    }
    if (g_settings.overlay_cpu) {
        char t[16];
        if (s.game_cpu_usage >= 0) snprintf(c, sizeof c, "game %d%%", s.game_cpu_usage);
        perf_row("CPU", blue, perf_num(a, sizeof a, s.cpu_usage, "%"), perf_num(t, sizeof t, s.cpu_temp_c, " C"),
                 s.game_cpu_usage >= 0 ? c : NULL);
    }
    if (g_settings.overlay_ram && s.ram_total_mib) {
        snprintf(a, sizeof a, "%.1f GB", s.ram_used_mib / 1024.0);
        snprintf(b, sizeof b, "/ %.1f GB", s.ram_total_mib / 1024.0);
        snprintf(c, sizeof c, "game %.1f GB", s.game_ram_mib / 1024.0);
        perf_row("RAM", pink, a, b, s.game_ram_mib ? c : NULL);
    }
#endif
    if (ms > 0) {
        snprintf(a, sizeof a, "%.0f", 1000.0f / ms);
        snprintf(b, sizeof b, "%.1f ms", ms);
        snprintf(c, sizeof c, "max %.1f ms", worst);
        perf_row("FPS", white, a, b, c);
    } else perf_row("FPS", white, "-", NULL, NULL);
    if (g_settings.overlay_graph) {
        // the frame times as a line: flat when every frame takes as long, a spike at a hitch
        ImGui::Dummy(ImVec2(0, em * 0.25f));
        ImVec2 p = ImGui::GetCursorScreenPos(), size(em * PERF_COLS, em * 2.2f);
        ImDrawList *dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), theme_u32(kSurfaceV), em * 0.3f);
        dl->AddRect(p, ImVec2(p.x + size.x, p.y + size.y), theme_u32(kLineV), em * 0.3f);
        float top = filled ? sum / filled * 2.0f : 33.4f;
        if (top < worst * 1.1f) top = worst * 1.1f;
        if (top < 1) top = 1;
        ImVec2 pts[180];
        float pad = em * 0.6f;
        for (int i = 0; i < filled; i++) {
            float t = times[(at - filled + i + 360) % 180];
            pts[i] = ImVec2(p.x + pad + (size.x - 2 * pad) * (filled > 1 ? (float)i / (filled - 1) : 0),
                            p.y + size.y - pad * 0.5f - (size.y - pad) * (t / top));
        }
        if (filled > 1) dl->AddPolyline(pts, filled, IM_COL32(235, 235, 235, 230), 0, em * 0.07f < 1 ? 1 : em * 0.07f);
        ImGui::Dummy(size);
        ImGui::Dummy(ImVec2(0, em * 0.15f));
    } else ImGui::Dummy(ImVec2(em * PERF_COLS, 0));  // (the overlay keeps its width)
#ifndef __APPLE__
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + em * PERF_COLS);
    if (g_settings.overlay_hardware) {
        if (s.gpu_name && *s.gpu_name) ImGui::TextColored(dim, "%s", s.gpu_name);
        if (s.cpu_name && *s.cpu_name) ImGui::TextColored(dim, "%s", s.cpu_name);
    }
    if (g_settings.overlay_render) {
        const char *up = g_settings.res_mode == RES_MATCH || g_settings.res_mode == RES_DISPLAY ? "Native"
                       : g_settings.upscaler == UPSCALE_FSR1 ? "FSR 1" : "Bilinear";
        const char *aa = g_settings.antialias == AA_SMAA ? "SMAA" : g_settings.antialias == AA_FXAA ? "FXAA" : "Off";
#ifndef __APPLE__  // (temporal upscaling: Windows, and FSR 2 on Linux)
        char name[48];
        if (vk_temporal_enabled()) {
            static const char *const modes[DLSS_MODE_COUNT] = {"", "Native AA", "Quality", "Balanced", "Performance"};
            int backend = g_settings.temporal_backend, mode = *settings_temporal_mode();
            const char *tech = "DLSS";
            if (backend == TEMPORAL_XESS) tech = "XeSS";
#ifdef _WIN32
            else if (backend == TEMPORAL_FSR4) tech = vk_fsr4_available() ? "FSR 4" : "FSR 3.1";
#endif
            else if (backend == TEMPORAL_FSR3) tech = "FSR 3.1";
            else if (backend == TEMPORAL_FSR2) tech = "FSR 2";
            if (mode < 0 || mode >= DLSS_MODE_COUNT) mode = 0;
            snprintf(name, sizeof name, "%s %s", tech, backend == TEMPORAL_DLSS && mode == DLSS_DLAA ? "DLAA" : modes[mode]);
            up = name, aa = "Temporal";
        }
#endif
        ImGui::TextColored(dim, tr_fmt("Upscaler: %s | Anti-aliasing: %s"), up, aa);
        if (s.render_w && s.out_w) ImGui::TextColored(dim, "%u x %u -> %u x %u", s.render_w, s.render_h, s.out_w, s.out_h);
    }
    ImGui::PopTextWrapPos();
    float pos[3];
    if (g_settings.overlay_position && odyssey_player_position(pos))  // (in metres: the game's units are centimetres)
        ImGui::Text("X %.1f  Y %.1f  Z %.1f", pos[0] / 100.0f, pos[1] / 100.0f, pos[2] / 100.0f);
#endif
}
// (the game's look) the game's own sounds for what this frame did: the cursor moved, something was pressed, or a
// setting changed under left / right
static void game_look_sounds(void) {
    ImGuiContext *g = ImGui::GetCurrentContext();
    static ImGuiID nav;
    static int tab, frame;
    static Settings was;
    int now = ImGui::GetFrameCount(), which = 0;
    if (frame == now - 1) {  // (not the first frame it's open)
        if (g->ActiveIdIsJustActivated || (g->NavActivateId && g->NavActivateId == g->NavId && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false)))
            which = SOUND_DECIDE;
        else if ((g->NavCursorVisible && g->NavId != nav) || g_tab != tab || memcmp(&was, &g_settings, sizeof was)) which = SOUND_CURSOR;
    }
    static int quiet;  // (no second sound for the same press: as it opens, on its release, or as the cursor settles)
    if (frame != now - 1) quiet = now + 12;
    nav = g->NavId, tab = g_tab, frame = now;
    memcpy(&was, &g_settings, sizeof was);
    if (!which || now < quiet) return;
    quiet = now + (which == SOUND_DECIDE ? 12 : 3);
    odyssey_options_sound(which);
}

// Opened from the game's Options (#130), drawn as the game's own pages: first its list of categories - the menu's tabs,
// in the same order - as the Options list; each opens a page as the game's Controls page with every setting of that
// tab: its title and hairline, the rows in the game's font under grey section bars, the selected row's description
// under them, the white footer. The rows are the menu's own (opt_native: the same code, applied and saved the same
// way). B goes back a page; F1 opens the whole menu (on that tab).
extern "C" int kbprompts_style(void);  // nvn/kbprompts.c: the game's prompts (0 its own, 1 keyboard, 2 Xbox, 3 PlayStation)
static void page_buttons(float scale) {  // (apart from Controls: the game's list has room for a hundred rows)
    if (feed_on()) { controls_feed(); return; }
    opt_begin("##buttons", scale);
    opt_section("Buttons for shake, spin throw and screenshot");
    controls_actions_draw();
    opt_section("Controls");
    controls_bindings_draw(scale);
    opt_end();
}
static const struct NativeCat { const char *name; int tab; void (*page)(float); } k_native_cats[] = {
    {"Display", 0, [](float) { tab_display(); }}, {"Graphics", 3, [](float) { tab_graphics(); }},
    {"Performance", 4, [](float) { tab_performance(); }}, {"Audio", 1, [](float) { tab_audio(); }},
    {"Controls", 8, [](float) { tab_about(); }}, {"Buttons and keys", 8, page_buttons}, {"Mods & Online", 2, tab_mods},
    {"System", 9, tab_system}};
static int native_cat_tab(int cat) { return k_native_cats[cat].tab; }
const char *native_cat_name(int cat) { return k_native_cats[cat].name; }
int native_cat_count(void) { return (int)(sizeof k_native_cats / sizeof *k_native_cats); }
bool native_cat_rows(int cat) { return cat >= 0 && cat < native_cat_count(); }
void native_cat_run(int cat) { k_native_cats[cat].page(1); }
static void native_page(float scale) {
    ImGuiIO &io = ImGui::GetIO();
    ImGuiContext *g = ImGui::GetCurrentContext();
    // (sized by the height, and by the width on a window narrower than about 4:3: every shape fits, centred)
    float W = io.DisplaySize.x, H = io.DisplaySize.y, u = fminf(H / 720.0f, W / 1000.0f);
    static int last_frame = -10, shown = -2, came_from = -1;
    bool opened = ImGui::GetFrameCount() - last_frame > 1;
    last_frame = ImGui::GetFrameCount();
    // the game's motion: the whole page fades in over its Options (and out at the end); a page slides in from the right
    // going in, from the left coming back; Reduce menu animations: none
    static float fade, slide, dir;
    static bool closing;
    static bool single;  // (one category: back closes it)
    if (opened) {
        int only = g_native_single.exchange(-1);
        single = only >= 0;
        g_native_cat = only, shown = -2, came_from = -1, fade = 0, closing = false;
    }
    int cat = g_native_cat.load();
    bool first = cat != shown;  // (this page's first frame: the cursor on its first row, or back on its category)
    if (first) slide = 0, dir = opened ? 0.5f : cat >= 0 ? 1.0f : -1.0f;
    shown = cat;
    {
        bool still = g_settings.reduce_motion;
        float dt = fminf(io.DeltaTime, 0.05f);
        fade = still ? (closing ? 0.0f : 1.0f) : fminf(1, fmaxf(0, fade + (closing ? -dt / 0.14f : dt / 0.16f)));
        slide = still ? 1.0f : fminf(1, slide + dt / 0.22f);
        if (closing && fade <= 0) { closing = false; set_open(false); return; }
    }
    float ease = 1 - (1 - slide) * (1 - slide) * (1 - slide), shift = (1 - ease) * 70 * u * dir;
    // The panel is whole from the first frame to the last: only the page on it fades. Faded with the page, the game's
    // Options rows, its title and the picture behind showed through for a few frames - a ghost of the other screen
    // under the new one, each time PC Settings opened or closed (Deck, 2026-12-12).
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, theme_u32(kPanelV));  // (the Options list under it hidden)
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(io.DisplaySize, ImGuiCond_Always);
    if (opened) ImGui::SetNextWindowFocus();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, fmaxf(0.01f, fade));
    ImGui::Begin("##native", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                       ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar(3);
    ImFont *font = g_game_font ? g_game_font : g_menu_font, *big = g_game_font_big ? g_game_font_big : g_menu_font_big;
    ImGui::PushFont(font);
    float base = ImGui::GetFontSize();
    ImDrawList *dl = ImGui::GetWindowDrawList();
    // the title, its hairline and the game's gear
    dl->AddText(big, 40 * u, ImVec2(60 * u + shift * 0.5f, 31 * u), theme_u32(kTextV, ease), cat < 0 ? tr("PC Settings") : tr(k_native_cats[cat].name));
    dl->AddLine(ImVec2(0, 86 * u), ImVec2(W, 86 * u), theme_u32(kLineV), fmaxf(1, u));
    {   // the game's gear (as its Options page's, #130): eight square teeth on a thick ring, a thinner ring inside
        ImVec2 c(W - 80 * u, 54 * u);
        ImU32 col = theme_u32(kTextV, 0.16f);
        for (int k = 0; k < 8; k++) {
            float a = k * 3.14159265f / 4 + 3.14159265f / 8, ca = cosf(a), sa = sinf(a);
            auto at = [&](float r, float t) { return ImVec2(c.x + ca * r - sa * t, c.y + sa * r + ca * t); };
            ImVec2 q[4] = {at(15.5f * u, -3.6f * u), at(20.5f * u, -2.8f * u), at(20.5f * u, 2.8f * u), at(15.5f * u, 3.6f * u)};
            dl->AddConvexPolyFilled(q, 4, col);
        }
        dl->AddCircle(c, 13.6f * u, col, 40, 5.0f * u);
        dl->AddCircle(c, 7.4f * u, col, 32, 2.6f * u);
    }
    // the rows: a column in the middle, as wide as the game's (narrower on a narrow window); the list of categories
    // narrower, also in the middle (owner 2026-12-11)
    float foot = 58 * u, desc_h = 76 * u, lw = fminf(820 * u, W - 140 * u), lx = (W - lw) * 0.5f, ly = 100 * u, margin = 50 * u;
    if (cat < 0) lw = fminf(420 * u, W - 140 * u), lx = (W - lw) * 0.5f, ly = 120 * u;
    ImGui::SetCursorScreenPos(ImVec2(lx - margin + shift, ly));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, fmaxf(0.01f, fade * ease));
    ImGui::BeginChild(cat < 0 ? "##nlist" : "##npage", ImVec2(lw + margin, H - foot - desc_h - ly), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NavFlattened);
    if (first) ImGui::SetScrollY(0);
    ImGui::SetWindowFontScale(27 * u / base);
    ImGui::Indent(margin);
    opt_native(true);
    int pick = -1;
    if (cat < 0) {
        opt_begin("##native_list", ImGui::GetFontSize() / 34);
        for (int i = 0; i < (int)(sizeof k_native_cats / sizeof *k_native_cats); i++) {
            if (first && i == (came_from >= 0 ? came_from : 0)) opt_focus_next();
            if (opt_action(k_native_cats[i].name, "", "")) pick = i;
        }
        opt_end();
    } else {
        if (first) opt_focus_first(true);
        k_native_cats[cat].page(ImGui::GetFontSize() / 34);
    }
    opt_native(false);
    ImGui::Dummy(ImVec2(0, 10 * u));
    ImGui::EndChild();
    ImGui::PopStyleVar();
    // the selected row's description (its first paragraph) - or the settings waiting for a restart
    {
        std::string d = cat < 0 ? std::string() : opt_native_desc();
        size_t cut = d.find("\n\n");
        if (cut != std::string::npos) d.resize(cut);
        char pend_summary[256] = "";
        int pend = settings_pending_restarts(pend_summary, sizeof pend_summary);
        char msg[360] = "";
        if (pend > 0)
            snprintf(msg, sizeof msg, pend == 1 ? tr_fmt("%d setting needs a restart to apply (%s)")
                                                : tr_fmt("%d settings need a restart to apply (%s)"), pend, pend_summary);
        float y = H - foot - desc_h + 14 * u, dw = fminf(820 * u, W - 140 * u);  // (a gap under a part-shown last row)
        dl->AddText(font, 19 * u, ImVec2((W - dw) * 0.5f, y), pend > 0 ? theme_u32(kWarnV) : kTextDim, pend > 0 ? msg : d.c_str(), NULL, dw);
    }
    // the footer: white under a gold line, its hints on the right
    dl->AddRectFilled(ImVec2(0, H - foot), ImVec2(W, H), theme_u32(g_theme->footer));
    dl->AddRectFilled(ImVec2(0, H - foot), ImVec2(W, H - foot + 3 * u), theme_u32(g_theme->footer_ink));
    {
        ImGui::SetWindowFontScale((g_theme->game ? 33 : 28) * u / base);  // (the game's footer words' size)
        bool pad = hint_force() >= 0 ? hint_force() < 3 : g->NavInputSource == ImGuiInputSource_Gamepad;
        int fam = hint_force() >= 0 && hint_force() < 3 ? hint_force() : input_pad_family();
        float hh = ImGui::GetFontSize() * 0.8f + 10 * scale;
        const char *act = cat < 0 ? "Select" : "Change";
        // (the buttons by the game's prompts: the game's A and B are its right and bottom buttons, so with Xbox or
        // PlayStation prompts they show as B / A or Circle / Cross, as the game's own footer under this page does)
        int st = kbprompts_style();
        if (st == 1) st = fam == 1 ? 2 : fam == 2 ? 3 : 0;  // (keyboard prompts, a controller in hand: its own)
        auto name = [&](int b) {
            bool east = b == SDL_GAMEPAD_BUTTON_EAST, south = b == SDL_GAMEPAD_BUTTON_SOUTH;
            if (st == 3 && (east || south)) return east ? "Circle" : "Cross";
            if (st == 2 && (east || south)) return east ? "B" : "A";
            return b == g_bind_pad[BIND_A] ? "A" : "B";  // (the game's own names)
        };
        auto hints = [&](ImDrawList *to, ImVec2 &at) {
            if (pad) key_cap(to, at, name(g_bind_pad[BIND_A]), act, scale), key_cap(to, at, name(g_bind_pad[BIND_B]), "Back", scale);
            else if (g_theme->game) {  // (the game's own keyboard and mouse prompts, as its menus show them: #130)
                key_cap(to, at, "MouseMove", "Select", scale);
                if (cat >= 0) key_cap(to, at, "Left / Right", "Change", scale);
                key_cap(to, at, "F1", "All settings", scale), key_cap(to, at, "RMB", "Back", scale);
                if (cat < 0) key_cap(to, at, "LMB", "Confirm", scale);
            } else key_cap(to, at, cat < 0 ? "Enter" : "Left / Right", act, scale), key_cap(to, at, "F1", "All settings", scale),
                 key_cap(to, at, "Esc", "Back", scale);
        };
        // measured first, then drawn from the right edge (by the last frame's width, the first frame's hints began at
        // the edge - one cut-off "Select" as the page opened - and a change of device put them a frame out of place)
        ImDrawList probe(ImGui::GetDrawListSharedData());
        probe._ResetForNewFrame();
        probe.PushClipRectFullScreen();
        probe.PushTextureID(ImGui::GetIO().Fonts->TexID);
        ImVec2 m(0, 0);
        hints(&probe, m);
        ImVec2 at(W - 40 * u - (m.x - 26 * scale), H - foot + (foot - hh) * 0.5f + 1 * u);
        hints(dl, at);
        ImGui::SetWindowFontScale(1);
    }
    quit_dialog(scale);
    ptbr_dialog(scale);
    if (closing) {}  // (fading out: nothing more)
    else if (pick >= 0) g_native_cat = pick;  // (its page from the next frame)
    else if (!opened && !first && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) && !ui_text_busy() && !g_quit_prompt.load() &&
             (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
              ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {  // (a right click: back, as in the game's menus)
        odyssey_options_sound(SOUND_CANCEL);
        if (cat < 0 || single) closing = true, g_game_look = false;  // (fades out, then closes - its sound now, not again at the close)
        else came_from = cat, g_native_cat = -1;  // (back to the list, on that category)
    }
    if (!closing) game_look_sounds();
    ImGui::PopFont();
    ImGui::End();
    ImGui::PopStyleVar();
}

#ifdef __APPLE__
void menu_render(id<MTLDevice> dev, id<MTLCommandBuffer> cb, id<MTLTexture> target) {
    const double tw = target.width, th = target.height;
#else
void menu_render(void *cmd, uint32_t target_w, uint32_t target_h) {
    const double tw = target_w, th = target_h;
#endif
    bool open = g_open.load(), setup = g_setup.load();
    bool kbd = g_kbd.load() == 1, note = g_note.load() == 1;
    {   // the game's own settings pages (game_page.h): their rows, worked out here
        static bool was_up;
        bool up = game_page_up();
        if (up || was_up) {
#ifdef __APPLE__
            if (!g_inited) init(dev);
#else
            if (!g_inited) init();
#endif
            ImGui::SetCurrentContext(g_ctx);
            game_page_feed();
        }
        was_up = up;
    }
    if (!open && !kbd && !note && !setup && !menu_stats_visible()) {
        if (g_inited) { pthread_mutex_lock(&q_lock); q_events.clear(); pthread_mutex_unlock(&q_lock); }
        return;
    }
#ifdef __APPLE__
    if (!g_inited) init(dev);
#else
    if (!g_inited) init();
#endif
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)tw, (float)th);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    io.MouseDrawCursor = open && !setup && g_draw_mouse_cursor.load();
    static double last;
    double now = SDL_GetTicksNS() / 1e9;
    io.DeltaTime = last > 0 && now > last ? (float)(now - last) : 1.0f / 60;
    last = now;
    drain_events(io);
    // fonts are built at 34/56 px for a ~1080 px tall output; scale to the window. The menu and overlays at 68% of
    // that (a menu over about 40% of the game's picture); the installer page at full size.
    extern bool setup_config_shown(void);  // (the configuration page: the menu's tabs, a little larger than in play)
    float scale = (float)(th / 1080.0) * (setup ? (setup_config_shown() ? 0.8f : 1.0f) : 0.68f);
    if (scale < 0.45f) scale = 0.45f;
    io.FontGlobalScale = scale;

#ifdef __APPLE__
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = target;
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
#endif
    // spacing/rounding follow the output size too (style tuned for 1080 p)
    static ImGuiStyle base;
    static float style_scale = -1;
    if (style_scale < 0) base = ImGui::GetStyle();
    if (fabsf(style_scale - scale) > 0.01f) {
        ImGui::GetStyle() = base;
        ImGui::GetStyle().ScaleAllSizes(scale);
        // (ScaleAllSizes rounds the pointer's scale down to a whole number: 0 below a 1.5x scale, so on a 1080p or
        // 1440p screen the menu's pointer was drawn at size 0 - #5, #11. Its size follows the screen, never below 1.)
        ImGui::GetStyle().MouseCursorScale = fmaxf(1.0f, scale / 0.68f);
        style_scale = scale;
    }
    // Dark mode, changed at once; the game's own page and its exit question keep the game's light look
    if (theme_pick(open && !setup && (g_native_page.load() || g_quit_only.load()))) {
        style_colors(base);
        style_colors(ImGui::GetStyle());
    }
#ifdef __APPLE__
    ImGui_ImplMetal_NewFrame(rp);
#else
    ImGui_ImplVulkan_NewFrame();
#endif
    ImGui::NewFrame();

    if (setup) {
        setup_draw(scale, g_menu_font, g_menu_font_big);
        osk_draw(g_menu_font_big, scale);  // controller on-screen keyboard works on Start Screen and --configure too
        open = false;
    } else if (menu_stats_visible() && (!open || !g_settings.performance_overlay)) {
        bool advanced = g_settings.performance_overlay;
        float margin = 16 * scale;
        // the overlay's corner, size and background are the player's choice; the plain FPS counter stays top right
        int corner = advanced ? g_settings.overlay_corner : OVERLAY_TOP_RIGHT;
        bool right = corner == OVERLAY_TOP_RIGHT || corner == OVERLAY_BOTTOM_RIGHT;
        bool bottom = corner == OVERLAY_BOTTOM_RIGHT || corner == OVERLAY_BOTTOM_LEFT;
        static const float sizes[3] = {0.64f, 0.80f, 1.0f};
        ImGui::SetNextWindowPos(ImVec2(right ? io.DisplaySize.x - margin : margin, bottom ? io.DisplaySize.y - margin : margin),
                                ImGuiCond_Always, ImVec2(right ? 1 : 0, bottom ? 1 : 0));
        ImGui::SetNextWindowBgAlpha(advanced ? g_settings.overlay_opacity * 0.01f : 0.5f);
        const Theme *menu_theme = g_theme;
        if (advanced) {
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8 * scale, 3 * scale));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16 * scale, 12 * scale));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 12 * scale);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1 * scale);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 1));  // (black, as the menu: see-through by the opacity)
            g_theme = &k_theme_dark;  // (on black: light words whatever the menu's look; the light look's were hard to read)
            ImGui::PushStyleColor(ImGuiCol_Border, kLineV);
            ImGui::PushStyleColor(ImGuiCol_Text, kTextV);
        }
        ImGui::Begin("##fps", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::PushFont(g_menu_font);  // (the menu's font: Roboto Medium)
        ImGui::SetWindowFontScale(advanced ? sizes[g_settings.overlay_size >= 0 && g_settings.overlay_size <= 2 ? g_settings.overlay_size : 1] : 1.0f);
        if (advanced) draw_performance();
        else ImGui::Text("%.0f fps", io.Framerate);
        ImGui::PopFont();
        ImGui::End();
        if (advanced) { ImGui::PopStyleColor(3); ImGui::PopStyleVar(4); }
        g_theme = menu_theme;
    }

    if (!setup) {  // a new release found at start: a note in the corner for a few seconds (the menu's Updates page has it)
        static double shown_at = -1;
        UpdStatus us;
        updater_status(&us);
        if (us.state == UPD_AVAILABLE && shown_at < 0) shown_at = now;
        if (shown_at >= 0 && now - shown_at < 12 && !open) {
            float margin = 16 * scale;
            ImGui::SetNextWindowPos(ImVec2(margin, io.DisplaySize.y - margin), ImGuiCond_Always, ImVec2(0, 1));
            ImGui::SetNextWindowBgAlpha(0.85f);
            ImGui::Begin("##update_note", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                                    ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
            ImGui::PushFont(g_menu_font);
            ImGui::Text(tr_fmt("Update %s available"), us.latest);
            ImGui::PushStyleColor(ImGuiCol_Text, kTextDimV);
            ImGui::TextUnformatted(tr("F1 > Updates to install it"));
            ImGui::PopStyleColor();
            ImGui::PopFont();
            ImGui::End();
        }
    }

    static float menu_anim = 0.0f;
    static char search_buf[64] = "";
    static bool search_focus_req = false;
    if (!open) {
        menu_anim = 0.0f;
        if (search_buf[0]) { search_buf[0] = 0; opt_set_filter(""); }
    }
    if (open && (g_quit_only.load() || g_native_page.load())) g_hole_set = false;  // (no live picture: the game as it is)
    if (open && g_quit_only.load()) {  // (Exit Game: the question alone, the game dimmed under it)
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 110));
        // (larger than over the settings menu: alone over the game, in the game's font, at a size its menus read at)
        float big = fmaxf(scale, (float)(th / 720.0) * 0.62f);
        ImGuiStyle kept = ImGui::GetStyle();
        ImGui::GetStyle().ScaleAllSizes(big / scale);
        io.FontGlobalScale = big;
        ImGui::PushFont(g_game_font ? g_game_font : g_menu_font);
        quit_dialog(big);
        ImGui::PopFont();
        io.FontGlobalScale = scale;
        ImGui::GetStyle() = kept;
        if (!g_quit_prompt.load()) set_open(false);
    } else if (open && g_native_page.load()) {
        settings_capture_boot_state();
        native_page(scale);
    } else if (open) {
        settings_capture_boot_state();
        menu_anim = ui_damp(menu_anim, 1.0f, 18.0f);
        float slide_y = g_settings.reduce_motion ? 0.0f : (1.0f - menu_anim) * 14.0f * scale;
        // dim the game behind the menu - all but the live picture's window onto it (last frame's place)
        bool hole = g_hole_prev_set = g_hole_set;
        memcpy(g_hole_prev, g_hole, sizeof g_hole);
        g_hole_set = false;
        const float *H = g_hole_prev;
        auto around = [&](ImDrawList *dl, ImVec2 a, ImVec2 z, ImU32 col, float rr) {  // (a rectangle less the hole)
            if (!hole) { dl->AddRectFilled(a, z, col, rr); return; }
            dl->AddRectFilled(a, ImVec2(z.x, H[1]), col, rr, ImDrawFlags_RoundCornersTop);
            dl->AddRectFilled(ImVec2(a.x, H[3]), z, col, rr, ImDrawFlags_RoundCornersBottom);
            dl->AddRectFilled(ImVec2(a.x, H[1]), ImVec2(H[0], H[3]), col);
            dl->AddRectFilled(ImVec2(H[2], H[1]), ImVec2(z.x, H[3]), col);
        };
        around(ImGui::GetBackgroundDrawList(), ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, (int)(130 * menu_anim)), 0);
        float w = io.DisplaySize.x, h = io.DisplaySize.y;
        ImGui::SetNextWindowPos(ImVec2(0, slide_y), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, fmaxf(0.05f, menu_anim));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14 * scale, 10 * scale));
        ImGui::Begin("##menu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor();
        {
            ImVec2 wp = ImGui::GetWindowPos(), ws = ImGui::GetWindowSize();
            around(ImGui::GetWindowDrawList(), wp, ImVec2(wp.x + ws.x, wp.y + ws.y), theme_u32(kPanelV, 0.96f * menu_anim), 0);
        }
        ImFont *keep_big = g_font_big;
        bool game = g_theme->game;
        g_font_big = game && g_game_font ? g_game_bold_big : g_menu_font_big;  // (the heavier cut: drawn small here)
        ImGui::PushFont(game && g_game_font ? g_game_bold : g_menu_font);
        ImGui::PushFont(g_font_big);
        if (game) {  // (the name of the row it was opened from)
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 10 * scale);
            ImGui::TextUnformatted(tr("PC Settings"));
        } else {
            float lh = ImGui::GetFontSize(), sz = lh * 1.35f;
            ImVec2 lp = ImGui::GetCursorScreenPos();
            theme_logo(ImGui::GetWindowDrawList(), ImVec2(lp.x, lp.y + lh * 0.5f - sz * 0.5f), sz, IM_COL32(59, 196, 90, 255), 0);
            ImGui::Dummy(ImVec2(sz, lh));
            ImGui::SameLine(0, lh * 0.4f);
            ImGui::TextUnformatted(RT_APP_NAME);
        }
        ImGui::PopFont();
        {
            ImGui::SameLine(0, 14 * scale);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + (ImGui::GetFontSize() * 0.45f));
            ImGui::TextDisabled("%s", APP_VERSION);
        }
        // Quick Settings Search pill (Ctrl+F) right next to the close button
        if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_F, false)) search_focus_req = true;
        {
            float bx = 44 * scale;
            float sw = fminf(280 * scale, ImGui::GetWindowWidth() * 0.24f);
            ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx - sw - 14 * scale);
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 2 * scale);
            ImGui::SetNextItemWidth(sw);
            if (search_focus_req) { ImGui::SetKeyboardFocusHere(); search_focus_req = false; }
            ImGui::PushStyleColor(ImGuiCol_FrameBg, kSidebarV);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 8 * scale);
            ImGui::InputTextWithHint("##search", tr("Search (Ctrl+F)..."), search_buf, sizeof search_buf);
            ImGui::PopStyleVar();
            ImGui::PopStyleColor();
            opt_set_filter(search_buf);
        }
        {
            float bx = 44 * scale;
            ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx);
            ImVec2 p = ImGui::GetCursorScreenPos();
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            bool close = ImGui::InvisibleButton("##close", ImVec2(bx, bx));
            ImGui::PopStyleColor();
            bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
            ImU32 col = theme_u32(kTextV, hot ? 1.0f : 0.85f);
            float m = bx * 0.3f, t = (hot ? 3.0f : 2.4f) * scale * 1.5f;
            ImDrawList *dl = ImGui::GetWindowDrawList();
            if (hot) dl->AddRect(p, ImVec2(p.x + bx, p.y + bx), kAccent, 6 * scale, 0, 2 * scale);
            dl->AddLine(ImVec2(p.x + m, p.y + m), ImVec2(p.x + bx - m, p.y + bx - m), col, t);
            dl->AddLine(ImVec2(p.x + bx - m, p.y + m), ImVec2(p.x + m, p.y + bx - m), col, t);
            if (close) set_open(false);
        }
        ImGui::Separator();

        bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
        float hint_h = hint_bar_height(scale);
        ImGui::BeginChild("##body", ImVec2(0, -hint_h), ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened);
        tabs_body(scale, NULL);
        ImGui::EndChild();
        hint_bar(scale, true);
        ptbr_dialog(scale);
        quit_dialog(scale);
        if (!any_popup && !opt_dropdown_recent() && !typing && !ui_text_busy() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false))) {
            if (search_buf[0]) { search_buf[0] = 0; opt_set_filter(""); }
            else if (!g_sidebar_was && ImGui::GetCurrentContext()->NavCursorVisible) g_focus_tab = -100, g_focus_frames = 0;
            else set_open(false);
        }
        if (g_game_look.load()) game_look_sounds();
        ImGui::PopFont();
        g_font_big = keep_big;
        ImGui::End();
        ImGui::PopStyleVar();
        osk_draw(g_font_big, scale);  // (a text field activated with the controller)
    }
    ui_toast_draw(scale);

    if (kbd) keyboard_draw(io, scale);
    if (note && !open) notice_draw(io, scale);  // (the menu opened over it: the notice waits behind it)
    // A start-time download of SMOO-Plus finished: the updater's corner note, once, for 12 s - it applies at the next
    // start (Settings > Online has its status too). Drawn after the menu, so opening it shows the note; nothing here
    // takes the game's input or changes its present path.
    if (!setup) {
        static bool smoo_due;
        static double smoo_at = -1;
        if (!smoo_due && smoo_install_take_ready_notice()) smoo_due = true;
        if (smoo_due) {
            if (smoo_at < 0) smoo_at = now;
            if (now - smoo_at < 12) {
                float margin = 16 * scale;
                ImGui::SetNextWindowPos(ImVec2(margin, io.DisplaySize.y - margin - (open ? hint_bar_height(scale) : 0)),
                                        ImGuiCond_Always, ImVec2(0, 1));
                ImGui::SetNextWindowBgAlpha(0.85f);
                ImGui::Begin("##smoo_note", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                                  ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
                ImGui::PushFont(g_menu_font);
                ImGui::TextUnformatted(tr("SMOO-Plus is ready"));
                ImGui::PushStyleColor(ImGuiCol_Text, kTextDimV);
                ImGui::TextUnformatted(tr("It applies the next time the game starts"));
                ImGui::PopStyleColor();
                ImGui::PopFont();
                ImGui::End();
            } else {
                smoo_due = false, smoo_at = -1;
            }
        }
    }
    ImGui::Render();
    g_text_busy = open && ui_text_busy();
#ifdef __APPLE__
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    ImGui_ImplMetal_RenderDrawData(ImGui::GetDrawData(), cb, enc);
    [enc endEncoding];
#else
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)cmd);  // inside the window image's rendering
#endif
    g_drawn = true;
}
