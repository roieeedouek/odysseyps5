/* OdysseyPS5: the SDL3 subset the runtime uses, implemented for the PS5 by ps5/sdl3_ps5/sdl3_ps5.c.
 *
 * Built with -Ips5/sdl3_ps5 in place of a real SDL3, so every `#include <SDL3/...>` in runtime/ and third_party/imgui
 * resolves here with no change to the call sites. Names, enum values and event layouts follow SDL 3.4's public API;
 * the console has one display (VK_KHR_display), up to four DualSense pads (libScePad), one 48 kHz stereo output
 * (libSceAudioOut) and no keyboard, mouse, clipboard, dialogs or software renderer (those calls are inert).
 *
 * C11 and C++17. <vulkan/vulkan.h> is only pulled in by SDL_vulkan.h. */
#ifndef ODYSSEY_PS5_SDL_H
#define ODYSSEY_PS5_SDL_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ basics (SDL_stdinc.h) */
#define SDL_MAJOR_VERSION 3
#define SDL_MINOR_VERSION 4
#define SDL_MICRO_VERSION 0
#define SDL_VERSIONNUM(a, b, c) ((a) * 1000000 + (b) * 1000 + (c))
#define SDL_VERSION SDL_VERSIONNUM(SDL_MAJOR_VERSION, SDL_MINOR_VERSION, SDL_MICRO_VERSION)
#define SDL_PLATFORM_PS5 1

#ifndef SDLCALL
#define SDLCALL
#endif
#ifndef SDL_DECLSPEC
#define SDL_DECLSPEC
#endif
#define SDL_PRINTF_FORMAT_STRING
#define SDL_PRINTF_VARARG_FUNC(n) __attribute__((format(printf, n, n + 1)))
#define SDL_FALLTHROUGH __attribute__((fallthrough))
#define SDL_INLINE inline
#define SDL_FORCE_INLINE static inline __attribute__((always_inline))

typedef int8_t Sint8;
typedef uint8_t Uint8;
typedef int16_t Sint16;
typedef uint16_t Uint16;
typedef int32_t Sint32;
typedef uint32_t Uint32;
typedef int64_t Sint64;
typedef uint64_t Uint64;
typedef Sint64 SDL_Time;
typedef void (*SDL_FunctionPointer)(void);

#define SDL_MAX_SINT16 ((Sint16)0x7FFF)
#define SDL_MIN_SINT16 ((Sint16)(~0x7FFF))
#define SDL_MAX_UINT32 ((Uint32)0xFFFFFFFFu)
#define SDL_arraysize(array) (sizeof(array) / sizeof((array)[0]))
#define SDL_zero(x) memset(&(x), 0, sizeof((x)))
#define SDL_zerop(x) memset((x), 0, sizeof(*(x)))
#define SDL_zeroa(x) memset((x), 0, sizeof((x)))
#define SDL_min(x, y) (((x) < (y)) ? (x) : (y))
#define SDL_max(x, y) (((x) > (y)) ? (x) : (y))
#define SDL_clamp(x, a, b) (((x) < (a)) ? (a) : (((x) > (b)) ? (b) : (x)))
#define SDL_FOURCC(A, B, C, D) \
    (((Uint32)(Uint8)(A) << 0) | ((Uint32)(Uint8)(B) << 8) | ((Uint32)(Uint8)(C) << 16) | ((Uint32)(Uint8)(D) << 24))
/* (a versioned interface struct: zeroed, its version set to its size) */
#define SDL_INIT_INTERFACE(iface)               \
    do {                                        \
        SDL_zerop(iface);                       \
        (iface)->version = sizeof(*(iface));    \
    } while (0)

void *SDL_malloc(size_t size);
void *SDL_calloc(size_t nmemb, size_t size);
void *SDL_realloc(void *mem, size_t size);
void SDL_free(void *mem);
char *SDL_strdup(const char *str);
size_t SDL_strlcpy(char *dst, const char *src, size_t maxlen);
int SDL_snprintf(char *text, size_t maxlen, const char *fmt, ...) SDL_PRINTF_VARARG_FUNC(3);
const char *SDL_getenv(const char *name);
Uint32 SDL_rand_bits(void);
Sint32 SDL_rand(Sint32 n);
float SDL_randf(void);
void SDL_srand(Uint64 seed);

/* ------------------------------------------------------------------ errors, hints, logs */
const char *SDL_GetError(void);
bool SDL_SetError(const char *fmt, ...) SDL_PRINTF_VARARG_FUNC(1);
bool SDL_ClearError(void);

#define SDL_HINT_AUDIO_DRIVER "SDL_AUDIO_DRIVER"
#define SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS "SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS"
#define SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN "SDL_WINDOW_ACTIVATE_WHEN_SHOWN"
#define SDL_HINT_VIDEO_DRIVER "SDL_VIDEO_DRIVER"
#define SDL_HINT_APP_NAME "SDL_APP_NAME"
#define SDL_HINT_APP_ID "SDL_APP_ID"
#define SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES "SDL_GAMECONTROLLER_IGNORE_DEVICES"
#define SDL_HINT_JOYSTICK_HIDAPI "SDL_JOYSTICK_HIDAPI"
#define SDL_HINT_JOYSTICK_HIDAPI_PS5 "SDL_JOYSTICK_HIDAPI_PS5"
#define SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH "SDL_MOUSE_FOCUS_CLICKTHROUGH"
#define SDL_HINT_IME_IMPLEMENTED_UI "SDL_IME_IMPLEMENTED_UI"
bool SDL_SetHint(const char *name, const char *value);
bool SDL_SetHintWithPriority(const char *name, const char *value, int priority);
const char *SDL_GetHint(const char *name);
bool SDL_GetHintBoolean(const char *name, bool default_value);

typedef enum SDL_LogCategory {
    SDL_LOG_CATEGORY_APPLICATION,
    SDL_LOG_CATEGORY_ERROR,
    SDL_LOG_CATEGORY_ASSERT,
    SDL_LOG_CATEGORY_SYSTEM,
    SDL_LOG_CATEGORY_AUDIO,
    SDL_LOG_CATEGORY_VIDEO,
    SDL_LOG_CATEGORY_RENDER,
    SDL_LOG_CATEGORY_INPUT,
    SDL_LOG_CATEGORY_TEST,
    SDL_LOG_CATEGORY_GPU,
    SDL_LOG_CATEGORY_CUSTOM = 19
} SDL_LogCategory;
void SDL_Log(const char *fmt, ...) SDL_PRINTF_VARARG_FUNC(1);
void SDL_LogInfo(int category, const char *fmt, ...) SDL_PRINTF_VARARG_FUNC(2);
void SDL_LogWarn(int category, const char *fmt, ...) SDL_PRINTF_VARARG_FUNC(2);
void SDL_LogError(int category, const char *fmt, ...) SDL_PRINTF_VARARG_FUNC(2);
void SDL_LogDebug(int category, const char *fmt, ...) SDL_PRINTF_VARARG_FUNC(2);

/* ------------------------------------------------------------------ init, platform, cpu, misc */
typedef Uint32 SDL_InitFlags;
#define SDL_INIT_AUDIO 0x00000010u
#define SDL_INIT_VIDEO 0x00000020u
#define SDL_INIT_JOYSTICK 0x00000200u
#define SDL_INIT_HAPTIC 0x00001000u
#define SDL_INIT_GAMEPAD 0x00002000u
#define SDL_INIT_EVENTS 0x00004000u
#define SDL_INIT_SENSOR 0x00008000u
#define SDL_INIT_CAMERA 0x00010000u
bool SDL_Init(SDL_InitFlags flags);
bool SDL_InitSubSystem(SDL_InitFlags flags);
void SDL_QuitSubSystem(SDL_InitFlags flags);
SDL_InitFlags SDL_WasInit(SDL_InitFlags flags);
void SDL_Quit(void);
bool SDL_SetAppMetadata(const char *appname, const char *appversion, const char *appidentifier);
bool SDL_SetAppMetadataProperty(const char *name, const char *value);
int SDL_GetVersion(void);
const char *SDL_GetRevision(void);

typedef void(SDLCALL *SDL_MainThreadCallback)(void *userdata);
bool SDL_IsMainThread(void);
bool SDL_RunOnMainThread(SDL_MainThreadCallback callback, void *userdata, bool wait_complete);

const char *SDL_GetPlatform(void);
int SDL_GetNumLogicalCPUCores(void);
int SDL_GetCPUCacheLineSize(void);
int SDL_GetSystemRAM(void);
bool SDL_HasSSE2(void);
bool SDL_HasSSE41(void);
bool SDL_HasSSE42(void);
bool SDL_HasAVX(void);
bool SDL_HasAVX2(void);
#if defined(__x86_64__) || defined(__i386__)
#define SDL_CPUPauseInstruction() __builtin_ia32_pause()
#else
#define SDL_CPUPauseInstruction() __asm__ __volatile__("" ::: "memory")
#endif

bool SDL_OpenURL(const char *url);
bool SDL_SetClipboardText(const char *text);
char *SDL_GetClipboardText(void);
bool SDL_HasClipboardText(void);

/* ------------------------------------------------------------------ properties */
typedef Uint32 SDL_PropertiesID;
#define SDL_PROP_WINDOW_WIN32_HWND_POINTER "SDL.window.win32.hwnd"
#define SDL_PROP_WINDOW_COCOA_WINDOW_POINTER "SDL.window.cocoa.window"
#define SDL_PROP_WINDOW_X11_WINDOW_NUMBER "SDL.window.x11.window"
#define SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER "SDL.window.wayland.surface"
void *SDL_GetPointerProperty(SDL_PropertiesID props, const char *name, void *default_value);
Sint64 SDL_GetNumberProperty(SDL_PropertiesID props, const char *name, Sint64 default_value);
bool SDL_GetBooleanProperty(SDL_PropertiesID props, const char *name, bool default_value);
const char *SDL_GetStringProperty(SDL_PropertiesID props, const char *name, const char *default_value);
SDL_PropertiesID SDL_CreateProperties(void);
void SDL_DestroyProperties(SDL_PropertiesID props);

