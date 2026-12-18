// OdysseyPS5: the ImGui_ImplSDL3_* platform backend on the console, in place of third_party/imgui/backends/
// imgui_impl_sdl3.cpp (built against ps5/sdl3_ps5's SDL3).
//
// The console has no keyboard, mouse, cursor, clipboard owner or IME: the backend sets the display size (the display
// mode SDL_Vulkan_CreateSurface picked), the frame's delta time, the window's focus, and the DualSense pads as ImGui's
// gamepad (ImGuiKey_Gamepad*: Cross activates, Circle cancels, Triangle / Square the menu and text keys, the D-pad and
// left stick move, L1 / R1 tab, L2 / R2 the analog triggers), so a window ImGui drives through this backend can be used
// with a controller. (runtime/ui/menu.mm feeds its own input queue and only uses ImGui_ImplVulkan; this file is what
// IMGUI_OBJ's imgui_impl_sdl3.o is on the PS5.)
#include "imgui.h"
#ifndef IMGUI_DISABLE
#include "imgui_impl_sdl3.h"

#include <SDL3/SDL.h>
#include <string.h>

namespace {

constexpr int kMaxPads = 8;

struct BackendData {
    SDL_Window *window = nullptr;
    SDL_WindowID window_id = 0;
    Uint64 last_ns = 0;
    ImGui_ImplSDL3_GamepadMode mode = ImGui_ImplSDL3_GamepadMode_AutoFirst;
    SDL_Gamepad *pads[kMaxPads] = {};
    int npads = 0;
    bool pads_owned = true;  // (opened here: closed here)
    bool refresh_pads = true;
    char *clipboard = nullptr;
};

BackendData *data() { return ImGui::GetCurrentContext() ? (BackendData *)ImGui::GetIO().BackendPlatformUserData : nullptr; }

const char *get_clipboard(ImGuiContext *) {
    BackendData *bd = data();
    if (!bd) return "";
    if (bd->clipboard) SDL_free(bd->clipboard);
    bd->clipboard = SDL_GetClipboardText();
    return bd->clipboard ? bd->clipboard : "";
}
void set_clipboard(ImGuiContext *, const char *text) { SDL_SetClipboardText(text); }

void close_pads(BackendData *bd) {
    if (bd->pads_owned)
        for (int i = 0; i < bd->npads; i++) SDL_CloseGamepad(bd->pads[i]);
    bd->npads = 0;
}

void open_pads(BackendData *bd) {
    if (bd->mode == ImGui_ImplSDL3_GamepadMode_Manual) return;
    close_pads(bd);
    bd->pads_owned = true;
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n && bd->npads < kMaxPads; i++) {
        if (SDL_Gamepad *g = SDL_OpenGamepad(ids[i])) {
            bd->pads[bd->npads++] = g;
            if (bd->mode == ImGui_ImplSDL3_GamepadMode_AutoFirst) break;
        }
    }
    SDL_free(ids);
}

// One button / axis over every pad the backend follows (the strongest wins).
bool any_button(BackendData *bd, SDL_GamepadButton b) {
    for (int i = 0; i < bd->npads; i++)
        if (SDL_GetGamepadButton(bd->pads[i], b)) return true;
    return false;
}
float axis01(BackendData *bd, SDL_GamepadAxis a, float lo, float hi) {
    float best = 0.0f;
    for (int i = 0; i < bd->npads; i++) {
        float v = ((float)SDL_GetGamepadAxis(bd->pads[i], a) - lo) / (hi - lo);
        v = v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v;
        if (v > best) best = v;
    }
    return best;
}

