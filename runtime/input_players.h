#pragma once
#include <stdbool.h>
#include <stdint.h>
union SDL_Event;
struct SDL_Gamepad;
#ifdef __cplusplus
extern "C" {
#endif
// SDL instance IDs are session-local. Requests are applied on the UI/event thread.
uint32_t input_primary_id(void);
uint32_t input_cappy_id(void);
bool input_cappy_assigned(void); // includes a disconnected controller awaiting reconnect
int input_cappy_family(void);
void input_cappy_assign(uint32_t id); // the player's choice (Controls); zero disconnects player two
void input_cappy_two_players(bool two); // the game asks for two controllers (or one again): Cappy gets one by itself
int input_cappy_players_wanted(void); // what Controls asks of the game: 2 (Cappy has a controller), 1 (just taken away), 0 as it is
void input_cappy_service(uint32_t primary_id);
bool input_cappy_event(const union SDL_Event *event);
void input_cappy_tick_begin(void);
void input_cappy_tick_end(void);
void input_cappy_reset_presses(void);
bool input_cappy_state(void *state, bool menu);
bool input_cappy_pair(void);   // it is a pair of Joy-Cons (the game then tells its hands apart)
bool input_cappy_shake(void);  // the Shake button, held on Cappy's controller
void input_cappy_motion(struct SDL_Gamepad *p);  // hle/input.c: its sensors, NULL = none
void input_cappy_rumble(float low, float high);
bool input_cappy_test_device(uint32_t id); // only process-local test devices
bool input_cappy_waits_for(uint32_t id);   // Cappy's controller, unplugged, coming back: not Mario's to take
uint32_t input_pick_cappy_pad(void);       // hle/input.c: the controller Cappy can have, 0 = none
void input_take_pad(uint32_t id);          // hle/input.c: Mario plays on that controller
void input_release_pad_for_cappy(uint32_t id); // hle/input.c: Mario gives that controller up (keyboard or another)
#ifdef __cplusplus
}
#endif