/* ------------------------------------------------------------------ GUID */
typedef struct SDL_GUID {
    Uint8 data[16];
} SDL_GUID;
void SDL_GUIDToString(SDL_GUID guid, char *pszGUID, int cbGUID);
SDL_GUID SDL_StringToGUID(const char *pchGUID);

/* ------------------------------------------------------------------ timers (SDL_timer.h) */
#define SDL_MS_PER_SECOND 1000
#define SDL_US_PER_SECOND 1000000
#define SDL_NS_PER_SECOND 1000000000LL
#define SDL_NS_PER_MS 1000000
#define SDL_NS_PER_US 1000
#define SDL_SECONDS_TO_NS(S) (((Uint64)(S)) * SDL_NS_PER_SECOND)
#define SDL_NS_TO_SECONDS(NS) ((NS) / SDL_NS_PER_SECOND)
#define SDL_MS_TO_NS(MS) (((Uint64)(MS)) * SDL_NS_PER_MS)
#define SDL_NS_TO_MS(NS) ((NS) / SDL_NS_PER_MS)
#define SDL_US_TO_NS(US) (((Uint64)(US)) * SDL_NS_PER_US)
#define SDL_NS_TO_US(NS) ((NS) / SDL_NS_PER_US)
Uint64 SDL_GetTicks(void);
Uint64 SDL_GetTicksNS(void);
Uint64 SDL_GetPerformanceCounter(void);
Uint64 SDL_GetPerformanceFrequency(void);
void SDL_Delay(Uint32 ms);
void SDL_DelayNS(Uint64 ns);
void SDL_DelayPrecise(Uint64 ns);

/* ------------------------------------------------------------------ threads (SDL_thread.h, SDL_mutex.h) */
typedef struct SDL_Thread SDL_Thread;
typedef Uint64 SDL_ThreadID;
typedef int(SDLCALL *SDL_ThreadFunction)(void *data);
typedef enum SDL_ThreadPriority {
    SDL_THREAD_PRIORITY_LOW,
    SDL_THREAD_PRIORITY_NORMAL,
    SDL_THREAD_PRIORITY_HIGH,
    SDL_THREAD_PRIORITY_TIME_CRITICAL
} SDL_ThreadPriority;
typedef enum SDL_ThreadState {
    SDL_THREAD_UNKNOWN,
    SDL_THREAD_ALIVE,
    SDL_THREAD_DETACHED,
    SDL_THREAD_COMPLETE
} SDL_ThreadState;
SDL_Thread *SDL_CreateThread(SDL_ThreadFunction fn, const char *name, void *data);
SDL_Thread *SDL_CreateThreadWithProperties(SDL_PropertiesID props);
const char *SDL_GetThreadName(SDL_Thread *thread);
SDL_ThreadID SDL_GetCurrentThreadID(void);
SDL_ThreadID SDL_GetThreadID(SDL_Thread *thread);
SDL_ThreadState SDL_GetThreadState(SDL_Thread *thread);
bool SDL_SetCurrentThreadPriority(SDL_ThreadPriority priority);
void SDL_WaitThread(SDL_Thread *thread, int *status);
void SDL_DetachThread(SDL_Thread *thread);

typedef struct SDL_Mutex SDL_Mutex;
typedef struct SDL_RWLock SDL_RWLock;
typedef struct SDL_Semaphore SDL_Semaphore;
typedef struct SDL_Condition SDL_Condition;
SDL_Mutex *SDL_CreateMutex(void);
void SDL_LockMutex(SDL_Mutex *mutex);
bool SDL_TryLockMutex(SDL_Mutex *mutex);
void SDL_UnlockMutex(SDL_Mutex *mutex);
void SDL_DestroyMutex(SDL_Mutex *mutex);
SDL_Condition *SDL_CreateCondition(void);
void SDL_DestroyCondition(SDL_Condition *cond);
void SDL_SignalCondition(SDL_Condition *cond);
void SDL_BroadcastCondition(SDL_Condition *cond);
void SDL_WaitCondition(SDL_Condition *cond, SDL_Mutex *mutex);
bool SDL_WaitConditionTimeout(SDL_Condition *cond, SDL_Mutex *mutex, Sint32 timeoutMS);

/* ------------------------------------------------------------------ filesystem (SDL_filesystem.h) */
typedef enum SDL_PathType { SDL_PATHTYPE_NONE, SDL_PATHTYPE_FILE, SDL_PATHTYPE_DIRECTORY, SDL_PATHTYPE_OTHER } SDL_PathType;
typedef struct SDL_PathInfo {
    SDL_PathType type;
    Uint64 size;
    SDL_Time create_time;
    SDL_Time modify_time;
    SDL_Time access_time;
} SDL_PathInfo;
const char *SDL_GetBasePath(void);
char *SDL_GetPrefPath(const char *org, const char *app);
char *SDL_GetCurrentDirectory(void);
bool SDL_CreateDirectory(const char *path);
bool SDL_RemovePath(const char *path);
bool SDL_RenamePath(const char *oldpath, const char *newpath);
bool SDL_CopyFile(const char *oldpath, const char *newpath);
bool SDL_GetPathInfo(const char *path, SDL_PathInfo *info);

/* ------------------------------------------------------------------ rects, pixels, surfaces */
typedef struct SDL_Point { int x, y; } SDL_Point;
typedef struct SDL_FPoint { float x, y; } SDL_FPoint;
typedef struct SDL_Rect { int x, y, w, h; } SDL_Rect;
typedef struct SDL_FRect { float x, y, w, h; } SDL_FRect;
typedef struct SDL_Color { Uint8 r, g, b, a; } SDL_Color;
typedef struct SDL_FColor { float r, g, b, a; } SDL_FColor;

typedef enum SDL_PixelFormat {
    SDL_PIXELFORMAT_UNKNOWN = 0,
    SDL_PIXELFORMAT_XRGB8888 = 0x16161804u,
    SDL_PIXELFORMAT_XBGR8888 = 0x16561804u,
    SDL_PIXELFORMAT_ARGB8888 = 0x16362004u,
    SDL_PIXELFORMAT_RGBA8888 = 0x16462004u,
    SDL_PIXELFORMAT_ABGR8888 = 0x16762004u,
    SDL_PIXELFORMAT_BGRA8888 = 0x16862004u,
    SDL_PIXELFORMAT_RGB24 = 0x17101803u,
    SDL_PIXELFORMAT_BGR24 = 0x17401803u,
    /* (little endian: the byte order R, G, B, A is ABGR8888's) */
    SDL_PIXELFORMAT_RGBA32 = SDL_PIXELFORMAT_ABGR8888,
    SDL_PIXELFORMAT_ARGB32 = SDL_PIXELFORMAT_BGRA8888,
    SDL_PIXELFORMAT_BGRA32 = SDL_PIXELFORMAT_ARGB8888,
    SDL_PIXELFORMAT_ABGR32 = SDL_PIXELFORMAT_RGBA8888,
    SDL_PIXELFORMAT_RGBX32 = SDL_PIXELFORMAT_XBGR8888,
    SDL_PIXELFORMAT_XRGB32 = SDL_PIXELFORMAT_XRGB8888
} SDL_PixelFormat;

typedef Uint32 SDL_SurfaceFlags;
#define SDL_SURFACE_PREALLOCATED 0x00000001u
typedef struct SDL_Surface {
    SDL_SurfaceFlags flags;
    SDL_PixelFormat format;
    int w, h;
    int pitch;
    void *pixels;
    int refcount;
    void *reserved;
} SDL_Surface;
SDL_Surface *SDL_CreateSurface(int width, int height, SDL_PixelFormat format);
SDL_Surface *SDL_CreateSurfaceFrom(int width, int height, SDL_PixelFormat format, void *pixels, int pitch);
void SDL_DestroySurface(SDL_Surface *surface);
bool SDL_SaveBMP(SDL_Surface *surface, const char *file);
SDL_Surface *SDL_LoadBMP(const char *file);
bool SDL_SavePNG(SDL_Surface *surface, const char *file);
SDL_Surface *SDL_LoadPNG(const char *file);

typedef Uint32 SDL_BlendMode;
#define SDL_BLENDMODE_NONE 0x00000000u
#define SDL_BLENDMODE_BLEND 0x00000001u
#define SDL_BLENDMODE_BLEND_PREMULTIPLIED 0x00000010u
#define SDL_BLENDMODE_ADD 0x00000002u
#define SDL_BLENDMODE_MOD 0x00000004u
typedef enum SDL_ScaleMode { SDL_SCALEMODE_INVALID = -1, SDL_SCALEMODE_NEAREST, SDL_SCALEMODE_LINEAR, SDL_SCALEMODE_PIXELART } SDL_ScaleMode;

/* ------------------------------------------------------------------ video (SDL_video.h) */
typedef Uint32 SDL_DisplayID;
typedef Uint32 SDL_WindowID;
typedef struct SDL_Window SDL_Window;
typedef struct SDL_DisplayModeData SDL_DisplayModeData;
typedef struct SDL_DisplayMode {
    SDL_DisplayID displayID;
    SDL_PixelFormat format;
    int w;
    int h;
    float pixel_density;
    float refresh_rate;
    int refresh_rate_numerator;
    int refresh_rate_denominator;
    SDL_DisplayModeData *internal;
} SDL_DisplayMode;
typedef enum SDL_DisplayOrientation {
    SDL_ORIENTATION_UNKNOWN,
    SDL_ORIENTATION_LANDSCAPE,
    SDL_ORIENTATION_LANDSCAPE_FLIPPED,
    SDL_ORIENTATION_PORTRAIT,
    SDL_ORIENTATION_PORTRAIT_FLIPPED
} SDL_DisplayOrientation;

