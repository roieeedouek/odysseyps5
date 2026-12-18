// What player 1 holds, for the game's lines about its controller (runtime/hle/odyssey_hints.c; told by runtime/hle/input.c)
#ifndef INPUT_HINTS_H
#define INPUT_HINTS_H
#include <stdbool.h>
enum { HINT_PAD_OTHER, HINT_PAD_NINTENDO, HINT_PAD_DUALSENSE, HINT_PAD_DUALSHOCK, HINT_PAD_DECK };
// motion: its gyro or accelerometer reaches the game; keys: the keyboard and mouse are in use; game: the game's own texts
// are wanted (Button prompts: Switch, or the game sees a pair of Joy-Cons)
int input_hint_pad(bool *motion, bool *keys, bool *game);
#endif
