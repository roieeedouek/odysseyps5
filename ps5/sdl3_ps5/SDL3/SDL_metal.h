/* OdysseyPS5: no Metal on the console (runtime/nvn/metal.m is the macOS build's); declared so a stray include compiles. */
#ifndef ODYSSEY_PS5_SDL_METAL_H
#define ODYSSEY_PS5_SDL_METAL_H
#include "SDL.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef void *SDL_MetalView;
SDL_MetalView SDL_Metal_CreateView(SDL_Window *window);
void SDL_Metal_DestroyView(SDL_MetalView view);
void *SDL_Metal_GetLayer(SDL_MetalView view);
#ifdef __cplusplus
}
#endif
#endif