typedef Uint64 SDL_WindowFlags;
#define SDL_WINDOW_FULLSCREEN 0x0000000000000001ull
#define SDL_WINDOW_OPENGL 0x0000000000000002ull
#define SDL_WINDOW_OCCLUDED 0x0000000000000004ull
#define SDL_WINDOW_HIDDEN 0x0000000000000008ull
#define SDL_WINDOW_BORDERLESS 0x0000000000000010ull
#define SDL_WINDOW_RESIZABLE 0x0000000000000020ull
#define SDL_WINDOW_MINIMIZED 0x0000000000000040ull
#define SDL_WINDOW_MAXIMIZED 0x0000000000000080ull
#define SDL_WINDOW_MOUSE_GRABBED 0x0000000000000100ull
#define SDL_WINDOW_INPUT_FOCUS 0x0000000000000200ull
#define SDL_WINDOW_MOUSE_FOCUS 0x0000000000000400ull
#define SDL_WINDOW_EXTERNAL 0x0000000000000800ull
#define SDL_WINDOW_MODAL 0x0000000000001000ull
#define SDL_WINDOW_HIGH_PIXEL_DENSITY 0x0000000000002000ull
#define SDL_WINDOW_MOUSE_CAPTURE 0x0000000000004000ull
#define SDL_WINDOW_MOUSE_RELATIVE_MODE 0x0000000000008000ull
#define SDL_WINDOW_ALWAYS_ON_TOP 0x0000000000010000ull
#define SDL_WINDOW_UTILITY 0x0000000000020000ull
#define SDL_WINDOW_TOOLTIP 0x0000000000040000ull
#define SDL_WINDOW_POPUP_MENU 0x0000000000080000ull
#define SDL_WINDOW_KEYBOARD_GRABBED 0x0000000000100000ull
#define SDL_WINDOW_VULKAN 0x0000000010000000ull
#define SDL_WINDOW_METAL 0x0000000020000000ull
#define SDL_WINDOW_TRANSPARENT 0x0000000040000000ull
#define SDL_WINDOW_NOT_FOCUSABLE 0x0000000080000000ull
#define SDL_WINDOWPOS_UNDEFINED_MASK 0x1FFF0000u
#define SDL_WINDOWPOS_UNDEFINED_DISPLAY(X) (SDL_WINDOWPOS_UNDEFINED_MASK | (X))
#define SDL_WINDOWPOS_UNDEFINED SDL_WINDOWPOS_UNDEFINED_DISPLAY(0)
#define SDL_WINDOWPOS_CENTERED_MASK 0x2FFF0000u
#define SDL_WINDOWPOS_CENTERED_DISPLAY(X) (SDL_WINDOWPOS_CENTERED_MASK | (X))
#define SDL_WINDOWPOS_CENTERED SDL_WINDOWPOS_CENTERED_DISPLAY(0)

const char *SDL_GetCurrentVideoDriver(void);
SDL_DisplayID *SDL_GetDisplays(int *count);
SDL_DisplayID SDL_GetPrimaryDisplay(void);
const char *SDL_GetDisplayName(SDL_DisplayID displayID);
bool SDL_GetDisplayBounds(SDL_DisplayID displayID, SDL_Rect *rect);
bool SDL_GetDisplayUsableBounds(SDL_DisplayID displayID, SDL_Rect *rect);
float SDL_GetDisplayContentScale(SDL_DisplayID displayID);
SDL_DisplayMode **SDL_GetFullscreenDisplayModes(SDL_DisplayID displayID, int *count);
bool SDL_GetClosestFullscreenDisplayMode(SDL_DisplayID displayID, int w, int h, float refresh_rate,
                                         bool include_high_density_modes, SDL_DisplayMode *closest);
const SDL_DisplayMode *SDL_GetDesktopDisplayMode(SDL_DisplayID displayID);
const SDL_DisplayMode *SDL_GetCurrentDisplayMode(SDL_DisplayID displayID);
SDL_DisplayID SDL_GetDisplayForWindow(SDL_Window *window);
SDL_DisplayID SDL_GetDisplayForPoint(const SDL_Point *point);

SDL_Window *SDL_CreateWindow(const char *title, int w, int h, SDL_WindowFlags flags);
void SDL_DestroyWindow(SDL_Window *window);
SDL_Window **SDL_GetWindows(int *count);
SDL_WindowID SDL_GetWindowID(SDL_Window *window);
SDL_Window *SDL_GetWindowFromID(SDL_WindowID id);
SDL_WindowFlags SDL_GetWindowFlags(SDL_Window *window);
SDL_PropertiesID SDL_GetWindowProperties(SDL_Window *window);
bool SDL_SetWindowTitle(SDL_Window *window, const char *title);
const char *SDL_GetWindowTitle(SDL_Window *window);
bool SDL_SetWindowIcon(SDL_Window *window, SDL_Surface *icon);
bool SDL_SetWindowPosition(SDL_Window *window, int x, int y);
bool SDL_GetWindowPosition(SDL_Window *window, int *x, int *y);
bool SDL_SetWindowSize(SDL_Window *window, int w, int h);
bool SDL_GetWindowSize(SDL_Window *window, int *w, int *h);
bool SDL_GetWindowSizeInPixels(SDL_Window *window, int *w, int *h);
bool SDL_SetWindowMinimumSize(SDL_Window *window, int min_w, int min_h);
float SDL_GetWindowPixelDensity(SDL_Window *window);
float SDL_GetWindowDisplayScale(SDL_Window *window);
bool SDL_SetWindowFullscreenMode(SDL_Window *window, const SDL_DisplayMode *mode);
const SDL_DisplayMode *SDL_GetWindowFullscreenMode(SDL_Window *window);
bool SDL_SetWindowFullscreen(SDL_Window *window, bool fullscreen);
bool SDL_SetWindowBordered(SDL_Window *window, bool bordered);
bool SDL_SetWindowResizable(SDL_Window *window, bool resizable);
bool SDL_ShowWindow(SDL_Window *window);
bool SDL_HideWindow(SDL_Window *window);
bool SDL_RaiseWindow(SDL_Window *window);
bool SDL_MaximizeWindow(SDL_Window *window);
bool SDL_MinimizeWindow(SDL_Window *window);
bool SDL_RestoreWindow(SDL_Window *window);
bool SDL_SyncWindow(SDL_Window *window);
bool SDL_SetWindowRelativeMouseMode(SDL_Window *window, bool enabled);
bool SDL_GetWindowRelativeMouseMode(SDL_Window *window);
bool SDL_SetWindowMouseGrab(SDL_Window *window, bool grabbed);
bool SDL_SetWindowKeyboardGrab(SDL_Window *window, bool grabbed);
bool SDL_SetWindowTextInputArea(SDL_Window *window, const SDL_Rect *rect, int cursor);
bool SDL_ScreenSaverEnabled(void);
bool SDL_EnableScreenSaver(void);
bool SDL_DisableScreenSaver(void);

/* ------------------------------------------------------------------ message boxes, dialogs */
typedef Uint32 SDL_MessageBoxFlags;
#define SDL_MESSAGEBOX_ERROR 0x00000010u
#define SDL_MESSAGEBOX_WARNING 0x00000020u
#define SDL_MESSAGEBOX_INFORMATION 0x00000040u
#define SDL_MESSAGEBOX_BUTTONS_LEFT_TO_RIGHT 0x00000080u
#define SDL_MESSAGEBOX_BUTTONS_RIGHT_TO_LEFT 0x00000100u
typedef Uint32 SDL_MessageBoxButtonFlags;
#define SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT 0x00000001u
#define SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT 0x00000002u
typedef struct SDL_MessageBoxButtonData {
    SDL_MessageBoxButtonFlags flags;
    int buttonID;
    const char *text;
} SDL_MessageBoxButtonData;
typedef struct SDL_MessageBoxColor { Uint8 r, g, b; } SDL_MessageBoxColor;
typedef struct SDL_MessageBoxColorScheme { SDL_MessageBoxColor colors[5]; } SDL_MessageBoxColorScheme;
typedef struct SDL_MessageBoxData {
    SDL_MessageBoxFlags flags;
    SDL_Window *window;
    const char *title;
    const char *message;
    int numbuttons;
    const SDL_MessageBoxButtonData *buttons;
    const SDL_MessageBoxColorScheme *colorScheme;
} SDL_MessageBoxData;
bool SDL_ShowMessageBox(const SDL_MessageBoxData *messageboxdata, int *buttonid);
bool SDL_ShowSimpleMessageBox(SDL_MessageBoxFlags flags, const char *title, const char *message, SDL_Window *window);

typedef struct SDL_DialogFileFilter {
    const char *name;
    const char *pattern;
} SDL_DialogFileFilter;
typedef void(SDLCALL *SDL_DialogFileCallback)(void *userdata, const char *const *filelist, int filter);
void SDL_ShowOpenFileDialog(SDL_DialogFileCallback callback, void *userdata, SDL_Window *window,
                            const SDL_DialogFileFilter *filters, int nfilters, const char *default_location,
                            bool allow_many);
void SDL_ShowSaveFileDialog(SDL_DialogFileCallback callback, void *userdata, SDL_Window *window,
                            const SDL_DialogFileFilter *filters, int nfilters, const char *default_location);
void SDL_ShowOpenFolderDialog(SDL_DialogFileCallback callback, void *userdata, SDL_Window *window,
                              const char *default_location, bool allow_many);

/* ------------------------------------------------------------------ the 2D renderer (none on the console) */
typedef struct SDL_Renderer SDL_Renderer;
typedef struct SDL_Texture SDL_Texture;
typedef enum SDL_TextureAccess { SDL_TEXTUREACCESS_STATIC, SDL_TEXTUREACCESS_STREAMING, SDL_TEXTUREACCESS_TARGET } SDL_TextureAccess;
typedef struct SDL_Vertex {
    SDL_FPoint position;
    SDL_FColor color;
    SDL_FPoint tex_coord;
} SDL_Vertex;
#define SDL_SOFTWARE_RENDERER "software"
SDL_Renderer *SDL_CreateRenderer(SDL_Window *window, const char *name);
void SDL_DestroyRenderer(SDL_Renderer *renderer);
bool SDL_RenderClear(SDL_Renderer *renderer);
bool SDL_RenderPresent(SDL_Renderer *renderer);
bool SDL_RenderDebugText(SDL_Renderer *renderer, float x, float y, const char *str);
bool SDL_RenderGeometry(SDL_Renderer *renderer, SDL_Texture *texture, const SDL_Vertex *vertices, int num_vertices,
                        const int *indices, int num_indices);
