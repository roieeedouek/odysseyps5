/* OdysseyPS5: the SDL3 the runtime calls, on the PS5 (declared in ps5/sdl3_ps5/SDL3/SDL.h).
 *
 *  - display:  one window on the console's one display. SDL_Vulkan_CreateSurface makes a VK_KHR_display plane surface
 *              on the mode ODYSSEY_PS5_DISPLAY (3840x2160 default; 2560x1440, 1920x1080) at ODYSSEY_PS5_HZ (60 default:
 *              59.94 Hz, or 120: 119.88 Hz) through RADV's own vk_icdGetInstanceProcAddr (linked in), and every size
 *              query answers that mode.
 *  - input:    up to four DualSense pads, one per signed-in user (libScePad), as SDL gamepads 1..4: buttons, sticks,
 *              triggers, rumble, light bar, gyro and accelerometer (SDL units). Virtual joysticks work too (in memory).
 *              No keyboard, mouse or touch on the console.
 *  - audio:    every SDL_AudioStream is mixed by one thread into the system user's main port (libSceAudioOut, 48 kHz
 *              stereo 16-bit, 256-frame grains, ~5.3 ms each): any rate (linear resampling), S16/S32/F32/U8/S8, 1, 2,
 *              6 (5.1) or 8 (7.1) channels folded to stereo. SDL_PutAudioStreamData never blocks (a full ring drops its
 *              oldest audio) and SDL_GetAudioStreamQueued falls as the console plays, so the runtime's pacing works.
 *  - the rest: threads, mutexes, timers, files, events, hints, logs; message boxes are logged, file dialogs cancel,
 *              the 2D renderer and HID are absent (their callers already handle NULL / failure).
 */
#define VK_NO_PROTOTYPES
#include <SDL3/SDL.h>
#include <SDL3/SDL_metal.h>
#include <SDL3/SDL_vulkan.h>

#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

/* ================================================================== the console's libraries (no SDK headers) */
PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char *name); /* RADV, linked in */

int sceUserServiceInitialize(const void *params);
int sceUserServiceGetInitialUser(int32_t *user_id);
typedef struct { int32_t user_id[4]; } OdyUserList; /* unused entries -1 */
int sceUserServiceGetLoginUserIdList(OdyUserList *list);

int scePadInit(void);
int scePadOpen(int32_t user_id, int32_t port_type, int32_t index, const void *params);
int scePadGetHandle(int32_t user_id, int32_t port_type, int32_t index);
int scePadClose(int32_t handle);
int scePadRead(int32_t handle, void *data, int32_t count);
int scePadReadState(int32_t handle, void *data);
int scePadSetVibrationMode(int32_t handle, int32_t mode);
int scePadSetVibration(int32_t handle, const void *param);
int scePadSetLightBar(int32_t handle, const void *param);
int scePadSetMotionSensorState(int32_t handle, bool enable);
int scePadSetTiltCorrectionState(int32_t handle, bool enable);
int scePadSetAngularVelocityDeadbandState(int32_t handle, bool enable);

int sceAudioOutInit(void);
int sceAudioOutOpen(int32_t user, int32_t type, int32_t index, uint32_t grain, uint32_t rate, uint32_t format);
int sceAudioOutOutput(int32_t port, const void *samples);
int sceAudioOutClose(int32_t port);
int sceKernelUsleep(uint32_t microseconds);
int scePthreadSetprio(pthread_t thread, int prio);
int scePthreadSetprio(pthread_t thread, int prio);

/* One pad sample as libScePad writes it (ScePadData): 120 bytes.
   Sony libScePad ABI: orientation (0x0c), acceleration in G (0x1c), angularVelocity in rad/s (0x28). */
typedef struct OdyPadData {
    uint32_t buttons;           /* 0x00 */
    uint8_t lx, ly, rx, ry;     /* 0x04: 0..255, 128 at rest, y down-positive */
    uint8_t l2, r2;             /* 0x08: 0..255 */
    uint8_t pad0[2];            /* 0x0a */
    float orientation[4];       /* 0x0c: quaternion x, y, z, w */
    float acceleration[3];      /* 0x1c: G */
    float angular_velocity[3];  /* 0x28: rad/s */
    uint8_t touch[24];          /* 0x34: ScePadTouchData */
    int32_t connected;          /* 0x4c */
    uint64_t timestamp_us;      /* 0x50 */
    uint8_t extension[16];      /* 0x58 */
    uint8_t connected_count;    /* 0x68 */
    uint8_t reserved[15];       /* 0x69 */
} OdyPadData;
_Static_assert(sizeof(OdyPadData) == 120, "ScePadData is 120 bytes");
_Static_assert(offsetof(OdyPadData, orientation) == 0x0c, "orientation at 0x0c");
_Static_assert(offsetof(OdyPadData, acceleration) == 0x1c, "acceleration at 0x1c");
_Static_assert(offsetof(OdyPadData, angular_velocity) == 0x28, "angular velocity at 0x28");
_Static_assert(offsetof(OdyPadData, connected) == 0x4c, "connected at 0x4c");
_Static_assert(offsetof(OdyPadData, timestamp_us) == 0x50, "timestamp at 0x50");

enum {
    PS_SHARE = 0x00000001, /* (Create: the system's on retail firmware; Back when it is reported) */
    PS_L3 = 0x00000002,
    PS_R3 = 0x00000004,
    PS_OPTIONS = 0x00000008,
    PS_UP = 0x00000010,
    PS_RIGHT = 0x00000020,
    PS_DOWN = 0x00000040,
    PS_LEFT = 0x00000080,
    PS_L2 = 0x00000100,
    PS_R2 = 0x00000200,
    PS_L1 = 0x00000400,
    PS_R1 = 0x00000800,
    PS_TRIANGLE = 0x00001000,
    PS_CIRCLE = 0x00002000,
    PS_CROSS = 0x00004000,
    PS_SQUARE = 0x00008000,
    PS_TOUCH_PAD = 0x00100000,
    PS_INTERCEPTED = (int)0x80000000u, /* the shell has the pad (home screen, a system dialog) */
};
#define AUDIO_ALREADY_INITIALISED ((int)0x8026000e)

/* ================================================================== logging, errors, small things */
static void ody_log(const char *fmt, ...) SDL_PRINTF_VARARG_FUNC(1);
static void ody_log(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    fprintf(stderr, "[sdl-ps5] %s\n", buf);
    fflush(stderr);
}

static __thread char g_error[512];
const char *SDL_GetError(void) { return g_error; }
bool SDL_SetError(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_error, sizeof g_error, fmt, ap);
    va_end(ap);
    return false;
}
bool SDL_ClearError(void) {
    g_error[0] = 0;
    return true;
}
static bool unsupported(const char *what) { return SDL_SetError("%s is not available on the PS5", what); }

void *SDL_malloc(size_t size) { return malloc(size ? size : 1); }
void *SDL_calloc(size_t nmemb, size_t size) { return calloc(nmemb ? nmemb : 1, size ? size : 1); }
void *SDL_realloc(void *mem, size_t size) { return realloc(mem, size ? size : 1); }
void SDL_free(void *mem) { free(mem); }
char *SDL_strdup(const char *str) {
    size_t n = str ? strlen(str) + 1 : 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, str ? str : "", n);
    return p;
}
size_t SDL_strlcpy(char *dst, const char *src, size_t maxlen) {
    size_t n = strlen(src);
    if (maxlen) {
        size_t c = n < maxlen - 1 ? n : maxlen - 1;
        memcpy(dst, src, c);
        dst[c] = 0;
    }
    return n;
}
int SDL_snprintf(char *text, size_t maxlen, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(text, maxlen, fmt, ap);
    va_end(ap);
    return r;
}
const char *SDL_getenv(const char *name) { return getenv(name); }

static uint64_t g_rand_state = 0x9E3779B97F4A7C15ull;
static pthread_mutex_t g_rand_lock = PTHREAD_MUTEX_INITIALIZER;
void SDL_srand(Uint64 seed) {
    pthread_mutex_lock(&g_rand_lock);
    g_rand_state = seed ? seed : (Uint64)time(NULL) ^ 0x9E3779B97F4A7C15ull;
    pthread_mutex_unlock(&g_rand_lock);
}
Uint32 SDL_rand_bits(void) {
    pthread_mutex_lock(&g_rand_lock);
    g_rand_state = g_rand_state * 0xff1cd035ull + 0x05; /* (SDL's own LCG constants) */
    Uint32 r = (Uint32)(g_rand_state >> 32);
    pthread_mutex_unlock(&g_rand_lock);
    return r;
}
Sint32 SDL_rand(Sint32 n) { return n <= 0 ? 0 : (Sint32)(((Uint64)SDL_rand_bits() * (Uint64)n) >> 32); }
float SDL_randf(void) { return (float)(SDL_rand_bits() >> 8) * 0x1.0p-24f; }

/* ---- hints: a small table; a hint not set here falls back to the environment, as SDL's do */
#define MAX_HINTS 64
static struct { char name[96]; char value[160]; } g_hints[MAX_HINTS];
static int g_nhints;
static pthread_mutex_t g_hint_lock = PTHREAD_MUTEX_INITIALIZER;
bool SDL_SetHint(const char *name, const char *value) {
    if (!name) return SDL_SetError("no hint name");
    pthread_mutex_lock(&g_hint_lock);
    int i = 0;
    while (i < g_nhints && strcmp(g_hints[i].name, name)) i++;
    if (i == g_nhints && g_nhints < MAX_HINTS) SDL_strlcpy(g_hints[g_nhints++].name, name, sizeof g_hints[0].name);
    if (i < g_nhints) SDL_strlcpy(g_hints[i].value, value ? value : "", sizeof g_hints[0].value);
    pthread_mutex_unlock(&g_hint_lock);
    return i < MAX_HINTS;
}
bool SDL_SetHintWithPriority(const char *name, const char *value, int priority) {
    (void)priority;
    return SDL_SetHint(name, value);
}
const char *SDL_GetHint(const char *name) {
    const char *r = NULL;
    pthread_mutex_lock(&g_hint_lock);
    for (int i = 0; i < g_nhints; i++)
        if (!strcmp(g_hints[i].name, name)) r = g_hints[i].value;
    pthread_mutex_unlock(&g_hint_lock);
    return r ? r : getenv(name);
}
bool SDL_GetHintBoolean(const char *name, bool default_value) {
    const char *v = SDL_GetHint(name);
    if (!v || !*v) return default_value;
    return !(*v == '0' || !strcasecmp(v, "false"));
}

static void log_v(const char *level, int category, const char *fmt, va_list ap) {
    char buf[1024];
    vsnprintf(buf, sizeof buf, fmt, ap);
    (void)category;
    fprintf(stderr, "%s%s\n", level, buf);
    fflush(stderr);
}
void SDL_Log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_v("", -1, fmt, ap);
    va_end(ap);
}
#define LOG_FN(fn, level)                     \
    void fn(int category, const char *fmt, ...) { \
        va_list ap;                           \
        va_start(ap, fmt);                    \
        log_v(level, category, fmt, ap);      \
        va_end(ap);                           \
    }
LOG_FN(SDL_LogInfo, "INFO: ")
LOG_FN(SDL_LogWarn, "WARN: ")
LOG_FN(SDL_LogError, "ERROR: ")
LOG_FN(SDL_LogDebug, "DEBUG: ")

/* ================================================================== time */
static uint64_t mono_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static uint64_t g_t0;
static void ticks_init(void) {
    if (!g_t0) g_t0 = mono_ns();
}
__attribute__((constructor)) static void ody_sdl_ctor(void) { ticks_init(); }
Uint64 SDL_GetTicksNS(void) {
    ticks_init();
    return mono_ns() - g_t0;
}
Uint64 SDL_GetTicks(void) { return SDL_GetTicksNS() / 1000000ull; }
Uint64 SDL_GetPerformanceCounter(void) { return mono_ns(); }
Uint64 SDL_GetPerformanceFrequency(void) { return 1000000000ull; }
void SDL_DelayNS(Uint64 ns) {
    struct timespec t = {(time_t)(ns / 1000000000ull), (long)(ns % 1000000000ull)};
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}
void SDL_Delay(Uint32 ms) { SDL_DelayNS((Uint64)ms * 1000000ull); }
void SDL_DelayPrecise(Uint64 ns) {
    const uint64_t end = mono_ns() + ns;
    if (ns > 2000000ull) SDL_DelayNS(ns - 1500000ull); /* (sleep most of it, then spin) */
    while (mono_ns() < end) SDL_CPUPauseInstruction();
}

/* ================================================================== init, platform, main thread */
static atomic_uint g_inited;
static pthread_t g_main_thread;
static atomic_bool g_main_set;
static void pads_open(void);
static void audio_subsystem_init(void);
static void push_window_event(SDL_EventType type, SDL_WindowID id);

static void note_main_thread(void) {
    bool expected = false;
    if (atomic_compare_exchange_strong(&g_main_set, &expected, true)) g_main_thread = pthread_self();
}
bool SDL_InitSubSystem(SDL_InitFlags flags) {
    ticks_init();
    note_main_thread();
    if (flags & SDL_INIT_GAMEPAD) flags |= SDL_INIT_JOYSTICK;
    if (flags & (SDL_INIT_JOYSTICK | SDL_INIT_SENSOR | SDL_INIT_HAPTIC)) flags |= SDL_INIT_EVENTS;
    if (flags & (SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_CAMERA)) flags |= SDL_INIT_EVENTS;
    const unsigned before = atomic_fetch_or(&g_inited, flags);
    if ((flags & SDL_INIT_JOYSTICK) && !(before & SDL_INIT_JOYSTICK)) pads_open();
    if ((flags & SDL_INIT_AUDIO) && !(before & SDL_INIT_AUDIO)) audio_subsystem_init();
    return true;
}
bool SDL_Init(SDL_InitFlags flags) { return SDL_InitSubSystem(flags); }
void SDL_QuitSubSystem(SDL_InitFlags flags) { (void)flags; } /* (devices stay open: the title ends by the shell) */
SDL_InitFlags SDL_WasInit(SDL_InitFlags flags) {
    const unsigned f = atomic_load(&g_inited);
    return flags ? (f & flags) : f;
}
void SDL_Quit(void) {}
bool SDL_SetAppMetadata(const char *appname, const char *appversion, const char *appidentifier) {
    (void)appname, (void)appversion, (void)appidentifier;
    return true;
}
bool SDL_SetAppMetadataProperty(const char *name, const char *value) {
    (void)name, (void)value;
    return true;
}
int SDL_GetVersion(void) { return SDL_VERSION; }
const char *SDL_GetRevision(void) { return "OdysseyPS5 sdl3_ps5"; }
const char *SDL_GetPlatform(void) { return "PS5"; }

int SDL_GetNumLogicalCPUCores(void) {
    /* (a game process on the PS5 gets 13 of the Zen 2's 16 hardware threads, the 14th at times) */
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1 || n > 16) n = 13;
    return (int)n;
}
int SDL_GetCPUCacheLineSize(void) { return 64; }
int SDL_GetSystemRAM(void) { return 16384; } /* (GDDR6 16 GiB; a title is given ~13.5 of it) */
bool SDL_HasSSE2(void) { return true; }
bool SDL_HasSSE41(void) { return true; }
bool SDL_HasSSE42(void) { return true; }
bool SDL_HasAVX(void) { return true; }
bool SDL_HasAVX2(void) { return true; }

bool SDL_OpenURL(const char *url) {
    ody_log("OpenURL %s: no browser for a title", url ? url : "(null)");
    return unsupported("Opening a URL");
}
static char *g_clipboard;
static pthread_mutex_t g_clip_lock = PTHREAD_MUTEX_INITIALIZER;
bool SDL_SetClipboardText(const char *text) {
    pthread_mutex_lock(&g_clip_lock);
    free(g_clipboard);
    g_clipboard = text ? SDL_strdup(text) : NULL;
    pthread_mutex_unlock(&g_clip_lock);
    return true;
}
char *SDL_GetClipboardText(void) {
    pthread_mutex_lock(&g_clip_lock);
    char *r = SDL_strdup(g_clipboard ? g_clipboard : "");
    pthread_mutex_unlock(&g_clip_lock);
    return r;
}
bool SDL_HasClipboardText(void) {
    pthread_mutex_lock(&g_clip_lock);
    bool r = g_clipboard && *g_clipboard;
    pthread_mutex_unlock(&g_clip_lock);
    return r;
}

/* ---- properties: no window system handles on the console */
void *SDL_GetPointerProperty(SDL_PropertiesID props, const char *name, void *default_value) {
    (void)props, (void)name;
    return default_value;
}
Sint64 SDL_GetNumberProperty(SDL_PropertiesID props, const char *name, Sint64 default_value) {
    (void)props, (void)name;
    return default_value;
}
bool SDL_GetBooleanProperty(SDL_PropertiesID props, const char *name, bool default_value) {
    (void)props, (void)name;
    return default_value;
}
const char *SDL_GetStringProperty(SDL_PropertiesID props, const char *name, const char *default_value) {
    (void)props, (void)name;
    return default_value;
}
SDL_PropertiesID SDL_CreateProperties(void) { return 1; }
void SDL_DestroyProperties(SDL_PropertiesID props) { (void)props; }

void SDL_GUIDToString(SDL_GUID guid, char *psz, int cb) {
    static const char hex[] = "0123456789abcdef";
    if (!psz || cb <= 0) return;
    int o = 0;
    for (int i = 0; i < 16 && o + 2 < cb; i++) {
        psz[o++] = hex[guid.data[i] >> 4];
        psz[o++] = hex[guid.data[i] & 15];
    }
    psz[o] = 0;
}
SDL_GUID SDL_StringToGUID(const char *s) {
    SDL_GUID g;
    memset(&g, 0, sizeof g);
    for (int i = 0; s && i < 16 && s[2 * i] && s[2 * i + 1]; i++) {
        unsigned v = 0;
        sscanf(s + 2 * i, "%2x", &v);
        g.data[i] = (Uint8)v;
    }
    return g;
}

