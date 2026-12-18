/* OdysseyPS5: SDL3's Vulkan entry points on the console. The surface is a VK_KHR_display plane surface on the
   display's one mode (ps5/sdl3_ps5/sdl3_ps5.c); the loader is RADV itself (vk_icdGetInstanceProcAddr, linked in). */
#ifndef ODYSSEY_PS5_SDL_VULKAN_H
#define ODYSSEY_PS5_SDL_VULKAN_H

#include "SDL.h"
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

bool SDL_Vulkan_LoadLibrary(const char *path);
SDL_FunctionPointer SDL_Vulkan_GetVkGetInstanceProcAddr(void);
void SDL_Vulkan_UnloadLibrary(void);
/* {"VK_KHR_surface", "VK_KHR_display"} */
const char *const *SDL_Vulkan_GetInstanceExtensions(Uint32 *count);
bool SDL_Vulkan_CreateSurface(SDL_Window *window, VkInstance instance, const struct VkAllocationCallbacks *allocator,
                              VkSurfaceKHR *surface);
void SDL_Vulkan_DestroySurface(VkInstance instance, VkSurfaceKHR surface, const struct VkAllocationCallbacks *allocator);
bool SDL_Vulkan_GetPresentationSupport(VkInstance instance, VkPhysicalDevice physicalDevice, Uint32 queueFamilyIndex);

#ifdef __cplusplus
}
#endif

#endif