bool SDL_RenderFillRect(SDL_Renderer *renderer, const SDL_FRect *rect);
bool SDL_RenderTexture(SDL_Renderer *renderer, SDL_Texture *texture, const SDL_FRect *srcrect, const SDL_FRect *dstrect);
SDL_Surface *SDL_RenderReadPixels(SDL_Renderer *renderer, const SDL_Rect *rect);
bool SDL_SetRenderClipRect(SDL_Renderer *renderer, const SDL_Rect *rect);
bool SDL_SetRenderDrawColor(SDL_Renderer *renderer, Uint8 r, Uint8 g, Uint8 b, Uint8 a);
bool SDL_SetRenderScale(SDL_Renderer *renderer, float scaleX, float scaleY);
bool SDL_SetRenderVSync(SDL_Renderer *renderer, int vsync);
bool SDL_GetCurrentRenderOutputSize(SDL_Renderer *renderer, int *w, int *h);
bool SDL_GetRenderOutputSize(SDL_Renderer *renderer, int *w, int *h);
SDL_Texture *SDL_CreateTexture(SDL_Renderer *renderer, SDL_PixelFormat format, SDL_TextureAccess access, int w, int h);
SDL_Texture *SDL_CreateTextureFromSurface(SDL_Renderer *renderer, SDL_Surface *surface);
void SDL_DestroyTexture(SDL_Texture *texture);
bool SDL_SetTextureBlendMode(SDL_Texture *texture, SDL_BlendMode blendMode);
bool SDL_SetTextureScaleMode(SDL_Texture *texture, SDL_ScaleMode scaleMode);
bool SDL_UpdateTexture(SDL_Texture *texture, const SDL_Rect *rect, const void *pixels, int pitch);

/* ------------------------------------------------------------------ keyboard (SDL_scancode.h, SDL_keycode.h, SDL_keyboard.h) */
typedef enum SDL_Scancode {
    SDL_SCANCODE_UNKNOWN = 0,
    SDL_SCANCODE_A = 4, SDL_SCANCODE_B, SDL_SCANCODE_C, SDL_SCANCODE_D, SDL_SCANCODE_E, SDL_SCANCODE_F, SDL_SCANCODE_G,
    SDL_SCANCODE_H, SDL_SCANCODE_I, SDL_SCANCODE_J, SDL_SCANCODE_K, SDL_SCANCODE_L, SDL_SCANCODE_M, SDL_SCANCODE_N,
    SDL_SCANCODE_O, SDL_SCANCODE_P, SDL_SCANCODE_Q, SDL_SCANCODE_R, SDL_SCANCODE_S, SDL_SCANCODE_T, SDL_SCANCODE_U,
    SDL_SCANCODE_V, SDL_SCANCODE_W, SDL_SCANCODE_X, SDL_SCANCODE_Y, SDL_SCANCODE_Z,
    SDL_SCANCODE_1 = 30, SDL_SCANCODE_2, SDL_SCANCODE_3, SDL_SCANCODE_4, SDL_SCANCODE_5, SDL_SCANCODE_6,
    SDL_SCANCODE_7, SDL_SCANCODE_8, SDL_SCANCODE_9, SDL_SCANCODE_0,
    SDL_SCANCODE_RETURN = 40, SDL_SCANCODE_ESCAPE = 41, SDL_SCANCODE_BACKSPACE = 42, SDL_SCANCODE_TAB = 43,
    SDL_SCANCODE_SPACE = 44, SDL_SCANCODE_MINUS = 45, SDL_SCANCODE_EQUALS = 46, SDL_SCANCODE_LEFTBRACKET = 47,
    SDL_SCANCODE_RIGHTBRACKET = 48, SDL_SCANCODE_BACKSLASH = 49, SDL_SCANCODE_NONUSHASH = 50,
    SDL_SCANCODE_SEMICOLON = 51, SDL_SCANCODE_APOSTROPHE = 52, SDL_SCANCODE_GRAVE = 53, SDL_SCANCODE_COMMA = 54,
    SDL_SCANCODE_PERIOD = 55, SDL_SCANCODE_SLASH = 56, SDL_SCANCODE_CAPSLOCK = 57,
    SDL_SCANCODE_F1 = 58, SDL_SCANCODE_F2, SDL_SCANCODE_F3, SDL_SCANCODE_F4, SDL_SCANCODE_F5, SDL_SCANCODE_F6,
    SDL_SCANCODE_F7, SDL_SCANCODE_F8, SDL_SCANCODE_F9, SDL_SCANCODE_F10, SDL_SCANCODE_F11, SDL_SCANCODE_F12,
    SDL_SCANCODE_PRINTSCREEN = 70, SDL_SCANCODE_SCROLLLOCK = 71, SDL_SCANCODE_PAUSE = 72, SDL_SCANCODE_INSERT = 73,
    SDL_SCANCODE_HOME = 74, SDL_SCANCODE_PAGEUP = 75, SDL_SCANCODE_DELETE = 76, SDL_SCANCODE_END = 77,
    SDL_SCANCODE_PAGEDOWN = 78, SDL_SCANCODE_RIGHT = 79, SDL_SCANCODE_LEFT = 80, SDL_SCANCODE_DOWN = 81,
    SDL_SCANCODE_UP = 82, SDL_SCANCODE_NUMLOCKCLEAR = 83, SDL_SCANCODE_KP_DIVIDE = 84, SDL_SCANCODE_KP_MULTIPLY = 85,
    SDL_SCANCODE_KP_MINUS = 86, SDL_SCANCODE_KP_PLUS = 87, SDL_SCANCODE_KP_ENTER = 88,
    SDL_SCANCODE_KP_1 = 89, SDL_SCANCODE_KP_2, SDL_SCANCODE_KP_3, SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_5,
    SDL_SCANCODE_KP_6, SDL_SCANCODE_KP_7, SDL_SCANCODE_KP_8, SDL_SCANCODE_KP_9, SDL_SCANCODE_KP_0,
    SDL_SCANCODE_KP_PERIOD = 99, SDL_SCANCODE_NONUSBACKSLASH = 100, SDL_SCANCODE_APPLICATION = 101,
    SDL_SCANCODE_POWER = 102, SDL_SCANCODE_KP_EQUALS = 103,
    SDL_SCANCODE_F13 = 104, SDL_SCANCODE_F14, SDL_SCANCODE_F15, SDL_SCANCODE_F16, SDL_SCANCODE_F17,
    SDL_SCANCODE_F18, SDL_SCANCODE_F19, SDL_SCANCODE_F20, SDL_SCANCODE_F21, SDL_SCANCODE_F22, SDL_SCANCODE_F23,
    SDL_SCANCODE_F24,
    SDL_SCANCODE_MENU = 118,
    SDL_SCANCODE_MUTE = 127, SDL_SCANCODE_VOLUMEUP = 128, SDL_SCANCODE_VOLUMEDOWN = 129,
    SDL_SCANCODE_LCTRL = 224, SDL_SCANCODE_LSHIFT = 225, SDL_SCANCODE_LALT = 226, SDL_SCANCODE_LGUI = 227,
    SDL_SCANCODE_RCTRL = 228, SDL_SCANCODE_RSHIFT = 229, SDL_SCANCODE_RALT = 230, SDL_SCANCODE_RGUI = 231,
    SDL_SCANCODE_MODE = 257,
    SDL_SCANCODE_RESERVED = 400,
    SDL_SCANCODE_COUNT = 512
} SDL_Scancode;

typedef Uint32 SDL_Keycode;
#define SDLK_EXTENDED_MASK (1u << 29)
#define SDLK_SCANCODE_MASK (1u << 30)
#define SDL_SCANCODE_TO_KEYCODE(X) ((SDL_Keycode)(X) | SDLK_SCANCODE_MASK)
#define SDLK_UNKNOWN 0x00000000u
#define SDLK_RETURN 0x0000000du
#define SDLK_ESCAPE 0x0000001bu
#define SDLK_BACKSPACE 0x00000008u
#define SDLK_TAB 0x00000009u
#define SDLK_SPACE 0x00000020u
#define SDLK_DELETE 0x0000007fu

typedef Uint16 SDL_Keymod;
#define SDL_KMOD_NONE 0x0000u
#define SDL_KMOD_LSHIFT 0x0001u
#define SDL_KMOD_RSHIFT 0x0002u
#define SDL_KMOD_LEVEL5 0x0004u
#define SDL_KMOD_LCTRL 0x0040u
#define SDL_KMOD_RCTRL 0x0080u
#define SDL_KMOD_LALT 0x0100u
#define SDL_KMOD_RALT 0x0200u
#define SDL_KMOD_LGUI 0x0400u
#define SDL_KMOD_RGUI 0x0800u
#define SDL_KMOD_NUM 0x1000u
#define SDL_KMOD_CAPS 0x2000u
#define SDL_KMOD_MODE 0x4000u
#define SDL_KMOD_SCROLL 0x8000u
#define SDL_KMOD_CTRL (SDL_KMOD_LCTRL | SDL_KMOD_RCTRL)
#define SDL_KMOD_SHIFT (SDL_KMOD_LSHIFT | SDL_KMOD_RSHIFT)
#define SDL_KMOD_ALT (SDL_KMOD_LALT | SDL_KMOD_RALT)
#define SDL_KMOD_GUI (SDL_KMOD_LGUI | SDL_KMOD_RGUI)

typedef Uint32 SDL_KeyboardID;
SDL_Window *SDL_GetKeyboardFocus(void);
const bool *SDL_GetKeyboardState(int *numkeys);
SDL_Keymod SDL_GetModState(void);
void SDL_SetModState(SDL_Keymod modstate);
SDL_Keycode SDL_GetKeyFromScancode(SDL_Scancode scancode, SDL_Keymod modstate, bool key_event);
SDL_Scancode SDL_GetScancodeFromKey(SDL_Keycode key, SDL_Keymod *modstate);
const char *SDL_GetScancodeName(SDL_Scancode scancode);
SDL_Scancode SDL_GetScancodeFromName(const char *name);
const char *SDL_GetKeyName(SDL_Keycode key);
SDL_Keycode SDL_GetKeyFromName(const char *name);
bool SDL_StartTextInput(SDL_Window *window);
bool SDL_StopTextInput(SDL_Window *window);
bool SDL_TextInputActive(SDL_Window *window);
bool SDL_HasScreenKeyboardSupport(void);