/* ================================================================== threads, mutexes, conditions */
struct SDL_Thread {
    pthread_t thread;
    SDL_ThreadFunction fn;
    void *data;
    char name[64];
    int status;
    atomic_int state; /* SDL_ThreadState */
};
static void *thread_main(void *arg) {
    SDL_Thread *t = (SDL_Thread *)arg;
    t->status = t->fn(t->data);
    int expected = SDL_THREAD_ALIVE;
    if (!atomic_compare_exchange_strong(&t->state, &expected, SDL_THREAD_COMPLETE)) {
        /* (detached while it ran: nobody waits, so it frees itself) */
        free(t);
    }
    return NULL;
}
SDL_Thread *SDL_CreateThread(SDL_ThreadFunction fn, const char *name, void *data) {
    SDL_Thread *t = (SDL_Thread *)calloc(1, sizeof *t);
    if (!t) return NULL;
    t->fn = fn, t->data = data;
    SDL_strlcpy(t->name, name ? name : "SDL thread", sizeof t->name);
    atomic_store(&t->state, SDL_THREAD_ALIVE);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    /* (the console's default thread stack is small; SDL threads get the desktop's usual size) */
    pthread_attr_setstacksize(&attr, 2u << 20);
    const int r = pthread_create(&t->thread, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
    if (r != 0) {
        free(t);
        SDL_SetError("pthread_create: %d", r);
        return NULL;
    }
    return t;
}
SDL_Thread *SDL_CreateThreadWithProperties(SDL_PropertiesID props) {
    (void)props;
    SDL_SetError("SDL_CreateThreadWithProperties: use SDL_CreateThread");
    return NULL;
}
const char *SDL_GetThreadName(SDL_Thread *thread) { return thread ? thread->name : NULL; }
SDL_ThreadID SDL_GetCurrentThreadID(void) { return (SDL_ThreadID)(uintptr_t)pthread_self(); }
SDL_ThreadID SDL_GetThreadID(SDL_Thread *thread) {
    return thread ? (SDL_ThreadID)(uintptr_t)thread->thread : SDL_GetCurrentThreadID();
}
SDL_ThreadState SDL_GetThreadState(SDL_Thread *thread) {
    return thread ? (SDL_ThreadState)atomic_load(&thread->state) : SDL_THREAD_UNKNOWN;
}
bool SDL_SetCurrentThreadPriority(SDL_ThreadPriority priority) {
    (void)priority; /* (the console's scheduler: the runtime's threads keep the title's default priority) */
    return true;
}
void SDL_WaitThread(SDL_Thread *thread, int *status) {
    if (!thread) return;
    pthread_join(thread->thread, NULL);
    if (status) *status = thread->status;
    free(thread);
}
void SDL_DetachThread(SDL_Thread *thread) {
    if (!thread) return;
    int expected = SDL_THREAD_ALIVE;
    if (atomic_compare_exchange_strong(&thread->state, &expected, SDL_THREAD_DETACHED)) {
        pthread_detach(thread->thread);
    } else if (expected == SDL_THREAD_COMPLETE) {
        SDL_WaitThread(thread, NULL); /* (finished already: reap it) */
    }
}

struct SDL_Mutex { pthread_mutex_t m; };
struct SDL_Condition { pthread_cond_t c; };
SDL_Mutex *SDL_CreateMutex(void) {
    SDL_Mutex *m = (SDL_Mutex *)calloc(1, sizeof *m);
    if (!m) return NULL;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); /* (SDL's mutexes are recursive) */
    pthread_mutex_init(&m->m, &a);
    pthread_mutexattr_destroy(&a);
    return m;
}
void SDL_LockMutex(SDL_Mutex *m) { if (m) pthread_mutex_lock(&m->m); }
bool SDL_TryLockMutex(SDL_Mutex *m) { return !m || pthread_mutex_trylock(&m->m) == 0; }
void SDL_UnlockMutex(SDL_Mutex *m) { if (m) pthread_mutex_unlock(&m->m); }
void SDL_DestroyMutex(SDL_Mutex *m) {
    if (!m) return;
    pthread_mutex_destroy(&m->m);
    free(m);
}
SDL_Condition *SDL_CreateCondition(void) {
    SDL_Condition *c = (SDL_Condition *)calloc(1, sizeof *c);
    if (c) pthread_cond_init(&c->c, NULL);
    return c;
}
void SDL_DestroyCondition(SDL_Condition *c) {
    if (!c) return;
    pthread_cond_destroy(&c->c);
    free(c);
}
void SDL_SignalCondition(SDL_Condition *c) { if (c) pthread_cond_signal(&c->c); }
void SDL_BroadcastCondition(SDL_Condition *c) { if (c) pthread_cond_broadcast(&c->c); }
void SDL_WaitCondition(SDL_Condition *c, SDL_Mutex *m) { if (c && m) pthread_cond_wait(&c->c, &m->m); }
bool SDL_WaitConditionTimeout(SDL_Condition *c, SDL_Mutex *m, Sint32 ms) {
    if (!c || !m) return false;
    if (ms < 0) {
        pthread_cond_wait(&c->c, &m->m);
        return true;
    }
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) ts.tv_sec++, ts.tv_nsec -= 1000000000L;
    return pthread_cond_timedwait(&c->c, &m->m, &ts) == 0;
}

/* ================================================================== files */
const char *SDL_GetBasePath(void) { return "/app0/"; }
char *SDL_GetPrefPath(const char *org, const char *app) {
    char buf[512];
    snprintf(buf, sizeof buf, "/data/%s%s%s/", org && *org ? org : "", org && *org ? "/" : "", app && *app ? app : "odyssey");
    SDL_CreateDirectory(buf);
    return SDL_strdup(buf);
}
char *SDL_GetCurrentDirectory(void) {
    char buf[1024];
    if (!getcwd(buf, sizeof buf - 1)) return SDL_strdup("/app0/");
    size_t n = strlen(buf);
    if (n && buf[n - 1] != '/') buf[n] = '/', buf[n + 1] = 0;
    return SDL_strdup(buf);
}
bool SDL_CreateDirectory(const char *path) {
    if (!path || !*path) return SDL_SetError("no path");
    char buf[1024];
    SDL_strlcpy(buf, path, sizeof buf);
    /* (missing parents are made too, as SDL's does) */
    for (char *p = buf + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(buf, 0777) != 0 && errno != EEXIST) {
            struct stat st;
            if (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) {
                *p = '/';
                return SDL_SetError("mkdir %s: %s", buf, strerror(errno));
            }
        }
        *p = '/';
    }
    if (mkdir(buf, 0777) != 0 && errno != EEXIST) return SDL_SetError("mkdir %s: %s", buf, strerror(errno));
    struct stat st;
    if (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode)) return SDL_SetError("%s is not a directory", buf);
    return true;
}
bool SDL_RemovePath(const char *path) {
    if (!path) return SDL_SetError("no path");
    if (remove(path) == 0 || errno == ENOENT) return true;
    if (rmdir(path) == 0) return true;
    return SDL_SetError("remove %s: %s", path, strerror(errno));
}
bool SDL_RenamePath(const char *oldpath, const char *newpath) {
    if (!oldpath || !newpath) return SDL_SetError("no path");
    if (rename(oldpath, newpath) == 0) return true;
    return SDL_SetError("rename %s -> %s: %s", oldpath, newpath, strerror(errno));
}
bool SDL_CopyFile(const char *oldpath, const char *newpath) {
    FILE *in = fopen(oldpath, "rb");
    if (!in) return SDL_SetError("open %s: %s", oldpath, strerror(errno));
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s.tmp", newpath);
    FILE *out = fopen(tmp, "wb");
    if (!out) {
        fclose(in);
        return SDL_SetError("open %s: %s", tmp, strerror(errno));
    }
    char buf[65536];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) ok &= fwrite(buf, 1, n, out) == n;
    fclose(in);
    ok &= fclose(out) == 0;
    return ok ? SDL_RenamePath(tmp, newpath) : SDL_SetError("copy %s failed", oldpath);
}
bool SDL_GetPathInfo(const char *path, SDL_PathInfo *info) {
    struct stat st;
    if (info) memset(info, 0, sizeof *info);
    if (!path || stat(path, &st) != 0) return SDL_SetError("stat %s: %s", path ? path : "(null)", strerror(errno));
    if (info) {
        info->type = S_ISREG(st.st_mode) ? SDL_PATHTYPE_FILE : S_ISDIR(st.st_mode) ? SDL_PATHTYPE_DIRECTORY : SDL_PATHTYPE_OTHER;
        info->size = (Uint64)st.st_size;
        info->modify_time = (SDL_Time)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
        info->access_time = (SDL_Time)st.st_atim.tv_sec * 1000000000LL + st.st_atim.tv_nsec;
        info->create_time = (SDL_Time)st.st_ctim.tv_sec * 1000000000LL + st.st_ctim.tv_nsec;
    }
    return true;
}

/* ================================================================== surfaces (screenshots: BMP and PNG writers) */
static int bpp_of(SDL_PixelFormat f) {
    switch (f) {
    case SDL_PIXELFORMAT_RGB24: case SDL_PIXELFORMAT_BGR24: return 3;
    case SDL_PIXELFORMAT_UNKNOWN: return 0;
    default: return 4;
    }
}
SDL_Surface *SDL_CreateSurface(int width, int height, SDL_PixelFormat format) {
    const int bpp = bpp_of(format);
    if (width <= 0 || height <= 0 || !bpp) {
        SDL_SetError("bad surface %dx%d", width, height);
        return NULL;
    }
    SDL_Surface *s = (SDL_Surface *)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->format = format, s->w = width, s->h = height, s->pitch = (width * bpp + 3) & ~3, s->refcount = 1;
    s->pixels = calloc((size_t)s->pitch, (size_t)height);
    if (!s->pixels) {
        free(s);
        SDL_SetError("out of memory");
        return NULL;
    }
    return s;
}
SDL_Surface *SDL_CreateSurfaceFrom(int width, int height, SDL_PixelFormat format, void *pixels, int pitch) {
    if (width <= 0 || height <= 0 || !pixels || !bpp_of(format)) {
        SDL_SetError("bad surface %dx%d", width, height);
        return NULL;
    }
    SDL_Surface *s = (SDL_Surface *)calloc(1, sizeof *s);
    if (!s) return NULL;
    s->flags = SDL_SURFACE_PREALLOCATED, s->format = format, s->w = width, s->h = height, s->pitch = pitch;
    s->pixels = pixels, s->refcount = 1;
    return s;
}
void SDL_DestroySurface(SDL_Surface *s) {
    if (!s || --s->refcount > 0) return;
    if (!(s->flags & SDL_SURFACE_PREALLOCATED)) free(s->pixels);
    free(s);
}
/* one pixel as R, G, B, A */
static void pixel_rgba(const SDL_Surface *s, int x, int y, uint8_t out[4]) {
    const uint8_t *p = (const uint8_t *)s->pixels + (size_t)y * (size_t)s->pitch + (size_t)x * (size_t)bpp_of(s->format);
    switch (s->format) {
    case SDL_PIXELFORMAT_ABGR8888: out[0] = p[0], out[1] = p[1], out[2] = p[2], out[3] = p[3]; break; /* R G B A bytes */
    case SDL_PIXELFORMAT_XBGR8888: out[0] = p[0], out[1] = p[1], out[2] = p[2], out[3] = 255; break;
    case SDL_PIXELFORMAT_ARGB8888: out[0] = p[2], out[1] = p[1], out[2] = p[0], out[3] = p[3]; break; /* B G R A bytes */
    case SDL_PIXELFORMAT_XRGB8888: out[0] = p[2], out[1] = p[1], out[2] = p[0], out[3] = 255; break;
    case SDL_PIXELFORMAT_RGBA8888: out[0] = p[3], out[1] = p[2], out[2] = p[1], out[3] = p[0]; break; /* A B G R bytes */
    case SDL_PIXELFORMAT_BGRA8888: out[0] = p[1], out[1] = p[2], out[2] = p[3], out[3] = p[0]; break; /* A R G B bytes */
    case SDL_PIXELFORMAT_RGB24: out[0] = p[0], out[1] = p[1], out[2] = p[2], out[3] = 255; break;
    case SDL_PIXELFORMAT_BGR24: out[0] = p[2], out[1] = p[1], out[2] = p[0], out[3] = 255; break;
    default: out[0] = out[1] = out[2] = 0, out[3] = 255; break;
    }
}
static void put_le32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24); }
static void put_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }
bool SDL_SaveBMP(SDL_Surface *s, const char *file) {
    if (!s || !file) return SDL_SetError("SDL_SaveBMP: no surface or file");
    FILE *f = fopen(file, "wb");
    if (!f) return SDL_SetError("open %s: %s", file, strerror(errno));
    const uint32_t row = (uint32_t)s->w * 4, size = 54 + row * (uint32_t)s->h;
    uint8_t h[54] = {'B', 'M'};
    put_le32(h + 2, size), put_le32(h + 10, 54), put_le32(h + 14, 40), put_le32(h + 18, (uint32_t)s->w);
    put_le32(h + 22, (uint32_t)-s->h); /* (top-down) */
    h[26] = 1, h[28] = 32, put_le32(h + 34, row * (uint32_t)s->h), put_le32(h + 38, 2835), put_le32(h + 42, 2835);
    bool ok = fwrite(h, 1, 54, f) == 54;
    uint8_t *line = (uint8_t *)malloc(row);
    for (int y = 0; ok && line && y < s->h; y++) {
        for (int x = 0; x < s->w; x++) {
            uint8_t c[4];
            pixel_rgba(s, x, y, c);
            line[x * 4 + 0] = c[2], line[x * 4 + 1] = c[1], line[x * 4 + 2] = c[0], line[x * 4 + 3] = c[3];
        }
        ok = fwrite(line, 1, row, f) == row;
    }
    free(line);
    ok &= fclose(f) == 0;
    return ok ? true : SDL_SetError("writing %s failed", file);
}
static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n) {
    static uint32_t table[256];
    static atomic_bool made;
    if (!atomic_load(&made)) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        atomic_store(&made, true);
    }
    crc = ~crc;
    while (n--) crc = table[(crc ^ *p++) & 0xff] ^ (crc >> 8);
    return ~crc;
}
static bool png_chunk(FILE *f, const char type[4], const uint8_t *data, uint32_t len) {
    uint8_t hdr[8];
    put_be32(hdr, len);
    memcpy(hdr + 4, type, 4);
    uint32_t crc = crc32_update(0, hdr + 4, 4);
    if (len) crc = crc32_update(crc, data, len);
    uint8_t tail[4];
    put_be32(tail, crc);
    return fwrite(hdr, 1, 8, f) == 8 && (!len || fwrite(data, 1, len, f) == len) && fwrite(tail, 1, 4, f) == 4;
}
/* An RGBA PNG with stored (uncompressed) deflate blocks: no zlib on the console, and a screenshot is a debug aid. */
bool SDL_SavePNG(SDL_Surface *s, const char *file) {
    if (!s || !file) return SDL_SetError("SDL_SavePNG: no surface or file");
    const size_t row = (size_t)s->w * 4 + 1, raw_len = row * (size_t)s->h;
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    if (!raw) return SDL_SetError("out of memory");
    for (int y = 0; y < s->h; y++) {
        uint8_t *r = raw + row * (size_t)y;
        r[0] = 0;
        for (int x = 0; x < s->w; x++) pixel_rgba(s, x, y, r + 1 + x * 4);
    }
    const size_t nblocks = (raw_len + 65534) / 65535;
    const size_t z_len = 2 + raw_len + nblocks * 5 + 4;
    uint8_t *z = (uint8_t *)malloc(z_len);
    if (!z) {
        free(raw);
        return SDL_SetError("out of memory");
    }
    size_t o = 0;
    z[o++] = 0x78, z[o++] = 0x01;
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < raw_len; i += 65535) {
        const size_t n = raw_len - i < 65535 ? raw_len - i : 65535;
        z[o++] = i + n >= raw_len ? 1 : 0;
        z[o++] = (uint8_t)n, z[o++] = (uint8_t)(n >> 8), z[o++] = (uint8_t)~n, z[o++] = (uint8_t)(~n >> 8);
        memcpy(z + o, raw + i, n);
        o += n;
        for (size_t k = 0; k < n; k++) {
            a = (a + raw[i + k]) % 65521u;
            b = (b + a) % 65521u;
        }
    }
    put_be32(z + o, (b << 16) | a);
    o += 4;
    free(raw);
    FILE *f = fopen(file, "wb");
    if (!f) {
        free(z);
        return SDL_SetError("open %s: %s", file, strerror(errno));
    }
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    uint8_t ihdr[13];
    put_be32(ihdr, (uint32_t)s->w), put_be32(ihdr + 4, (uint32_t)s->h);
    ihdr[8] = 8, ihdr[9] = 6, ihdr[10] = 0, ihdr[11] = 0, ihdr[12] = 0;
    bool ok = fwrite(sig, 1, 8, f) == 8 && png_chunk(f, "IHDR", ihdr, 13) && png_chunk(f, "IDAT", z, (uint32_t)o) &&
              png_chunk(f, "IEND", NULL, 0);
    free(z);
    ok &= fclose(f) == 0;
    return ok ? true : SDL_SetError("writing %s failed", file);
}
SDL_Surface *SDL_LoadBMP(const char *file) {
    (void)file;
    unsupported("SDL_LoadBMP");
    return NULL;
}
SDL_Surface *SDL_LoadPNG(const char *file) {
    (void)file;
    unsupported("SDL_LoadPNG"); /* (only the desktop window's icon is loaded this way) */
    return NULL;
}

/* ================================================================== the 2D renderer: none (the prep window's callers handle NULL) */
SDL_Renderer *SDL_CreateRenderer(SDL_Window *window, const char *name) {
    (void)window, (void)name;
    unsupported("The 2D renderer");
    return NULL;
}
void SDL_DestroyRenderer(SDL_Renderer *r) { (void)r; }
bool SDL_RenderClear(SDL_Renderer *r) { (void)r; return unsupported("The 2D renderer"); }
bool SDL_RenderPresent(SDL_Renderer *r) { (void)r; return unsupported("The 2D renderer"); }
bool SDL_RenderDebugText(SDL_Renderer *r, float x, float y, const char *str) {
    (void)r, (void)x, (void)y, (void)str;
    return unsupported("The 2D renderer");
}
bool SDL_RenderGeometry(SDL_Renderer *r, SDL_Texture *t, const SDL_Vertex *v, int nv, const int *idx, int ni) {
    (void)r, (void)t, (void)v, (void)nv, (void)idx, (void)ni;
    return unsupported("The 2D renderer");
}
bool SDL_RenderFillRect(SDL_Renderer *r, const SDL_FRect *rect) { (void)r, (void)rect; return unsupported("The 2D renderer"); }
bool SDL_RenderTexture(SDL_Renderer *r, SDL_Texture *t, const SDL_FRect *s, const SDL_FRect *d) {
    (void)r, (void)t, (void)s, (void)d;
    return unsupported("The 2D renderer");
}
SDL_Surface *SDL_RenderReadPixels(SDL_Renderer *r, const SDL_Rect *rect) {
    (void)r, (void)rect;
    unsupported("The 2D renderer");
    return NULL;
}
bool SDL_SetRenderClipRect(SDL_Renderer *r, const SDL_Rect *rect) { (void)r, (void)rect; return unsupported("The 2D renderer"); }
bool SDL_SetRenderDrawColor(SDL_Renderer *r, Uint8 cr, Uint8 cg, Uint8 cb, Uint8 ca) {
    (void)r, (void)cr, (void)cg, (void)cb, (void)ca;
    return unsupported("The 2D renderer");
}
bool SDL_SetRenderScale(SDL_Renderer *r, float sx, float sy) { (void)r, (void)sx, (void)sy; return unsupported("The 2D renderer"); }
bool SDL_SetRenderVSync(SDL_Renderer *r, int vsync) { (void)r, (void)vsync; return unsupported("The 2D renderer"); }
bool SDL_GetCurrentRenderOutputSize(SDL_Renderer *r, int *w, int *h) {
    (void)r;
    if (w) *w = 0;
    if (h) *h = 0;
    return unsupported("The 2D renderer");
}
bool SDL_GetRenderOutputSize(SDL_Renderer *r, int *w, int *h) { return SDL_GetCurrentRenderOutputSize(r, w, h); }
SDL_Texture *SDL_CreateTexture(SDL_Renderer *r, SDL_PixelFormat f, SDL_TextureAccess a, int w, int h) {
    (void)r, (void)f, (void)a, (void)w, (void)h;
    unsupported("The 2D renderer");
    return NULL;
}
SDL_Texture *SDL_CreateTextureFromSurface(SDL_Renderer *r, SDL_Surface *s) {
    (void)r, (void)s;
    unsupported("The 2D renderer");
    return NULL;
}
void SDL_DestroyTexture(SDL_Texture *t) { (void)t; }
bool SDL_SetTextureBlendMode(SDL_Texture *t, SDL_BlendMode m) { (void)t, (void)m; return unsupported("The 2D renderer"); }
bool SDL_SetTextureScaleMode(SDL_Texture *t, SDL_ScaleMode m) { (void)t, (void)m; return unsupported("The 2D renderer"); }
bool SDL_UpdateTexture(SDL_Texture *t, const SDL_Rect *r, const void *p, int pitch) {
    (void)t, (void)r, (void)p, (void)pitch;
    return unsupported("The 2D renderer");
}