void update_gamepads(BackendData *bd) {
    ImGuiIO &io = ImGui::GetIO();
    if (bd->refresh_pads) {
        open_pads(bd);
        bd->refresh_pads = false;
    }
    io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    if (bd->npads == 0) return;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    // ImGui's dead zone for analog navigation (as the desktop backend's): a stick pushed past 8000 starts, 32767 full
    constexpr float dz = 8000.0f;
    struct { ImGuiKey key; SDL_GamepadButton button; } buttons[] = {
        {ImGuiKey_GamepadStart, SDL_GAMEPAD_BUTTON_START},
        {ImGuiKey_GamepadBack, SDL_GAMEPAD_BUTTON_BACK},
        {ImGuiKey_GamepadFaceLeft, SDL_GAMEPAD_BUTTON_WEST},     // Square: the menu
        {ImGuiKey_GamepadFaceRight, SDL_GAMEPAD_BUTTON_EAST},    // Circle: cancel / close
        {ImGuiKey_GamepadFaceUp, SDL_GAMEPAD_BUTTON_NORTH},      // Triangle: text input
        {ImGuiKey_GamepadFaceDown, SDL_GAMEPAD_BUTTON_SOUTH},    // Cross: activate
        {ImGuiKey_GamepadDpadLeft, SDL_GAMEPAD_BUTTON_DPAD_LEFT},
        {ImGuiKey_GamepadDpadRight, SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
        {ImGuiKey_GamepadDpadUp, SDL_GAMEPAD_BUTTON_DPAD_UP},
        {ImGuiKey_GamepadDpadDown, SDL_GAMEPAD_BUTTON_DPAD_DOWN},
        {ImGuiKey_GamepadL1, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},
        {ImGuiKey_GamepadR1, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},
        {ImGuiKey_GamepadL3, SDL_GAMEPAD_BUTTON_LEFT_STICK},
        {ImGuiKey_GamepadR3, SDL_GAMEPAD_BUTTON_RIGHT_STICK},
    };
    for (const auto &b : buttons) io.AddKeyEvent(b.key, any_button(bd, b.button));
    struct { ImGuiKey key; SDL_GamepadAxis axis; float lo, hi; } axes[] = {
        {ImGuiKey_GamepadL2, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 0.0f, 32767.0f},
        {ImGuiKey_GamepadR2, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 0.0f, 32767.0f},
        {ImGuiKey_GamepadLStickLeft, SDL_GAMEPAD_AXIS_LEFTX, -dz, -32768.0f},
        {ImGuiKey_GamepadLStickRight, SDL_GAMEPAD_AXIS_LEFTX, dz, 32767.0f},
        {ImGuiKey_GamepadLStickUp, SDL_GAMEPAD_AXIS_LEFTY, -dz, -32768.0f},
        {ImGuiKey_GamepadLStickDown, SDL_GAMEPAD_AXIS_LEFTY, dz, 32767.0f},
        {ImGuiKey_GamepadRStickLeft, SDL_GAMEPAD_AXIS_RIGHTX, -dz, -32768.0f},
        {ImGuiKey_GamepadRStickRight, SDL_GAMEPAD_AXIS_RIGHTX, dz, 32767.0f},
        {ImGuiKey_GamepadRStickUp, SDL_GAMEPAD_AXIS_RIGHTY, -dz, -32768.0f},
        {ImGuiKey_GamepadRStickDown, SDL_GAMEPAD_AXIS_RIGHTY, dz, 32767.0f},
    };
    for (const auto &a : axes) {
        const float v = axis01(bd, a.axis, a.lo, a.hi);
        io.AddKeyAnalogEvent(a.key, v > 0.1f, v);
    }
}

bool init(SDL_Window *window) {
    ImGuiIO &io = ImGui::GetIO();
    IM_ASSERT(io.BackendPlatformUserData == nullptr && "Already initialized a platform backend!");
    BackendData *bd = IM_NEW(BackendData)();
    bd->window = window;
    bd->window_id = SDL_GetWindowID(window);
    io.BackendPlatformUserData = bd;
    io.BackendPlatformName = "imgui_impl_sdl3_ps5";
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;  // (no mouse on the console: the controller drives ImGui)
    io.MouseDrawCursor = false;
    ImGuiPlatformIO &pio = ImGui::GetPlatformIO();
    pio.Platform_GetClipboardTextFn = get_clipboard;
    pio.Platform_SetClipboardTextFn = set_clipboard;
    ImGuiViewport *vp = ImGui::GetMainViewport();
    vp->PlatformHandle = (void *)(intptr_t)bd->window_id;
    vp->PlatformHandleRaw = nullptr;
    return true;
}

}  // namespace