/* ------------------------------------------------------------------ mouse, touch (SDL_mouse.h, SDL_touch.h) */
typedef Uint32 SDL_MouseID;
typedef Uint64 SDL_TouchID;
typedef Uint64 SDL_FingerID;
typedef Uint32 SDL_MouseButtonFlags;
typedef struct SDL_Cursor SDL_Cursor;
#define SDL_BUTTON_LEFT 1
#define SDL_BUTTON_MIDDLE 2
#define SDL_BUTTON_RIGHT 3
#define SDL_BUTTON_X1 4
#define SDL_BUTTON_X2 5
#define SDL_BUTTON_MASK(X) (1u << ((X) - 1))
#define SDL_BUTTON_LMASK SDL_BUTTON_MASK(SDL_BUTTON_LEFT)
#define SDL_BUTTON_MMASK SDL_BUTTON_MASK(SDL_BUTTON_MIDDLE)
#define SDL_BUTTON_RMASK SDL_BUTTON_MASK(SDL_BUTTON_RIGHT)
#define SDL_BUTTON_X1MASK SDL_BUTTON_MASK(SDL_BUTTON_X1)
#define SDL_BUTTON_X2MASK SDL_BUTTON_MASK(SDL_BUTTON_X2)
#define SDL_TOUCH_MOUSEID ((SDL_MouseID)-1)
#define SDL_MOUSE_TOUCHID ((SDL_TouchID)-1)
#define SDL_PEN_MOUSEID ((SDL_MouseID)-2)
#define SDL_PEN_TOUCHID ((SDL_TouchID)-2)
typedef enum SDL_MouseWheelDirection { SDL_MOUSEWHEEL_NORMAL, SDL_MOUSEWHEEL_FLIPPED } SDL_MouseWheelDirection;
typedef enum SDL_SystemCursor { SDL_SYSTEM_CURSOR_DEFAULT, SDL_SYSTEM_CURSOR_TEXT, SDL_SYSTEM_CURSOR_COUNT = 20 } SDL_SystemCursor;
SDL_Window *SDL_GetMouseFocus(void);
SDL_MouseButtonFlags SDL_GetMouseState(float *x, float *y);
SDL_MouseButtonFlags SDL_GetGlobalMouseState(float *x, float *y);
void SDL_WarpMouseInWindow(SDL_Window *window, float x, float y);
bool SDL_CaptureMouse(bool enabled);
bool SDL_ShowCursor(void);
bool SDL_HideCursor(void);
bool SDL_CursorVisible(void);
SDL_Cursor *SDL_CreateSystemCursor(SDL_SystemCursor id);
bool SDL_SetCursor(SDL_Cursor *cursor);
void SDL_DestroyCursor(SDL_Cursor *cursor);

/* ------------------------------------------------------------------ sensors, joysticks, gamepads */
typedef Uint32 SDL_SensorID;
typedef enum SDL_SensorType {
    SDL_SENSOR_INVALID = -1,
    SDL_SENSOR_UNKNOWN,
    SDL_SENSOR_ACCEL,
    SDL_SENSOR_GYRO,
    SDL_SENSOR_ACCEL_L,
    SDL_SENSOR_GYRO_L,
    SDL_SENSOR_ACCEL_R,
    SDL_SENSOR_GYRO_R,
    SDL_SENSOR_COUNT
} SDL_SensorType;
#define SDL_STANDARD_GRAVITY 9.80665f

typedef Uint32 SDL_JoystickID;
typedef struct SDL_Joystick SDL_Joystick;
typedef enum SDL_JoystickType {
    SDL_JOYSTICK_TYPE_UNKNOWN,
    SDL_JOYSTICK_TYPE_GAMEPAD,
    SDL_JOYSTICK_TYPE_WHEEL,
    SDL_JOYSTICK_TYPE_ARCADE_STICK,
    SDL_JOYSTICK_TYPE_FLIGHT_STICK,
    SDL_JOYSTICK_TYPE_DANCE_PAD,
    SDL_JOYSTICK_TYPE_GUITAR,
    SDL_JOYSTICK_TYPE_DRUM_KIT,
    SDL_JOYSTICK_TYPE_ARCADE_PAD,
    SDL_JOYSTICK_TYPE_THROTTLE,
    SDL_JOYSTICK_TYPE_COUNT
} SDL_JoystickType;
typedef enum SDL_JoystickConnectionState {
    SDL_JOYSTICK_CONNECTION_INVALID = -1,
    SDL_JOYSTICK_CONNECTION_UNKNOWN,
    SDL_JOYSTICK_CONNECTION_WIRED,
    SDL_JOYSTICK_CONNECTION_WIRELESS
} SDL_JoystickConnectionState;
typedef enum SDL_PowerState {
    SDL_POWERSTATE_ERROR = -1,
    SDL_POWERSTATE_UNKNOWN,
    SDL_POWERSTATE_ON_BATTERY,
    SDL_POWERSTATE_NO_BATTERY,
    SDL_POWERSTATE_CHARGING,
    SDL_POWERSTATE_CHARGED
} SDL_PowerState;
#define SDL_JOYSTICK_AXIS_MAX 32767
#define SDL_JOYSTICK_AXIS_MIN -32768

typedef struct SDL_VirtualJoystickTouchpadDesc {
    Uint16 nfingers;
    Uint16 padding[3];
} SDL_VirtualJoystickTouchpadDesc;
typedef struct SDL_VirtualJoystickSensorDesc {
    SDL_SensorType type;
    float rate;
} SDL_VirtualJoystickSensorDesc;
typedef struct SDL_VirtualJoystickDesc {
    Uint32 version;
    Uint16 type;
    Uint16 padding;
    Uint16 vendor_id;
    Uint16 product_id;
    Uint16 naxes;
    Uint16 nbuttons;
    Uint16 nballs;
    Uint16 nhats;
    Uint16 ntouchpads;
    Uint16 nsensors;
    Uint16 padding2[2];
    Uint32 button_mask;
    Uint32 axis_mask;
    const char *name;
    const SDL_VirtualJoystickTouchpadDesc *touchpads;
    const SDL_VirtualJoystickSensorDesc *sensors;
    void *userdata;
    void(SDLCALL *Update)(void *userdata);
    void(SDLCALL *SetPlayerIndex)(void *userdata, int player_index);
    bool(SDLCALL *Rumble)(void *userdata, Uint16 low_frequency_rumble, Uint16 high_frequency_rumble);
    bool(SDLCALL *RumbleTriggers)(void *userdata, Uint16 left_rumble, Uint16 right_rumble);
    bool(SDLCALL *SetLED)(void *userdata, Uint8 red, Uint8 green, Uint8 blue);
    bool(SDLCALL *SendEffect)(void *userdata, const void *data, int size);
    bool(SDLCALL *SetSensorsEnabled)(void *userdata, bool enabled);
    void(SDLCALL *Cleanup)(void *userdata);
} SDL_VirtualJoystickDesc;

bool SDL_HasJoystick(void);
SDL_JoystickID *SDL_GetJoysticks(int *count);
SDL_Joystick *SDL_OpenJoystick(SDL_JoystickID instance_id);
SDL_Joystick *SDL_GetJoystickFromID(SDL_JoystickID instance_id);
void SDL_CloseJoystick(SDL_Joystick *joystick);
SDL_JoystickID SDL_GetJoystickID(SDL_Joystick *joystick);
const char *SDL_GetJoystickName(SDL_Joystick *joystick);
const char *SDL_GetJoystickNameForID(SDL_JoystickID instance_id);
SDL_JoystickType SDL_GetJoystickType(SDL_Joystick *joystick);
Uint16 SDL_GetJoystickVendor(SDL_Joystick *joystick);
Uint16 SDL_GetJoystickProduct(SDL_Joystick *joystick);
SDL_GUID SDL_GetJoystickGUID(SDL_Joystick *joystick);
SDL_GUID SDL_GetJoystickGUIDForID(SDL_JoystickID instance_id);
bool SDL_JoystickConnected(SDL_Joystick *joystick);
int SDL_GetNumJoystickAxes(SDL_Joystick *joystick);
int SDL_GetNumJoystickButtons(SDL_Joystick *joystick);
Sint16 SDL_GetJoystickAxis(SDL_Joystick *joystick, int axis);
bool SDL_GetJoystickButton(SDL_Joystick *joystick, int button);
bool SDL_RumbleJoystick(SDL_Joystick *joystick, Uint16 low_frequency_rumble, Uint16 high_frequency_rumble, Uint32 duration_ms);
void SDL_UpdateJoysticks(void);
void SDL_SetJoystickEventsEnabled(bool enabled);
bool SDL_JoystickEventsEnabled(void);
bool SDL_IsJoystickVirtual(SDL_JoystickID instance_id);
SDL_JoystickID SDL_AttachVirtualJoystick(const SDL_VirtualJoystickDesc *desc);
bool SDL_DetachVirtualJoystick(SDL_JoystickID instance_id);
bool SDL_SetJoystickVirtualAxis(SDL_Joystick *joystick, int axis, Sint16 value);
bool SDL_SetJoystickVirtualButton(SDL_Joystick *joystick, int button, bool down);
bool SDL_SetJoystickVirtualBall(SDL_Joystick *joystick, int ball, Sint16 xrel, Sint16 yrel);
bool SDL_SetJoystickVirtualHat(SDL_Joystick *joystick, int hat, Uint8 value);
bool SDL_SetJoystickVirtualTouchpad(SDL_Joystick *joystick, int touchpad, int finger, bool down, float x, float y, float pressure);
bool SDL_SendJoystickVirtualSensorData(SDL_Joystick *joystick, SDL_SensorType type, Uint64 sensor_timestamp,
                                       const float *data, int num_values);