/* ================================================================== events */
#define EVENT_CAP 8192
static SDL_Event g_events[EVENT_CAP];
static int g_ev_head, g_ev_count;
static pthread_mutex_t g_ev_lock = PTHREAD_MUTEX_INITIALIZER;
static SDL_EventFilter g_filter;
static void *g_filter_ud;
#define MAX_WATCHES 8
static struct { SDL_EventFilter fn; void *ud; } g_watches[MAX_WATCHES];
static atomic_uint g_next_user_event = SDL_EVENT_USER;
static unsigned g_ev_dropped;

/* Queue one event (any thread). false when the filter dropped it or the queue is full. */
static bool queue_event(SDL_Event *e) {
    if (!e->common.timestamp) e->common.timestamp = SDL_GetTicksNS();
    if (g_filter && !g_filter(g_filter_ud, e)) return false;
    for (int i = 0; i < MAX_WATCHES; i++)
        if (g_watches[i].fn) g_watches[i].fn(g_watches[i].ud, e);
    pthread_mutex_lock(&g_ev_lock);
    bool ok = g_ev_count < EVENT_CAP;
    if (ok) {
        g_events[(g_ev_head + g_ev_count) % EVENT_CAP] = *e;
        g_ev_count++;
    } else if (g_ev_dropped++ % 1024 == 0) {
        ody_log("event queue full: %u events dropped so far", g_ev_dropped);
    }
    pthread_mutex_unlock(&g_ev_lock);
    return ok;
}
static bool pop_event(SDL_Event *out) {
    pthread_mutex_lock(&g_ev_lock);
    bool ok = g_ev_count > 0;
    if (ok) {
        if (out) *out = g_events[g_ev_head];
        g_ev_head = (g_ev_head + 1) % EVENT_CAP;
        g_ev_count--;
    }
    pthread_mutex_unlock(&g_ev_lock);
    return ok;
}

/* ---- SDL_RunOnMainThread: callbacks the main thread runs at its next event pump */
typedef struct MainCall {
    SDL_MainThreadCallback fn;
    void *ud;
    bool wait;
    atomic_bool done;
    struct MainCall *next;
} MainCall;
static MainCall *g_calls, **g_calls_tail = &g_calls;
static pthread_mutex_t g_call_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_call_cond = PTHREAD_COND_INITIALIZER;
bool SDL_IsMainThread(void) { return !atomic_load(&g_main_set) || pthread_equal(pthread_self(), g_main_thread); }
static void run_main_calls(void) {
    if (!SDL_IsMainThread()) return;
    pthread_mutex_lock(&g_call_lock);
    MainCall *list = g_calls;
    g_calls = NULL, g_calls_tail = &g_calls;
    pthread_mutex_unlock(&g_call_lock);
    while (list) {
        MainCall *c = list;
        list = c->next;
        c->fn(c->ud);
        if (c->wait) {
            pthread_mutex_lock(&g_call_lock);
            atomic_store(&c->done, true);
            pthread_cond_broadcast(&g_call_cond);
            pthread_mutex_unlock(&g_call_lock);
        } else {
            free(c);
        }
    }
}
bool SDL_RunOnMainThread(SDL_MainThreadCallback callback, void *userdata, bool wait_complete) {
    if (!callback) return SDL_SetError("no callback");
    if (SDL_IsMainThread()) {
        callback(userdata);
        return true;
    }
    MainCall *c = (MainCall *)calloc(1, sizeof *c);
    if (!c) return SDL_SetError("out of memory");
    c->fn = callback, c->ud = userdata, c->wait = wait_complete;
    pthread_mutex_lock(&g_call_lock);
    *g_calls_tail = c;
    g_calls_tail = &c->next;
    if (wait_complete) {
        while (!atomic_load(&c->done)) pthread_cond_wait(&g_call_cond, &g_call_lock);
    }
    pthread_mutex_unlock(&g_call_lock);
    if (wait_complete) free(c);
    return true;
}

static void devices_pump(bool force);
void SDL_PumpEvents(void) {
    run_main_calls();
    devices_pump(true);
}
bool SDL_PollEvent(SDL_Event *event) {
    run_main_calls();
    /* (the pads are read when the queue has run dry: a `while (SDL_PollEvent(&e))` loop ends once nothing new came) */
    pthread_mutex_lock(&g_ev_lock);
    const bool empty = g_ev_count == 0;
    pthread_mutex_unlock(&g_ev_lock);
    if (empty) devices_pump(false);
    if (!event) {
        pthread_mutex_lock(&g_ev_lock);
        const bool any = g_ev_count > 0;
        pthread_mutex_unlock(&g_ev_lock);
        return any;
    }
    return pop_event(event);
}
bool SDL_WaitEventTimeout(SDL_Event *event, Sint32 timeoutMS) {
    const uint64_t end = timeoutMS < 0 ? UINT64_MAX : SDL_GetTicksNS() + (uint64_t)timeoutMS * 1000000ull;
    for (;;) {
        if (SDL_PollEvent(event)) return true;
        if (SDL_GetTicksNS() >= end) return false;
        SDL_DelayNS(1000000ull);
    }
}
bool SDL_WaitEvent(SDL_Event *event) { return SDL_WaitEventTimeout(event, -1); }
bool SDL_PushEvent(SDL_Event *event) {
    if (!event) return SDL_SetError("no event");
    SDL_Event e = *event;
    return queue_event(&e);
}
int SDL_PeepEvents(SDL_Event *events, int numevents, SDL_EventAction action, Uint32 minType, Uint32 maxType) {
    if (action == SDL_ADDEVENT) {
        int n = 0;
        for (; n < numevents; n++)
            if (!SDL_PushEvent(&events[n])) break;
        return n;
    }
    int found = 0;
    pthread_mutex_lock(&g_ev_lock);
    SDL_Event *keep = (SDL_Event *)malloc(sizeof(SDL_Event) * (size_t)(g_ev_count ? g_ev_count : 1));
    int nkeep = 0;
    for (int i = 0; i < g_ev_count; i++) {
        SDL_Event *e = &g_events[(g_ev_head + i) % EVENT_CAP];
        const bool match = e->type >= minType && e->type <= maxType && (!events || found < numevents);
        if (match) {
            if (events && found < numevents) events[found] = *e;
            found++;
            if (action == SDL_GETEVENT) continue;
        }
        if (keep) keep[nkeep++] = *e;
    }
    if (action == SDL_GETEVENT && keep) {
        for (int i = 0; i < nkeep; i++) g_events[i] = keep[i];
        g_ev_head = 0, g_ev_count = nkeep;
    }
    pthread_mutex_unlock(&g_ev_lock);
    free(keep);
    return found;
}
bool SDL_HasEvents(Uint32 minType, Uint32 maxType) { return SDL_PeepEvents(NULL, 0, SDL_PEEKEVENT, minType, maxType) > 0; }
bool SDL_HasEvent(Uint32 type) { return SDL_HasEvents(type, type); }
void SDL_FlushEvents(Uint32 minType, Uint32 maxType) { SDL_PeepEvents(NULL, 0, SDL_GETEVENT, minType, maxType); }
void SDL_FlushEvent(Uint32 type) { SDL_FlushEvents(type, type); }
void SDL_SetEventFilter(SDL_EventFilter filter, void *userdata) { g_filter = filter, g_filter_ud = userdata; }
bool SDL_AddEventWatch(SDL_EventFilter filter, void *userdata) {
    for (int i = 0; i < MAX_WATCHES; i++)
        if (!g_watches[i].fn) {
            g_watches[i].ud = userdata, g_watches[i].fn = filter;
            return true;
        }
    return SDL_SetError("too many event watches");
}
void SDL_RemoveEventWatch(SDL_EventFilter filter, void *userdata) {
    for (int i = 0; i < MAX_WATCHES; i++)
        if (g_watches[i].fn == filter && g_watches[i].ud == userdata) g_watches[i].fn = NULL;
}
void SDL_SetEventEnabled(Uint32 type, bool enabled) { (void)type, (void)enabled; }
bool SDL_EventEnabled(Uint32 type) { (void)type; return true; }
Uint32 SDL_RegisterEvents(int numevents) {
    if (numevents <= 0) return 0;
    const unsigned first = atomic_fetch_add(&g_next_user_event, (unsigned)numevents);
    return first + (unsigned)numevents - 1 <= SDL_EVENT_LAST ? first : 0;
}

/* ================================================================== the display and the window */
typedef struct OdyMode { int w, h, mhz; } OdyMode;
static pthread_mutex_t g_video_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_mode_w = 3840, g_mode_h = 2160, g_mode_mhz = 59940, g_want_mhz = 59940;
static OdyMode g_modes[32];
static int g_nmodes;
static SDL_DisplayMode g_sdl_mode;

static void mode_wanted(void) {
    static bool done;
    if (done) return;
    done = true;
    const char *e = getenv("ODYSSEY_PS5_DISPLAY");
    int w = 0, h = 0;
    if (e && sscanf(e, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
        if (!((w == 1920 && h == 1080) || (w == 2560 && h == 1440) || (w == 3840 && h == 2160)))
            ody_log("ODYSSEY_PS5_DISPLAY=%s is none of 1920x1080, 2560x1440, 3840x2160: tried anyway", e);
        g_mode_w = w, g_mode_h = h;
    }
    const char *hz = getenv("ODYSSEY_PS5_HZ");
    g_want_mhz = g_mode_mhz = hz && atoi(hz) > 61 ? 119880 : 59940;
}
static void fill_sdl_mode(SDL_DisplayMode *m, int w, int h, int mhz) {
    memset(m, 0, sizeof *m);
    m->displayID = 1;
    m->format = SDL_PIXELFORMAT_XRGB8888;
    m->w = w, m->h = h;
    m->pixel_density = 1.0f;
    m->refresh_rate = (float)mhz / 1000.0f;
    m->refresh_rate_numerator = mhz, m->refresh_rate_denominator = 1000;
}
void SDL_PS5_GetDisplayMode(int *w, int *h, int *refresh_mhz) {
    pthread_mutex_lock(&g_video_lock);
    mode_wanted();
    if (w) *w = g_mode_w;
    if (h) *h = g_mode_h;
    if (refresh_mhz) *refresh_mhz = g_mode_mhz;
    pthread_mutex_unlock(&g_video_lock);
}

struct SDL_Window {
    bool used;
    SDL_WindowID id;
    SDL_WindowFlags flags;
    bool relative_mouse;
    char title[128];
    SDL_DisplayMode fullscreen_mode;
};
#define MAX_WINDOWS 4
static SDL_Window g_windows[MAX_WINDOWS];
static SDL_WindowID g_next_window_id = 1;
static SDL_Window *live_window(SDL_Window *w) {
    return w && w >= g_windows && w < g_windows + MAX_WINDOWS && w->used ? w : NULL;
}

const char *SDL_GetCurrentVideoDriver(void) { return atomic_load(&g_inited) & SDL_INIT_VIDEO ? "ps5" : NULL; }
SDL_DisplayID *SDL_GetDisplays(int *count) {
    SDL_DisplayID *d = (SDL_DisplayID *)calloc(2, sizeof *d);
    if (d) d[0] = 1;
    if (count) *count = d ? 1 : 0;
    return d;
}
SDL_DisplayID SDL_GetPrimaryDisplay(void) { return 1; }
const char *SDL_GetDisplayName(SDL_DisplayID id) { return id == 1 ? "PS5 Display" : NULL; }
bool SDL_GetDisplayBounds(SDL_DisplayID id, SDL_Rect *rect) {
    if (id != 1 || !rect) return SDL_SetError("no display %u", id);
    int w, h;
    SDL_PS5_GetDisplayMode(&w, &h, NULL);
    rect->x = rect->y = 0, rect->w = w, rect->h = h;
    return true;
}
bool SDL_GetDisplayUsableBounds(SDL_DisplayID id, SDL_Rect *rect) { return SDL_GetDisplayBounds(id, rect); }
float SDL_GetDisplayContentScale(SDL_DisplayID id) { (void)id; return 1.0f; }
SDL_DisplayMode **SDL_GetFullscreenDisplayModes(SDL_DisplayID id, int *count) {
    if (id != 1) {
        if (count) *count = 0;
        SDL_SetError("no display %u", id);
        return NULL;
    }
    pthread_mutex_lock(&g_video_lock);
    mode_wanted();
    OdyMode list[32];
    int n = g_nmodes;
    if (n) memcpy(list, g_modes, sizeof(OdyMode) * (size_t)n);
    else list[0] = (OdyMode){g_mode_w, g_mode_h, g_mode_mhz}, n = 1;
    pthread_mutex_unlock(&g_video_lock);
    /* (one allocation: the NULL-ended pointer array, then the modes it points at; the caller frees it once) */
    SDL_DisplayMode **arr = (SDL_DisplayMode **)calloc(1, sizeof(SDL_DisplayMode *) * (size_t)(n + 1) + sizeof(SDL_DisplayMode) * (size_t)n);
    if (!arr) {
        if (count) *count = 0;
        return NULL;
    }
    SDL_DisplayMode *modes = (SDL_DisplayMode *)(arr + n + 1);
    for (int i = 0; i < n; i++) {
        fill_sdl_mode(&modes[i], list[i].w, list[i].h, list[i].mhz);
        arr[i] = &modes[i];
    }
    if (count) *count = n;
    return arr;
}
bool SDL_GetClosestFullscreenDisplayMode(SDL_DisplayID id, int w, int h, float refresh_rate, bool hd, SDL_DisplayMode *closest) {
    (void)hd;
    int n = 0;
    SDL_DisplayMode **m = SDL_GetFullscreenDisplayModes(id, &n);
    if (!m || !n) {
        free(m);
        return false;
    }
    int best = 0;
    double best_d = 1e30;
    for (int i = 0; i < n; i++) {
        double d = fabs((double)(m[i]->w - w)) + fabs((double)(m[i]->h - h)) +
                   (refresh_rate > 0 ? fabs((double)(m[i]->refresh_rate - refresh_rate)) * 10.0 : 0.0);
        if (d < best_d) best_d = d, best = i;
    }
    if (closest) *closest = *m[best];
    free(m);
    return true;
}
const SDL_DisplayMode *SDL_GetDesktopDisplayMode(SDL_DisplayID id) {
    if (id != 1) {
        SDL_SetError("no display %u", id);
        return NULL;
    }
    pthread_mutex_lock(&g_video_lock);
    mode_wanted();
    fill_sdl_mode(&g_sdl_mode, g_mode_w, g_mode_h, g_mode_mhz);
    pthread_mutex_unlock(&g_video_lock);
    return &g_sdl_mode;
}
const SDL_DisplayMode *SDL_GetCurrentDisplayMode(SDL_DisplayID id) { return SDL_GetDesktopDisplayMode(id); }
SDL_DisplayID SDL_GetDisplayForWindow(SDL_Window *w) { return live_window(w) ? 1 : 0; }
SDL_DisplayID SDL_GetDisplayForPoint(const SDL_Point *p) { (void)p; return 1; }

SDL_Window *SDL_CreateWindow(const char *title, int w, int h, SDL_WindowFlags flags) {
    (void)w, (void)h; /* (the window is the display: its size is the mode's) */
    pthread_mutex_lock(&g_video_lock);
    mode_wanted();
    SDL_Window *win = NULL;
    for (int i = 0; i < MAX_WINDOWS && !win; i++)
        if (!g_windows[i].used) win = &g_windows[i];
    if (win) {
        memset(win, 0, sizeof *win);
        win->used = true;
        win->id = g_next_window_id++;
        win->flags = (flags & (SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY)) | SDL_WINDOW_FULLSCREEN |
                     SDL_WINDOW_BORDERLESS;
        if (!(flags & SDL_WINDOW_HIDDEN)) win->flags |= SDL_WINDOW_INPUT_FOCUS;
        SDL_strlcpy(win->title, title ? title : "", sizeof win->title);
    }
    pthread_mutex_unlock(&g_video_lock);
    if (!win) {
        SDL_SetError("too many windows");
        return NULL;
    }
    atomic_fetch_or(&g_inited, SDL_INIT_VIDEO | SDL_INIT_EVENTS);
    ody_log("window %u \"%s\": %dx%d at %d mHz%s", win->id, win->title, g_mode_w, g_mode_h, g_mode_mhz,
            (flags & SDL_WINDOW_HIDDEN) ? " (hidden)" : "");
    if (!(flags & SDL_WINDOW_HIDDEN)) {
        push_window_event(SDL_EVENT_WINDOW_SHOWN, win->id);
        push_window_event(SDL_EVENT_WINDOW_FOCUS_GAINED, win->id);
    }
    return win;
}
void SDL_DestroyWindow(SDL_Window *window) {
    SDL_Window *w = live_window(window);
    if (!w) return;
    push_window_event(SDL_EVENT_WINDOW_DESTROYED, w->id);
    pthread_mutex_lock(&g_video_lock);
    w->used = false;
    pthread_mutex_unlock(&g_video_lock);
}
SDL_Window **SDL_GetWindows(int *count) {
    SDL_Window **arr = (SDL_Window **)calloc(MAX_WINDOWS + 1, sizeof *arr);
    int n = 0;
    pthread_mutex_lock(&g_video_lock);
    for (int i = 0; arr && i < MAX_WINDOWS; i++)
        if (g_windows[i].used) arr[n++] = &g_windows[i];
    pthread_mutex_unlock(&g_video_lock);
    if (count) *count = n;
    return arr;
}
SDL_WindowID SDL_GetWindowID(SDL_Window *w) { return live_window(w) ? w->id : 0; }
SDL_Window *SDL_GetWindowFromID(SDL_WindowID id) {
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (g_windows[i].used && g_windows[i].id == id) return &g_windows[i];
    return NULL;
}
SDL_WindowFlags SDL_GetWindowFlags(SDL_Window *w) { return live_window(w) ? w->flags : 0; }
SDL_PropertiesID SDL_GetWindowProperties(SDL_Window *w) { return live_window(w) ? 1 : 0; }
bool SDL_SetWindowTitle(SDL_Window *w, const char *title) {
    if (!live_window(w)) return SDL_SetError("no window");
    SDL_strlcpy(w->title, title ? title : "", sizeof w->title);
    return true;
}
const char *SDL_GetWindowTitle(SDL_Window *w) { return live_window(w) ? w->title : ""; }
bool SDL_SetWindowIcon(SDL_Window *w, SDL_Surface *icon) { (void)w, (void)icon; return true; }
bool SDL_SetWindowPosition(SDL_Window *w, int x, int y) { (void)w, (void)x, (void)y; return true; }
bool SDL_GetWindowPosition(SDL_Window *w, int *x, int *y) {
    (void)w;
    if (x) *x = 0;
    if (y) *y = 0;
    return true;
}
bool SDL_SetWindowSize(SDL_Window *w, int width, int height) { (void)w, (void)width, (void)height; return true; }
bool SDL_GetWindowSize(SDL_Window *w, int *width, int *height) {
    if (!live_window(w)) {
        if (width) *width = 0;
        if (height) *height = 0;
        return SDL_SetError("no window");
    }
    SDL_PS5_GetDisplayMode(width, height, NULL);
    return true;
}
bool SDL_GetWindowSizeInPixels(SDL_Window *w, int *width, int *height) { return SDL_GetWindowSize(w, width, height); }
bool SDL_SetWindowMinimumSize(SDL_Window *w, int mw, int mh) { (void)w, (void)mw, (void)mh; return true; }
float SDL_GetWindowPixelDensity(SDL_Window *w) { (void)w; return 1.0f; }
float SDL_GetWindowDisplayScale(SDL_Window *w) { (void)w; return 1.0f; }
bool SDL_SetWindowFullscreenMode(SDL_Window *w, const SDL_DisplayMode *mode) {
    if (!live_window(w)) return SDL_SetError("no window");
    if (mode) w->fullscreen_mode = *mode;
    else memset(&w->fullscreen_mode, 0, sizeof w->fullscreen_mode);
    return true;
}
const SDL_DisplayMode *SDL_GetWindowFullscreenMode(SDL_Window *w) {
    return live_window(w) && w->fullscreen_mode.w ? &w->fullscreen_mode : NULL;
}
bool SDL_SetWindowFullscreen(SDL_Window *w, bool fullscreen) { (void)w, (void)fullscreen; return true; }
bool SDL_SetWindowBordered(SDL_Window *w, bool b) { (void)w, (void)b; return true; }
bool SDL_SetWindowResizable(SDL_Window *w, bool r) { (void)w, (void)r; return true; }
bool SDL_ShowWindow(SDL_Window *w) {
    if (!live_window(w)) return SDL_SetError("no window");
    if (w->flags & SDL_WINDOW_HIDDEN) {
        w->flags = (w->flags & ~SDL_WINDOW_HIDDEN) | SDL_WINDOW_INPUT_FOCUS;
        push_window_event(SDL_EVENT_WINDOW_SHOWN, w->id);
        push_window_event(SDL_EVENT_WINDOW_FOCUS_GAINED, w->id);
    }
    return true;
}
bool SDL_HideWindow(SDL_Window *w) {
    if (!live_window(w)) return SDL_SetError("no window");
    w->flags |= SDL_WINDOW_HIDDEN; /* (the display keeps showing what is presented to it) */
    return true;
}
bool SDL_RaiseWindow(SDL_Window *w) { (void)w; return true; }
bool SDL_MaximizeWindow(SDL_Window *w) { (void)w; return true; }
bool SDL_MinimizeWindow(SDL_Window *w) { (void)w; return true; }
bool SDL_RestoreWindow(SDL_Window *w) { (void)w; return true; }
bool SDL_SyncWindow(SDL_Window *w) { (void)w; return true; }
bool SDL_SetWindowRelativeMouseMode(SDL_Window *w, bool enabled) {
    if (!live_window(w)) return SDL_SetError("no window");
    w->relative_mouse = enabled;
    return true;
}
bool SDL_GetWindowRelativeMouseMode(SDL_Window *w) { return live_window(w) && w->relative_mouse; }
bool SDL_SetWindowMouseGrab(SDL_Window *w, bool g) { (void)w, (void)g; return true; }
bool SDL_SetWindowKeyboardGrab(SDL_Window *w, bool g) { (void)w, (void)g; return true; }
bool SDL_SetWindowTextInputArea(SDL_Window *w, const SDL_Rect *r, int c) { (void)w, (void)r, (void)c; return true; }
bool SDL_ScreenSaverEnabled(void) { return false; }
bool SDL_EnableScreenSaver(void) { return true; }
bool SDL_DisableScreenSaver(void) { return true; }
SDL_Window *SDL_GetWindowFromEvent(const SDL_Event *e) {
    if (!e) return NULL;
    if (e->type >= SDL_EVENT_WINDOW_SHOWN && e->type <= SDL_EVENT_WINDOW_HDR_STATE_CHANGED) return SDL_GetWindowFromID(e->window.windowID);
    return NULL;
}
static void push_window_event(SDL_EventType type, SDL_WindowID id) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.window.type = type;
    e.window.windowID = id;
    queue_event(&e);
}