bool ImGui_ImplSDL3_InitForOpenGL(SDL_Window *window, void *) { return init(window); }
bool ImGui_ImplSDL3_InitForVulkan(SDL_Window *window) { return init(window); }
bool ImGui_ImplSDL3_InitForD3D(SDL_Window *window) { return init(window); }
bool ImGui_ImplSDL3_InitForMetal(SDL_Window *window) { return init(window); }
bool ImGui_ImplSDL3_InitForSDLRenderer(SDL_Window *window, SDL_Renderer *) { return init(window); }
bool ImGui_ImplSDL3_InitForSDLGPU(SDL_Window *window) { return init(window); }
bool ImGui_ImplSDL3_InitForOther(SDL_Window *window) { return init(window); }

void ImGui_ImplSDL3_Shutdown() {
    BackendData *bd = data();
    IM_ASSERT(bd != nullptr && "No platform backend to shutdown, or already shutdown?");
    ImGuiIO &io = ImGui::GetIO();
    close_pads(bd);
    if (bd->clipboard) SDL_free(bd->clipboard);
    io.BackendPlatformName = nullptr;
    io.BackendPlatformUserData = nullptr;
    io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    ImGuiPlatformIO &pio = ImGui::GetPlatformIO();
    pio.Platform_GetClipboardTextFn = nullptr;
    pio.Platform_SetClipboardTextFn = nullptr;
    IM_DELETE(bd);
}

void ImGui_ImplSDL3_NewFrame() {
    BackendData *bd = data();
    IM_ASSERT(bd != nullptr && "Context or backend not initialized! Did you call ImGui_ImplSDL3_Init()?");
    ImGuiIO &io = ImGui::GetIO();
    // the display: the window is the display's mode, one pixel per point
    int w = 0, h = 0;
    if (!SDL_GetWindowSize(bd->window, &w, &h) || w <= 0 || h <= 0) SDL_PS5_GetDisplayMode(&w, &h, nullptr);
    io.DisplaySize = ImVec2((float)w, (float)h);
    io.DisplayFramebufferScale = ImVec2(1.0f, 1.0f);
    // the time since the last frame (never 0: ImGui asserts on it)
    const Uint64 now = SDL_GetTicksNS();
    io.DeltaTime = bd->last_ns && now > bd->last_ns ? (float)((double)(now - bd->last_ns) / 1e9) : 1.0f / 60.0f;
    if (io.DeltaTime <= 0.0f) io.DeltaTime = 1.0f / 1000.0f;
    bd->last_ns = now;
    update_gamepads(bd);
}

bool ImGui_ImplSDL3_ProcessEvent(const SDL_Event *event) {
    BackendData *bd = data();
    IM_ASSERT(bd != nullptr && "Context or backend not initialized! Did you call ImGui_ImplSDL3_Init()?");
    ImGuiIO &io = ImGui::GetIO();
    switch (event->type) {
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        if (event->window.windowID != bd->window_id) return false;
        io.AddFocusEvent(event->type == SDL_EVENT_WINDOW_FOCUS_GAINED);
        return true;
    case SDL_EVENT_GAMEPAD_ADDED:
    case SDL_EVENT_GAMEPAD_REMOVED:
        bd->refresh_pads = true;
        return true;
    case SDL_EVENT_TEXT_INPUT:
        if (event->text.windowID != bd->window_id || !event->text.text) return false;
        io.AddInputCharactersUTF8(event->text.text);
        return true;
    default:
        return false;
    }
}

void ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode mode, SDL_Gamepad **manual_gamepads_array, int manual_gamepads_count) {
    BackendData *bd = data();
    IM_ASSERT(bd != nullptr && "Context or backend not initialized! Did you call ImGui_ImplSDL3_Init()?");
    close_pads(bd);
    bd->mode = mode;
    if (mode == ImGui_ImplSDL3_GamepadMode_Manual) {
        IM_ASSERT(manual_gamepads_array != nullptr || manual_gamepads_count <= 0);
        bd->pads_owned = false;
        for (int i = 0; i < manual_gamepads_count && bd->npads < kMaxPads; i++) bd->pads[bd->npads++] = manual_gamepads_array[i];
    } else {
        IM_ASSERT(manual_gamepads_array == nullptr && manual_gamepads_count <= 0);
        bd->refresh_pads = true;
    }
}

#endif  // IMGUI_DISABLE