typedef struct SDL_Gamepad SDL_Gamepad;
typedef enum SDL_GamepadType {
    SDL_GAMEPAD_TYPE_UNKNOWN = 0,
    SDL_GAMEPAD_TYPE_STANDARD,
    SDL_GAMEPAD_TYPE_XBOX360,
    SDL_GAMEPAD_TYPE_XBOXONE,
    SDL_GAMEPAD_TYPE_PS3,
    SDL_GAMEPAD_TYPE_PS4,
    SDL_GAMEPAD_TYPE_PS5,
    SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO,
    SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT,
    SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT,
    SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR,
    SDL_GAMEPAD_TYPE_GAMECUBE,
    SDL_GAMEPAD_TYPE_COUNT
} SDL_GamepadType;
typedef enum SDL_GamepadButton {
    SDL_GAMEPAD_BUTTON_INVALID = -1,
    SDL_GAMEPAD_BUTTON_SOUTH,
    SDL_GAMEPAD_BUTTON_EAST,
    SDL_GAMEPAD_BUTTON_WEST,
    SDL_GAMEPAD_BUTTON_NORTH,
    SDL_GAMEPAD_BUTTON_BACK,
    SDL_GAMEPAD_BUTTON_GUIDE,
    SDL_GAMEPAD_BUTTON_START,
    SDL_GAMEPAD_BUTTON_LEFT_STICK,
    SDL_GAMEPAD_BUTTON_RIGHT_STICK,
    SDL_GAMEPAD_BUTTON_LEFT_SHOULDER,
    SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER,
    SDL_GAMEPAD_BUTTON_DPAD_UP,
    SDL_GAMEPAD_BUTTON_DPAD_DOWN,
    SDL_GAMEPAD_BUTTON_DPAD_LEFT,
    SDL_GAMEPAD_BUTTON_DPAD_RIGHT,
    SDL_GAMEPAD_BUTTON_MISC1,
    SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1,
    SDL_GAMEPAD_BUTTON_LEFT_PADDLE1,
    SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2,
    SDL_GAMEPAD_BUTTON_LEFT_PADDLE2,
    SDL_GAMEPAD_BUTTON_TOUCHPAD,
    SDL_GAMEPAD_BUTTON_MISC2,
    SDL_GAMEPAD_BUTTON_MISC3,
    SDL_GAMEPAD_BUTTON_MISC4,
    SDL_GAMEPAD_BUTTON_MISC5,
    SDL_GAMEPAD_BUTTON_MISC6,
    SDL_GAMEPAD_BUTTON_COUNT
} SDL_GamepadButton;
typedef enum SDL_GamepadButtonLabel {
    SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN,
    SDL_GAMEPAD_BUTTON_LABEL_A,
    SDL_GAMEPAD_BUTTON_LABEL_B,
    SDL_GAMEPAD_BUTTON_LABEL_X,
    SDL_GAMEPAD_BUTTON_LABEL_Y,
    SDL_GAMEPAD_BUTTON_LABEL_CROSS,
    SDL_GAMEPAD_BUTTON_LABEL_CIRCLE,
    SDL_GAMEPAD_BUTTON_LABEL_SQUARE,
    SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE
} SDL_GamepadButtonLabel;
typedef enum SDL_GamepadAxis {
    SDL_GAMEPAD_AXIS_INVALID = -1,
    SDL_GAMEPAD_AXIS_LEFTX,
    SDL_GAMEPAD_AXIS_LEFTY,
    SDL_GAMEPAD_AXIS_RIGHTX,
    SDL_GAMEPAD_AXIS_RIGHTY,
    SDL_GAMEPAD_AXIS_LEFT_TRIGGER,
    SDL_GAMEPAD_AXIS_RIGHT_TRIGGER,
    SDL_GAMEPAD_AXIS_COUNT
} SDL_GamepadAxis;

bool SDL_HasGamepad(void);
SDL_JoystickID *SDL_GetGamepads(int *count);
bool SDL_IsGamepad(SDL_JoystickID instance_id);
SDL_Gamepad *SDL_OpenGamepad(SDL_JoystickID instance_id);
SDL_Gamepad *SDL_GetGamepadFromID(SDL_JoystickID instance_id);
SDL_Gamepad *SDL_GetGamepadFromPlayerIndex(int player_index);
void SDL_CloseGamepad(SDL_Gamepad *gamepad);
bool SDL_GamepadConnected(SDL_Gamepad *gamepad);
SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad *gamepad);
SDL_Joystick *SDL_GetGamepadJoystick(SDL_Gamepad *gamepad);
SDL_PropertiesID SDL_GetGamepadProperties(SDL_Gamepad *gamepad);
const char *SDL_GetGamepadName(SDL_Gamepad *gamepad);
const char *SDL_GetGamepadNameForID(SDL_JoystickID instance_id);
const char *SDL_GetGamepadPath(SDL_Gamepad *gamepad);
const char *SDL_GetGamepadPathForID(SDL_JoystickID instance_id);
const char *SDL_GetGamepadSerial(SDL_Gamepad *gamepad);
Uint64 SDL_GetGamepadSteamHandle(SDL_Gamepad *gamepad);
SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad *gamepad);
SDL_GamepadType SDL_GetGamepadTypeForID(SDL_JoystickID instance_id);
SDL_GamepadType SDL_GetRealGamepadType(SDL_Gamepad *gamepad);
Uint16 SDL_GetGamepadVendor(SDL_Gamepad *gamepad);
Uint16 SDL_GetGamepadVendorForID(SDL_JoystickID instance_id);
Uint16 SDL_GetGamepadProduct(SDL_Gamepad *gamepad);
Uint16 SDL_GetGamepadProductForID(SDL_JoystickID instance_id);
SDL_GUID SDL_GetGamepadGUIDForID(SDL_JoystickID instance_id);
int SDL_GetGamepadPlayerIndex(SDL_Gamepad *gamepad);
bool SDL_SetGamepadPlayerIndex(SDL_Gamepad *gamepad, int player_index);
SDL_JoystickConnectionState SDL_GetGamepadConnectionState(SDL_Gamepad *gamepad);
SDL_PowerState SDL_GetGamepadPowerInfo(SDL_Gamepad *gamepad, int *percent);
bool SDL_GamepadHasButton(SDL_Gamepad *gamepad, SDL_GamepadButton button);
bool SDL_GamepadHasAxis(SDL_Gamepad *gamepad, SDL_GamepadAxis axis);
bool SDL_GetGamepadButton(SDL_Gamepad *gamepad, SDL_GamepadButton button);
Sint16 SDL_GetGamepadAxis(SDL_Gamepad *gamepad, SDL_GamepadAxis axis);
SDL_GamepadButtonLabel SDL_GetGamepadButtonLabel(SDL_Gamepad *gamepad, SDL_GamepadButton button);
SDL_GamepadButtonLabel SDL_GetGamepadButtonLabelForType(SDL_GamepadType type, SDL_GamepadButton button);
bool SDL_GamepadHasSensor(SDL_Gamepad *gamepad, SDL_SensorType type);
bool SDL_SetGamepadSensorEnabled(SDL_Gamepad *gamepad, SDL_SensorType type, bool enabled);
bool SDL_GamepadSensorEnabled(SDL_Gamepad *gamepad, SDL_SensorType type);
float SDL_GetGamepadSensorDataRate(SDL_Gamepad *gamepad, SDL_SensorType type);
bool SDL_GetGamepadSensorData(SDL_Gamepad *gamepad, SDL_SensorType type, float *data, int num_values);
int SDL_GetNumGamepadTouchpads(SDL_Gamepad *gamepad);
bool SDL_RumbleGamepad(SDL_Gamepad *gamepad, Uint16 low_frequency_rumble, Uint16 high_frequency_rumble, Uint32 duration_ms);
bool SDL_RumbleGamepadTriggers(SDL_Gamepad *gamepad, Uint16 left_rumble, Uint16 right_rumble, Uint32 duration_ms);
bool SDL_SetGamepadLED(SDL_Gamepad *gamepad, Uint8 red, Uint8 green, Uint8 blue);
bool SDL_SendGamepadEffect(SDL_Gamepad *gamepad, const void *data, int size);
void SDL_UpdateGamepads(void);
void SDL_SetGamepadEventsEnabled(bool enabled);
bool SDL_GamepadEventsEnabled(void);
int SDL_AddGamepadMapping(const char *mapping);
const char *SDL_GetGamepadStringForButton(SDL_GamepadButton button);
const char *SDL_GetGamepadStringForAxis(SDL_GamepadAxis axis);

/* ------------------------------------------------------------------ HID (no raw devices on the console) */
typedef struct SDL_hid_device SDL_hid_device;
typedef enum SDL_hid_bus_type {
    SDL_HID_API_BUS_UNKNOWN = 0x00,
    SDL_HID_API_BUS_USB = 0x01,
    SDL_HID_API_BUS_BLUETOOTH = 0x02,
    SDL_HID_API_BUS_I2C = 0x03,
    SDL_HID_API_BUS_SPI = 0x04
} SDL_hid_bus_type;
typedef struct SDL_hid_device_info {
    char *path;
    unsigned short vendor_id;
    unsigned short product_id;
    wchar_t *serial_number;
    unsigned short release_number;
    wchar_t *manufacturer_string;
    wchar_t *product_string;
    unsigned short usage_page;
    unsigned short usage;
    int interface_number;
    int interface_class;
    int interface_subclass;
    int interface_protocol;
    SDL_hid_bus_type bus_type;
    struct SDL_hid_device_info *next;
} SDL_hid_device_info;
int SDL_hid_init(void);
int SDL_hid_exit(void);
SDL_hid_device_info *SDL_hid_enumerate(unsigned short vendor_id, unsigned short product_id);
void SDL_hid_free_enumeration(SDL_hid_device_info *devs);
SDL_hid_device *SDL_hid_open(unsigned short vendor_id, unsigned short product_id, const wchar_t *serial_number);
SDL_hid_device *SDL_hid_open_path(const char *path);
int SDL_hid_write(SDL_hid_device *dev, const unsigned char *data, size_t length);
int SDL_hid_read_timeout(SDL_hid_device *dev, unsigned char *data, size_t length, int milliseconds);
int SDL_hid_read(SDL_hid_device *dev, unsigned char *data, size_t length);
int SDL_hid_set_nonblocking(SDL_hid_device *dev, int nonblock);
int SDL_hid_send_feature_report(SDL_hid_device *dev, const unsigned char *data, size_t length);
int SDL_hid_get_feature_report(SDL_hid_device *dev, unsigned char *data, size_t length);
int SDL_hid_close(SDL_hid_device *dev);