/* ---- Vulkan: RADV's own loader entry and its VK_KHR_display */
bool SDL_Vulkan_LoadLibrary(const char *path) { (void)path; return true; }
void SDL_Vulkan_UnloadLibrary(void) {}
SDL_FunctionPointer SDL_Vulkan_GetVkGetInstanceProcAddr(void) { return (SDL_FunctionPointer)vk_icdGetInstanceProcAddr; }
const char *const *SDL_Vulkan_GetInstanceExtensions(Uint32 *count) {
    static const char *const ext[] = {"VK_KHR_surface", "VK_KHR_display"};
    if (count) *count = 2;
    return ext;
}
bool SDL_Vulkan_GetPresentationSupport(VkInstance instance, VkPhysicalDevice gpu, Uint32 family) {
    (void)instance, (void)gpu, (void)family;
    return true;
}
/* The plane surface of the wanted display mode. Every mode is logged; the one of the wanted size whose refresh is
   closest to ODYSSEY_PS5_HZ's is taken (else the largest at that rate, else the display's first). */
bool SDL_Vulkan_CreateSurface(SDL_Window *window, VkInstance instance, const struct VkAllocationCallbacks *allocator,
                              VkSurfaceKHR *surface) {
    if (!live_window(window)) return SDL_SetError("SDL_Vulkan_CreateSurface: no window");
    if (!instance || !surface) return SDL_SetError("SDL_Vulkan_CreateSurface: no instance or surface");
    pthread_mutex_lock(&g_video_lock);
    mode_wanted();
    const int want_w = g_mode_w, want_h = g_mode_h, want_mhz = g_want_mhz;
    pthread_mutex_unlock(&g_video_lock);
#define GET(name) PFN_##name name = (PFN_##name)vk_icdGetInstanceProcAddr(instance, #name)
    GET(vkEnumeratePhysicalDevices);
    GET(vkGetPhysicalDeviceDisplayPropertiesKHR);
    GET(vkGetDisplayModePropertiesKHR);
    GET(vkCreateDisplayPlaneSurfaceKHR);
#undef GET
    if (!vkEnumeratePhysicalDevices || !vkGetPhysicalDeviceDisplayPropertiesKHR || !vkGetDisplayModePropertiesKHR ||
        !vkCreateDisplayPlaneSurfaceKHR)
        return SDL_SetError("the Vulkan instance has no VK_KHR_display (enable SDL_Vulkan_GetInstanceExtensions' list)");
    uint32_t n = 1;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    VkResult r = vkEnumeratePhysicalDevices(instance, &n, &gpu);
    if (r < 0 || !n || !gpu) return SDL_SetError("vkEnumeratePhysicalDevices: %d", (int)r);
    VkDisplayPropertiesKHR display;
    n = 1;
    r = vkGetPhysicalDeviceDisplayPropertiesKHR(gpu, &n, &display);
    if (r < 0 || !n) return SDL_SetError("no display (vkGetPhysicalDeviceDisplayPropertiesKHR: %d)", (int)r);
    ody_log("display \"%s\": %ux%u", display.displayName ? display.displayName : "?", display.physicalResolution.width,
            display.physicalResolution.height);
    VkDisplayModePropertiesKHR modes[32];
    n = 32;
    r = vkGetDisplayModePropertiesKHR(gpu, display.display, &n, modes);
    if (r < 0 || !n) return SDL_SetError("no display modes (vkGetDisplayModePropertiesKHR: %d)", (int)r);
    int pick = -1, rate_pick = -1;
    for (uint32_t i = 0; i < n; i++) {
        const VkDisplayModeParametersKHR *p = &modes[i].parameters;
        ody_log("display mode %u: %ux%u @ %u mHz", i, p->visibleRegion.width, p->visibleRegion.height, p->refreshRate);
        const int d = abs((int)p->refreshRate - want_mhz);
        if ((int)p->visibleRegion.width == want_w && (int)p->visibleRegion.height == want_h &&
            (pick < 0 || d < abs((int)modes[pick].parameters.refreshRate - want_mhz)))
            pick = (int)i;
        const VkDisplayModeParametersKHR *q = rate_pick >= 0 ? &modes[rate_pick].parameters : NULL;
        if (d < 1000 && (!q || (uint64_t)p->visibleRegion.width * p->visibleRegion.height >
                                   (uint64_t)q->visibleRegion.width * q->visibleRegion.height))
            rate_pick = (int)i;
    }
    if (pick < 0) {
        pick = rate_pick >= 0 ? rate_pick : 0;
        ody_log("no %dx%d @ %d mHz mode: mode %d instead", want_w, want_h, want_mhz, pick);
    }
    const VkDisplayModeParametersKHR *p = &modes[pick].parameters;
    VkDisplaySurfaceCreateInfoKHR ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR;
    ci.displayMode = modes[pick].displayMode;
    ci.planeIndex = 0;
    ci.planeStackIndex = 0;
    ci.transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    ci.globalAlpha = 1.0f;
    ci.alphaMode = VK_DISPLAY_PLANE_ALPHA_OPAQUE_BIT_KHR;
    ci.imageExtent = p->visibleRegion;
    r = vkCreateDisplayPlaneSurfaceKHR(instance, &ci, allocator, surface);
    ody_log("display mode chosen: %ux%u @ %u mHz (mode %d): surface %d", p->visibleRegion.width, p->visibleRegion.height,
            p->refreshRate, pick, (int)r);
    if (r != VK_SUCCESS) return SDL_SetError("vkCreateDisplayPlaneSurfaceKHR: %d", (int)r);
    pthread_mutex_lock(&g_video_lock);
    g_mode_w = (int)p->visibleRegion.width, g_mode_h = (int)p->visibleRegion.height, g_mode_mhz = (int)p->refreshRate;
    g_nmodes = 0;
    for (uint32_t i = 0; i < n && g_nmodes < 32; i++) {
        const VkDisplayModeParametersKHR *q = &modes[i].parameters;
        g_modes[g_nmodes++] = (OdyMode){(int)q->visibleRegion.width, (int)q->visibleRegion.height, (int)q->refreshRate};
    }
    pthread_mutex_unlock(&g_video_lock);
    return true;
}
void SDL_Vulkan_DestroySurface(VkInstance instance, VkSurfaceKHR surface, const struct VkAllocationCallbacks *allocator) {
    if (!instance || !surface) return;
    PFN_vkDestroySurfaceKHR destroy = (PFN_vkDestroySurfaceKHR)vk_icdGetInstanceProcAddr(instance, "vkDestroySurfaceKHR");
    if (destroy) destroy(instance, surface, allocator);
}

SDL_MetalView SDL_Metal_CreateView(SDL_Window *w) {
    (void)w;
    unsupported("Metal");
    return NULL;
}
void SDL_Metal_DestroyView(SDL_MetalView v) { (void)v; }
void *SDL_Metal_GetLayer(SDL_MetalView v) { (void)v; return NULL; }

/* ================================================================== message boxes and dialogs: logged / cancelled */
bool SDL_ShowMessageBox(const SDL_MessageBoxData *d, int *buttonid) {
    if (!d) return SDL_SetError("no message box");
    ody_log("message box \"%s\": %s", d->title ? d->title : "", d->message ? d->message : "");
    int pick = d->numbuttons > 0 && d->buttons ? d->buttons[0].buttonID : -1;
    for (int i = 0; i < d->numbuttons && d->buttons; i++)
        if (d->buttons[i].flags & SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT) pick = d->buttons[i].buttonID;
    if (buttonid) *buttonid = pick;
    return true;
}
bool SDL_ShowSimpleMessageBox(SDL_MessageBoxFlags flags, const char *title, const char *message, SDL_Window *w) {
    (void)w;
    ody_log("%s \"%s\": %s", (flags & SDL_MESSAGEBOX_ERROR) ? "error" : (flags & SDL_MESSAGEBOX_WARNING) ? "warning" : "note",
            title ? title : "", message ? message : "");
    return true;
}
static void dialog_cancel(SDL_DialogFileCallback cb, void *ud) {
    static const char *const none[] = {NULL};
    ody_log("file dialog: none on the console (cancelled)");
    if (cb) cb(ud, none, -1);
}
void SDL_ShowOpenFileDialog(SDL_DialogFileCallback cb, void *ud, SDL_Window *w, const SDL_DialogFileFilter *f, int nf,
                            const char *loc, bool many) {
    (void)w, (void)f, (void)nf, (void)loc, (void)many;
    dialog_cancel(cb, ud);
}
void SDL_ShowSaveFileDialog(SDL_DialogFileCallback cb, void *ud, SDL_Window *w, const SDL_DialogFileFilter *f, int nf,
                            const char *loc) {
    (void)w, (void)f, (void)nf, (void)loc;
    dialog_cancel(cb, ud);
}
void SDL_ShowOpenFolderDialog(SDL_DialogFileCallback cb, void *ud, SDL_Window *w, const char *loc, bool many) {
    (void)w, (void)loc, (void)many;
    dialog_cancel(cb, ud);
}

