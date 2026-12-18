#pragma once

#include <SDL3/SDL.h>

#ifdef _WIN32
void dualsense_haptics_set_pad(SDL_Gamepad *pad);
bool dualsense_haptics_has_pad(void);
bool dualsense_haptics_vibration(int side, const float value[4]);
const char *dualsense_haptics_status(void);
void dualsense_haptics_shutdown(void);
void input_haptics_refresh(void);
void input_haptics_shutdown(void);
#endif