/* ------------------------------------------------------------------ audio (SDL_audio.h) */
typedef enum SDL_AudioFormat {
    SDL_AUDIO_UNKNOWN = 0x0000u,
    SDL_AUDIO_U8 = 0x0008u,
    SDL_AUDIO_S8 = 0x8008u,
    SDL_AUDIO_S16LE = 0x8010u,
    SDL_AUDIO_S16BE = 0x9010u,
    SDL_AUDIO_S32LE = 0x8020u,
    SDL_AUDIO_S32BE = 0x9020u,
    SDL_AUDIO_F32LE = 0x8120u,
    SDL_AUDIO_F32BE = 0x9120u,
    SDL_AUDIO_S16 = SDL_AUDIO_S16LE,
    SDL_AUDIO_S32 = SDL_AUDIO_S32LE,
    SDL_AUDIO_F32 = SDL_AUDIO_F32LE
} SDL_AudioFormat;
#define SDL_AUDIO_MASK_BITSIZE (0xFFu)
#define SDL_AUDIO_BITSIZE(x) ((x) & SDL_AUDIO_MASK_BITSIZE)
#define SDL_AUDIO_BYTESIZE(x) (SDL_AUDIO_BITSIZE(x) / 8)
#define SDL_AUDIO_FRAMESIZE(x) (SDL_AUDIO_BYTESIZE((x).format) * (x).channels)
typedef Uint32 SDL_AudioDeviceID;
#define SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK ((SDL_AudioDeviceID)0xFFFFFFFFu)
#define SDL_AUDIO_DEVICE_DEFAULT_RECORDING ((SDL_AudioDeviceID)0xFFFFFFFEu)
typedef struct SDL_AudioSpec {
    SDL_AudioFormat format;
    int channels;
    int freq;
} SDL_AudioSpec;
typedef struct SDL_AudioStream SDL_AudioStream;
typedef void(SDLCALL *SDL_AudioStreamCallback)(void *userdata, SDL_AudioStream *stream, int additional_amount, int total_amount);
int SDL_GetNumAudioDrivers(void);
const char *SDL_GetAudioDriver(int index);
const char *SDL_GetCurrentAudioDriver(void);
SDL_AudioDeviceID *SDL_GetAudioPlaybackDevices(int *count);
SDL_AudioDeviceID *SDL_GetAudioRecordingDevices(int *count);
const char *SDL_GetAudioDeviceName(SDL_AudioDeviceID devid);
bool SDL_GetAudioDeviceFormat(SDL_AudioDeviceID devid, SDL_AudioSpec *spec, int *sample_frames);
SDL_AudioDeviceID SDL_OpenAudioDevice(SDL_AudioDeviceID devid, const SDL_AudioSpec *spec);
void SDL_CloseAudioDevice(SDL_AudioDeviceID devid);
bool SDL_PauseAudioDevice(SDL_AudioDeviceID devid);
bool SDL_ResumeAudioDevice(SDL_AudioDeviceID devid);
SDL_AudioStream *SDL_CreateAudioStream(const SDL_AudioSpec *src_spec, const SDL_AudioSpec *dst_spec);
SDL_AudioStream *SDL_OpenAudioDeviceStream(SDL_AudioDeviceID devid, const SDL_AudioSpec *spec,
                                           SDL_AudioStreamCallback callback, void *userdata);
bool SDL_BindAudioStream(SDL_AudioDeviceID devid, SDL_AudioStream *stream);
void SDL_UnbindAudioStream(SDL_AudioStream *stream);
SDL_AudioDeviceID SDL_GetAudioStreamDevice(SDL_AudioStream *stream);
bool SDL_GetAudioStreamFormat(SDL_AudioStream *stream, SDL_AudioSpec *src_spec, SDL_AudioSpec *dst_spec);
bool SDL_PutAudioStreamData(SDL_AudioStream *stream, const void *buf, int len);
int SDL_GetAudioStreamData(SDL_AudioStream *stream, void *buf, int len);
int SDL_GetAudioStreamAvailable(SDL_AudioStream *stream);
int SDL_GetAudioStreamQueued(SDL_AudioStream *stream);
bool SDL_FlushAudioStream(SDL_AudioStream *stream);
bool SDL_ClearAudioStream(SDL_AudioStream *stream);
float SDL_GetAudioStreamGain(SDL_AudioStream *stream);
bool SDL_SetAudioStreamGain(SDL_AudioStream *stream, float gain);
float SDL_GetAudioStreamFrequencyRatio(SDL_AudioStream *stream);
bool SDL_SetAudioStreamFrequencyRatio(SDL_AudioStream *stream, float ratio);
bool SDL_SetAudioStreamGetCallback(SDL_AudioStream *stream, SDL_AudioStreamCallback callback, void *userdata);
bool SDL_SetAudioStreamPutCallback(SDL_AudioStream *stream, SDL_AudioStreamCallback callback, void *userdata);
bool SDL_PauseAudioStreamDevice(SDL_AudioStream *stream);
bool SDL_ResumeAudioStreamDevice(SDL_AudioStream *stream);
bool SDL_AudioStreamDevicePaused(SDL_AudioStream *stream);
bool SDL_LockAudioStream(SDL_AudioStream *stream);
bool SDL_UnlockAudioStream(SDL_AudioStream *stream);
void SDL_DestroyAudioStream(SDL_AudioStream *stream);

/* ------------------------------------------------------------------ events (SDL_events.h) */
typedef enum SDL_EventType {
    SDL_EVENT_FIRST = 0,
    SDL_EVENT_QUIT = 0x100,
    SDL_EVENT_TERMINATING,
    SDL_EVENT_LOW_MEMORY,
    SDL_EVENT_WILL_ENTER_BACKGROUND,
    SDL_EVENT_DID_ENTER_BACKGROUND,
    SDL_EVENT_WILL_ENTER_FOREGROUND,
    SDL_EVENT_DID_ENTER_FOREGROUND,
    SDL_EVENT_LOCALE_CHANGED,
    SDL_EVENT_SYSTEM_THEME_CHANGED,
    SDL_EVENT_DISPLAY_ORIENTATION = 0x151,
    SDL_EVENT_DISPLAY_ADDED,
    SDL_EVENT_DISPLAY_REMOVED,
    SDL_EVENT_DISPLAY_MOVED,
    SDL_EVENT_DISPLAY_DESKTOP_MODE_CHANGED,
    SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED,
    SDL_EVENT_DISPLAY_CONTENT_SCALE_CHANGED,
    SDL_EVENT_DISPLAY_USABLE_BOUNDS_CHANGED,
    SDL_EVENT_WINDOW_SHOWN = 0x202,
    SDL_EVENT_WINDOW_HIDDEN,
    SDL_EVENT_WINDOW_EXPOSED,
    SDL_EVENT_WINDOW_MOVED,
    SDL_EVENT_WINDOW_RESIZED,
    SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED,
    SDL_EVENT_WINDOW_METAL_VIEW_RESIZED,
    SDL_EVENT_WINDOW_MINIMIZED,
    SDL_EVENT_WINDOW_MAXIMIZED,
    SDL_EVENT_WINDOW_RESTORED,
    SDL_EVENT_WINDOW_MOUSE_ENTER,
    SDL_EVENT_WINDOW_MOUSE_LEAVE,
    SDL_EVENT_WINDOW_FOCUS_GAINED,
    SDL_EVENT_WINDOW_FOCUS_LOST,
    SDL_EVENT_WINDOW_CLOSE_REQUESTED,
    SDL_EVENT_WINDOW_HIT_TEST,
    SDL_EVENT_WINDOW_ICCPROF_CHANGED,
    SDL_EVENT_WINDOW_DISPLAY_CHANGED,
    SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED,
    SDL_EVENT_WINDOW_SAFE_AREA_CHANGED,
    SDL_EVENT_WINDOW_OCCLUDED,
    SDL_EVENT_WINDOW_ENTER_FULLSCREEN,
    SDL_EVENT_WINDOW_LEAVE_FULLSCREEN,
    SDL_EVENT_WINDOW_DESTROYED,
    SDL_EVENT_WINDOW_HDR_STATE_CHANGED,
    SDL_EVENT_KEY_DOWN = 0x300,
    SDL_EVENT_KEY_UP,
    SDL_EVENT_TEXT_EDITING,
    SDL_EVENT_TEXT_INPUT,
    SDL_EVENT_KEYMAP_CHANGED,
    SDL_EVENT_KEYBOARD_ADDED,
    SDL_EVENT_KEYBOARD_REMOVED,
    SDL_EVENT_TEXT_EDITING_CANDIDATES,
    SDL_EVENT_SCREEN_KEYBOARD_SHOWN,
    SDL_EVENT_SCREEN_KEYBOARD_HIDDEN,
    SDL_EVENT_MOUSE_MOTION = 0x400,
    SDL_EVENT_MOUSE_BUTTON_DOWN,
    SDL_EVENT_MOUSE_BUTTON_UP,
    SDL_EVENT_MOUSE_WHEEL,
    SDL_EVENT_MOUSE_ADDED,
    SDL_EVENT_MOUSE_REMOVED,
    SDL_EVENT_JOYSTICK_AXIS_MOTION = 0x600,
    SDL_EVENT_JOYSTICK_BALL_MOTION,
    SDL_EVENT_JOYSTICK_HAT_MOTION,
    SDL_EVENT_JOYSTICK_BUTTON_DOWN,
    SDL_EVENT_JOYSTICK_BUTTON_UP,
    SDL_EVENT_JOYSTICK_ADDED,
    SDL_EVENT_JOYSTICK_REMOVED,
    SDL_EVENT_JOYSTICK_BATTERY_UPDATED,
    SDL_EVENT_JOYSTICK_UPDATE_COMPLETE,
    SDL_EVENT_GAMEPAD_AXIS_MOTION = 0x650,
    SDL_EVENT_GAMEPAD_BUTTON_DOWN,
    SDL_EVENT_GAMEPAD_BUTTON_UP,
    SDL_EVENT_GAMEPAD_ADDED,
    SDL_EVENT_GAMEPAD_REMOVED,
    SDL_EVENT_GAMEPAD_REMAPPED,
    SDL_EVENT_GAMEPAD_TOUCHPAD_DOWN,
    SDL_EVENT_GAMEPAD_TOUCHPAD_MOTION,
    SDL_EVENT_GAMEPAD_TOUCHPAD_UP,
    SDL_EVENT_GAMEPAD_SENSOR_UPDATE,
    SDL_EVENT_GAMEPAD_UPDATE_COMPLETE,
    SDL_EVENT_GAMEPAD_STEAM_HANDLE_UPDATED,
    SDL_EVENT_FINGER_DOWN = 0x700,
    SDL_EVENT_FINGER_UP,
    SDL_EVENT_FINGER_MOTION,
    SDL_EVENT_FINGER_CANCELED,
    SDL_EVENT_CLIPBOARD_UPDATE = 0x900,
    SDL_EVENT_DROP_FILE = 0x1000,
    SDL_EVENT_DROP_TEXT,
    SDL_EVENT_DROP_BEGIN,
    SDL_EVENT_DROP_COMPLETE,
    SDL_EVENT_DROP_POSITION,
    SDL_EVENT_AUDIO_DEVICE_ADDED = 0x1100,
    SDL_EVENT_AUDIO_DEVICE_REMOVED,
    SDL_EVENT_AUDIO_DEVICE_FORMAT_CHANGED,
    SDL_EVENT_SENSOR_UPDATE = 0x1200,
    SDL_EVENT_RENDER_TARGETS_RESET = 0x2000,
    SDL_EVENT_RENDER_DEVICE_RESET,
    SDL_EVENT_RENDER_DEVICE_LOST,
    SDL_EVENT_POLL_SENTINEL = 0x7F00,
    SDL_EVENT_USER = 0x8000,
    SDL_EVENT_LAST = 0xFFFF,
    SDL_EVENT_ENUM_PADDING = 0x7FFFFFFF
} SDL_EventType;