/* ================================================================== keyboard and mouse: none on the console */
static const struct { SDL_Scancode sc; const char *name; } g_sc_names[] = {
    {SDL_SCANCODE_RETURN, "Return"}, {SDL_SCANCODE_ESCAPE, "Escape"}, {SDL_SCANCODE_BACKSPACE, "Backspace"},
    {SDL_SCANCODE_TAB, "Tab"}, {SDL_SCANCODE_SPACE, "Space"}, {SDL_SCANCODE_MINUS, "-"}, {SDL_SCANCODE_EQUALS, "="},
    {SDL_SCANCODE_LEFTBRACKET, "["}, {SDL_SCANCODE_RIGHTBRACKET, "]"}, {SDL_SCANCODE_BACKSLASH, "\\"},
    {SDL_SCANCODE_NONUSHASH, "#"}, {SDL_SCANCODE_SEMICOLON, ";"}, {SDL_SCANCODE_APOSTROPHE, "'"},
    {SDL_SCANCODE_GRAVE, "`"}, {SDL_SCANCODE_COMMA, ","}, {SDL_SCANCODE_PERIOD, "."}, {SDL_SCANCODE_SLASH, "/"},
    {SDL_SCANCODE_CAPSLOCK, "CapsLock"}, {SDL_SCANCODE_F1, "F1"}, {SDL_SCANCODE_F2, "F2"}, {SDL_SCANCODE_F3, "F3"},
    {SDL_SCANCODE_F4, "F4"}, {SDL_SCANCODE_F5, "F5"}, {SDL_SCANCODE_F6, "F6"}, {SDL_SCANCODE_F7, "F7"},
    {SDL_SCANCODE_F8, "F8"}, {SDL_SCANCODE_F9, "F9"}, {SDL_SCANCODE_F10, "F10"}, {SDL_SCANCODE_F11, "F11"},
    {SDL_SCANCODE_F12, "F12"}, {SDL_SCANCODE_PRINTSCREEN, "PrintScreen"}, {SDL_SCANCODE_SCROLLLOCK, "ScrollLock"},
    {SDL_SCANCODE_PAUSE, "Pause"}, {SDL_SCANCODE_INSERT, "Insert"}, {SDL_SCANCODE_HOME, "Home"},
    {SDL_SCANCODE_PAGEUP, "PageUp"}, {SDL_SCANCODE_DELETE, "Delete"}, {SDL_SCANCODE_END, "End"},
    {SDL_SCANCODE_PAGEDOWN, "PageDown"}, {SDL_SCANCODE_RIGHT, "Right"}, {SDL_SCANCODE_LEFT, "Left"},
    {SDL_SCANCODE_DOWN, "Down"}, {SDL_SCANCODE_UP, "Up"}, {SDL_SCANCODE_NUMLOCKCLEAR, "Numlock"},
    {SDL_SCANCODE_KP_DIVIDE, "Keypad /"}, {SDL_SCANCODE_KP_MULTIPLY, "Keypad *"}, {SDL_SCANCODE_KP_MINUS, "Keypad -"},
    {SDL_SCANCODE_KP_PLUS, "Keypad +"}, {SDL_SCANCODE_KP_ENTER, "Keypad Enter"}, {SDL_SCANCODE_KP_1, "Keypad 1"},
    {SDL_SCANCODE_KP_2, "Keypad 2"}, {SDL_SCANCODE_KP_3, "Keypad 3"}, {SDL_SCANCODE_KP_4, "Keypad 4"},
    {SDL_SCANCODE_KP_5, "Keypad 5"}, {SDL_SCANCODE_KP_6, "Keypad 6"}, {SDL_SCANCODE_KP_7, "Keypad 7"},
    {SDL_SCANCODE_KP_8, "Keypad 8"}, {SDL_SCANCODE_KP_9, "Keypad 9"}, {SDL_SCANCODE_KP_0, "Keypad 0"},
    {SDL_SCANCODE_KP_PERIOD, "Keypad ."}, {SDL_SCANCODE_APPLICATION, "Application"}, {SDL_SCANCODE_MENU, "Menu"},
    {SDL_SCANCODE_LCTRL, "Left Ctrl"}, {SDL_SCANCODE_LSHIFT, "Left Shift"}, {SDL_SCANCODE_LALT, "Left Alt"},
    {SDL_SCANCODE_LGUI, "Left GUI"}, {SDL_SCANCODE_RCTRL, "Right Ctrl"}, {SDL_SCANCODE_RSHIFT, "Right Shift"},
    {SDL_SCANCODE_RALT, "Right Alt"}, {SDL_SCANCODE_RGUI, "Right GUI"},
};
const char *SDL_GetScancodeName(SDL_Scancode sc) {
    static char single[SDL_SCANCODE_0 + 1][2];
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) {
        single[sc][0] = (char)('A' + (sc - SDL_SCANCODE_A));
        return single[sc];
    }
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_0) {
        single[sc][0] = sc == SDL_SCANCODE_0 ? '0' : (char)('1' + (sc - SDL_SCANCODE_1));
        return single[sc];
    }
    for (size_t i = 0; i < SDL_arraysize(g_sc_names); i++)
        if (g_sc_names[i].sc == sc) return g_sc_names[i].name;
    return "";
}
SDL_Scancode SDL_GetScancodeFromName(const char *name) {
    if (!name || !*name) return SDL_SCANCODE_UNKNOWN;
    if (!name[1]) {
        const char c = name[0];
        if (c >= 'a' && c <= 'z') return (SDL_Scancode)(SDL_SCANCODE_A + (c - 'a'));
        if (c >= 'A' && c <= 'Z') return (SDL_Scancode)(SDL_SCANCODE_A + (c - 'A'));
        if (c >= '1' && c <= '9') return (SDL_Scancode)(SDL_SCANCODE_1 + (c - '1'));
        if (c == '0') return SDL_SCANCODE_0;
    }
    for (size_t i = 0; i < SDL_arraysize(g_sc_names); i++)
        if (!strcasecmp(g_sc_names[i].name, name)) return g_sc_names[i].sc;
    if (!strcasecmp(name, "Enter")) return SDL_SCANCODE_RETURN;
    if (!strcasecmp(name, "Esc")) return SDL_SCANCODE_ESCAPE;
    return SDL_SCANCODE_UNKNOWN;
}
SDL_Keycode SDL_GetKeyFromScancode(SDL_Scancode sc, SDL_Keymod mod, bool key_event) {
    (void)key_event;
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) return (SDL_Keycode)((mod & SDL_KMOD_SHIFT ? 'A' : 'a') + (sc - SDL_SCANCODE_A));
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return (SDL_Keycode)('1' + (sc - SDL_SCANCODE_1));
    switch (sc) {
    case SDL_SCANCODE_0: return '0';
    case SDL_SCANCODE_RETURN: return SDLK_RETURN;
    case SDL_SCANCODE_ESCAPE: return SDLK_ESCAPE;
    case SDL_SCANCODE_BACKSPACE: return SDLK_BACKSPACE;
    case SDL_SCANCODE_TAB: return SDLK_TAB;
    case SDL_SCANCODE_SPACE: return SDLK_SPACE;
    case SDL_SCANCODE_DELETE: return SDLK_DELETE;
    case SDL_SCANCODE_UNKNOWN: return SDLK_UNKNOWN;
    default: return SDL_SCANCODE_TO_KEYCODE(sc);
    }
}
SDL_Scancode SDL_GetScancodeFromKey(SDL_Keycode key, SDL_Keymod *mod) {
    if (mod) *mod = SDL_KMOD_NONE;
    if (key & SDLK_SCANCODE_MASK) return (SDL_Scancode)(key & ~SDLK_SCANCODE_MASK);
    if (key >= 'a' && key <= 'z') return (SDL_Scancode)(SDL_SCANCODE_A + (key - 'a'));
    if (key >= 'A' && key <= 'Z') {
        if (mod) *mod = SDL_KMOD_SHIFT;
        return (SDL_Scancode)(SDL_SCANCODE_A + (key - 'A'));
    }
    if (key >= '1' && key <= '9') return (SDL_Scancode)(SDL_SCANCODE_1 + (key - '1'));
    switch (key) {
    case '0': return SDL_SCANCODE_0;
    case SDLK_RETURN: return SDL_SCANCODE_RETURN;
    case SDLK_ESCAPE: return SDL_SCANCODE_ESCAPE;
    case SDLK_BACKSPACE: return SDL_SCANCODE_BACKSPACE;
    case SDLK_TAB: return SDL_SCANCODE_TAB;
    case SDLK_SPACE: return SDL_SCANCODE_SPACE;
    case SDLK_DELETE: return SDL_SCANCODE_DELETE;
    default: return SDL_SCANCODE_UNKNOWN;
    }
}
const char *SDL_GetKeyName(SDL_Keycode key) { return SDL_GetScancodeName(SDL_GetScancodeFromKey(key, NULL)); }
SDL_Keycode SDL_GetKeyFromName(const char *name) { return SDL_GetKeyFromScancode(SDL_GetScancodeFromName(name), 0, false); }
SDL_Window *SDL_GetKeyboardFocus(void) {
    for (int i = MAX_WINDOWS - 1; i >= 0; i--)
        if (g_windows[i].used && (g_windows[i].flags & SDL_WINDOW_INPUT_FOCUS)) return &g_windows[i];
    return NULL;
}
const bool *SDL_GetKeyboardState(int *numkeys) {
    static const bool none[SDL_SCANCODE_COUNT];
    if (numkeys) *numkeys = SDL_SCANCODE_COUNT;
    return none;
}
SDL_Keymod SDL_GetModState(void) { return SDL_KMOD_NONE; }
void SDL_SetModState(SDL_Keymod m) { (void)m; }
static bool g_text_input;
bool SDL_StartTextInput(SDL_Window *w) { (void)w; g_text_input = true; return true; }
bool SDL_StopTextInput(SDL_Window *w) { (void)w; g_text_input = false; return true; }
bool SDL_TextInputActive(SDL_Window *w) { (void)w; return g_text_input; }
bool SDL_HasScreenKeyboardSupport(void) { return false; } /* (the runtime's own on-screen keyboard is used: ui/osk) */
SDL_Window *SDL_GetMouseFocus(void) { return NULL; }
SDL_MouseButtonFlags SDL_GetMouseState(float *x, float *y) {
    if (x) *x = 0;
    if (y) *y = 0;
    return 0;
}
SDL_MouseButtonFlags SDL_GetGlobalMouseState(float *x, float *y) { return SDL_GetMouseState(x, y); }
void SDL_WarpMouseInWindow(SDL_Window *w, float x, float y) { (void)w, (void)x, (void)y; }
bool SDL_CaptureMouse(bool e) { (void)e; return true; }
static bool g_cursor_visible;
bool SDL_ShowCursor(void) { g_cursor_visible = true; return true; }
bool SDL_HideCursor(void) { g_cursor_visible = false; return true; }
bool SDL_CursorVisible(void) { return g_cursor_visible; }
SDL_Cursor *SDL_CreateSystemCursor(SDL_SystemCursor id) { (void)id; return NULL; }
bool SDL_SetCursor(SDL_Cursor *c) { (void)c; return true; }
void SDL_DestroyCursor(SDL_Cursor *c) { (void)c; }

/* ================================================================== joysticks and gamepads
 * Slots 0..3: the DualSense pads of up to four signed-in users (instance ids 1..4). Slots 4..: virtual joysticks
 * (instance ids 100 up). An SDL_Gamepad* and an SDL_Joystick* are both the slot's address. */
#define PAD_SLOTS 4
#define MAX_DEVS (PAD_SLOTS + 8)
#define MAX_VAXES 16
#define MAX_VBUTTONS 32
#define DUALSENSE_VID 0x054c
#define DUALSENSE_PID 0x0ce6

typedef struct OdyDev {
    bool used;      /* a slot with a device (physical: a pad opened for a user; virtual: attached) */
    bool physical;
    bool connected; /* reported to the program (ADDED sent, REMOVED not yet) */
    SDL_JoystickID id;
    int open_gamepad, open_joystick;
    int player_index;
    SDL_GamepadType type;
    SDL_JoystickType jtype;
    Uint16 vendor, product;
    char name[128], path[64], serial[64];
    /* the gamepad's state, in SDL's terms */
    uint32_t buttons;
    Sint16 axes[SDL_GAMEPAD_AXIS_COUNT];
    float accel[3], gyro[3];
    bool sensor_on[SDL_SENSOR_COUNT];
    /* physical */
    int32_t user, handle;
    uint32_t raw_buttons;
    bool motion_state;
    Uint16 rumble_low, rumble_high;
    Uint64 rumble_until; /* ns, 0: none pending */
    /* virtual */
    SDL_VirtualJoystickDesc desc;
    SDL_VirtualJoystickSensorDesc vsensors[8];
    int nvsensors;
    Sint16 vaxes[MAX_VAXES];
    bool vbuttons[MAX_VBUTTONS];
} OdyDev;
static OdyDev g_devs[MAX_DEVS];
static pthread_mutex_t g_dev_lock;
static pthread_once_t g_dev_once = PTHREAD_ONCE_INIT;
static bool g_pad_service;
static SDL_JoystickID g_next_virtual = 100;
static uint64_t g_last_scan, g_last_pump;
static atomic_flag g_pumping = ATOMIC_FLAG_INIT;

static void dev_lock_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE); /* (a virtual device's callbacks may call back in) */
    pthread_mutex_init(&g_dev_lock, &a);
    pthread_mutexattr_destroy(&a);
}
static void dev_lock(void) {
    pthread_once(&g_dev_once, dev_lock_init);
    pthread_mutex_lock(&g_dev_lock);
}
static void dev_unlock(void) { pthread_mutex_unlock(&g_dev_lock); }

static OdyDev *dev_by_id(SDL_JoystickID id) {
    for (int i = 0; i < MAX_DEVS; i++)
        if (g_devs[i].used && g_devs[i].id == id) return &g_devs[i];
    return NULL;
}
static OdyDev *dev_of(const void *handle) {
    const OdyDev *d = (const OdyDev *)handle;
    return d >= g_devs && d < g_devs + MAX_DEVS && d->used ? (OdyDev *)d : NULL;
}
static void push_device_event(SDL_EventType type, SDL_JoystickID id) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.gdevice.type = type;
    e.gdevice.which = id;
    queue_event(&e);
}
static void push_button(SDL_JoystickID id, int button, bool down, uint64_t ts) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.gbutton.type = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
    e.gbutton.timestamp = ts;
    e.gbutton.which = id;
    e.gbutton.button = (Uint8)button;
    e.gbutton.down = down;
    queue_event(&e);
}
static void push_axis(SDL_JoystickID id, int axis, Sint16 value, uint64_t ts) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.gaxis.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
    e.gaxis.timestamp = ts;
    e.gaxis.which = id;
    e.gaxis.axis = (Uint8)axis;
    e.gaxis.value = value;
    queue_event(&e);
}
static void push_sensor(SDL_JoystickID id, SDL_SensorType type, const float *data, uint64_t sensor_ts) {
    SDL_Event e;
    memset(&e, 0, sizeof e);
    e.gsensor.type = SDL_EVENT_GAMEPAD_SENSOR_UPDATE;
    e.gsensor.which = id;
    e.gsensor.sensor = type;
    memcpy(e.gsensor.data, data, sizeof(float) * 3);
    e.gsensor.sensor_timestamp = sensor_ts;
    queue_event(&e);
}
/* (an attached device becomes visible: the joystick, then the gamepad) */
static void announce(OdyDev *d) {
    if (d->connected) return;
    d->connected = true;
    push_device_event(SDL_EVENT_JOYSTICK_ADDED, d->id);
    if (d->jtype == SDL_JOYSTICK_TYPE_GAMEPAD) push_device_event(SDL_EVENT_GAMEPAD_ADDED, d->id);
    ody_log("gamepad %u: \"%s\" (%04x:%04x) added", d->id, d->name, d->vendor, d->product);
}
static void unannounce(OdyDev *d, const char *why) {
    if (!d->connected) return;
    d->connected = false;
    if (d->jtype == SDL_JOYSTICK_TYPE_GAMEPAD) push_device_event(SDL_EVENT_GAMEPAD_REMOVED, d->id);
    push_device_event(SDL_EVENT_JOYSTICK_REMOVED, d->id);
    ody_log("gamepad %u: removed (%s)", d->id, why);
}

/* ---- the DualSense pads */
static float g_motion_sign[6] = {1, 1, 1, 1, 1, 1};
static void pad_rest(OdyDev *d) {
    d->buttons = 0, d->raw_buttons = 0;
    memset(d->axes, 0, sizeof d->axes);
    memset(d->accel, 0, sizeof d->accel), memset(d->gyro, 0, sizeof d->gyro);
    d->accel[1] = SDL_STANDARD_GRAVITY; /* (lying still, face up) */
}
static void pad_set_motion(OdyDev *d) {
    const bool want = d->sensor_on[SDL_SENSOR_ACCEL] || d->sensor_on[SDL_SENSOR_GYRO];
    if (!d->physical || d->handle < 0 || want == d->motion_state) return;
    d->motion_state = want;
    const int r = scePadSetMotionSensorState(d->handle, want);
    if (want) {
        scePadSetTiltCorrectionState(d->handle, false);           /* (raw rates: the game integrates them itself) */
        scePadSetAngularVelocityDeadbandState(d->handle, false);
    }
    ody_log("gamepad %u: motion sensors %s (%d)", d->id, want ? "on" : "off", r);
}
static bool pad_slot_open(int slot, int32_t user, int attempts) {
    OdyDev *d = &g_devs[slot];
    int32_t handle = -1;
    for (int a = 0; a < attempts && handle < 0; a++) {
        handle = scePadOpen(user, 0, 0, NULL);
        if (handle < 0 && a + 1 < attempts) sceKernelUsleep(100000); /* (the pad service may not have the device yet) */
    }
    if (handle < 0) handle = scePadGetHandle(user, 0, 0); /* (already ours) */
    if (handle < 0) {
        static int32_t told = -1;
        if (told != user) ody_log("scePadOpen failed for user %d: 0x%08x", (int)user, (unsigned)handle);
        told = user;
        return false;
    }
    const bool was_open = d->used && d->user == user; /* (the same user's pad again: its program-side state stays) */
    if (!was_open) {
        const int og = d->open_gamepad, oj = d->open_joystick;
        memset(d, 0, sizeof *d);
        d->open_gamepad = og, d->open_joystick = oj;
    }
    d->used = true, d->physical = true;
    d->id = (SDL_JoystickID)(slot + 1);
    d->user = user, d->handle = handle;
    d->player_index = slot;
    d->type = SDL_GAMEPAD_TYPE_PS5, d->jtype = SDL_JOYSTICK_TYPE_GAMEPAD;
    d->vendor = DUALSENSE_VID, d->product = DUALSENSE_PID;
    d->motion_state = false;
    SDL_strlcpy(d->name, "DualSense Wireless Controller", sizeof d->name);
    snprintf(d->path, sizeof d->path, "scePad/user/%d", (int)user);
    snprintf(d->serial, sizeof d->serial, "ps5-user-%08x", (unsigned)user);
    pad_rest(d);
    ody_log("pad slot %d (gamepad %u) opened for user %d: handle %d, rumble mode %d", slot, d->id, (int)user, (int)handle,
            scePadSetVibrationMode(handle, 2));
    pad_set_motion(d);
    return true;
}
static void pad_slot_close(int slot, const char *why) {
    OdyDev *d = &g_devs[slot];
    if (!d->used || !d->physical) return;
    unannounce(d, why);
    ody_log("pad slot %d: user %d %s, close %d", slot, (int)d->user, why, scePadClose(d->handle));
    d->used = false;
    d->handle = -1;
}
/* The signed-in users again (about once a second): a signed-out user's pad goes, a new user's takes a free slot. */
static void pads_scan(void) {
    OdyUserList list = {{-1, -1, -1, -1}};
    if (sceUserServiceGetLoginUserIdList(&list) < 0) return;
    for (int s = 0; s < PAD_SLOTS; s++) {
        if (!g_devs[s].used || !g_devs[s].physical) continue;
        bool in = false;
        for (int i = 0; i < 4; i++) in |= list.user_id[i] != -1 && list.user_id[i] == g_devs[s].user;
        if (!in && s > 0) pad_slot_close(s, "signed out"); /* (slot 0, the user who started the title, stays) */
    }
    for (int i = 0; i < 4; i++) {
        const int32_t user = list.user_id[i];
        if (user == -1) continue;
        bool known = false;
        for (int s = 0; s < PAD_SLOTS; s++) known |= g_devs[s].used && g_devs[s].physical && g_devs[s].user == user;
        for (int s = 0; s < PAD_SLOTS && !known; s++)
            if (!g_devs[s].used) {
                pad_slot_open(s, user, 1);
                break;
            }
    }
}
static void pads_open(void) {
    dev_lock();
    if (g_pad_service) {
        dev_unlock();
        return;
    }
    for (int i = 0; i < 6; i++) {
        const char *e = getenv("ODYSSEY_PS5_MOTION_SIGNS"); /* (6 signs: accel x y z, gyro x y z, e.g. "++-+--") */
        if (e && (int)strlen(e) >= 6) g_motion_sign[i] = e[i] == '-' ? -1.0f : 1.0f;
    }
    const int ur = sceUserServiceInitialize(NULL);
    int32_t user = -1;
    const int gr = sceUserServiceGetInitialUser(&user);
    const int pr = scePadInit();
    if (gr < 0 || pr < 0) {
        ody_log("no pads: sceUserServiceInitialize 0x%08x, GetInitialUser 0x%08x, scePadInit 0x%08x", (unsigned)ur, (unsigned)gr,
                (unsigned)pr);
        dev_unlock();
        return;
    }
    g_pad_service = true;
    for (int s = 0; s < PAD_SLOTS; s++) g_devs[s].handle = -1;
    pad_slot_open(0, user, 10);
    pads_scan();
    g_last_scan = SDL_GetTicksNS();
    dev_unlock();
}
static Sint16 stick_axis(uint8_t v) { return (Sint16)((int)v * 257 - 32768); }
static Sint16 trigger_axis(uint8_t v) { return (Sint16)((int)v * 32767 / 255); }
static uint32_t map_buttons(uint32_t raw) {
    static const struct { uint32_t ps; int sdl; } map[] = {
        {PS_CROSS, SDL_GAMEPAD_BUTTON_SOUTH},          {PS_CIRCLE, SDL_GAMEPAD_BUTTON_EAST},
        {PS_SQUARE, SDL_GAMEPAD_BUTTON_WEST},          {PS_TRIANGLE, SDL_GAMEPAD_BUTTON_NORTH},
        {PS_SHARE, SDL_GAMEPAD_BUTTON_BACK},           {PS_TOUCH_PAD, SDL_GAMEPAD_BUTTON_BACK},
        {PS_OPTIONS, SDL_GAMEPAD_BUTTON_START},        {PS_L3, SDL_GAMEPAD_BUTTON_LEFT_STICK},
        {PS_R3, SDL_GAMEPAD_BUTTON_RIGHT_STICK},       {PS_L1, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER},
        {PS_R1, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER},    {PS_UP, SDL_GAMEPAD_BUTTON_DPAD_UP},
        {PS_DOWN, SDL_GAMEPAD_BUTTON_DPAD_DOWN},       {PS_LEFT, SDL_GAMEPAD_BUTTON_DPAD_LEFT},
        {PS_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_RIGHT},
    };
    /* Create is the system's on retail firmware, so the touch pad's click is Back (the Switch's -): Touch pad + Options
       is the runtime's Back + Start chord that opens its settings menu (runtime/ui/menu.mm). */
    uint32_t out = 0;
    for (size_t i = 0; i < SDL_arraysize(map); i++)
        if (raw & map[i].ps) out |= 1u << map[i].sdl;
    return out;
}
/* One sample into the slot's state, with an event for each change (the program sees taps shorter than a frame). */
static void pad_apply(OdyDev *d, const OdyPadData *s) {
    const uint64_t now = SDL_GetTicksNS();
    const bool intercepted = (s->buttons & (uint32_t)PS_INTERCEPTED) != 0;
    const uint32_t raw = intercepted ? 0 : s->buttons;
    const uint32_t b = map_buttons(raw);
    const uint32_t changed = b ^ d->buttons;
    d->raw_buttons = raw;
    for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT; i++)
        if (changed & (1u << i)) push_button(d->id, i, (b >> i) & 1, now);
    d->buttons = b;
    Sint16 ax[SDL_GAMEPAD_AXIS_COUNT];
    if (intercepted) memset(ax, 0, sizeof ax);
    else {
        ax[SDL_GAMEPAD_AXIS_LEFTX] = stick_axis(s->lx), ax[SDL_GAMEPAD_AXIS_LEFTY] = stick_axis(s->ly);
        ax[SDL_GAMEPAD_AXIS_RIGHTX] = stick_axis(s->rx), ax[SDL_GAMEPAD_AXIS_RIGHTY] = stick_axis(s->ry);
        ax[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] = trigger_axis(s->l2), ax[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] = trigger_axis(s->r2);
    }
    for (int i = 0; i < SDL_GAMEPAD_AXIS_COUNT; i++)
        if (ax[i] != d->axes[i]) {
            d->axes[i] = ax[i];
            push_axis(d->id, i, ax[i], now);
        }
    if (!intercepted && d->motion_state) {
        static bool logged_raw;
        if (!logged_raw && (s->acceleration[0] != 0.0f || s->acceleration[1] != 0.0f || s->acceleration[2] != 0.0f ||
                            s->angular_velocity[0] != 0.0f || s->angular_velocity[1] != 0.0f || s->angular_velocity[2] != 0.0f)) {
            logged_raw = true;
            ody_log("gamepad %u raw motion: accel@0x1c=(%.3f, %.3f, %.3f) gyro@0x28=(%.3f, %.3f, %.3f)",
                    (unsigned)d->id, s->acceleration[0], s->acceleration[1], s->acceleration[2],
                    s->angular_velocity[0], s->angular_velocity[1], s->angular_velocity[2]);
        }
        /* SDL's units: m/s^2 and rad/s; the pad reports G and rad/s on the same axes (+x right, +y up, +z toward the
           player) */
        for (int i = 0; i < 3; i++) {
            d->accel[i] = s->acceleration[i] * SDL_STANDARD_GRAVITY * g_motion_sign[i];
            d->gyro[i] = s->angular_velocity[i] * g_motion_sign[3 + i];
        }
        const uint64_t sts = s->timestamp_us * 1000ull;
        if (d->sensor_on[SDL_SENSOR_GYRO]) push_sensor(d->id, SDL_SENSOR_GYRO, d->gyro, sts);
        if (d->sensor_on[SDL_SENSOR_ACCEL]) push_sensor(d->id, SDL_SENSOR_ACCEL, d->accel, sts);
    }
}
static void pad_send_rumble(OdyDev *d, Uint16 low, Uint16 high) {
    const uint8_t motors[2] = {(uint8_t)(low >> 8), (uint8_t)(high >> 8)}; /* ScePadVibrationParam: large, small */
    if (d->handle >= 0) scePadSetVibration(d->handle, motors);
    d->rumble_low = low, d->rumble_high = high;
}
static void pads_read(void) {
    static OdyPadData samples[64];
    const uint64_t now = SDL_GetTicksNS();
    if (now - g_last_scan >= 1000000000ull) {
        pads_scan();
        g_last_scan = now;
    }
    for (int s = 0; s < PAD_SLOTS; s++) {
        OdyDev *d = &g_devs[s];
        if (!d->used || !d->physical || d->handle < 0) continue;
        if (d->rumble_until && now >= d->rumble_until) {
            d->rumble_until = 0;
            pad_send_rumble(d, 0, 0);
        }
        int n = scePadRead(d->handle, samples, 64);
        if (n == 0 && !d->connected && scePadReadState(d->handle, &samples[0]) >= 0) n = 1; /* (an idle pad is announced too) */
        if (n < 0) {
            unannounce(d, "read failed");
            pad_rest(d);
            continue;
        }
        for (int i = 0; i < n && i < 64; i++) {
            if (!samples[i].connected) {
                if (d->connected) {
                    unannounce(d, "turned off");
                    d->buttons = 0, memset(d->axes, 0, sizeof d->axes);
                }
                continue;
            }
            if (!d->connected) announce(d);
            pad_apply(d, &samples[i]);
        }
    }
}
static void devices_pump(bool force) {
    if (!(atomic_load(&g_inited) & SDL_INIT_JOYSTICK)) return;
    if (atomic_flag_test_and_set(&g_pumping)) return; /* (another thread is reading the pads) */
    const uint64_t now = SDL_GetTicksNS();
    if (force || now - g_last_pump >= 500000ull) {
        g_last_pump = now;
        dev_lock();
        if (g_pad_service) pads_read();
        for (int i = PAD_SLOTS; i < MAX_DEVS; i++)
            if (g_devs[i].used && g_devs[i].desc.Update) g_devs[i].desc.Update(g_devs[i].desc.userdata);
        dev_unlock();
    }
    atomic_flag_clear(&g_pumping);
}
void SDL_UpdateGamepads(void) { devices_pump(true); }
void SDL_UpdateJoysticks(void) { devices_pump(true); }
void SDL_SetJoystickEventsEnabled(bool e) { (void)e; }
bool SDL_JoystickEventsEnabled(void) { return true; }
void SDL_SetGamepadEventsEnabled(bool e) { (void)e; }
bool SDL_GamepadEventsEnabled(void) { return true; }

