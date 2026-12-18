#ifdef _WIN32
#include "dualsense_haptics.h"

#include <stdarg.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../rt.h"
#include "../settings.h"
#include "../../third_party/renhdrum/renhdrum_recomp_bridge.h"

// Chamadas serializadas pelo pad_rumble_lock. O bridge replica as amostras para todos os controles
// registrados, então só registramos o controle do Mario.
static _Atomic(SDL_Gamepad *) active_pad;
enum {
    HAPTICS_NO_PAD = 0,
    HAPTICS_STEAM_INPUT = 1,
    HAPTICS_DLL_MISSING = 2,
    HAPTICS_AUDIO_FAIL = 3,
    HAPTICS_ACTIVE = 4,
    HAPTICS_ACTIVE_STEAM = 5,  // (#262: the Steam Controller (2026)'s grips)
};
static _Atomic int haptics_state = HAPTICS_NO_PAD;

static bool haptics_enabled(void) {
    const char *e = getenv("ODYSSEY_RENHDRUM");
    if (e && !strcmp(e, "0")) return false;
    if (e && !strcmp(e, "1")) return true;
    return g_settings.renhdrum;
}

void hos_log(const char *fmt, ...) {
    char message[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof message, fmt, args);
    va_end(args);
    LOG("[haptics] %s\n", message);
}

int64_t hos_now_ns(void) {
    return (int64_t)SDL_GetTicksNS();
}

int hos_sdl_init(uint32_t subsystems) {
    return SDL_WasInit(subsystems) == subsystems;
}

void dualsense_haptics_set_pad(SDL_Gamepad *pad) {
    SDL_Gamepad *previous = atomic_exchange(&active_pad, NULL);
    if (previous) rh_detach(previous);
    atomic_store(&haptics_state, HAPTICS_NO_PAD);
    if (!pad || SDL_IsJoystickVirtual(SDL_GetGamepadID(pad))) return;
    Uint16 vendor = SDL_GetGamepadVendor(pad), product = SDL_GetGamepadProduct(pad);
    // (#262) the Steam Controller (2026): RenHDrum plays its grips over HID (bridge part 3: 1302 wired, 1303 Bluetooth,
    // 1304 dongle) - no SDL audio. Only when the game has the controller itself: with Steam Input on, the game's pad is
    // Steam's virtual one (other ids, a Steam handle) and the grips stay Steam's.
    bool steam_ctl = vendor == 0x28de && (product == 0x1302 || product == 0x1303 || product == 0x1304);
    if (!steam_ctl && (vendor != 0x054c || (product != 0x0ce6 && product != 0x0df2))) return;
    if (SDL_GetGamepadSteamHandle(pad)) {
        atomic_store(&haptics_state, HAPTICS_STEAM_INPUT);
        return;
    }
    if (!haptics_enabled()) {
        rh_set_enabled(0);
        return;
    }

    rh_set_switch_gen(1);
    rh_set_enabled(1);
    if (!rh_load()) {
        atomic_store(&haptics_state, HAPTICS_DLL_MISSING);
        return;
    }
    // O SDL exige que o subsistema seja iniciado na thread principal, antes das tentativas do worker.
    if (!steam_ctl && SDL_GetGamepadConnectionState(pad) != SDL_JOYSTICK_CONNECTION_WIRELESS &&
        !SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        LOG("[haptics] SDL audio initialization failed: %s\n", SDL_GetError());
        atomic_store(&haptics_state, HAPTICS_AUDIO_FAIL);
        return;
    }
    rh_attach(pad);
    atomic_store(&active_pad, pad);
    atomic_store(&haptics_state, steam_ctl ? HAPTICS_ACTIVE_STEAM : HAPTICS_ACTIVE);
}

bool dualsense_haptics_has_pad(void) {
    return atomic_load(&active_pad) != NULL;
}

bool dualsense_haptics_vibration(int side, const float value[4]) {
    return dualsense_haptics_has_pad() && rh_vibration(side, value[0], value[1], value[2], value[3]);
}

const char *dualsense_haptics_status(void) {
    if (!haptics_enabled()) return "Off (using standard rumble).";
    int st = atomic_load(&haptics_state);
    if (st == HAPTICS_ACTIVE && dualsense_haptics_has_pad()) {
        const char *line = rh_status_line();
        if (line && !strncmp(line, "Connected:", 10)) return line;
        return "DualSense connected - HD haptics active via RenHDrum.";
    }
    if (st == HAPTICS_ACTIVE_STEAM && dualsense_haptics_has_pad()) {
        const char *line = rh_status_line();
        if (line && !strncmp(line, "Connected:", 10)) return line;
        return "Steam Controller connected - grip haptics via RenHDrum (experimental).";
    }
    if (st == HAPTICS_DLL_MISSING)
        return "renhdrum.dll not found next to SuperOdysseyRecomp.exe (using standard rumble).";
    if (st == HAPTICS_STEAM_INPUT)
        return "DualSense is using Steam Input - disable Steam Input for HD haptics.";
    if (st == HAPTICS_AUDIO_FAIL)
        return "SDL audio failed to start for USB DualSense HD haptics (using standard rumble).";
    return "Ready: connect a DualSense / DualSense Edge controller (needs renhdrum.dll).";
}

void dualsense_haptics_shutdown(void) {
    atomic_store(&active_pad, NULL);
    atomic_store(&haptics_state, HAPTICS_NO_PAD);
    rh_shutdown();
}
#endif