typedef struct SDL_CommonEvent {
    Uint32 type;
    Uint32 reserved;
    Uint64 timestamp;
} SDL_CommonEvent;
typedef struct SDL_DisplayEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_DisplayID displayID;
    Sint32 data1;
    Sint32 data2;
} SDL_DisplayEvent;
typedef struct SDL_WindowEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_WindowID windowID;
    Sint32 data1;
    Sint32 data2;
} SDL_WindowEvent;
typedef struct SDL_KeyboardDeviceEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_KeyboardID which;
} SDL_KeyboardDeviceEvent;
typedef struct SDL_KeyboardEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_WindowID windowID;
    SDL_KeyboardID which;
    SDL_Scancode scancode;
    SDL_Keycode key;
    SDL_Keymod mod;
    Uint16 raw;
    bool down;
    bool repeat;
} SDL_KeyboardEvent;
typedef struct SDL_TextEditingEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_WindowID windowID;
    const char *text;
    Sint32 start;
    Sint32 length;
} SDL_TextEditingEvent;
typedef struct SDL_TextInputEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_WindowID windowID;
    const char *text;
} SDL_TextInputEvent;
typedef struct SDL_MouseDeviceEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_MouseID which;
} SDL_MouseDeviceEvent;
typedef struct SDL_MouseMotionEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_WindowID windowID;
    SDL_MouseID which;
    SDL_MouseButtonFlags state;
    float x;
    float y;
    float xrel;
    float yrel;
} SDL_MouseMotionEvent;
typedef struct SDL_MouseButtonEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_WindowID windowID;
    SDL_MouseID which;
    Uint8 button;
    bool down;
    Uint8 clicks;
    Uint8 padding;
    float x;
    float y;
} SDL_MouseButtonEvent;
typedef struct SDL_MouseWheelEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_WindowID windowID;
    SDL_MouseID which;
    float x;
    float y;
    SDL_MouseWheelDirection direction;
    float mouse_x;
    float mouse_y;
    Sint32 integer_x;
    Sint32 integer_y;
} SDL_MouseWheelEvent;
typedef struct SDL_JoyAxisEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_JoystickID which;
    Uint8 axis;
    Uint8 padding1;
    Uint8 padding2;
    Uint8 padding3;
    Sint16 value;
    Uint16 padding4;
} SDL_JoyAxisEvent;
typedef struct SDL_JoyButtonEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_JoystickID which;
    Uint8 button;
    bool down;
    Uint8 padding1;
    Uint8 padding2;
} SDL_JoyButtonEvent;
typedef struct SDL_JoyDeviceEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_JoystickID which;
} SDL_JoyDeviceEvent;
typedef struct SDL_GamepadAxisEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_JoystickID which;
    Uint8 axis;
    Uint8 padding1;
    Uint8 padding2;
    Uint8 padding3;
    Sint16 value;
    Uint16 padding4;
} SDL_GamepadAxisEvent;
typedef struct SDL_GamepadButtonEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_JoystickID which;
    Uint8 button;
    bool down;
    Uint8 padding1;
    Uint8 padding2;
} SDL_GamepadButtonEvent;
typedef struct SDL_GamepadDeviceEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_JoystickID which;
} SDL_GamepadDeviceEvent;
typedef struct SDL_GamepadTouchpadEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_JoystickID which;
    Sint32 touchpad;
    Sint32 finger;
    float x;
    float y;
    float pressure;
} SDL_GamepadTouchpadEvent;
typedef struct SDL_GamepadSensorEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_JoystickID which;
    Sint32 sensor;
    float data[3];
    Uint64 sensor_timestamp;
} SDL_GamepadSensorEvent;
typedef struct SDL_AudioDeviceEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_AudioDeviceID which;
    bool recording;
    Uint8 padding1;
    Uint8 padding2;
    Uint8 padding3;
} SDL_AudioDeviceEvent;
typedef struct SDL_TouchFingerEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_TouchID touchID;
    SDL_FingerID fingerID;
    float x;
    float y;
    float dx;
    float dy;
    float pressure;
    SDL_WindowID windowID;
} SDL_TouchFingerEvent;
typedef struct SDL_DropEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_WindowID windowID;
    float x;
    float y;
    const char *source;
    const char *data;
} SDL_DropEvent;
typedef struct SDL_SensorEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_SensorID which;
    float data[6];
    Uint64 sensor_timestamp;
} SDL_SensorEvent;
typedef struct SDL_QuitEvent {
    SDL_EventType type;
    Uint32 reserved;
    Uint64 timestamp;
} SDL_QuitEvent;
typedef struct SDL_UserEvent {
    Uint32 type;
    Uint32 reserved;
    Uint64 timestamp;
    SDL_WindowID windowID;
    Sint32 code;
    void *data1;
    void *data2;
} SDL_UserEvent;

typedef union SDL_Event {
    Uint32 type;
    SDL_CommonEvent common;
    SDL_DisplayEvent display;
    SDL_WindowEvent window;
    SDL_KeyboardDeviceEvent kdevice;
    SDL_KeyboardEvent key;
    SDL_TextEditingEvent edit;
    SDL_TextInputEvent text;
    SDL_MouseDeviceEvent mdevice;
    SDL_MouseMotionEvent motion;
    SDL_MouseButtonEvent button;
    SDL_MouseWheelEvent wheel;
    SDL_JoyDeviceEvent jdevice;
    SDL_JoyAxisEvent jaxis;
    SDL_JoyButtonEvent jbutton;
    SDL_GamepadDeviceEvent gdevice;
    SDL_GamepadAxisEvent gaxis;
    SDL_GamepadButtonEvent gbutton;
    SDL_GamepadTouchpadEvent gtouchpad;
    SDL_GamepadSensorEvent gsensor;
    SDL_AudioDeviceEvent adevice;
    SDL_SensorEvent sensor;
    SDL_QuitEvent quit;
    SDL_UserEvent user;
    SDL_TouchFingerEvent tfinger;
    SDL_DropEvent drop;
    Uint8 padding[128];
} SDL_Event;
#ifdef __cplusplus
static_assert(sizeof(SDL_Event) == 128, "SDL_Event is 128 bytes");
#else
_Static_assert(sizeof(SDL_Event) == 128, "SDL_Event is 128 bytes");
#endif

typedef enum SDL_EventAction { SDL_ADDEVENT, SDL_PEEKEVENT, SDL_GETEVENT } SDL_EventAction;
typedef bool(SDLCALL *SDL_EventFilter)(void *userdata, SDL_Event *event);
void SDL_PumpEvents(void);
int SDL_PeepEvents(SDL_Event *events, int numevents, SDL_EventAction action, Uint32 minType, Uint32 maxType);
bool SDL_HasEvent(Uint32 type);
bool SDL_HasEvents(Uint32 minType, Uint32 maxType);
void SDL_FlushEvent(Uint32 type);
void SDL_FlushEvents(Uint32 minType, Uint32 maxType);
bool SDL_PollEvent(SDL_Event *event);
bool SDL_WaitEvent(SDL_Event *event);
bool SDL_WaitEventTimeout(SDL_Event *event, Sint32 timeoutMS);
bool SDL_PushEvent(SDL_Event *event);
void SDL_SetEventFilter(SDL_EventFilter filter, void *userdata);
bool SDL_AddEventWatch(SDL_EventFilter filter, void *userdata);
void SDL_RemoveEventWatch(SDL_EventFilter filter, void *userdata);
void SDL_SetEventEnabled(Uint32 type, bool enabled);
bool SDL_EventEnabled(Uint32 type);
Uint32 SDL_RegisterEvents(int numevents);
SDL_Window *SDL_GetWindowFromEvent(const SDL_Event *event);

/* ------------------------------------------------------------------ the console's own (OdysseyPS5) */
/* The display mode SDL_Vulkan_CreateSurface picked (or the one asked for before it), in pixels and mHz. */
void SDL_PS5_GetDisplayMode(int *w, int *h, int *refresh_mhz);
/* The DualSense light bar of a gamepad (scePadSetLightBar). */
bool SDL_PS5_SetLightBar(SDL_Gamepad *gamepad, Uint8 red, Uint8 green, Uint8 blue);

#ifdef __cplusplus
}
#endif

#endif /* ODYSSEY_PS5_SDL_H */