bool SDL_PS5_SetLightBar(SDL_Gamepad *g, Uint8 r, Uint8 gr, Uint8 b) { return SDL_SetGamepadLED(g, r, gr, b); }

/* ---- lists and lookups */
static SDL_JoystickID *list_ids(int *count, bool gamepads_only) {
    dev_lock();
    SDL_JoystickID *ids = (SDL_JoystickID *)calloc(MAX_DEVS + 1, sizeof *ids);
    int n = 0;
    for (int i = 0; ids && i < MAX_DEVS; i++)
        if (g_devs[i].used && g_devs[i].connected && (!gamepads_only || g_devs[i].jtype == SDL_JOYSTICK_TYPE_GAMEPAD))
            ids[n++] = g_devs[i].id;
    dev_unlock();
    if (count) *count = n;
    return ids;
}
SDL_JoystickID *SDL_GetGamepads(int *count) { return list_ids(count, true); }
SDL_JoystickID *SDL_GetJoysticks(int *count) { return list_ids(count, false); }
bool SDL_HasGamepad(void) {
    int n = 0;
    free(SDL_GetGamepads(&n));
    return n > 0;
}
bool SDL_HasJoystick(void) {
    int n = 0;
    free(SDL_GetJoysticks(&n));
    return n > 0;
}
bool SDL_IsGamepad(SDL_JoystickID id) {
    dev_lock();
    OdyDev *d = dev_by_id(id);
    bool r = d && d->connected && d->jtype == SDL_JOYSTICK_TYPE_GAMEPAD;
    dev_unlock();
    return r;
}
SDL_Gamepad *SDL_OpenGamepad(SDL_JoystickID id) {
    dev_lock();
    OdyDev *d = dev_by_id(id);
    if (!d || !d->connected || d->jtype != SDL_JOYSTICK_TYPE_GAMEPAD) {
        dev_unlock();
        SDL_SetError("no gamepad %u", id);
        return NULL;
    }
    d->open_gamepad++;
    dev_unlock();
    return (SDL_Gamepad *)d;
}
SDL_Gamepad *SDL_GetGamepadFromID(SDL_JoystickID id) {
    dev_lock();
    OdyDev *d = dev_by_id(id);
    SDL_Gamepad *g = d && d->open_gamepad > 0 ? (SDL_Gamepad *)d : NULL;
    dev_unlock();
    return g;
}
SDL_Gamepad *SDL_GetGamepadFromPlayerIndex(int player_index) {
    dev_lock();
    SDL_Gamepad *g = NULL;
    for (int i = 0; i < MAX_DEVS && !g; i++)
        if (g_devs[i].used && g_devs[i].open_gamepad > 0 && g_devs[i].player_index == player_index) g = (SDL_Gamepad *)&g_devs[i];
    dev_unlock();
    return g;
}
void SDL_CloseGamepad(SDL_Gamepad *g) {
    dev_lock();
    OdyDev *d = dev_of(g);
    if (d && d->open_gamepad > 0 && --d->open_gamepad == 0 && d->physical && (d->rumble_low || d->rumble_high)) {
        d->rumble_until = 0;
        pad_send_rumble(d, 0, 0);
    }
    dev_unlock();
}
bool SDL_GamepadConnected(SDL_Gamepad *g) {
    dev_lock();
    OdyDev *d = dev_of(g);
    bool r = d && d->connected;
    dev_unlock();
    return r;
}
SDL_JoystickID SDL_GetGamepadID(SDL_Gamepad *g) {
    OdyDev *d = dev_of(g);
    return d ? d->id : 0;
}
SDL_Joystick *SDL_GetGamepadJoystick(SDL_Gamepad *g) { return dev_of(g) ? (SDL_Joystick *)g : NULL; }
SDL_PropertiesID SDL_GetGamepadProperties(SDL_Gamepad *g) { return dev_of(g) ? 1 : 0; }
/* (the strings live in the slot, which stays put: valid while the device is) */
#define FOR_ID(field, fallback)            \
    dev_lock();                            \
    OdyDev *d = dev_by_id(id);             \
    __typeof__(fallback) r = d ? d->field : (fallback); \
    dev_unlock();                          \
    return r
#define FOR_DEV(handle, field, fallback)   \
    OdyDev *d = dev_of(handle);            \
    return d ? d->field : (fallback)
const char *SDL_GetGamepadName(SDL_Gamepad *g) { FOR_DEV(g, name, (const char *)NULL); }
const char *SDL_GetGamepadNameForID(SDL_JoystickID id) { FOR_ID(name, (const char *)NULL); }
const char *SDL_GetGamepadPath(SDL_Gamepad *g) { FOR_DEV(g, path, (const char *)NULL); }
const char *SDL_GetGamepadPathForID(SDL_JoystickID id) { FOR_ID(path, (const char *)NULL); }
const char *SDL_GetGamepadSerial(SDL_Gamepad *g) {
    OdyDev *d = dev_of(g);
    return d && d->serial[0] ? d->serial : NULL;
}
Uint64 SDL_GetGamepadSteamHandle(SDL_Gamepad *g) { (void)g; return 0; }
SDL_GamepadType SDL_GetGamepadType(SDL_Gamepad *g) { FOR_DEV(g, type, SDL_GAMEPAD_TYPE_UNKNOWN); }
SDL_GamepadType SDL_GetRealGamepadType(SDL_Gamepad *g) { return SDL_GetGamepadType(g); }
SDL_GamepadType SDL_GetGamepadTypeForID(SDL_JoystickID id) { FOR_ID(type, SDL_GAMEPAD_TYPE_UNKNOWN); }
Uint16 SDL_GetGamepadVendor(SDL_Gamepad *g) { FOR_DEV(g, vendor, (Uint16)0); }
Uint16 SDL_GetGamepadVendorForID(SDL_JoystickID id) { FOR_ID(vendor, (Uint16)0); }
Uint16 SDL_GetGamepadProduct(SDL_Gamepad *g) { FOR_DEV(g, product, (Uint16)0); }
Uint16 SDL_GetGamepadProductForID(SDL_JoystickID id) { FOR_ID(product, (Uint16)0); }
static SDL_GUID guid_of(const OdyDev *d) {
    SDL_GUID g;
    memset(&g, 0, sizeof g);
    if (!d) return g;
    g.data[0] = d->physical ? SDL_HID_API_BUS_BLUETOOTH : 0; /* (SDL's layout: bus, crc, vendor, 0, product, 0, version) */
    g.data[4] = (Uint8)d->vendor, g.data[5] = (Uint8)(d->vendor >> 8);
    g.data[8] = (Uint8)d->product, g.data[9] = (Uint8)(d->product >> 8);
    g.data[14] = d->physical ? 'p' : 'v'; /* (SDL's driver signature byte: 'h' hidapi, 'v' virtual) */
    g.data[15] = (Uint8)d->id;
    return g;
}
SDL_GUID SDL_GetGamepadGUIDForID(SDL_JoystickID id) {
    dev_lock();
    SDL_GUID g = guid_of(dev_by_id(id));
    dev_unlock();
    return g;
}
SDL_GUID SDL_GetJoystickGUIDForID(SDL_JoystickID id) { return SDL_GetGamepadGUIDForID(id); }
SDL_GUID SDL_GetJoystickGUID(SDL_Joystick *j) { return guid_of(dev_of(j)); }
int SDL_GetGamepadPlayerIndex(SDL_Gamepad *g) { FOR_DEV(g, player_index, -1); }
bool SDL_SetGamepadPlayerIndex(SDL_Gamepad *g, int player_index) {
    dev_lock();
    OdyDev *d = dev_of(g);
    if (d) {
        d->player_index = player_index;
        if (d->desc.SetPlayerIndex) d->desc.SetPlayerIndex(d->desc.userdata, player_index);
    }
    dev_unlock();
    return d ? true : SDL_SetError("no gamepad");
}
SDL_JoystickConnectionState SDL_GetGamepadConnectionState(SDL_Gamepad *g) {
    OdyDev *d = dev_of(g);
    return !d ? SDL_JOYSTICK_CONNECTION_INVALID : d->physical ? SDL_JOYSTICK_CONNECTION_WIRELESS : SDL_JOYSTICK_CONNECTION_UNKNOWN;
}
SDL_PowerState SDL_GetGamepadPowerInfo(SDL_Gamepad *g, int *percent) {
    (void)g;
    if (percent) *percent = -1;
    return SDL_POWERSTATE_UNKNOWN;
}
bool SDL_GamepadHasButton(SDL_Gamepad *g, SDL_GamepadButton b) {
    OdyDev *d = dev_of(g);
    if (!d || b < 0 || b >= SDL_GAMEPAD_BUTTON_COUNT) return false;
    if (d->physical) return b <= SDL_GAMEPAD_BUTTON_DPAD_RIGHT && b != SDL_GAMEPAD_BUTTON_GUIDE;
    return d->desc.button_mask ? (d->desc.button_mask >> b) & 1 : b < d->desc.nbuttons;
}
bool SDL_GamepadHasAxis(SDL_Gamepad *g, SDL_GamepadAxis a) {
    OdyDev *d = dev_of(g);
    if (!d || a < 0 || a >= SDL_GAMEPAD_AXIS_COUNT) return false;
    if (d->physical) return true;
    return d->desc.axis_mask ? (d->desc.axis_mask >> a) & 1 : a < d->desc.naxes;
}
bool SDL_GetGamepadButton(SDL_Gamepad *g, SDL_GamepadButton b) {
    if (b < 0 || b >= SDL_GAMEPAD_BUTTON_COUNT) return false;
    dev_lock();
    OdyDev *d = dev_of(g);
    bool r = d && d->connected && ((d->buttons >> b) & 1);
    dev_unlock();
    return r;
}
Sint16 SDL_GetGamepadAxis(SDL_Gamepad *g, SDL_GamepadAxis a) {
    if (a < 0 || a >= SDL_GAMEPAD_AXIS_COUNT) return 0;
    dev_lock();
    OdyDev *d = dev_of(g);
    Sint16 r = d && d->connected ? d->axes[a] : 0;
    dev_unlock();
    return r;
}
SDL_GamepadButtonLabel SDL_GetGamepadButtonLabelForType(SDL_GamepadType type, SDL_GamepadButton b) {
    switch (type) {
    case SDL_GAMEPAD_TYPE_PS3: case SDL_GAMEPAD_TYPE_PS4: case SDL_GAMEPAD_TYPE_PS5:
        switch (b) {
        case SDL_GAMEPAD_BUTTON_SOUTH: return SDL_GAMEPAD_BUTTON_LABEL_CROSS;
        case SDL_GAMEPAD_BUTTON_EAST: return SDL_GAMEPAD_BUTTON_LABEL_CIRCLE;
        case SDL_GAMEPAD_BUTTON_WEST: return SDL_GAMEPAD_BUTTON_LABEL_SQUARE;
        case SDL_GAMEPAD_BUTTON_NORTH: return SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE;
        default: return SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
        }
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO: case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: case SDL_GAMEPAD_TYPE_GAMECUBE:
        switch (b) {
        case SDL_GAMEPAD_BUTTON_SOUTH: return SDL_GAMEPAD_BUTTON_LABEL_B;
        case SDL_GAMEPAD_BUTTON_EAST: return SDL_GAMEPAD_BUTTON_LABEL_A;
        case SDL_GAMEPAD_BUTTON_WEST: return SDL_GAMEPAD_BUTTON_LABEL_Y;
        case SDL_GAMEPAD_BUTTON_NORTH: return SDL_GAMEPAD_BUTTON_LABEL_X;
        default: return SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
        }
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT: case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
        return SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
    default:
        switch (b) {
        case SDL_GAMEPAD_BUTTON_SOUTH: return SDL_GAMEPAD_BUTTON_LABEL_A;
        case SDL_GAMEPAD_BUTTON_EAST: return SDL_GAMEPAD_BUTTON_LABEL_B;
        case SDL_GAMEPAD_BUTTON_WEST: return SDL_GAMEPAD_BUTTON_LABEL_X;
        case SDL_GAMEPAD_BUTTON_NORTH: return SDL_GAMEPAD_BUTTON_LABEL_Y;
        default: return SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN;
        }
    }
}
SDL_GamepadButtonLabel SDL_GetGamepadButtonLabel(SDL_Gamepad *g, SDL_GamepadButton b) {
    return SDL_GetGamepadButtonLabelForType(SDL_GetGamepadType(g), b);
}
bool SDL_GamepadHasSensor(SDL_Gamepad *g, SDL_SensorType t) {
    dev_lock();
    OdyDev *d = dev_of(g);
    bool r = false;
    if (d && d->physical) r = t == SDL_SENSOR_ACCEL || t == SDL_SENSOR_GYRO;
    else if (d)
        for (int i = 0; i < d->nvsensors; i++) r |= d->vsensors[i].type == t;
    dev_unlock();
    return r;
}
bool SDL_SetGamepadSensorEnabled(SDL_Gamepad *g, SDL_SensorType t, bool enabled) {
    if (t <= SDL_SENSOR_UNKNOWN || t >= SDL_SENSOR_COUNT) return SDL_SetError("bad sensor %d", (int)t);
    if (!SDL_GamepadHasSensor(g, t)) return SDL_SetError("the gamepad has no sensor %d", (int)t);
    dev_lock();
    OdyDev *d = dev_of(g);
    bool ok = d != NULL;
    if (d) {
        bool any_before = false, any_after = false;
        for (int i = 0; i < SDL_SENSOR_COUNT; i++) any_before |= d->sensor_on[i];
        d->sensor_on[t] = enabled;
        for (int i = 0; i < SDL_SENSOR_COUNT; i++) any_after |= d->sensor_on[i];
        if (d->physical) pad_set_motion(d);
        else if (any_before != any_after && d->desc.SetSensorsEnabled)
            ok = d->desc.SetSensorsEnabled(d->desc.userdata, any_after);
    }
    dev_unlock();
    return ok;
}
bool SDL_GamepadSensorEnabled(SDL_Gamepad *g, SDL_SensorType t) {
    OdyDev *d = dev_of(g);
    return d && t > SDL_SENSOR_UNKNOWN && t < SDL_SENSOR_COUNT && d->sensor_on[t];
}
float SDL_GetGamepadSensorDataRate(SDL_Gamepad *g, SDL_SensorType t) {
    OdyDev *d = dev_of(g);
    if (!d) return 0.0f;
    if (d->physical) return t == SDL_SENSOR_ACCEL || t == SDL_SENSOR_GYRO ? 250.0f : 0.0f;
    for (int i = 0; i < d->nvsensors; i++)
        if (d->vsensors[i].type == t) return d->vsensors[i].rate;
    return 0.0f;
}
bool SDL_GetGamepadSensorData(SDL_Gamepad *g, SDL_SensorType t, float *data, int num_values) {
    dev_lock();
    OdyDev *d = dev_of(g);
    bool ok = d && (t == SDL_SENSOR_ACCEL || t == SDL_SENSOR_GYRO);
    if (ok && data)
        for (int i = 0; i < num_values && i < 3; i++) data[i] = t == SDL_SENSOR_ACCEL ? d->accel[i] : d->gyro[i];
    dev_unlock();
    return ok ? true : SDL_SetError("no such sensor");
}
int SDL_GetNumGamepadTouchpads(SDL_Gamepad *g) { (void)g; return 0; }
bool SDL_RumbleGamepad(SDL_Gamepad *g, Uint16 low, Uint16 high, Uint32 duration_ms) {
    dev_lock();
    OdyDev *d = dev_of(g);
    bool ok = d != NULL;
    if (d && d->physical) {
        /* (as SDL: a nonzero rumble stops after its duration, at most ~65 s; one with no duration lasts) */
        d->rumble_until = (low || high) && duration_ms ? SDL_GetTicksNS() + (uint64_t)SDL_min(duration_ms, 0xFFFFu) * 1000000ull : 0;
        if (low != d->rumble_low || high != d->rumble_high) pad_send_rumble(d, low, high);
    } else if (d) {
        ok = d->desc.Rumble ? d->desc.Rumble(d->desc.userdata, low, high) : SDL_SetError("no rumble");
    }
    dev_unlock();
    return ok ? true : SDL_SetError("no gamepad");
}
bool SDL_RumbleGamepadTriggers(SDL_Gamepad *g, Uint16 left, Uint16 right, Uint32 duration_ms) {
    (void)duration_ms;
    OdyDev *d = dev_of(g);
    if (d && !d->physical && d->desc.RumbleTriggers) return d->desc.RumbleTriggers(d->desc.userdata, left, right);
    return SDL_SetError("trigger rumble is not supported");
}
bool SDL_SetGamepadLED(SDL_Gamepad *g, Uint8 r, Uint8 gr, Uint8 b) {
    dev_lock();
    OdyDev *d = dev_of(g);
    bool ok = false;
    if (d && d->physical && d->handle >= 0) {
        const uint8_t color[4] = {r, gr, b, 0};
        ok = scePadSetLightBar(d->handle, color) >= 0;
    } else if (d && d->desc.SetLED) {
        ok = d->desc.SetLED(d->desc.userdata, r, gr, b);
    }
    dev_unlock();
    return ok ? true : SDL_SetError("no LED");
}
bool SDL_SendGamepadEffect(SDL_Gamepad *g, const void *data, int size) {
    OdyDev *d = dev_of(g);
    if (d && !d->physical && d->desc.SendEffect) return d->desc.SendEffect(d->desc.userdata, data, size);
    return SDL_SetError("effects are not supported");
}
int SDL_AddGamepadMapping(const char *mapping) { (void)mapping; return 0; }
const char *SDL_GetGamepadStringForButton(SDL_GamepadButton b) {
    static const char *const names[SDL_GAMEPAD_BUTTON_COUNT] = {
        "a", "b", "x", "y", "back", "guide", "start", "leftstick", "rightstick", "leftshoulder", "rightshoulder",
        "dpup", "dpdown", "dpleft", "dpright", "misc1", "paddle1", "paddle2", "paddle3", "paddle4", "touchpad",
        "misc2", "misc3", "misc4", "misc5", "misc6"};
    return b >= 0 && b < SDL_GAMEPAD_BUTTON_COUNT ? names[b] : NULL;
}
const char *SDL_GetGamepadStringForAxis(SDL_GamepadAxis a) {
    static const char *const names[SDL_GAMEPAD_AXIS_COUNT] = {"leftx", "lefty", "rightx", "righty", "lefttrigger", "righttrigger"};
    return a >= 0 && a < SDL_GAMEPAD_AXIS_COUNT ? names[a] : NULL;
}

/* ---- joysticks (the same devices) */
SDL_Joystick *SDL_OpenJoystick(SDL_JoystickID id) {
    dev_lock();
    OdyDev *d = dev_by_id(id);
    if (d && d->connected) d->open_joystick++;
    dev_unlock();
    if (!d) SDL_SetError("no joystick %u", id);
    return d && d->connected ? (SDL_Joystick *)d : NULL;
}
SDL_Joystick *SDL_GetJoystickFromID(SDL_JoystickID id) {
    dev_lock();
    OdyDev *d = dev_by_id(id);
    SDL_Joystick *j = d && (d->open_joystick > 0 || d->open_gamepad > 0) ? (SDL_Joystick *)d : NULL;
    dev_unlock();
    return j;
}
void SDL_CloseJoystick(SDL_Joystick *j) {
    dev_lock();
    OdyDev *d = dev_of(j);
    if (d && d->open_joystick > 0) d->open_joystick--;
    dev_unlock();
}
SDL_JoystickID SDL_GetJoystickID(SDL_Joystick *j) {
    OdyDev *d = dev_of(j);
    return d ? d->id : 0;
}
const char *SDL_GetJoystickName(SDL_Joystick *j) { FOR_DEV(j, name, (const char *)NULL); }
const char *SDL_GetJoystickNameForID(SDL_JoystickID id) { FOR_ID(name, (const char *)NULL); }
SDL_JoystickType SDL_GetJoystickType(SDL_Joystick *j) { FOR_DEV(j, jtype, SDL_JOYSTICK_TYPE_UNKNOWN); }
Uint16 SDL_GetJoystickVendor(SDL_Joystick *j) { FOR_DEV(j, vendor, (Uint16)0); }
Uint16 SDL_GetJoystickProduct(SDL_Joystick *j) { FOR_DEV(j, product, (Uint16)0); }
bool SDL_JoystickConnected(SDL_Joystick *j) { return SDL_GamepadConnected((SDL_Gamepad *)j); }
int SDL_GetNumJoystickAxes(SDL_Joystick *j) {
    OdyDev *d = dev_of(j);
    return !d ? -1 : d->physical ? SDL_GAMEPAD_AXIS_COUNT : d->desc.naxes;
}
int SDL_GetNumJoystickButtons(SDL_Joystick *j) {
    OdyDev *d = dev_of(j);
    return !d ? -1 : d->physical ? SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1 : d->desc.nbuttons;
}
Sint16 SDL_GetJoystickAxis(SDL_Joystick *j, int axis) {
    dev_lock();
    OdyDev *d = dev_of(j);
    Sint16 r = 0;
    if (d && d->physical && axis >= 0 && axis < SDL_GAMEPAD_AXIS_COUNT) {
        r = d->axes[axis];
        if (axis >= SDL_GAMEPAD_AXIS_LEFT_TRIGGER) r = (Sint16)(r * 2 - 32768); /* (a raw trigger is full range) */
    } else if (d && axis >= 0 && axis < MAX_VAXES) {
        r = d->vaxes[axis];
    }
    dev_unlock();
    return r;
}
bool SDL_GetJoystickButton(SDL_Joystick *j, int button) {
    dev_lock();
    OdyDev *d = dev_of(j);
    bool r = false;
    if (d && d->physical && button >= 0 && button < SDL_GAMEPAD_BUTTON_COUNT) r = (d->buttons >> button) & 1;
    else if (d && button >= 0 && button < MAX_VBUTTONS) r = d->vbuttons[button];
    dev_unlock();
    return r;
}
bool SDL_RumbleJoystick(SDL_Joystick *j, Uint16 low, Uint16 high, Uint32 ms) { return SDL_RumbleGamepad((SDL_Gamepad *)j, low, high, ms); }

/* ---- virtual joysticks (kept in memory, as SDL's own virtual driver) */
static SDL_GamepadType type_for(Uint16 vendor, Uint16 product) {
    if (vendor == 0x045e) return product == 0x028e ? SDL_GAMEPAD_TYPE_XBOX360 : SDL_GAMEPAD_TYPE_XBOXONE;
    if (vendor == DUALSENSE_VID)
        return product == 0x0ce6 || product == 0x0df2 ? SDL_GAMEPAD_TYPE_PS5 : product == 0x0268 ? SDL_GAMEPAD_TYPE_PS3 : SDL_GAMEPAD_TYPE_PS4;
    if (vendor == 0x057e) {
        if (product == 0x2006) return SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT;
        if (product == 0x2007) return SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT;
        if (product == 0x2008) return SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR;
        return SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO;
    }
    return SDL_GAMEPAD_TYPE_STANDARD;
}
SDL_JoystickID SDL_AttachVirtualJoystick(const SDL_VirtualJoystickDesc *desc) {
    if (!desc) {
        SDL_SetError("no description");
        return 0;
    }
    dev_lock();
    OdyDev *d = NULL;
    for (int i = PAD_SLOTS; i < MAX_DEVS && !d; i++)
        if (!g_devs[i].used) d = &g_devs[i];
    if (!d) {
        dev_unlock();
        SDL_SetError("too many virtual joysticks");
        return 0;
    }
    memset(d, 0, sizeof *d);
    d->used = true;
    d->id = g_next_virtual++;
    d->handle = -1;
    d->player_index = -1;
    memcpy(&d->desc, desc, SDL_min(sizeof d->desc, (size_t)(desc->version ? desc->version : sizeof d->desc)));
    d->desc.name = NULL;
    d->jtype = (SDL_JoystickType)desc->type;
    d->vendor = desc->vendor_id, d->product = desc->product_id;
    d->type = type_for(d->vendor, d->product);
    SDL_strlcpy(d->name, desc->name ? desc->name : "Virtual Joystick", sizeof d->name);
    snprintf(d->path, sizeof d->path, "virtual/%u", d->id);
    d->nvsensors = SDL_min((int)desc->nsensors, 8);
    for (int i = 0; i < d->nvsensors && desc->sensors; i++) d->vsensors[i] = desc->sensors[i];
    d->desc.sensors = NULL, d->desc.touchpads = NULL;
    /* (a virtual gamepad's triggers rest at the axis minimum) */
    d->vaxes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] = d->vaxes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] = SDL_JOYSTICK_AXIS_MIN;
    const SDL_JoystickID id = d->id;
    announce(d);
    dev_unlock();
    return id;
}
bool SDL_DetachVirtualJoystick(SDL_JoystickID id) {
    dev_lock();
    OdyDev *d = dev_by_id(id);
    if (!d || d->physical) {
        dev_unlock();
        return SDL_SetError("no virtual joystick %u", id);
    }
    unannounce(d, "detached");
    if (d->desc.Cleanup) d->desc.Cleanup(d->desc.userdata);
    d->used = false;
    dev_unlock();
    return true;
}
bool SDL_IsJoystickVirtual(SDL_JoystickID id) {
    dev_lock();
    OdyDev *d = dev_by_id(id);
    bool r = d && !d->physical;
    dev_unlock();
    return r;
}
bool SDL_SetJoystickVirtualAxis(SDL_Joystick *j, int axis, Sint16 value) {
    dev_lock();
    OdyDev *d = dev_of(j);
    if (!d || d->physical || axis < 0 || axis >= MAX_VAXES) {
        dev_unlock();
        return SDL_SetError("not a virtual joystick axis");
    }
    d->vaxes[axis] = value;
    if (d->jtype == SDL_JOYSTICK_TYPE_GAMEPAD && axis < SDL_GAMEPAD_AXIS_COUNT) {
        /* (SDL's gamepad mapping of a full-range trigger axis: -32768..32767 to 0..32767) */
        const Sint16 v = axis >= SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? (Sint16)(((int)value + 32768) / 2) : value;
        if (v != d->axes[axis]) {
            d->axes[axis] = v;
            if (d->connected) push_axis(d->id, axis, v, 0);
        }
    }
    dev_unlock();
    return true;
}
bool SDL_SetJoystickVirtualButton(SDL_Joystick *j, int button, bool down) {
    dev_lock();
    OdyDev *d = dev_of(j);
    if (!d || d->physical || button < 0 || button >= MAX_VBUTTONS) {
        dev_unlock();
        return SDL_SetError("not a virtual joystick button");
    }
    d->vbuttons[button] = down;
    if (d->jtype == SDL_JOYSTICK_TYPE_GAMEPAD && button < SDL_GAMEPAD_BUTTON_COUNT && (((d->buttons >> button) & 1) != down)) {
        d->buttons = down ? d->buttons | (1u << button) : d->buttons & ~(1u << button);
        if (d->connected) push_button(d->id, button, down, 0);
    }
    dev_unlock();
    return true;
}
bool SDL_SetJoystickVirtualBall(SDL_Joystick *j, int ball, Sint16 xrel, Sint16 yrel) {
    (void)j, (void)ball, (void)xrel, (void)yrel;
    return true;
}
bool SDL_SetJoystickVirtualHat(SDL_Joystick *j, int hat, Uint8 value) {
    (void)j, (void)hat, (void)value;
    return true;
}
bool SDL_SetJoystickVirtualTouchpad(SDL_Joystick *j, int touchpad, int finger, bool down, float x, float y, float pressure) {
    (void)j, (void)touchpad, (void)finger, (void)down, (void)x, (void)y, (void)pressure;
    return true;
}
bool SDL_SendJoystickVirtualSensorData(SDL_Joystick *j, SDL_SensorType type, Uint64 sensor_timestamp, const float *data, int n) {
    dev_lock();
    OdyDev *d = dev_of(j);
    if (!d || d->physical || type <= SDL_SENSOR_UNKNOWN || type >= SDL_SENSOR_COUNT) {
        dev_unlock();
        return SDL_SetError("not a virtual joystick sensor");
    }
    float v[3] = {0, 0, 0};
    for (int i = 0; i < n && i < 3 && data; i++) v[i] = data[i];
    if (type == SDL_SENSOR_ACCEL) memcpy(d->accel, v, sizeof v);
    if (type == SDL_SENSOR_GYRO) memcpy(d->gyro, v, sizeof v);
    if (d->sensor_on[type] && d->connected) push_sensor(d->id, type, v, sensor_timestamp);
    dev_unlock();
    return true;
}

/* ---- HID: no raw devices for a title */
int SDL_hid_init(void) { return 0; }
int SDL_hid_exit(void) { return 0; }
SDL_hid_device_info *SDL_hid_enumerate(unsigned short vid, unsigned short pid) {
    (void)vid, (void)pid;
    return NULL;
}
void SDL_hid_free_enumeration(SDL_hid_device_info *devs) { (void)devs; }
SDL_hid_device *SDL_hid_open(unsigned short vid, unsigned short pid, const wchar_t *serial) {
    (void)vid, (void)pid, (void)serial;
    unsupported("HID");
    return NULL;
}
SDL_hid_device *SDL_hid_open_path(const char *path) {
    (void)path;
    unsupported("HID");
    return NULL;
}
int SDL_hid_write(SDL_hid_device *d, const unsigned char *data, size_t n) { (void)d, (void)data, (void)n; return -1; }
int SDL_hid_read_timeout(SDL_hid_device *d, unsigned char *data, size_t n, int ms) {
    (void)d, (void)data, (void)n, (void)ms;
    return -1;
}
int SDL_hid_read(SDL_hid_device *d, unsigned char *data, size_t n) { return SDL_hid_read_timeout(d, data, n, -1); }
int SDL_hid_set_nonblocking(SDL_hid_device *d, int nb) { (void)d, (void)nb; return -1; }
int SDL_hid_send_feature_report(SDL_hid_device *d, const unsigned char *data, size_t n) { (void)d, (void)data, (void)n; return -1; }
int SDL_hid_get_feature_report(SDL_hid_device *d, unsigned char *data, size_t n) { (void)d, (void)data, (void)n; return -1; }
int SDL_hid_close(SDL_hid_device *d) { (void)d; return 0; }

/* ================================================================== audio */
#define AUDIO_GRAIN 256
#define AUDIO_RATE 48000
#define AUDIO_DEVICE_ID 2u

struct SDL_AudioStream {
    pthread_mutex_t lock; /* recursive: a callback may put data into its own stream */
    SDL_AudioSpec spec;
    int frame_bytes;
    uint8_t *ring;
    int cap, head, count; /* bytes */
    float gain;
    float ratio;
    bool paused;
    bool bound;
    SDL_AudioStreamCallback get_cb, put_cb;
    void *get_ud, *put_ud;
    /* the resampler: the frame before and at the read position, and the position between them */
    double phase;
    float prev[2], cur[2];
    uint64_t dropped;
    struct SDL_AudioStream *next;
};
static pthread_mutex_t g_audio_lock = PTHREAD_MUTEX_INITIALIZER; /* the stream list, the port */
static SDL_AudioStream *g_streams;
static int32_t g_audio_port = -1;
static pthread_t g_audio_thread;
static atomic_bool g_audio_running;
static bool g_audio_failed;

static int sample_bytes(SDL_AudioFormat f) { return (int)SDL_AUDIO_BYTESIZE(f); }
static bool format_ok(SDL_AudioFormat f) {
    return f == SDL_AUDIO_U8 || f == SDL_AUDIO_S8 || f == SDL_AUDIO_S16LE || f == SDL_AUDIO_S32LE || f == SDL_AUDIO_F32LE;
}
static float read_sample(const uint8_t *p, SDL_AudioFormat f) {
    switch (f) {
    case SDL_AUDIO_U8: return ((int)p[0] - 128) / 128.0f;
    case SDL_AUDIO_S8: return (int8_t)p[0] / 128.0f;
    case SDL_AUDIO_S16LE: {
        int16_t v;
        memcpy(&v, p, 2);
        return v / 32768.0f;
    }
    case SDL_AUDIO_S32LE: {
        int32_t v;
        memcpy(&v, p, 4);
        return (float)v / 2147483648.0f;
    }
    case SDL_AUDIO_F32LE: {
        float v;
        memcpy(&v, p, 4);
        return v;
    }
    default: return 0.0f;
    }
}
/* One frame of the stream (its lock held) as stereo: 5.1 and 7.1 folded down (ITU-style, normalised), mono doubled. */
static bool stream_pop_frame(SDL_AudioStream *s, float out[2]) {
    if (s->count < s->frame_bytes) return false;
    uint8_t frame[8 * 4];
    for (int i = 0; i < s->frame_bytes; i++) frame[i] = s->ring[(s->head + i) % s->cap];
    s->head = (s->head + s->frame_bytes) % s->cap;
    s->count -= s->frame_bytes;
    const int sb = sample_bytes(s->spec.format), ch = s->spec.channels;
    float c[8];
    for (int i = 0; i < ch && i < 8; i++) c[i] = read_sample(frame + i * sb, s->spec.format);
    switch (ch) {
    case 1: out[0] = out[1] = c[0]; break;
    case 2: out[0] = c[0], out[1] = c[1]; break;
    case 6: /* FL FR FC LFE BL BR */
        out[0] = (c[0] + 0.7071f * c[2] + 0.7071f * c[4]) * 0.5858f;
        out[1] = (c[1] + 0.7071f * c[2] + 0.7071f * c[5]) * 0.5858f;
        break;
    case 8: /* FL FR FC LFE BL BR SL SR */
        out[0] = (c[0] + 0.7071f * c[2] + 0.5f * c[4] + 0.7071f * c[6]) * 0.5f;
        out[1] = (c[1] + 0.7071f * c[2] + 0.5f * c[5] + 0.7071f * c[7]) * 0.5f;
        break;
    default: out[0] = c[0], out[1] = ch > 1 ? c[1] : c[0]; break;
    }
    return true;
}
/* Adds AUDIO_GRAIN frames of the stream at 48 kHz into mix (L R interleaved). */
static void stream_mix(SDL_AudioStream *s, float *mix) {
    pthread_mutex_lock(&s->lock);
    const double step = (double)s->spec.freq * (double)s->ratio / (double)AUDIO_RATE;
    if (s->get_cb) {
        /* (what the grain will take, as SDL tells a stream's get callback: what it lacks, and the whole amount) */
        const int need = (int)ceil(s->phase - 1.0 + step * AUDIO_GRAIN) * s->frame_bytes;
        const int total = need > 0 ? need : 0;
        const int lack = total > s->count ? total - s->count : 0;
        s->get_cb(s->get_ud, s, lack, total);
    }
    const float g = s->gain;
    for (int i = 0; i < AUDIO_GRAIN; i++) {
        while (s->phase >= 1.0) {
            s->prev[0] = s->cur[0], s->prev[1] = s->cur[1];
            if (!stream_pop_frame(s, s->cur)) s->cur[0] = s->cur[1] = 0.0f; /* (ran dry: silence) */
            s->phase -= 1.0;
        }
        const float t = (float)s->phase;
        mix[i * 2] += (s->prev[0] + (s->cur[0] - s->prev[0]) * t) * g;
        mix[i * 2 + 1] += (s->prev[1] + (s->cur[1] - s->prev[1]) * t) * g;
        s->phase += step;
    }
    pthread_mutex_unlock(&s->lock);
}
static void *audio_main(void *arg) {
    (void)arg;
    scePthreadSetprio(pthread_self(), 350); /* real-time audio pusher above normal (700) / high (600) */
    static int16_t grain[AUDIO_GRAIN * 2] __attribute__((aligned(64)));
    static float mix[AUDIO_GRAIN * 2];
    unsigned errors = 0;
    /* The console's realtime band for this thread (256 highest .. 767 lowest; a title's threads start at 700): it
       sleeps in sceAudioOutOutput nearly all the time and has 5.33 ms to hand each grain over, but at 700 the render
       and game threads that fill the CPU at 120 Hz could hold it off past that. The runtime's mixer (audren) runs at
       platform/ps5.c's realtime priority (400, ODYSSEY_PS5_PRIO_RT); this thread one step above it, as it is the one
       with the hard deadline. ODYSSEY_PS5_AUDIO_PRIO=<256..767> (0: the default 700). Fails quietly where not allowed. */
    {
        const char *e = getenv("ODYSSEY_PS5_AUDIO_PRIO");
        int prio = e && *e ? atoi(e) : 0;
        if (!e || !*e) {
            const char *rt = getenv("ODYSSEY_PS5_PRIO_RT");
            prio = (rt && *rt ? atoi(rt) : 400) - 1;
        }
        if (prio >= 256 && prio <= 767) {
            const int r = scePthreadSetprio(pthread_self(), prio);
            ody_log("audio: output thread priority %d (%s)", prio, r == 0 ? "set" : "refused");
        }
    }
    while (atomic_load(&g_audio_running)) {
        memset(mix, 0, sizeof mix);
        pthread_mutex_lock(&g_audio_lock);
        for (SDL_AudioStream *s = g_streams; s; s = s->next)
            if (s->bound && !s->paused) stream_mix(s, mix);
        pthread_mutex_unlock(&g_audio_lock);
        for (int i = 0; i < AUDIO_GRAIN * 2; i++) {
            float v = mix[i] * 32767.0f;
            grain[i] = (int16_t)(v > 32767.0f ? 32767 : v < -32768.0f ? -32768 : (int)lrintf(v));
        }
        /* (blocks until the console takes the grain: this paces the thread, one grain every 5.33 ms) */
        if (sceAudioOutOutput(g_audio_port, grain) < 0) {
            if (errors++ == 0) ody_log("sceAudioOutOutput failed");
            sceKernelUsleep(5000);
        }
    }
    sceAudioOutOutput(g_audio_port, NULL); /* (the grain still queued) */
    return NULL;
}
static bool audio_start(void) {
    pthread_mutex_lock(&g_audio_lock);
    if (g_audio_port >= 0 || g_audio_failed) {
        const bool ok = g_audio_port >= 0;
        pthread_mutex_unlock(&g_audio_lock);
        return ok;
    }
    const int init = sceAudioOutInit();
    if (init < 0 && init != AUDIO_ALREADY_INITIALISED) {
        ody_log("sceAudioOutInit 0x%08x: no sound", (unsigned)init);
        g_audio_failed = true;
        pthread_mutex_unlock(&g_audio_lock);
        return SDL_SetError("sceAudioOutInit 0x%08x", (unsigned)init);
    }
    /* the system user's main port: 256-frame grains, 48 kHz, 16-bit stereo (SCE_AUDIO_OUT_PARAM_FORMAT_S16_STEREO) */
    const int port = sceAudioOutOpen(0xff, 0, 0, AUDIO_GRAIN, AUDIO_RATE, 1);
    if (port < 0) {
        ody_log("sceAudioOutOpen 0x%08x: no sound", (unsigned)port);
        g_audio_failed = true;
        pthread_mutex_unlock(&g_audio_lock);
        return SDL_SetError("sceAudioOutOpen 0x%08x", (unsigned)port);
    }
    g_audio_port = port;
    atomic_store(&g_audio_running, true);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u << 10);
    const int r = pthread_create(&g_audio_thread, &attr, audio_main, NULL);
    pthread_attr_destroy(&attr);
    if (r != 0) {
        atomic_store(&g_audio_running, false);
        sceAudioOutClose(port);
        g_audio_port = -1;
        g_audio_failed = true;
        pthread_mutex_unlock(&g_audio_lock);
        return SDL_SetError("no audio thread");
    }
    ody_log("audio: 48 kHz stereo S16 on port %d, %d-frame grains", port, AUDIO_GRAIN);
    pthread_mutex_unlock(&g_audio_lock);
    return true;
}
static void audio_subsystem_init(void) { (void)audio_start(); }

int SDL_GetNumAudioDrivers(void) { return 1; }
const char *SDL_GetAudioDriver(int index) { return index == 0 ? "ps5" : NULL; }
const char *SDL_GetCurrentAudioDriver(void) { return atomic_load(&g_inited) & SDL_INIT_AUDIO ? "ps5" : NULL; }
SDL_AudioDeviceID *SDL_GetAudioPlaybackDevices(int *count) {
    SDL_AudioDeviceID *d = (SDL_AudioDeviceID *)calloc(2, sizeof *d);
    if (d) d[0] = AUDIO_DEVICE_ID;
    if (count) *count = d ? 1 : 0;
    return d;
}
SDL_AudioDeviceID *SDL_GetAudioRecordingDevices(int *count) {
    if (count) *count = 0;
    return (SDL_AudioDeviceID *)calloc(1, sizeof(SDL_AudioDeviceID));
}
const char *SDL_GetAudioDeviceName(SDL_AudioDeviceID devid) {
    return devid == AUDIO_DEVICE_ID || devid == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK ? "PS5 Audio Out (main)" : NULL;
}
bool SDL_GetAudioDeviceFormat(SDL_AudioDeviceID devid, SDL_AudioSpec *spec, int *sample_frames) {
    if (devid != AUDIO_DEVICE_ID && devid != SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK) return SDL_SetError("no audio device %u", devid);
    if (spec) spec->format = SDL_AUDIO_S16, spec->channels = 2, spec->freq = AUDIO_RATE;
    if (sample_frames) *sample_frames = AUDIO_GRAIN;
    return true;
}
SDL_AudioDeviceID SDL_OpenAudioDevice(SDL_AudioDeviceID devid, const SDL_AudioSpec *spec) {
    (void)spec;
    if (devid != AUDIO_DEVICE_ID && devid != SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK) {
        SDL_SetError("no audio device %u", devid);
        return 0;
    }
    return audio_start() ? AUDIO_DEVICE_ID : 0;
}
void SDL_CloseAudioDevice(SDL_AudioDeviceID devid) { (void)devid; }
bool SDL_PauseAudioDevice(SDL_AudioDeviceID devid) { (void)devid; return true; }
bool SDL_ResumeAudioDevice(SDL_AudioDeviceID devid) { (void)devid; return true; }

SDL_AudioStream *SDL_CreateAudioStream(const SDL_AudioSpec *src, const SDL_AudioSpec *dst) {
    (void)dst; /* (the device side is always the console's 48 kHz stereo) */
    if (!src || !format_ok(src->format) || src->channels < 1 || src->channels > 8 || src->freq < 1000 || src->freq > 384000) {
        SDL_SetError("unsupported audio format");
        return NULL;
    }
    SDL_AudioStream *s = (SDL_AudioStream *)calloc(1, sizeof *s);
    if (!s) return NULL;
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&s->lock, &a);
    pthread_mutexattr_destroy(&a);
    s->spec = *src;
    s->frame_bytes = sample_bytes(src->format) * src->channels;
    /* (the ring: 128 KiB, or 250 ms of the source if that is more; it never blocks a put, a full one drops its oldest) */
    int cap = src->freq / 4 * s->frame_bytes;
    if (cap < 128 * 1024) cap = 128 * 1024;
    cap -= cap % s->frame_bytes;
    s->ring = (uint8_t *)malloc((size_t)cap);
    if (!s->ring) {
        free(s);
        SDL_SetError("out of memory");
        return NULL;
    }
    s->cap = cap;
    s->gain = 1.0f, s->ratio = 1.0f;
    s->paused = true;
    s->phase = 1.0;
    pthread_mutex_lock(&g_audio_lock);
    s->next = g_streams;
    g_streams = s;
    pthread_mutex_unlock(&g_audio_lock);
    return s;
}
SDL_AudioStream *SDL_OpenAudioDeviceStream(SDL_AudioDeviceID devid, const SDL_AudioSpec *spec, SDL_AudioStreamCallback callback,
                                           void *userdata) {
    if (devid != AUDIO_DEVICE_ID && devid != SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK) {
        SDL_SetError("no audio device %u", devid);
        return NULL;
    }
    if (!audio_start()) return NULL;
    SDL_AudioStream *s = SDL_CreateAudioStream(spec, NULL);
    if (!s) return NULL;
    s->get_cb = callback, s->get_ud = userdata;
    s->bound = true; /* (and paused, as SDL opens it: SDL_ResumeAudioStreamDevice starts it) */
    ody_log("audio stream: %s %d ch %d Hz%s", spec->format == SDL_AUDIO_F32 ? "F32" : spec->format == SDL_AUDIO_S16 ? "S16" : "other",
            spec->channels, spec->freq, spec->channels > 2 ? " (folded to stereo)" : "");
    return s;
}
bool SDL_BindAudioStream(SDL_AudioDeviceID devid, SDL_AudioStream *s) {
    if (!s) return SDL_SetError("no stream");
    if (devid != AUDIO_DEVICE_ID && devid != SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK) return SDL_SetError("no audio device %u", devid);
    if (!audio_start()) return false;
    pthread_mutex_lock(&s->lock);
    s->bound = true, s->paused = false;
    pthread_mutex_unlock(&s->lock);
    return true;
}
void SDL_UnbindAudioStream(SDL_AudioStream *s) {
    if (!s) return;
    pthread_mutex_lock(&s->lock);
    s->bound = false;
    pthread_mutex_unlock(&s->lock);
}
SDL_AudioDeviceID SDL_GetAudioStreamDevice(SDL_AudioStream *s) { return s && s->bound ? AUDIO_DEVICE_ID : 0; }
bool SDL_GetAudioStreamFormat(SDL_AudioStream *s, SDL_AudioSpec *src, SDL_AudioSpec *dst) {
    if (!s) return SDL_SetError("no stream");
    if (src) *src = s->spec;
    if (dst) dst->format = SDL_AUDIO_S16, dst->channels = 2, dst->freq = AUDIO_RATE;
    return true;
}
bool SDL_PutAudioStreamData(SDL_AudioStream *s, const void *buf, int len) {
    if (!s || (!buf && len > 0) || len < 0) return SDL_SetError("bad audio data");
    if (!len) return true;
    pthread_mutex_lock(&s->lock);
    const uint8_t *p = (const uint8_t *)buf;
    if (len > s->cap) { /* (more than the whole ring: only its newest part can be kept) */
        p += len - s->cap;
        len = s->cap;
    }
    const int over = s->count + len - s->cap;
    if (over > 0) {
        const int drop = ((over + s->frame_bytes - 1) / s->frame_bytes) * s->frame_bytes;
        const int d = drop < s->count ? drop : s->count;
        s->head = (s->head + d) % s->cap;
        s->count -= d;
        if (s->dropped++ % 256 == 0) ody_log("audio stream full: its oldest %d bytes dropped (%llu times)", d, (unsigned long long)s->dropped);
    }
    int tail = (s->head + s->count) % s->cap;
    const int first = len < s->cap - tail ? len : s->cap - tail;
    memcpy(s->ring + tail, p, (size_t)first);
    if (len > first) memcpy(s->ring, p + first, (size_t)(len - first));
    s->count += len;
    if (s->put_cb) s->put_cb(s->put_ud, s, len, len);
    pthread_mutex_unlock(&s->lock);
    return true;
}
int SDL_GetAudioStreamData(SDL_AudioStream *s, void *buf, int len) {
    if (!s || !buf || len < 0) return -1;
    pthread_mutex_lock(&s->lock);
    int n = len < s->count ? len : s->count;
    n -= n % s->frame_bytes;
    for (int i = 0; i < n; i++) ((uint8_t *)buf)[i] = s->ring[(s->head + i) % s->cap];
    s->head = (s->head + n) % s->cap;
    s->count -= n;
    pthread_mutex_unlock(&s->lock);
    return n;
}
int SDL_GetAudioStreamAvailable(SDL_AudioStream *s) { return SDL_GetAudioStreamQueued(s); }
int SDL_GetAudioStreamQueued(SDL_AudioStream *s) {
    if (!s) return -1;
    pthread_mutex_lock(&s->lock);
    const int n = s->count;
    pthread_mutex_unlock(&s->lock);
    return n;
}
bool SDL_FlushAudioStream(SDL_AudioStream *s) { return s ? true : SDL_SetError("no stream"); }
bool SDL_ClearAudioStream(SDL_AudioStream *s) {
    if (!s) return SDL_SetError("no stream");
    pthread_mutex_lock(&s->lock);
    s->head = s->count = 0;
    s->phase = 1.0, s->prev[0] = s->prev[1] = s->cur[0] = s->cur[1] = 0.0f;
    pthread_mutex_unlock(&s->lock);
    return true;
}
float SDL_GetAudioStreamGain(SDL_AudioStream *s) {
    if (!s) return -1.0f;
    pthread_mutex_lock(&s->lock);
    const float g = s->gain;
    pthread_mutex_unlock(&s->lock);
    return g;
}
bool SDL_SetAudioStreamGain(SDL_AudioStream *s, float gain) {
    if (!s || gain < 0.0f) return SDL_SetError("bad gain");
    pthread_mutex_lock(&s->lock);
    s->gain = gain;
    pthread_mutex_unlock(&s->lock);
    return true;
}
float SDL_GetAudioStreamFrequencyRatio(SDL_AudioStream *s) { return s ? s->ratio : 0.0f; }
bool SDL_SetAudioStreamFrequencyRatio(SDL_AudioStream *s, float ratio) {
    if (!s || ratio < 0.01f || ratio > 100.0f) return SDL_SetError("bad ratio");
    pthread_mutex_lock(&s->lock);
    s->ratio = ratio;
    pthread_mutex_unlock(&s->lock);
    return true;
}
bool SDL_SetAudioStreamGetCallback(SDL_AudioStream *s, SDL_AudioStreamCallback cb, void *ud) {
    if (!s) return SDL_SetError("no stream");
    pthread_mutex_lock(&s->lock);
    s->get_cb = cb, s->get_ud = ud;
    pthread_mutex_unlock(&s->lock);
    return true;
}
bool SDL_SetAudioStreamPutCallback(SDL_AudioStream *s, SDL_AudioStreamCallback cb, void *ud) {
    if (!s) return SDL_SetError("no stream");
    pthread_mutex_lock(&s->lock);
    s->put_cb = cb, s->put_ud = ud;
    pthread_mutex_unlock(&s->lock);
    return true;
}
bool SDL_PauseAudioStreamDevice(SDL_AudioStream *s) {
    if (!s) return SDL_SetError("no stream");
    pthread_mutex_lock(&s->lock);
    s->paused = true;
    pthread_mutex_unlock(&s->lock);
    return true;
}
bool SDL_ResumeAudioStreamDevice(SDL_AudioStream *s) {
    if (!s) return SDL_SetError("no stream");
    pthread_mutex_lock(&s->lock);
    s->paused = false;
    pthread_mutex_unlock(&s->lock);
    return true;
}
bool SDL_AudioStreamDevicePaused(SDL_AudioStream *s) { return s && s->paused; }
bool SDL_LockAudioStream(SDL_AudioStream *s) {
    if (!s) return SDL_SetError("no stream");
    pthread_mutex_lock(&s->lock);
    return true;
}
bool SDL_UnlockAudioStream(SDL_AudioStream *s) {
    if (!s) return SDL_SetError("no stream");
    pthread_mutex_unlock(&s->lock);
    return true;
}
void SDL_DestroyAudioStream(SDL_AudioStream *s) {
    if (!s) return;
    pthread_mutex_lock(&g_audio_lock); /* (waits out a mix in progress) */
    for (SDL_AudioStream **pp = &g_streams; *pp; pp = &(*pp)->next)
        if (*pp == s) {
            *pp = s->next;
            break;
        }
    pthread_mutex_unlock(&g_audio_lock);
    pthread_mutex_destroy(&s->lock);
    free(s->ring);
    free(s);
}
