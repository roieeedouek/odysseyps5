// Vulkan device, window, swapchain and presentation (counterpart of the window/present half of metal.m).
#include <SDL3/SDL.h>
#ifdef _WIN32
#include <windows.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>  // (NVIDIA Streamline: the window surface through its proxy)
#endif
#include <SDL3/SDL_vulkan.h>
#include <dirent.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../paths.h"
#include "../../odyssey_pose.h"
#include "../../settings.h"
#include "../../ui/menu.h"
#include "../../ui/events.h"
#include "../../diagnostics.h"
#include "../../updater.h"
#include "../../hle/dualsense_haptics.h"
#include "dlss_probe.h"
#include "xess_sdk.h"
#include "fsr3_sdk.h"
#include "sl_glue.h"
#ifdef _WIN32
#define SL_TEST_EXIT() vk_sl_shutdown()  // (tests exit at once: Streamline's threads stopped first)
#else
#define SL_TEST_EXIT() ((void)0)
#endif
#include "shaders.h"
#include "vk.h"
#include "../../version.h"
#include "../interp.h"
#include "../output_scale.h"
#include "../../ui/performance.h"
#include "../renderer.h"
static bool chosen_gpu_is_nvidia(void);  // (below: Streamline only for NVIDIA's cards)

VkG g_vk;
static PFN_vkSetHdrMetadataEXT g_fn_set_hdr_metadata;
static _Atomic bool g_no_present;  // (quitting: no present to a window going away - ui_run)
bool vk_image_share_small(VkImageCreateInfo *ci) {
    static _Thread_local uint32_t fams[2];
    if (g_vk.cqfam == UINT32_MAX || g_vk.cqfam == g_vk.qfam || ci->samples != VK_SAMPLE_COUNT_1_BIT) return false;
    if ((uint64_t)ci->extent.width * ci->extent.height * ci->extent.depth * ci->arrayLayers > 65536) return false;  // (e.g. 32x32x32 lookup tables)
    fams[0] = g_vk.qfam, fams[1] = g_vk.cqfam;
    ci->sharingMode = VK_SHARING_MODE_CONCURRENT;
    ci->queueFamilyIndexCount = 2;
    ci->pQueueFamilyIndices = fams;
    return true;
}
void vk_buffer_share(VkBufferCreateInfo *bi) {
    static _Thread_local uint32_t fams[2];
    if (g_vk.cqfam == UINT32_MAX || g_vk.cqfam == g_vk.qfam) return;
    fams[0] = g_vk.qfam, fams[1] = g_vk.cqfam;
    bi->sharingMode = VK_SHARING_MODE_CONCURRENT;
    bi->queueFamilyIndexCount = 2;
    bi->pQueueFamilyIndices = fams;
}
static SDL_Window *window;
static atomic_bool ui_ready;
static VkDebugUtilsMessengerEXT messenger;
static struct { int32_t id; uint32_t count; bool error; char name[96]; } val_ids[256];  // (debug_cb)
static int val_n;
extern uint64_t renderer_present_count(void);

// ================================================================== instance / device
static VKAPI_ATTR VkBool32 VKAPI_CALL debug_cb(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *d, void *user) {
    (void)type, (void)user;
    // Grouped by the layer's message ID: the first 5 of each in full, then counted (vk_validation_summary). Before,
    // the first 500 messages in all - one repeated error every draw used them up in the first frame.
    if (sev < VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) return VK_FALSE;
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&lock);
    int i = 0;
    while (i < val_n && val_ids[i].id != d->messageIdNumber) i++;
    if (i == val_n && val_n < (int)(sizeof val_ids / sizeof *val_ids)) {
        val_ids[val_n].id = d->messageIdNumber;
        val_ids[val_n].error = sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        snprintf(val_ids[val_n].name, sizeof val_ids[val_n].name, "%s", d->pMessageIdName ? d->pMessageIdName : "?");
        val_n++;
    }
    uint32_t seen = i < (int)(sizeof val_ids / sizeof *val_ids) ? ++val_ids[i].count : 0;
    pthread_mutex_unlock(&lock);
    if (seen <= 5) LOG("[vk] %s (#%u, frame %llu): %s\n", sev >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT ? "ERROR" : "warning",
                       seen, (unsigned long long)renderer_present_count(), d->pMessage);
    return VK_FALSE;
}
// (ODYSSEY_VK_VALIDATION) a name for an object, so the layer's messages say which one
void vk_debug_name(VkObjectType type, uint64_t handle, const char *name) {
    static PFN_vkSetDebugUtilsObjectNameEXT f;
    if (!messenger || !handle) return;
    if (!f) f = (PFN_vkSetDebugUtilsObjectNameEXT)vkGetInstanceProcAddr(g_vk.inst, "vkSetDebugUtilsObjectNameEXT");
    if (!f) return;
    VkDebugUtilsObjectNameInfoEXT ni = {.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT, .objectType = type,
                                        .objectHandle = handle, .pObjectName = name};
    f(g_vk.dev, &ni);
}
// (ODYSSEY_VK_VALIDATION) every distinct message so far and how often - at the quit, and every 60 s
void vk_validation_summary(void) {
    if (!messenger) return;
    LOG("[vk] validation: %d distinct messages\n", val_n);
    for (int i = 0; i < val_n; i++)
        LOG("[vk]   %s %6u x %s\n", val_ids[i].error ? "ERROR  " : "warning", val_ids[i].count, val_ids[i].name);
}

static bool has_ext(VkExtensionProperties *e, uint32_t n, const char *name);

// ODYSSEY_VK_VALIDATION=1: Khronos validation layer (MSYS2 package vulkan-validation-layers)
static uint32_t inst_api_version(void) {
    const char *e = getenv("ODYSSEY_VK_12");
    if (e && atoi(e)) return VK_API_VERSION_1_2;
    uint32_t ver = VK_API_VERSION_1_2;
    vk_ps5_load_global();  // (PS5: the first Vulkan call there is)
    PFN_vkEnumerateInstanceVersion fn = (PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion");
    if (fn && fn(&ver) == VK_SUCCESS && ver >= VK_API_VERSION_1_3) return VK_API_VERSION_1_3;
    return VK_API_VERSION_1_2;
}

static void create_instance(void) {
    vk_ps5_load_global();
    Uint32 n_sdl = 0;
    const char *const *sdl_ext = SDL_Vulkan_GetInstanceExtensions(&n_sdl);
    const char *ext[32];
    uint32_t n_ext = 0;
    for (Uint32 i = 0; i < n_sdl && n_ext < 14; i++) ext[n_ext++] = sdl_ext[i];
#ifdef _WIN32
    vk_dlss_probe_instance(ext, &n_ext, SDL_arraysize(ext) - 1);
    vk_xess_instance_extensions(ext, &n_ext, SDL_arraysize(ext) - 1);
#endif
    bool validate = getenv("ODYSSEY_VK_VALIDATION") != NULL;
    if (validate) ext[n_ext++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    {   // HDR output (settings hdr): the HDR10 colour space for the window, where the driver has it
        uint32_t ne = 0;
        vkEnumerateInstanceExtensionProperties(NULL, &ne, NULL);
        VkExtensionProperties *ie = calloc(ne ? ne : 1, sizeof *ie);
        vkEnumerateInstanceExtensionProperties(NULL, &ne, ie);
        if (has_ext(ie, ne, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) && n_ext < SDL_arraysize(ext) - 1)
            ext[n_ext++] = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME, g_vk.colorspace_ext = true;
#ifdef _WIN32
        // (VK_EXT_full_screen_exclusive needs it: Borderless must be able to tell the driver it is not exclusive)
        if (has_ext(ie, ne, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) && n_ext < SDL_arraysize(ext) - 1)
            ext[n_ext++] = VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, g_vk.surf_caps2 = true;
#endif
        free(ie);
    }
    const char *layers[] = {"VK_LAYER_KHRONOS_validation"};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "SuperOdysseyRecomp",
                             .pEngineName = "SuperOdysseyRecomp", .apiVersion = inst_api_version()};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                               .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext,
                               .enabledLayerCount = validate ? 1 : 0, .ppEnabledLayerNames = layers};
    PFN_vkCreateInstance create = vkCreateInstance;
#ifdef _WIN32
    // (only when the card that will draw is NVIDIA's: Streamline's vkCreateDevice asks any card for NVIDIA's own
    // extensions - another card chosen in Graphics card, on a PC that also has an NVIDIA one, stopped the game at start:
    // "Required device extension VK_NV_optical_flow unsupported", create_dev failed -7)
    // (asked only when Streamline would be set up: sl_glue.cpp vk_sl_init's own condition - DLSS frame generation or Reflex)
    const char *sl_env = getenv("ODYSSEY_SL");
    bool sl_wanted = sl_env && *sl_env ? atoi(sl_env) != 0 : g_settings.frame_gen == FG_DLSS || g_settings.low_latency != 0;
    if (plat_configure_mode()) sl_wanted = false;  // (the configuration program draws no game frames)
    if (!g_vk.headless && sl_wanted && chosen_gpu_is_nvidia() && vk_sl_init()) {  // (NVIDIA Streamline: its proxy sets up what DLSS-G / Reflex need)
        PFN_vkCreateInstance p = (PFN_vkCreateInstance)vk_sl_instance_proc(VK_NULL_HANDLE, "vkCreateInstance");
        if (p) create = p;
        bool have = false;  // (its plugins name their objects: VK_EXT_debug_utils, else a null call in sl.common)
        for (uint32_t i = 0; i < ci.enabledExtensionCount; i++) have |= !strcmp(ext[i], "VK_EXT_debug_utils");
        if (!have && !validate && ci.enabledExtensionCount < SDL_arraysize(ext)) ext[ci.enabledExtensionCount++] = "VK_EXT_debug_utils";
    }
#endif
    VkResult r = create(&ci, NULL, &g_vk.inst);
    if (r != VK_SUCCESS && validate) {
        LOG("[vk] validation layer unavailable (%d); continuing without\n", r);
        ci.enabledLayerCount = 0;
        for (uint32_t i = 0; i < ci.enabledExtensionCount; i++) {
            if (!strcmp(ext[i], VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
                ext[i] = ext[--ci.enabledExtensionCount];
                break;
            }
        }
        validate = false;
        r = create(&ci, NULL, &g_vk.inst);
    }
    if (r != VK_SUCCESS) FATAL("vkCreateInstance: %d (is a Vulkan 1.2+ driver installed?)\n", r);
    vk_ps5_load_instance(g_vk.inst);
    if (validate) {
        PFN_vkCreateDebugUtilsMessengerEXT f =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(g_vk.inst, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = {
            .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
            .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
            .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
            .pfnUserCallback = debug_cb};
        if (f) f(g_vk.inst, &mi, NULL, &messenger);
    }
}

static bool has_ext(VkExtensionProperties *e, uint32_t n, const char *name) {
    for (uint32_t i = 0; i < n; i++) if (!strcmp(e[i].extensionName, name)) return true;
    return false;
}

#ifdef _WIN32
static void *vk_dlss_probe_thread(void *arg) { (void)arg; vk_dlss_probe_run(); return NULL; }
#endif

// Which graphics card: the menu's choice by its name (settings gpu), else discrete first, then integrated;
// ODYSSEY_GPU=<index> overrides both. Vulkan 1.2+; any card with 1.3 goes before one without (an older laptop's discrete
// card next to newer integrated graphics: the integrated one runs the tested path). Also used for prep_identity.
static int gpu_score(uint32_t i, const VkPhysicalDeviceProperties *p) {
    if (p->apiVersion < VK_API_VERSION_1_2) return -1;
    const char *env = getenv("ODYSSEY_GPU");
    if (env && *env) { if (atoi(env) == (int)i) return 100; }
    else if (g_settings.gpu[0] && !strcmp(g_settings.gpu, p->deviceName)) return 100;
    int base = p->deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3 : p->deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
    return base + (p->apiVersion >= VK_API_VERSION_1_3 ? 3 : 0);
}

// Cached best Vulkan 1.3 physical device properties across pre-device boot probes (Streamline, low-end detection,
// shader preparation identity) so startup creates at most one throwaway VkInstance instead of three.
static bool probe_best_gpu(VkPhysicalDeviceProperties *out) {
    if (g_vk.props.vendorID) { *out = g_vk.props; return true; }
    static bool probed, valid;
    static VkPhysicalDeviceProperties cached;
    static char cached_gpu[sizeof g_settings.gpu];
    static char cached_env[32];
    const char *env = getenv("ODYSSEY_GPU");
    if (!env) env = "";
    if (!probed || strcmp(cached_gpu, g_settings.gpu) != 0 || strcmp(cached_env, env) != 0) {
        probed = true;
        valid = false;
        memset(&cached, 0, sizeof cached);
        snprintf(cached_gpu, sizeof cached_gpu, "%s", g_settings.gpu);
        snprintf(cached_env, sizeof cached_env, "%s", env);
        VkApplicationInfo ai = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = inst_api_version()};
        VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &ai};
        VkInstance inst;
        if (vkCreateInstance(&ci, NULL, &inst) == VK_SUCCESS) {
            vk_ps5_load_instance(inst);
            uint32_t n = 0;
            vkEnumeratePhysicalDevices(inst, &n, NULL);
            VkPhysicalDevice pd[16];
            if (n > 16) n = 16;
            vkEnumeratePhysicalDevices(inst, &n, pd);
            int best = -1;
            for (uint32_t i = 0; i < n; i++) {
                VkPhysicalDeviceProperties p;
                vkGetPhysicalDeviceProperties(pd[i], &p);
                int sc = gpu_score(i, &p);
                if (sc > best) best = sc, cached = p, valid = true;
            }
            vkDestroyInstance(inst, NULL);
        }
    }
    if (valid) *out = cached;
    return valid;
}

// Whether the card gpu_score picks is NVIDIA's (before the instance: reuses probe_best_gpu)
static bool chosen_gpu_is_nvidia(void) {
    VkPhysicalDeviceProperties p;
    if (!probe_best_gpu(&p)) return true;  // (as before: Streamline decides)
    if (p.vendorID && p.vendorID != 0x10de) LOG("[streamline] not used: the card that draws isn't NVIDIA's\n");
    return !p.vendorID || p.vendorID == 0x10de;
}
// The VkPhysicalDeviceType of the card gpu_score will pick, -1 without one: for a first start's settings, before any
// window or device (runtime/settings.c settings_low_end)
int vk_first_start_gpu_type(void) {
    VkPhysicalDeviceProperties p;
    return probe_best_gpu(&p) ? (int)p.deviceType : -1;
}
// (the menu's Graphics card list: the Vulkan 1.3 cards found at start, by name)
static char g_gpu_names[8][VK_MAX_PHYSICAL_DEVICE_NAME_SIZE];
static int g_gpu_count;
int vk_gpu_list(const char *names[8]) {
    for (int i = 0; i < g_gpu_count; i++) names[i] = g_gpu_names[i];
    return g_gpu_count;
}
const char *vk_gpu_in_use(void) { return g_vk.props.deviceName; }

// Discrete GPU first (or the one chosen: gpu_score), needs Vulkan 1.3 and a queue that can present.
static void pick_device(void) {
    uint32_t n = 0;
    PFN_vkEnumeratePhysicalDevices enumerate = vkEnumeratePhysicalDevices;
#ifdef _WIN32
    if (vk_sl_active()) {  // (NVIDIA Streamline learns each GPU's instance from its own vkEnumeratePhysicalDevices)
        PFN_vkEnumeratePhysicalDevices p = (PFN_vkEnumeratePhysicalDevices)vk_sl_instance_proc(g_vk.inst, "vkEnumeratePhysicalDevices");
        if (p) enumerate = p;
    }
#endif
    enumerate(g_vk.inst, &n, NULL);
    if (!n) FATAL("no Vulkan device\n");
    VkPhysicalDevice *pd = calloc(n, sizeof *pd);
    enumerate(g_vk.inst, &n, pd);
    int best = -1, best_score = -1;
    g_gpu_count = 0;
    for (uint32_t i = 0; i < n; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(pd[i], &p);
        LOG("[vk] gpu %u: %s (api %u.%u.%u)\n", i, p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion),
            VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion));
        int score = gpu_score(i, &p);
        if (score < 0) continue;
        bool listed = false;  // (one entry per name: a card can be listed twice, e.g. by two Vulkan drivers)
        for (int k = 0; k < g_gpu_count; k++) listed |= !strcmp(g_gpu_names[k], p.deviceName);
        if (!listed && g_gpu_count < 8) snprintf(g_gpu_names[g_gpu_count++], sizeof g_gpu_names[0], "%s", p.deviceName);
        if (score > best_score) { best_score = score; best = (int)i; }
    }
    if (best < 0) FATAL("no Vulkan 1.2 device\n");
    if (g_settings.gpu[0] && best_score < 100)
        LOG("[vk] the chosen graphics card \"%s\" isn't there: picked automatically\n", g_settings.gpu);
    g_vk.phys = pd[best];
    free(pd);
    vkGetPhysicalDeviceProperties(g_vk.phys, &g_vk.props);
    VkPhysicalDeviceDriverProperties driver = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 description = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &driver};
    vkGetPhysicalDeviceProperties2(g_vk.phys, &description);
    char info[1024];
    snprintf(info, sizeof info, "%s; %s; %s; driver version %#x; vendor %#x device %#x; Vulkan %u.%u.%u",
             g_vk.props.deviceName, driver.driverName, driver.driverInfo, g_vk.props.driverVersion,
             g_vk.props.vendorID, g_vk.props.deviceID, VK_API_VERSION_MAJOR(g_vk.props.apiVersion),
             VK_API_VERSION_MINOR(g_vk.props.apiVersion), VK_API_VERSION_PATCH(g_vk.props.apiVersion));
    diagnostics_gpu(info);
#ifndef _WIN32
    // RADV on Rembrandt (Radeon 660M / 680M, Mesa 26.0.5; #139): the GPU reset at the opening's first 3D frame ("the
    // context is innocent") with pipeline libraries on and textures' ASTC decoded on the GPU; with both off it plays
    // (0.9.0 to 1.0.5). Both off there by default (as ODYSSEY_NO_GPL=1 ODYSSEY_ASTC_CPU=1; set in the environment, so the
    // shader preparation's own processes get them too). ODYSSEY_GPU_QUIRKS=0: not applied (tests).
    {
        const char *q = getenv("ODYSSEY_GPU_QUIRKS");
        if (driver.driverID == VK_DRIVER_ID_MESA_RADV && strstr(g_vk.props.deviceName, "REMBRANDT") && !(q && !atoi(q))) {
            setenv("ODYSSEY_NO_GPL", "1", 0);
            setenv("ODYSSEY_ASTC_CPU", "1", 0);
            LOG("[vk] RADV on Rembrandt: pipeline libraries off, ASTC decoded on the CPU (GPU resets otherwise, #139)\n");
        }
    }
#endif
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, NULL);
    VkQueueFamilyProperties *qp = calloc(nq, sizeof *qp);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk.phys, &nq, qp);
    g_vk.qfam = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++) {
        VkBool32 present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, i, g_vk.surface, &present);
        if ((qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && present) { g_vk.qfam = i; break; }
    }
    // (Linux: a compute-only family for exec.c's compute queue; ODYSSEY_VK_COMPUTE_QUEUE=0: none)
    g_vk.cqfam = UINT32_MAX;
#ifdef __linux__
    {
        const char *e = getenv("ODYSSEY_VK_COMPUTE_QUEUE");
        if (!e || !*e || atoi(e))
            for (uint32_t i = 0; i < nq; i++)
                if ((qp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qp[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && qp[i].timestampValidBits) {
                    g_vk.cqfam = i;
                    break;
                }
    }
#endif
    // (Windows: three more queues for FSR frame generation's presenter, which submits and presents from threads of
    // its own: present (a family that can present), image acquire (any), async compute (compute). Each a queue no
    // one else uses; the game's is family qfam index 0.)
    for (int k = 0; k < 3; k++) g_vk.fgfam[k] = UINT32_MAX;
#ifdef _WIN32
    if (!vk_sl_active()) {  // (not with NVIDIA Streamline: it adds queues of its own; FSR frame generation is off then)
        uint32_t used[32] = {0};
        if (g_vk.qfam < 32) used[g_vk.qfam] = 1;
        if (g_vk.cqfam < 32) used[g_vk.cqfam]++;
        for (int k = 0; k < 3; k++)
            for (int pass = 0; pass < 2 && g_vk.fgfam[k] == UINT32_MAX; pass++)
                for (uint32_t i = 0; i < nq && i < 32; i++) {
                    VkBool32 present = VK_FALSE;
                    vkGetPhysicalDeviceSurfaceSupportKHR(g_vk.phys, i, g_vk.surface, &present);
                    VkQueueFlags fl = qp[i].queueFlags;
                    bool ok = k == 0 ? present && (fl & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT))
                            : k == 2 ? (fl & VK_QUEUE_COMPUTE_BIT) != 0 : true;
                    // (first pass: a family of its own kind - present: the graphics one, acquire: transfer-only,
                    // async: compute-only; then any)
                    bool pref = k == 0 ? (fl & VK_QUEUE_GRAPHICS_BIT) != 0 : k == 1 ? !(fl & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT))
                              : !(fl & VK_QUEUE_GRAPHICS_BIT);
                    if (ok && (pass || pref) && used[i] < qp[i].queueCount) {
                        g_vk.fgfam[k] = i, g_vk.fgidx[k] = used[i]++;
                        break;
                    }
                }
        LOG("[vk] frame generation queues: present %d.%d, acquire %d.%d, async %d.%d\n", (int)g_vk.fgfam[0], (int)g_vk.fgidx[0],
            (int)g_vk.fgfam[1], (int)g_vk.fgidx[1], (int)g_vk.fgfam[2], (int)g_vk.fgidx[2]);
    }
#endif
    free(qp);
    if (g_vk.qfam == UINT32_MAX) FATAL("no graphics+present queue\n");
    LOG("[vk] using %s\n", g_vk.props.deviceName);
}

// Pipeline binaries by default everywhere but NVIDIA. NVIDIA's driver holds far more memory for a library made from a
// binary than for the same library from the pipeline cache (2026-11-17, RTX 4090, driver 610.x, Cap -> Sand -> Metro ->
// Wooded): a new player 6.0 -> 9.1 GB in RAM with binaries, 4.6 -> 6.1 GB without; returning 9.3 -> 11.9 vs 5.1 ->
// 5.7 GB; the preparation as fast (51 s) and the stutter no worse (frames over 50 ms 9 vs 8, worst 408 vs 252 ms).
// Without binaries the preparation fills the pipeline cache (cache/vk_pipelines.bin), as on GPUs that have none.
// ODYSSEY_PBIN=1: on, ODYSSEY_NO_PBIN=1: off, on any GPU. (In prep_identity: a change prepares the shaders again.)
static bool pbin_wanted(uint32_t vendor) {
    if (getenv("ODYSSEY_NO_PBIN")) return false;
    const char *e = getenv("ODYSSEY_PBIN");
    if (e && *e) return atoi(e) != 0;
    return vendor != 0x10de;
}

static void *remove_old_pbin(void *a) {
    (void)a;
    extern bool plat_remove_tree(const char *dir);
    plat_remove_tree("cache/old-pbin");
    return NULL;
}

static bool g_fault_ext;
// After VK_ERROR_DEVICE_LOST: what the driver says faulted (VK_EXT_device_fault), into the log.
void vk_device_fault_report(void) {
    static int once;
    if (once++) return;
    vk_checkpoints_report();
    if (!g_fault_ext) return;
    PFN_vkGetDeviceFaultInfoEXT get = (PFN_vkGetDeviceFaultInfoEXT)vkGetDeviceProcAddr(g_vk.dev, "vkGetDeviceFaultInfoEXT");
    if (!get) return;
    VkDeviceFaultCountsEXT c = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT};
    if (get(g_vk.dev, &c, NULL) != VK_SUCCESS) { LOG("[vk] device fault: no info\n"); return; }
    VkDeviceFaultAddressInfoEXT addr[16];
    VkDeviceFaultVendorInfoEXT vend[16];
    if (c.addressInfoCount > 16) c.addressInfoCount = 16;
    if (c.vendorInfoCount > 16) c.vendorInfoCount = 16;
    c.vendorBinarySize = 0;
    VkDeviceFaultInfoEXT info = {.sType = VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT, .pAddressInfos = addr, .pVendorInfos = vend};
    if (get(g_vk.dev, &c, &info) < 0) return;  // (VK_INCOMPLETE - no vendor binary asked for - still fills the rest)
    LOG("[vk] device fault: %s\n", info.description);
    static const char *const kind[] = {"none", "read invalid", "write invalid", "execute invalid", "ip unknown", "ip invalid", "ip valid"};
    for (uint32_t i = 0; i < c.addressInfoCount; i++)
        LOG("[vk]   address %s %#llx (precision %#llx)\n", addr[i].addressType < 7 ? kind[addr[i].addressType] : "?",
            (unsigned long long)addr[i].reportedAddress, (unsigned long long)addr[i].addressPrecision);
    for (uint32_t i = 0; i < c.vendorInfoCount; i++)
        LOG("[vk]   vendor: %s (code %#llx data %#llx)\n", vend[i].description, (unsigned long long)vend[i].vendorFaultCode,
            (unsigned long long)vend[i].vendorFaultData);
}

static bool dyn_state_wanted(uint32_t vendor, uint32_t api_version, uint32_t driver) {
    const char *e = getenv("ODYSSEY_DYN_STATE");
    if (e && *e) return atoi(e) != 0;
    // NVIDIA's own driver on Vulkan 1.2 (the 470 line, Kepler cards; #326 GTX 765M on Linux): it crashed in
    // vkCreateGraphicsPipelines at the first draw (libnvidia-glcore reading 0x10) with dynamic vertex input on; NVK on
    // the same card ran with it. Its driverVersion is major << 22 (470 -> 0x75c...); NVK's (vendor 0x10de too) is
    // Mesa's (25 << 22 ...), so it keeps them.
    if (vendor == 0x10de && api_version < VK_API_VERSION_1_3 && (driver >> 22) >= 100) return false;
#ifdef _WIN32
    // Intel's legacy Windows drivers (Vulkan 1.3.215, HD / UHD 620, #183) advertise
    // VK_EXT_vertex_input_dynamic_state but drop multi-attribute 3D geometry while drawing 2D HUD.
    // Keep dynamic vertex input / EDS3 off on pre-1.3.250 Intel Windows drivers unless forced.
    // (The current one too, Vulkan 1.4.323 on an Iris Xe, #271: no Mario in the title screen and pause menu, a black
    // pause background, no map background - the menus' 3D models among 2D layouts, the same loss - since 1.3.0, which
    // brought these states; 1.2.5, without them, drew the menus. Off on every Intel Windows driver, as 1.2.5 ran.
    // ODYSSEY_DYN_STATE=1 turns them back on; ODYSSEY_DYN_VI=0 / ODYSSEY_DYN_EDS3=0 tell which of the two it is.)
    if (vendor == 0x8086) return false;
    // AMD's older Windows driver line for RX 400/500 and Vega (Vulkan 1.3.260 in 26.11.2, #260 / #257 RX 570): 1.3.0
    // drew the world broken there and 1.3.2 lost the device right after Play; 1.2.5, which had none of these states,
    // ran. The current line (RDNA, Vulkan 1.4) runs them (Radeon 780M, validation layer clean).
    if (vendor == 0x1002 && api_version < VK_MAKE_API_VERSION(0, 1, 4, 0)) return false;
#else
    (void)vendor;
    (void)api_version;
#endif
    return true;
}

static bool legacy_renderpass_wanted(uint32_t vendor, uint32_t api_version, uint32_t driver) {
    const char *e = getenv("ODYSSEY_VK_RENDERPASS");
    if (e && *e) return atoi(e) != 0;
    const char *e12 = getenv("ODYSSEY_VK_12");
    if (api_version < VK_API_VERSION_1_3 || (e12 && atoi(e12))) return true;
#ifdef _WIN32
    // Intel's older Windows drivers for 6th-10th gen graphics (31.0.101.2115-2135, Vulkan 1.3.215; #128 #163 #199 #220
    // #234) crash in igvk64.dll (+0x5cfab2 reading 0x298) inside vkCmdBeginRendering in game 1.0.0's opening, in a pass
    // begun after the first depth clamp and before its SNORM target (1.3.2's report). Every Intel player who gets into
    // the game is on 31.0.101.2145 (and game 1.4.1), so which of the two matters isn't known: classic VkRenderPass +
    // VkFramebuffer only below 2145, so the drivers that work keep the tested path. Intel's Windows driverVersion is
    // (101 << 14) | build: 2145 = 0x194861.
    if (vendor == 0x8086 && api_version < VK_MAKE_API_VERSION(0, 1, 3, 250) && driver < ((101u << 14) | 2145u)) return true;
#else
    (void)vendor;
    (void)api_version;
    (void)driver;
#endif
    return false;
}

static void create_device(void) {
    uint32_t ne = 0;
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, NULL);
    VkExtensionProperties *ep = calloc(ne, sizeof *ep);
    vkEnumerateDeviceExtensionProperties(g_vk.phys, NULL, &ne, ep);
    const char *ext[40];
    uint32_t n_ext = 0;
    ext[n_ext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    g_vk.custom_border = has_ext(ep, ne, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
    if (g_vk.custom_border) ext[n_ext++] = VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME;
    g_vk.divisor = has_ext(ep, ne, VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME);
    if (g_vk.divisor) ext[n_ext++] = VK_EXT_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
    g_vk.host_import = has_ext(ep, ne, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);  // guest heap as a GPU buffer (exec.c)
    if (g_vk.host_import) ext[n_ext++] = VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME;
    VkPhysicalDeviceMapMemoryPlacedFeaturesEXT placed = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_FEATURES_EXT};
#ifdef __linux__
    const char *placed_env = getenv("ODYSSEY_VK_PLACED_HEAP");
    // (Extended memory: not the placed heap - one GPU allocation of the heap's whole 8 GB, zeroed, as a single buffer
    // bound whole; the heap is imported in windows instead: exec.c gwin_decide)
    if ((!placed_env || atoi(placed_env)) && !rt_extended_memory() && has_ext(ep, ne, VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME) &&
        has_ext(ep, ne, VK_KHR_MAP_MEMORY_2_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &placed};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &f);
        VkPhysicalDeviceMapMemoryPlacedPropertiesEXT p = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAP_MEMORY_PLACED_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &p};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &props);
        g_vk.placed_heap = placed.memoryMapPlaced && placed.memoryUnmapReserve && p.minPlacedMemoryMapAlignment &&
            !(HEAP_BASE % p.minPlacedMemoryMapAlignment) && !(HEAP_MAX % p.minPlacedMemoryMapAlignment);
        g_vk.placed_align = p.minPlacedMemoryMapAlignment;
        if (g_vk.placed_heap) {
            ext[n_ext++] = VK_EXT_MAP_MEMORY_PLACED_EXTENSION_NAME;
            ext[n_ext++] = VK_KHR_MAP_MEMORY_2_EXTENSION_NAME;
            placed.memoryMapRangePlaced = VK_FALSE;
        }
    }
#endif
    bool fault = has_ext(ep, ne, VK_EXT_DEVICE_FAULT_EXTENSION_NAME);  // device-lost diagnostics (vk_device_fault_report)
    if (fault) ext[n_ext++] = VK_EXT_DEVICE_FAULT_EXTENSION_NAME;
    g_fault_ext = fault;
    // ODYSSEY_VK_CHECKPOINTS=1 (NVIDIA): a marker before every draw / dispatch; on device loss the last ones the GPU
    // reached name the culprit (exec.c vk_checkpoint, vk_checkpoints_report)
    g_vk.checkpoints = getenv("ODYSSEY_VK_CHECKPOINTS") && has_ext(ep, ne, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
    if (g_vk.checkpoints) ext[n_ext++] = VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME;
    else if (getenv("ODYSSEY_VK_CHECKPOINTS")) LOG("[vk] no VK_NV_device_diagnostic_checkpoints\n");
    bool force_vk12 = getenv("ODYSSEY_VK_12") && atoi(getenv("ODYSSEY_VK_12"));
    g_vk.vk13 = !force_vk12 && g_vk.props.apiVersion >= VK_API_VERSION_1_3;
    g_vk.has_sync2 = g_vk.vk13;
    g_vk.has_dyn_rendering = g_vk.vk13;
    VkPhysicalDeviceSynchronization2FeaturesKHR sync2_ext = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR};
    VkPhysicalDeviceDynamicRenderingFeaturesKHR dynr_ext = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES_KHR};
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds1_ext = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2_ext = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
    bool has_eds1 = false, has_eds2 = false;
    if (!g_vk.vk13) {
        if (has_ext(ep, ne, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME)) {
            VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &eds1_ext};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2);
            if (eds1_ext.extendedDynamicState) {
                has_eds1 = true;
                ext[n_ext++] = VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME;
            }
        }
        if (has_ext(ep, ne, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME)) {
            VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &eds2_ext};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2);
            if (eds2_ext.extendedDynamicState2) {
                has_eds2 = true;
                ext[n_ext++] = VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME;
            }
        }
    }
    // (these states are only ever set while drawing: without the functions every draw would come out wrong)
    if (!g_vk.vk13 && !(has_eds1 && has_eds2))
        FATAL("%s: its driver has neither Vulkan 1.3 nor the extended dynamic state extensions; a newer graphics driver may add them\n",
              g_vk.props.deviceName);
    if (!g_vk.vk13 && !force_vk12) {
        if (has_ext(ep, ne, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME)) {
            VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &sync2_ext};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2);
            if (sync2_ext.synchronization2) {
                g_vk.has_sync2 = true;
                ext[n_ext++] = VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME;
            }
        }
        if (has_ext(ep, ne, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) {
            VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &dynr_ext};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2);
            if (dynr_ext.dynamicRendering) {
                g_vk.has_dyn_rendering = true;
                ext[n_ext++] = VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME;
            }
        }
    }
    if (!g_vk.vk13)
        LOG("[vk] Vulkan 1.2 compatibility mode (sync2=%d, dynamic_rendering=%d)\n",
            (int)g_vk.has_sync2, (int)g_vk.has_dyn_rendering);
    g_vk.legacy_renderpass = legacy_renderpass_wanted(g_vk.props.vendorID, g_vk.props.apiVersion, g_vk.props.driverVersion);
    if (g_vk.legacy_renderpass) {
        const char *e = getenv("ODYSSEY_VK_RENDERPASS");
        LOG("[vk] render passes: classic VkRenderPass (%s)\n",
            e && *e ? "ODYSSEY_VK_RENDERPASS" : !g_vk.vk13 ? "Vulkan 1.2" : "Intel Windows driver older than 31.0.101.2145");
    }
    // Pipeline libraries: the driver compiles a program's shaders once, a new combination of vertex layout, targets and
    // blending only links them (well under a millisecond instead of the 20-200 ms of a whole pipeline: the hitches when
    // something new shows up). Only with fast linking. ODYSSEY_NO_GPL=1: whole pipelines as before.
    VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gplp = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gplf = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    if (!g_vk.legacy_renderpass && has_ext(ep, ne, VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME) &&
        has_ext(ep, ne, VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) && !getenv("ODYSSEY_NO_GPL")) {
        VkPhysicalDeviceProperties2 p2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &gplp};
        vkGetPhysicalDeviceProperties2(g_vk.phys, &p2);
        VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &gplf};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2);
        g_vk.gpl = gplf.graphicsPipelineLibrary && gplp.graphicsPipelineLibraryFastLinking;
    }
    if (g_vk.gpl) {
        ext[n_ext++] = VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME;
        ext[n_ext++] = VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME;
    }
    LOG("[vk] pipeline libraries: %s\n", g_vk.gpl ? "on" : g_vk.legacy_renderpass ? "off (classic VkRenderPass)" :
        getenv("ODYSSEY_NO_GPL") ? "off (ODYSSEY_NO_GPL)" : "not supported");
    // maintenance5: a point drawn by a vertex shader that writes no point size is one pixel (undefined without it; Odyssey
    // draws a few point lists that way - the validation layer flagged them)
    VkPhysicalDeviceMaintenance5FeaturesKHR m5 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR};
    if (has_ext(ep, ne, VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &m5};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2);
        m5.pNext = NULL;
        if (m5.maintenance5) ext[n_ext++] = VK_KHR_MAINTENANCE_5_EXTENSION_NAME;
    }
    // Pipeline binaries: a compiled shader library saved as data of our own, and created from that data in a later run
    // or in another process - no compile (exec.c lib_binary_*). ODYSSEY_NO_PBIN=1: off.
    VkPhysicalDevicePipelineBinaryFeaturesKHR pbf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_BINARY_FEATURES_KHR};
    if (g_vk.gpl && m5.maintenance5 && has_ext(ep, ne, VK_KHR_PIPELINE_BINARY_EXTENSION_NAME) && pbin_wanted(g_vk.props.vendorID)) {
        VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &pbf};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2);
        pbf.pNext = NULL;
        if (pbf.pipelineBinaries) ext[n_ext++] = VK_KHR_PIPELINE_BINARY_EXTENSION_NAME;
    }
    g_vk.pbin = pbf.pipelineBinaries;
    LOG("[vk] pipeline binaries: %s\n", g_vk.pbin ? "on" : pbin_wanted(g_vk.props.vendorID) ? "off (not supported)" : "off (pipeline cache instead)");
    {   // (the game, binaries off: a folder of them from before is of no use any more - removed in the background. Not
        // with the classic render passes of a Vulkan 1.2 card or an old driver: the PC's other card may have prepared
        // them, and its next start then compiled everything again while playing - 1-2.5 s freezes on a Deck, 2026-12-13)
        struct stat pst;
        if (!g_vk.pbin && !g_vk.legacy_renderpass && !g_vk.headless && stat("cache/pbin", &pst) == 0 && rename("cache/pbin", "cache/old-pbin") == 0) {
            pthread_t t;
            if (pthread_create(&t, NULL, remove_old_pbin, NULL) == 0) pthread_detach(t);
        }
    }
#ifdef _WIN32
    vk_dlss_probe_device(ep, ne, ext, &n_ext, SDL_arraysize(ext));
    vk_xess_device_extensions(ep, ne, ext, &n_ext, SDL_arraysize(ext));
    if (vk_sl_active()) {  // (NVIDIA Streamline looks some core 1.3 functions up by their extension names)
        static const char *const promoted[] = {"VK_KHR_synchronization2", "VK_KHR_copy_commands2", "VK_KHR_dynamic_rendering",
                                               "VK_KHR_create_renderpass2", "VK_KHR_maintenance3", "VK_KHR_get_memory_requirements2"};
        for (size_t k = 0; k < SDL_arraysize(promoted) && n_ext < SDL_arraysize(ext); k++) {
            bool has = false, there = false;
            for (uint32_t i = 0; i < n_ext; i++) has |= !strcmp(ext[i], promoted[k]);
            for (uint32_t i = 0; i < ne; i++) there |= !strcmp(ep[i].extensionName, promoted[k]);
            if (!has && there) ext[n_ext++] = promoted[k];
        }
    }
#endif
    // present timing (runtime/nvn/vulkan/pacing.c): when each image reached the screen
    VkPhysicalDevicePresentWaitFeaturesKHR pwf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR};
    VkPhysicalDevicePresentIdFeaturesKHR pidf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, .pNext = &pwf};
    if (vk_pacing_want() && has_ext(ep, ne, VK_KHR_PRESENT_ID_EXTENSION_NAME) && has_ext(ep, ne, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &pidf};
        vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2);
        g_pw_enabled = pidf.presentId && pwf.presentWait;
        if (g_pw_enabled) {
            ext[n_ext++] = VK_KHR_PRESENT_ID_EXTENSION_NAME;
            ext[n_ext++] = VK_KHR_PRESENT_WAIT_EXTENSION_NAME;
        }
    }
    // Dynamic pipeline state extensions (ODYSSEY_DYN_STATE=0 disables): move vertex input, blend/write-mask/a2c,
    // polygon mode, and depth clamp out of pipeline keys so cold boot & traversal link 5-10x fewer pipelines and
    // shadow-map depth-clamp draws never recompile pre-rasterization shader libraries (#160).
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vids_have = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vids_en = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
    bool has_eds3 = false, has_vids = false, want_dyn_dc = false;
    if (dyn_state_wanted(g_vk.props.vendorID, g_vk.props.apiVersion, g_vk.props.driverVersion)) {
        // (ODYSSEY_DYN_EDS3=0 / ODYSSEY_DYN_VI=0: one of the two off, to tell which a driver gets wrong)
        if (has_ext(ep, ne, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME) && !(getenv("ODYSSEY_DYN_EDS3") && !atoi(getenv("ODYSSEY_DYN_EDS3")))) {
            VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &eds3_have};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2);
            g_vk.dyn_poly_mode = eds3_have.extendedDynamicState3PolygonMode != 0;
            want_dyn_dc = eds3_have.extendedDynamicState3DepthClampEnable != 0;
            g_vk.dyn_blend = eds3_have.extendedDynamicState3ColorBlendEnable &&
                             eds3_have.extendedDynamicState3ColorBlendEquation &&
                             eds3_have.extendedDynamicState3ColorWriteMask &&
                             eds3_have.extendedDynamicState3AlphaToCoverageEnable;
            if (g_vk.dyn_poly_mode || want_dyn_dc || g_vk.dyn_blend) {
                has_eds3 = true;
                ext[n_ext++] = VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME;
            }
        }
        if (has_ext(ep, ne, VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME) && !(getenv("ODYSSEY_DYN_VI") && !atoi(getenv("ODYSSEY_DYN_VI")))) {
            VkPhysicalDeviceFeatures2 f2 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &vids_have};
            vkGetPhysicalDeviceFeatures2(g_vk.phys, &f2);
            if (vids_have.vertexInputDynamicState) {
                has_vids = true;
                g_vk.dyn_vertex_input = true;
                vids_en.vertexInputDynamicState = VK_TRUE;
                ext[n_ext++] = VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME;
            }
        }
    }
    bool has_hdr_meta = false;
    if (g_vk.colorspace_ext && has_ext(ep, ne, VK_EXT_HDR_METADATA_EXTENSION_NAME)) {
        ext[n_ext++] = VK_EXT_HDR_METADATA_EXTENSION_NAME;
        has_hdr_meta = true;
    }
#ifdef _WIN32
    // Borderless vs. exclusive full screen. Without this extension the Windows drivers (NVIDIA, AMD) decide on their own,
    // and a swapchain whose window covers the whole monitor - Borderless - is switched to exclusive full screen: a
    // display mode change, black flashes and a minimise on Alt+Tab, no overlays on top, the same as Exclusive fullscreen.
    // With it each swapchain says which it is (create_swapchain).
    g_vk.fse_ext = g_vk.surf_caps2 && has_ext(ep, ne, VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME) &&
                   !getenv("ODYSSEY_NO_FSE_EXT");
    if (g_vk.fse_ext) ext[n_ext++] = VK_EXT_FULL_SCREEN_EXCLUSIVE_EXTENSION_NAME;
#endif
    free(ep);

    // features the backend relies on (Vulkan 1.3 core when available, or Vulkan 1.2 + optional KHR extensions)
    VkPhysicalDeviceVulkan13Features have13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceVulkan12Features have12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = g_vk.vk13 ? &have13 : NULL};
    VkPhysicalDeviceVulkan11Features have11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &have12};
    VkPhysicalDeviceFeatures2 have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &have11};
    vkGetPhysicalDeviceFeatures2(g_vk.phys, &have);
    VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT div = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT,
        .vertexAttributeInstanceRateDivisor = VK_TRUE, .vertexAttributeInstanceRateZeroDivisor = VK_FALSE};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cbc = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT, .customBorderColors = VK_TRUE,
        .customBorderColorWithoutFormat = VK_TRUE, .pNext = g_vk.divisor ? &div : NULL};
    void *tail_next = g_vk.custom_border ? (void *)&cbc : g_vk.divisor ? (void *)&div : NULL;
    VkPhysicalDeviceVulkan13Features f13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                            .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE,
                                            .shaderDemoteToHelperInvocation = have13.shaderDemoteToHelperInvocation,
                                            .shaderTerminateInvocation = have13.shaderTerminateInvocation,
                                            .maintenance4 = have13.maintenance4,
                                            .shaderIntegerDotProduct = have13.shaderIntegerDotProduct,
                                            .subgroupSizeControl = have13.subgroupSizeControl,
                                            .computeFullSubgroups = have13.computeFullSubgroups,
                                            // texel fetches outside the image return 0 on the Switch; in Vulkan they are
                                            // undefined without this (Odyssey's dynamic resolution: device lost)
                                            .robustImageAccess = have13.robustImageAccess,
                                            .pipelineCreationCacheControl = have13.pipelineCreationCacheControl,
                                            .pNext = tail_next};
    if (!g_vk.vk13) {
        if (has_eds1) { eds1_ext.pNext = tail_next; tail_next = &eds1_ext; }
        if (has_eds2) { eds2_ext.pNext = tail_next; tail_next = &eds2_ext; }
        if (g_vk.has_sync2) { sync2_ext.pNext = tail_next; tail_next = &sync2_ext; }
        if (g_vk.has_dyn_rendering) { dynr_ext.pNext = tail_next; tail_next = &dynr_ext; }
    }
    VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
                                            .shaderFloat16 = have12.shaderFloat16,
                                            .shaderSubgroupExtendedTypes = have12.shaderSubgroupExtendedTypes,
                                            .timelineSemaphore = VK_TRUE,
                                            .shaderInt8 = have12.shaderInt8,
                                            .samplerMirrorClampToEdge = have12.samplerMirrorClampToEdge,
                                            // (Turnip on Adreno 750 has no uniformAndStorageBuffer8BitAccess, and no shader here uses it)
                                            .uniformAndStorageBuffer8BitAccess = have12.uniformAndStorageBuffer8BitAccess,
                                            .storageBuffer8BitAccess = have12.storageBuffer8BitAccess,
                                            .scalarBlockLayout = have12.scalarBlockLayout,
                                            .pNext = g_vk.vk13 ? (void *)&f13 : tail_next};
    VkPhysicalDeviceVulkan11Features f11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES,
                                            .uniformAndStorageBuffer16BitAccess = have11.uniformAndStorageBuffer16BitAccess,
                                            .storageBuffer16BitAccess = have11.storageBuffer16BitAccess, .pNext = &f12};
    VkPhysicalDeviceFaultFeaturesEXT ff = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT, .deviceFault = VK_TRUE,
                                           .pNext = &f11};
    VkPhysicalDeviceFeatures2 f = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = fault ? (void *)&ff : (void *)&f11};
    if (g_vk.gpl) { gplf.pNext = f.pNext; f.pNext = &gplf; }  // (graphicsPipelineLibrary: true from the query)
    if (m5.maintenance5) { m5.pNext = f.pNext; f.pNext = &m5; }
    if (g_vk.pbin) { pbf.pNext = f.pNext; f.pNext = &pbf; }
    g_vk.cache_control = g_vk.vk13 && have13.pipelineCreationCacheControl;
    VkPhysicalDeviceFeatures *b = &f.features, *h = &have.features;
    b->independentBlend = h->independentBlend;
    b->dualSrcBlend = h->dualSrcBlend;
    b->fillModeNonSolid = h->fillModeNonSolid;
    g_vk.feat_fill_non_solid = h->fillModeNonSolid != 0;
    b->samplerAnisotropy = h->samplerAnisotropy;
    g_vk.feat_aniso = h->samplerAnisotropy;
    b->textureCompressionBC = h->textureCompressionBC;
    g_vk.feat_bc = h->textureCompressionBC != 0;
    // (ASTC: Intel's integrated GPUs, Adreno and Apple's decode it themselves, and textures.c made ASTC images there
    // without the feature on - outside Vulkan's rules, on the driver #163 / #199 / #234 crash in. Off: decoded on the
    // CPU, as on desktop GPUs)
    b->textureCompressionASTC_LDR = h->textureCompressionASTC_LDR;
    g_vk.feat_astc = h->textureCompressionASTC_LDR;
    b->shaderInt64 = h->shaderInt64;
    b->shaderInt16 = h->shaderInt16;
    b->depthBiasClamp = h->depthBiasClamp;
    b->depthClamp = h->depthClamp;
    g_vk.features_depth_clamp = h->depthClamp;
#ifdef _WIN32
    // Intel's Windows drivers offer depth clamp but crash in igvk64.dll (+0x5cfab2, exception at 0x298) the first
    // time a pipeline uses it - the game's sun shadow map, at the first gameplay frame: the legacy driver (UHD 620,
    // Vulkan 1.3.215: #122) and the current one too (0.9.0 had it off on the legacy one only: #148, same address).
    // Left off on every Intel Windows driver: the shadow map clips casters past its range instead, as before 0.3.1.
    // ODYSSEY_DEPTH_CLAMP=1 / =0 still forces it on / off (exec.c).
    // (#163, #199: with it left off in our pipelines only, 1.0.0 and 1.0.2 still crashed at the same address - in
    // vkCmdBeginRendering of the game's first shadow-map pass, right after its nvnCommandBufferSetDepthClamp - on the
    // legacy driver; the device's feature was still enabled. Now not enabled either.)
    if (g_vk.props.vendorID == 0x8086 && !getenv("ODYSSEY_DEPTH_CLAMP")) {
        g_vk.features_depth_clamp = false;
        b->depthClamp = VK_FALSE;
        LOG("[vk] depth clamp: off on this Intel driver (Vulkan %u.%u.%u; Intel's Windows drivers crash with it)\n",
            VK_API_VERSION_MAJOR(g_vk.props.apiVersion), VK_API_VERSION_MINOR(g_vk.props.apiVersion), VK_API_VERSION_PATCH(g_vk.props.apiVersion));
    }
#endif
    {   // (what the driver says of the game's G-buffer formats - the pass Intel's driver crashes beginning, #163 / #234:
        // optimal-tiling features, hex)
        static const VkFormat gf[] = {VK_FORMAT_R16G16_SNORM, VK_FORMAT_R32G32_SFLOAT, VK_FORMAT_B10G11R11_UFLOAT_PACK32,
                                      VK_FORMAT_R16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT};
        char s[200];
        size_t o = 0;
        for (size_t i = 0; i < sizeof gf / sizeof *gf && o < sizeof s - 24; i++) {
            VkFormatProperties p;
            vkGetPhysicalDeviceFormatProperties(g_vk.phys, gf[i], &p);
            o += (size_t)snprintf(s + o, sizeof s - o, " %d:%#x", (int)gf[i], p.optimalTilingFeatures);
        }
        LOG("[vk] G-buffer formats:%s\n", s);
    }
    b->largePoints = h->largePoints;
    b->wideLines = h->wideLines;
    b->imageCubeArray = h->imageCubeArray;
    b->sampleRateShading = h->sampleRateShading;
    b->fragmentStoresAndAtomics = h->fragmentStoresAndAtomics;
    b->vertexPipelineStoresAndAtomics = h->vertexPipelineStoresAndAtomics;
    b->robustBufferAccess = h->robustBufferAccess;  // guest shaders index cbufs freely: keep OOB reads harmless
    b->shaderClipDistance = h->shaderClipDistance;
    b->shaderStorageImageWriteWithoutFormat = h->shaderStorageImageWriteWithoutFormat;
    b->shaderStorageImageReadWithoutFormat = h->shaderStorageImageReadWithoutFormat;
    b->shaderStorageImageExtendedFormats = h->shaderStorageImageExtendedFormats;
#ifdef _WIN32
    vk_xess_enable_features(&f, &f11, &f12, &f13);
#endif
    g_vk.storage_write_without_format = b->shaderStorageImageWriteWithoutFormat;
    if (g_vk.placed_heap) { placed.pNext = f.pNext; f.pNext = &placed; }
    if (g_pw_enabled) { pidf.presentId = VK_TRUE, pwf.presentWait = VK_TRUE, pwf.pNext = f.pNext; f.pNext = &pidf; }
    if (g_vk.dyn_blend && !h->independentBlend) g_vk.dyn_blend = false;
    g_vk.dyn_depth_clamp = want_dyn_dc && g_vk.features_depth_clamp;
    if (has_eds3) {
        eds3_en.extendedDynamicState3PolygonMode = g_vk.dyn_poly_mode ? VK_TRUE : VK_FALSE;
        eds3_en.extendedDynamicState3DepthClampEnable = g_vk.dyn_depth_clamp ? VK_TRUE : VK_FALSE;
        eds3_en.extendedDynamicState3ColorBlendEnable = g_vk.dyn_blend ? VK_TRUE : VK_FALSE;
        eds3_en.extendedDynamicState3ColorBlendEquation = g_vk.dyn_blend ? VK_TRUE : VK_FALSE;
        eds3_en.extendedDynamicState3ColorWriteMask = g_vk.dyn_blend ? VK_TRUE : VK_FALSE;
        eds3_en.extendedDynamicState3AlphaToCoverageEnable = g_vk.dyn_blend ? VK_TRUE : VK_FALSE;
        eds3_en.pNext = f.pNext;
        f.pNext = &eds3_en;
    }
    if (has_vids) {
        vids_en.pNext = f.pNext;
        f.pNext = &vids_en;
    }
    if (!h->shaderInt64) LOG("[vk] warning: no shaderInt64 (64-bit address math in shaders)\n");
    static const float prios[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    VkDeviceQueueCreateInfo qis[5];
    uint32_t nqi = 0;
    {   // (each family once, with as many queues as asked of it: the game's, the compute queue, frame generation's)
        uint32_t fam[5] = {g_vk.qfam, g_vk.cqfam, g_vk.fgfam[0], g_vk.fgfam[1], g_vk.fgfam[2]};
        uint32_t idx[5] = {0, 0, g_vk.fgidx[0], g_vk.fgidx[1], g_vk.fgidx[2]};
        for (int k = 0; k < 5; k++) {
            if (fam[k] == UINT32_MAX) continue;
            uint32_t j = 0;
            while (j < nqi && qis[j].queueFamilyIndex != fam[k]) j++;
            if (j == nqi) qis[nqi++] = (VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                                                 .queueFamilyIndex = fam[k], .queueCount = 0, .pQueuePriorities = prios};
            if (qis[j].queueCount < idx[k] + 1) qis[j].queueCount = idx[k] + 1;
        }
    }
    VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &f,
                             .queueCreateInfoCount = nqi,
                             .pQueueCreateInfos = qis, .enabledExtensionCount = n_ext, .ppEnabledExtensionNames = ext};
    PFN_vkCreateDevice create_dev = vkCreateDevice;
#ifdef _WIN32
    if (vk_sl_active()) {
        PFN_vkCreateDevice p = (PFN_vkCreateDevice)vk_sl_instance_proc(g_vk.inst, "vkCreateDevice");
        if (p) create_dev = p;
    }
#endif
    VK_CHECK(create_dev(g_vk.phys, &di, NULL, &g_vk.dev));
    vk_ps5_load_device(g_vk.dev);
    if (!g_vk.vk13 && g_vk.has_sync2) {
        g_vk.fn_barrier2 = (PFN_vkCmdPipelineBarrier2)vkGetDeviceProcAddr(g_vk.dev, "vkCmdPipelineBarrier2KHR");
        g_vk.fn_submit2 = (PFN_vkQueueSubmit2)vkGetDeviceProcAddr(g_vk.dev, "vkQueueSubmit2KHR");
        g_vk.fn_timestamp2 = (PFN_vkCmdWriteTimestamp2)vkGetDeviceProcAddr(g_vk.dev, "vkCmdWriteTimestamp2KHR");
        if (!g_vk.fn_barrier2 || !g_vk.fn_submit2 || !g_vk.fn_timestamp2) g_vk.has_sync2 = false;
    }
    if (!g_vk.vk13 && g_vk.has_dyn_rendering) {
        g_vk.fn_begin_rendering = (PFN_vkCmdBeginRendering)vkGetDeviceProcAddr(g_vk.dev, "vkCmdBeginRenderingKHR");
        g_vk.fn_end_rendering = (PFN_vkCmdEndRendering)vkGetDeviceProcAddr(g_vk.dev, "vkCmdEndRenderingKHR");
        if (!g_vk.fn_begin_rendering || !g_vk.fn_end_rendering) g_vk.has_dyn_rendering = false;
    }
    if (!g_vk.vk13) {
        if (has_eds1) {
            g_vk.fn_set_cull_mode = (PFN_vkCmdSetCullModeEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetCullModeEXT");
            g_vk.fn_set_front_face = (PFN_vkCmdSetFrontFaceEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetFrontFaceEXT");
            g_vk.fn_set_prim_topo = (PFN_vkCmdSetPrimitiveTopologyEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetPrimitiveTopologyEXT");
            g_vk.fn_set_depth_test = (PFN_vkCmdSetDepthTestEnableEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetDepthTestEnableEXT");
            g_vk.fn_set_depth_write = (PFN_vkCmdSetDepthWriteEnableEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetDepthWriteEnableEXT");
            g_vk.fn_set_depth_cmp = (PFN_vkCmdSetDepthCompareOpEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetDepthCompareOpEXT");
            g_vk.fn_set_stencil_test = (PFN_vkCmdSetStencilTestEnableEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetStencilTestEnableEXT");
            g_vk.fn_set_stencil_op = (PFN_vkCmdSetStencilOpEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetStencilOpEXT");
        }
        if (has_eds2) {
            g_vk.fn_set_depth_bias_en = (PFN_vkCmdSetDepthBiasEnableEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetDepthBiasEnableEXT");
            g_vk.fn_set_prim_restart = (PFN_vkCmdSetPrimitiveRestartEnableEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetPrimitiveRestartEnableEXT");
        }
    }
    if (g_vk.dyn_poly_mode) {
        g_vk.fn_set_polygon_mode = (PFN_vkCmdSetPolygonModeEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetPolygonModeEXT");
        if (!g_vk.fn_set_polygon_mode) g_vk.dyn_poly_mode = false;
    }
    if (g_vk.dyn_depth_clamp) {
        g_vk.fn_set_depth_clamp_enable = (PFN_vkCmdSetDepthClampEnableEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetDepthClampEnableEXT");
        if (!g_vk.fn_set_depth_clamp_enable) g_vk.dyn_depth_clamp = false;
    }
    if (g_vk.dyn_blend) {
        g_vk.fn_set_color_blend_enable = (PFN_vkCmdSetColorBlendEnableEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetColorBlendEnableEXT");
        g_vk.fn_set_color_blend_equation = (PFN_vkCmdSetColorBlendEquationEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetColorBlendEquationEXT");
        g_vk.fn_set_color_write_mask = (PFN_vkCmdSetColorWriteMaskEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetColorWriteMaskEXT");
        g_vk.fn_set_a2c_enable = (PFN_vkCmdSetAlphaToCoverageEnableEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetAlphaToCoverageEnableEXT");
        if (!g_vk.fn_set_color_blend_enable || !g_vk.fn_set_color_blend_equation ||
            !g_vk.fn_set_color_write_mask || !g_vk.fn_set_a2c_enable)
            g_vk.dyn_blend = false;
    }
    if (g_vk.dyn_vertex_input) {
        g_vk.fn_set_vertex_input = (PFN_vkCmdSetVertexInputEXT)vkGetDeviceProcAddr(g_vk.dev, "vkCmdSetVertexInputEXT");
        if (!g_vk.fn_set_vertex_input) g_vk.dyn_vertex_input = false;
    }
    if (has_hdr_meta)
        g_fn_set_hdr_metadata = (PFN_vkSetHdrMetadataEXT)vkGetDeviceProcAddr(g_vk.dev, "vkSetHdrMetadataEXT");
    LOG("[vk] dynamic state: vertex_input=%d blend=%d poly_mode=%d depth_clamp=%d\n",
        (int)g_vk.dyn_vertex_input, (int)g_vk.dyn_blend, (int)g_vk.dyn_poly_mode, (int)g_vk.dyn_depth_clamp);
#ifdef _WIN32
    vk_sl_device_ready(g_vk.inst, g_vk.phys, g_vk.dev, g_vk.qfam);
#endif
    vk_pacing_init();
#ifdef _WIN32
    vk_xess_device_created();
#endif
    vkGetDeviceQueue(g_vk.dev, g_vk.qfam, 0, &g_vk.queue);
    for (int k = 0; k < 3; k++) if (g_vk.fgfam[k] != UINT32_MAX) vkGetDeviceQueue(g_vk.dev, g_vk.fgfam[k], g_vk.fgidx[k], &g_vk.fgq[k]);

    VmaAllocatorCreateInfo ai = {.physicalDevice = g_vk.phys, .device = g_vk.dev, .instance = g_vk.inst,
                                 .vulkanApiVersion = g_vk.vk13 ? VK_API_VERSION_1_3 : VK_API_VERSION_1_2};
    // Low memory: 64 MB blocks instead of VMA's 256 MB - less of them left empty (Wooded Kingdom, 1.4.1, an integrated
    // GPU at 1280x720: 1760 MB of blocks for 1483 MB of images and buffers). ODYSSEY_VK_BLOCK_MB=<n> for tests.
    // Integrated graphics too: a new 256 MB block took 28 ms there, on the render thread at a texture's creation - a
    // stutter in the Metro Kingdom a few seconds after arriving, at every visit (Radeon 780M, 2026-12-11); a 64 MB one
    // goes unnoticed in the frame.
    {
        const char *e = getenv("ODYSSEY_VK_BLOCK_MB");
        bool igpu = g_vk.props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        uint64_t mb = e && *e ? (uint64_t)atoi(e) : settings_low_memory() || igpu ? 64 : 0;
        if (mb) ai.preferredLargeHeapBlockSize = mb << 20;
    }
    VK_CHECK(vmaCreateAllocator(&ai, &g_vk.vma));

    VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                    .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0};
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &g_vk.timeline));
    VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.qfam};
    VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &g_vk.pool));
    if (g_vk.cqfam != UINT32_MAX) {
        vkGetDeviceQueue(g_vk.dev, g_vk.cqfam, 0, &g_vk.cqueue);
        VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &g_vk.ctimeline));
        VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                       .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = g_vk.cqfam};
        VK_CHECK(vkCreateCommandPool(g_vk.dev, &cpi, NULL, &g_vk.cpool));
        LOG("[vk] compute queue: family %u\n", g_vk.cqfam);
    }

    void vk_cache_crash_guard(void);
    if (!g_vk.headless) vk_cache_crash_guard();
    // pipeline cache: cache/vk_pipelines.bin (written by vk_pipeline_cache_save; the shader preparation's process has an
    // empty one: it saves pipeline binaries only)
    size_t sz = 0;
    void *data = NULL;
    FILE *fp = g_vk.headless || getenv("ODYSSEY_NO_PCACHE_LOAD") ? NULL : fopen("cache/vk_pipelines.bin", "rb");  // (the switch: tests)
    if (fp) {
        fseek(fp, 0, SEEK_END);
        sz = (size_t)ftell(fp);
        fseek(fp, 0, SEEK_SET);
        data = malloc(sz);
        if (fread(data, 1, sz, fp) != sz) sz = 0;
        fclose(fp);
    }
    VkPipelineCacheCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = sz,
                                    .pInitialData = data};
    extern bool g_pcache_had_data;
    g_pcache_had_data = sz > 0;
    if (vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache) != VK_SUCCESS) {
        pc.initialDataSize = 0;
        VK_CHECK(vkCreatePipelineCache(g_vk.dev, &pc, NULL, &g_vk.pcache));
    }
    free(data);
}

// The preparation's process on a GPU without pipeline binaries (exec.c vk_prepare_main): the game's pipeline cache file
// merged into its own, the libraries compiled into it and saved for the game, which finds them there at their first
// draw (and the driver's own shader cache has them too - Mesa's on the Steam Deck)
void vk_pcache_load_headless(void) {
    FILE *fp = fopen("cache/vk_pipelines.bin", "rb");
    if (!fp) return;
    fseek(fp, 0, SEEK_END);
    size_t sz = (size_t)ftell(fp);
    fseek(fp, 0, SEEK_SET);
    void *data = sz ? malloc(sz) : NULL;
    bool ok = data && fread(data, 1, sz, fp) == sz;
    fclose(fp);
    VkPipelineCacheCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, .initialDataSize = sz, .pInitialData = data};
    VkPipelineCache tmp;
    if (ok && vkCreatePipelineCache(g_vk.dev, &pc, NULL, &tmp) == VK_SUCCESS) {
        vkMergePipelineCaches(g_vk.dev, g_vk.pcache, 1, &tmp);
        vkDestroyPipelineCache(g_vk.dev, tmp, NULL);
    }
    free(data);
}

static pthread_mutex_t pcache_save_lock = PTHREAD_MUTEX_INITIALIZER;  // (the exit and an autosave at once)
// (vk_prepare_install: the preparation's processes write the file meanwhile - this process's copy is merged in after)
static _Atomic bool pcache_preparing;
void vk_pipeline_cache_save(void) {
    if (getenv("ODYSSEY_NO_PCACHE_LOAD") || pcache_preparing) return;  // (a test without it loaded: its file isn't replaced by this run's part)
    pthread_mutex_lock(&pcache_save_lock);
    size_t sz = 0;
    void *data = NULL;
    if (vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, NULL) == VK_SUCCESS && sz && (data = malloc(sz)) &&
        vkGetPipelineCacheData(g_vk.dev, g_vk.pcache, &sz, data) == VK_SUCCESS) {
        mkdir("cache", 0755);
        FILE *f = fopen("cache/vk_pipelines.bin.tmp", "wb");
        if (f) {
            bool ok = fwrite(data, 1, sz, f) == sz;
            ok = fclose(f) == 0 && ok;
            if (!ok || !SDL_RenamePath("cache/vk_pipelines.bin.tmp", "cache/vk_pipelines.bin"))
                remove("cache/vk_pipelines.bin.tmp");
        }
    }
    free(data);
    pthread_mutex_unlock(&pcache_save_lock);
}

// The pipeline cache is also saved while playing, 30 s after new compiles, on a thread of its own: a crash or a killed
// process lost every compile of the run (the next start compiled them all again), and NVIDIA's own shader cache holds
// 1 GB by default, too little to keep a play-through's programs.
_Atomic unsigned g_pcache_dirty;  // (exec.c: libraries and pipelines compiled since the last save - not cache hits)
_Atomic unsigned g_lists_dirty;   // (exec.c: the small lists changed - recipes, drawn programs, first-scene pipelines)
static _Atomic bool autosave_pcache;  // (this autosave writes the pipeline cache too)
void vk_pipeline_recipes_save(void);
void vk_pipeline_prewarm(bool build);
static bool recovering_pipeline_cache;
static bool prewarm_held;  // (the start-up warm-up held while a shader preparation is due: see vk_init's end)
static bool prep_due_at_start;  // (vk_cache_crash_guard)
bool vk_prepare_due(void);
static _Atomic bool autosave_running;
static _Atomic uint64_t autosave_ns;  // (how long the last one took: a big cache is saved less often)
static void *autosave_thread(void *a) {
    (void)a;
    SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_LOW);
    uint64_t t0 = plat_now_ns();
    bool pcache = atomic_load(&autosave_pcache);
    if (pcache) vk_pipeline_cache_save();  // (the big one: only when the driver compiled something)
    vk_pipeline_recipes_save();
    extern void vk_drawn_programs_save(void);
    vk_drawn_programs_save();
    if (pcache) atomic_store(&autosave_ns, plat_now_ns() - t0);
    static int nlog;
    extern uint64_t renderer_present_count(void);
    if (nlog++ < 50) LOG("[vk] %s saved while playing: %.0f ms (frame %llu)\n", pcache ? "pipeline cache" : "pipeline lists",
                         (plat_now_ns() - t0) / 1e6, (unsigned long long)renderer_present_count());
    atomic_store(&autosave_running, false);
    return NULL;
}
static void pcache_autosave(void) {
    static int on = -1;
    if (on < 0) on = !getenv("ODYSSEY_NO_AUTOSAVE");
    if (!on) return;
    static uint64_t last_list, last_pcache;
    uint64_t now = plat_now_ns();
    if (!last_list) last_list = last_pcache = now;
    if (atomic_load(&autosave_running)) return;
    unsigned pdirty = atomic_load(&g_pcache_dirty);
    unsigned ldirty = atomic_load(&g_lists_dirty);
    if (!pdirty && !ldirty) return;
    // Never run the multi-second vkGetPipelineCacheData() dump during active play or brief menu toggles:
    // on a large cache it allocates ~850 MB and locks the driver's VkPipelineCache mutex for 3+ seconds,
    // stalling any shader/pipeline creation on kingdom arrival (248 ms spike). Full cache saves on clean
    // exit (quick_exit_handler); only opt-in ODYSSEY_AUTOSAVE_PCACHE=1 enables mid-play cache dumps.
    // Small recipe/drawn lists (~2-5 ms, lock-free snapshot) still save in the background every 60 s.
    static int pcache_midplay = -1;
    if (pcache_midplay < 0) {
        const char *e = getenv("ODYSSEY_AUTOSAVE_PCACHE");
#ifdef __PROSPERO__
        // PS5: the player leaves through the PS button / games_stop (the process is killed, quick_exit_handler never
        // runs), so a cache saved only on a clean exit is lost and RADV recompiles every pipeline (~26 s of hitching)
        // at the next boot. On by default; ODYSSEY_AUTOSAVE_PCACHE=0 turns it off. The dump + write run on
        // autosave_thread (never the render thread), tmp file + rename in vk_pipeline_cache_save.
        pcache_midplay = e ? atoi(e) != 0 : 1;
#else
        pcache_midplay = e && atoi(e);
#endif
    }
    bool quiet = !menu_overlay_lockfree();
    uint64_t pcache_every = 180000000000ull;
    uint64_t quiet_every = 15000000000ull;
#ifdef __PROSPERO__
    pcache_every = 20000000000ull;  // (a burst of >= 32 new pipelines: saved within ~20 s, not 3 minutes)
    // "quiet spell": no new compiles for 4 s, so the driver's cache lock isn't taken while pipelines are being built
    static unsigned last_pdirty;
    static uint64_t pdirty_changed_at;
    if (pdirty != last_pdirty || !pdirty_changed_at) last_pdirty = pdirty, pdirty_changed_at = now;
    quiet = quiet && now - pdirty_changed_at >= 4000000000ull;
#endif
    if (atomic_load(&autosave_ns) * 60 > pcache_every) pcache_every = atomic_load(&autosave_ns) * 60;
    bool want_pcache = pcache_midplay && pdirty > 0 && ((quiet && now - last_pcache >= quiet_every) ||
                                                        (pdirty >= 32 && now - last_pcache >= pcache_every));
    bool want_lists = ldirty > 0 && now - last_list >= 60000000000ull;
    if (!want_pcache && !want_lists) return;
    if (want_pcache) {
        last_pcache = last_list = now;
        atomic_store(&g_pcache_dirty, 0);
        atomic_store(&g_lists_dirty, 0);
    } else {
        last_list = now;
        atomic_store(&g_lists_dirty, 0);
    }
    atomic_store(&autosave_pcache, want_pcache);
    atomic_store(&autosave_running, true);
    pthread_t t;
    if (pthread_create(&t, NULL, autosave_thread, NULL) == 0) pthread_detach(t);
    else atomic_store(&autosave_running, false);
}

// Guard Vulkan cache loading and prewarming. Once they return, unrelated game or
// SDL startup failures must not invalidate the prepared pipelines.
// A full shader preparation finished (or the player closed it). Its name carries the translation's generation: raise
// it when the translator's output changes for shaders already prepared (2: TMML's computed level clamped at 0; 3: static
// SSY / PBK / PCNT stacks - with exec.c's PRECOMPILE_LIST, whose programs' SPIR-V keys changed too), so an
// updated install prepares again instead of compiling the changed shaders while playing.
#define PREPARED_MARK "cache/prepared-3"
#define CACHE_START_MARKER "cache/starting"
#define CACHE_START_TAG "vulkan-loading-cache-v3"
static _Atomic bool cache_start_pending;
static int cache_start_interrupted_count(void) {
    char tag[64];
    FILE *f = fopen(CACHE_START_MARKER, "r");
    if (!f) return 0;
    int count = 0;
    if (fgets(tag, sizeof tag, f) && !strncmp(tag, CACHE_START_TAG, strlen(CACHE_START_TAG))) {
        const char *colon = strchr(tag, ':');
        count = colon ? atoi(colon + 1) : 1;
        if (count < 1) count = 1;
    }
    fclose(f);
    return count;
}

// A damaged record found in the SPIR-V pack last time (shaders.c pack_load): the pack set aside and the shaders
// prepared again (the preparation is then due: prepare_due, which calls this before it decides) - garbage that still
// looks like SPIR-V crashed the drivers (#180)
static void damaged_pack_aside(void) {
    struct stat st;
    if (stat("cache/shaders.pack.damaged", &st) != 0) return;
    LOG("[shader] cache/shaders.pack had damaged records: set aside (cache/shaders.pack.bad), shaders prepared again\n");
    remove("cache/shaders.pack.bad");
    rename("cache/shaders.pack", "cache/shaders.pack.bad");
    remove("cache/shaders.pack.damaged");
    remove(PREPARED_MARK);
}

void vk_cache_crash_guard(void) {
    damaged_pack_aside();
    int interrupted = cache_start_interrupted_count();
#ifdef __PROSPERO__
    // PS5: the shell kills the app (PS button / games_stop) at any moment, also during a start; two kills in a row
    // are not a crash loop. Never set the warm pipeline cache / prepared shaders aside for that (it cost the next
    // boot every compile again). ODYSSEY_PS5_CACHE_RESET=1 restores the recovery (a real crash loop).
    if (interrupted >= 2 && !getenv("ODYSSEY_PS5_CACHE_RESET")) {
        LOG("[vk] previous starts ended early (PS5: killed by the shell?): caches kept\n");
        interrupted = 1;
    }
#endif
    if (interrupted >= 2) {
        // Only set caches aside after two consecutive interrupted starts (avoids nuking all prepared caches on
        // a single user-aborted startup or transient OOM).
        recovering_pipeline_cache = true;
        LOG("[vk] two consecutive starts ended early: the driver's pipeline caches are set aside (once)\n");
        remove("cache/vk_pipelines.bin.old");
        rename("cache/vk_pipelines.bin", "cache/vk_pipelines.bin.old");
        remove("cache/prepare.list");
        remove(PREPARED_MARK);
        remove("cache/precompiled");
        remove("cache/precompile.list");
        remove("cache/precompile.next");
        remove("cache/precompile-v2.list");
        remove("cache/precompile-v2.next");
        remove("cache/precompile-v3.list");
        remove("cache/precompile-v3.next");
        DIR *d = opendir("cache/pbin");
        for (struct dirent *e; d && (e = readdir(d)) != NULL;) {
            if (e->d_name[0] == '.') continue;
            char path[600];
            snprintf(path, sizeof path, "cache/pbin/%s", e->d_name);
            remove(path);
        }
        if (d) closedir(d);
        interrupted = 0;
    } else if (interrupted == 1) {
        LOG("[vk] previous start ended early; keeping prepared shader caches (will reset if this start also fails)\n");
    }
    prep_due_at_start = !recovering_pipeline_cache && vk_prepare_due();
    mkdir("cache", 0755);
    FILE *f = fopen(CACHE_START_MARKER, "w");
    if (f) {
        fprintf(f, "%s:%d\n", CACHE_START_TAG, interrupted + 1);
        fclose(f);
        atomic_store(&cache_start_pending, true);
    }
}
static void vk_start_ok(void) {
    if (atomic_exchange(&cache_start_pending, false)) remove(CACHE_START_MARKER);
}

// ================================================================== swapchain
// (Windows: while FSR frame generation is on, the swapchain is AMD's - its acquire / present / images instead of
// Vulkan's: fsr3_sdk.c)
// (and with NVIDIA Streamline, its proxies for the swapchain functions: sl_glue.cpp)
#ifdef _WIN32
#define SL_FN(type, name) static type p; static bool got; \
    if (!got && vk_sl_active()) p = (type)vk_sl_device_proc(g_vk.dev, name); got = got || vk_sl_active();
#endif
static VkResult sc_acquire(VkSemaphore sem, uint32_t *image) {
#ifdef _WIN32
    if (vk_fg_active()) return vk_fg_acquire(g_vk.swapchain, sem, image);
    SL_FN(PFN_vkAcquireNextImageKHR, "vkAcquireNextImageKHR")
    if (p) {
        extern uint64_t renderer_present_count(void);
        vk_sl_frame_start(renderer_present_count());  // (Reflex: its sleep, then this frame's first markers)
    }
    if (p) return p(g_vk.dev, g_vk.swapchain, UINT64_MAX, sem, VK_NULL_HANDLE, image);
#endif
    return vkAcquireNextImageKHR(g_vk.dev, g_vk.swapchain, UINT64_MAX, sem, VK_NULL_HANDLE, image);
}
static VkResult sc_present(VkQueue q, const VkPresentInfoKHR *pi) {
#ifdef _WIN32
    if (vk_fg_active()) return vk_fg_present(q, pi);
    SL_FN(PFN_vkQueuePresentKHR, "vkQueuePresentKHR")
    if (p) {
        extern uint64_t renderer_present_count(void);
        uint64_t frame = renderer_present_count();
        vk_sl_before_present(frame, g_vk.sc_extent.width, g_vk.sc_extent.height);
        VkResult r = p(q, pi);
        vk_sl_marker(frame, 5);  // (present end)
        return r;
    }
#endif
    VkResult r = vkQueuePresentKHR(q, pi);
#ifdef __PROSPERO__
    if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
        static uint32_t ps5_presents;
        /* Keep the PS5 splash screen (pic1.png) visible during the ~7 s boot/prewarm and initial black frames;
           reveal the swapchain only once the game has presented its first live frames. */
        if (ps5_presents < 10 && ++ps5_presents == 4) {
            extern void plat_ps5_hide_splash(void);
            plat_ps5_hide_splash();
        }
    }
#endif
    return r;
}
static VkResult sc_create(const VkSwapchainCreateInfoKHR *ci, VkSwapchainKHR *sc) {
#ifdef _WIN32
    SL_FN(PFN_vkCreateSwapchainKHR, "vkCreateSwapchainKHR")
    if (p) return p(g_vk.dev, ci, NULL, sc);
#endif
    return vkCreateSwapchainKHR(g_vk.dev, ci, NULL, sc);
}
static void sc_destroy(VkSwapchainKHR sc) {
#ifdef _WIN32
    SL_FN(PFN_vkDestroySwapchainKHR, "vkDestroySwapchainKHR")
    if (p) { p(g_vk.dev, sc, NULL); return; }
#endif
    vkDestroySwapchainKHR(g_vk.dev, sc, NULL);
}
static VkResult sc_images(uint32_t *n, VkImage *images) {
#ifdef _WIN32
    SL_FN(PFN_vkGetSwapchainImagesKHR, "vkGetSwapchainImagesKHR")
    if (p) return p(g_vk.dev, g_vk.swapchain, n, images);
#endif
    return vkGetSwapchainImagesKHR(g_vk.dev, g_vk.swapchain, n, images);
}
static void device_wait_idle(void) {
#ifdef _WIN32
    SL_FN(PFN_vkDeviceWaitIdle, "vkDeviceWaitIdle")
    if (p) { p(g_vk.dev); return; }
#endif
    vkDeviceWaitIdle(g_vk.dev);
}
static VkPresentModeKHR present_mode(void) {
    // The menu's VSync (Display tab: settings.h VSYNC_*, named as in Savage Wind Recomp): On FIFO, Fast MAILBOX,
    // Adaptive FIFO_RELAXED, Off IMMEDIATE (the default). Fast and Off never make the game wait for the display: it
    // paces itself (vi.c's emulated 60 Hz vsync). With FIFO every submission queues behind the one waiting for a
    // window image, so a throttled / captured / busy compositor slows the whole game (4-21 fps with the GPU mostly
    // idle; mailbox: 60). ODYSSEY_VK_PRESENT=fifo|mailbox|relaxed|immediate overrides it (tests).
    const char *e = getenv("ODYSSEY_VK_PRESENT");
    static const VkPresentModeKHR by_setting[VSYNC_COUNT] = {VK_PRESENT_MODE_MAILBOX_KHR, VK_PRESENT_MODE_IMMEDIATE_KHR,
                                                             VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_FIFO_RELAXED_KHR};
    VkPresentModeKHR want = e ? (!strcmp(e, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR
                                 : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR
                                 : !strcmp(e, "relaxed") ? VK_PRESENT_MODE_FIFO_RELAXED_KHR : VK_PRESENT_MODE_FIFO_KHR)
                              : by_setting[g_settings.vsync >= 0 && g_settings.vsync < VSYNC_COUNT ? g_settings.vsync : VSYNC_OFF];
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, NULL);
    VkPresentModeKHR m[16];
    if (n > 16) n = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_vk.phys, g_vk.surface, &n, m);
    // The closest the driver has: Off -> Fast (neither waits for the display; gamescope / Wayland may lack immediate),
    // otherwise FIFO_RELAXED before FIFO (AMD's Windows driver in exclusive fullscreen, issue #13: slow motion on a ROG
    // Ally only there - a late image goes out at once instead of waiting another refresh); Fast with neither of those
    // (Intel: fifo and immediate only) -> Off, since FIFO would make the game wait for the display. Logged, with what
    // the driver offers.
    static const char *const names[] = {"immediate", "mailbox", "fifo", "fifo relaxed"};
    VkPresentModeKHR order[4] = {want, VK_PRESENT_MODE_FIFO_RELAXED_KHR, VK_PRESENT_MODE_FIFO_KHR, VK_PRESENT_MODE_FIFO_KHR};
    if (want == VK_PRESENT_MODE_IMMEDIATE_KHR) order[1] = VK_PRESENT_MODE_MAILBOX_KHR, order[2] = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
    if (want == VK_PRESENT_MODE_MAILBOX_KHR) order[2] = VK_PRESENT_MODE_IMMEDIATE_KHR;
    VkPresentModeKHR got = VK_PRESENT_MODE_FIFO_KHR;
    bool found = false;
    for (int k = 0; k < 4 && !found; k++)
        for (uint32_t i = 0; i < n; i++) if (m[i] == order[k]) { got = order[k]; found = true; break; }
    static VkPresentModeKHR logged = (VkPresentModeKHR)-1;
    if (got != logged) {
        logged = got;
        char offered[64] = "";
        for (uint32_t i = 0; i < n; i++)
            if ((uint32_t)m[i] < 4) snprintf(offered + strlen(offered), sizeof offered - strlen(offered), "%s%s", i ? ", " : "", names[m[i]]);
        LOG("[vk] present mode: %s (the driver offers %s)\n", (uint32_t)got < 4 ? names[got] : "?", offered);
    }
    // (vi.c's vsync timer: with VSync Off an image is shown the moment it is presented - nothing of the display to
    // lock to)
    extern volatile bool g_present_immediate;
    g_present_immediate = got == VK_PRESENT_MODE_IMMEDIATE_KHR;
    return got;
}

// (the menu's HDR row: whether this display offers HDR10, and whether the window is)
static bool g_hdr10_offered;
static int g_hdr_meta_peak, g_hdr_meta_white;
static void apply_hdr_metadata(bool force) {
    if (!g_vk.sc_hdr || !g_vk.swapchain || !g_fn_set_hdr_metadata) return;
    int peak = g_settings.hdr_peak > 0 ? g_settings.hdr_peak : 1000;
    int white = g_settings.hdr_game_white > 0 ? g_settings.hdr_game_white : 203;
    if (!force && peak == g_hdr_meta_peak && white == g_hdr_meta_white) return;
    g_hdr_meta_peak = peak;
    g_hdr_meta_white = white;
    // BT.2020 mastering primaries + D65 white point (SMPTE ST 2086) so Windows 11 DWM / displays tone-map accurately (#253).
    VkHdrMetadataEXT meta = {
        .sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT,
        .displayPrimaryRed = {0.708f, 0.292f},
        .displayPrimaryGreen = {0.170f, 0.797f},
        .displayPrimaryBlue = {0.131f, 0.046f},
        .whitePoint = {0.3127f, 0.3290f},
        .maxLuminance = (float)peak,
        .minLuminance = 0.001f,
        .maxContentLightLevel = (float)peak,
        .maxFrameAverageLightLevel = (float)white,
    };
#ifdef _WIN32
    // (frame generation's swapchain is AMD's wrapper, not a driver's handle: the driver read it as one and crashed, #297)
    if (vk_fg_active()) { vk_fg_set_hdr_metadata(g_vk.swapchain, &meta); return; }
#endif
    g_fn_set_hdr_metadata(g_vk.dev, 1, &g_vk.swapchain, &meta);
}
int vk_hdr_state(void) { return g_vk.sc_hdr ? 2 : g_hdr10_offered ? 1 : 0; }

static bool create_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    // (failing: the window's surface gone for a moment - exclusive full screen while the display sleeps or another
    // program takes it, during the minutes of a game-code build: AMD's driver answers VK_ERROR_UNKNOWN, #184. As when
    // minimised: no swapchain now, tried again at the next frame - it was a fatal error)
    VkResult cr = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps);
    if (cr != VK_SUCCESS) {
        static int n;
        if (n++ < 5) LOG("[vk] the window's surface can't be read (%d): no picture until it can\n", cr);
        return false;
    }
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : (VkExtent2D){(uint32_t)w, (uint32_t)h};
    if (!ext.width || !ext.height) return false;  // minimised or occluded exclusive fullscreen
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, NULL);
    VkSurfaceFormatKHR fmts[64];
    if (nf > 64) nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_vk.phys, g_vk.surface, &nf, fmts);
    // scanout shows the bytes the game wrote (see the raw views in the present pass): a UNORM swapchain like Metal's
    VkSurfaceFormatKHR sf = fmts[0];
    for (uint32_t i = 0; i < nf; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; break; }
    g_vk.ui_format = sf.format;  // (the menu's: SDR)
    {   // HDR output (settings hdr): a 10-bit HDR10 window (PQ, BT.2020), where the display offers one; else SDR as above
        static uint64_t logged;
        uint64_t sig = nf;
        for (uint32_t i = 0; i < nf; i++) sig = sig * 31 + (uint64_t)fmts[i].format * 7 + fmts[i].colorSpace;
        if (sig != logged) {
            logged = sig;
            char list[1024] = "";
            for (uint32_t i = 0; i < nf; i++) {
                size_t l = strlen(list);
                snprintf(list + l, sizeof list - l, "%s%d/%d", i ? " " : "", (int)fmts[i].format, (int)fmts[i].colorSpace);
            }
            LOG("[hdr] window formats (format/colour space): %s\n", list);
        }
        bool want = g_settings.hdr && g_vk.colorspace_ext && !g_vk.headless;
        bool got = false;
        g_hdr10_offered = false;
        for (uint32_t i = 0; i < nf; i++) g_hdr10_offered |= fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT;
        for (uint32_t i = 0; want && i < nf; i++)
            if ((fmts[i].format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || fmts[i].format == VK_FORMAT_A2R10G10B10_UNORM_PACK32) &&
                fmts[i].colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) { sf = fmts[i]; got = true; break; }
        if (got != g_vk.sc_hdr || (want && !got))
            LOG("[hdr] output %s\n", got ? "HDR10 (PQ, BT.2020)" : want ? "SDR: this display offers no HDR10 (turn HDR on in the "
                                                                          "system's display settings)" : "SDR");
        g_vk.sc_hdr = got;
    }
    uint32_t count = caps.minImageCount + 1;
    if (getenv("ODYSSEY_VK_IMAGES") && atoi(getenv("ODYSSEY_VK_IMAGES")) > 0) count = (uint32_t)atoi(getenv("ODYSSEY_VK_IMAGES"));  // (tests)
    if (count < caps.minImageCount) count = caps.minImageCount;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > 8) count = 8;
    VkSwapchainKHR old = g_vk.swapchain;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_vk.surface, .minImageCount = count,
        .imageFormat = sf.format, .imageColorSpace = sf.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = present_mode(), .clipped = VK_TRUE,
        .oldSwapchain = old};
#ifdef __PROSPERO__
    // PS5: the surface is the display's own plane (VK_KHR_display): one fixed mode, no window to resize. Take the
    // identity transform (what a plane offers) and a composite alpha the plane supports, not whatever it reports as
    // current - and never ask for more images than the plane's maximum (checked above).
    if (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ci.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)) {
        static const VkCompositeAlphaFlagBitsKHR alpha[] = {VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
                                                            VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR};
        for (size_t k = 0; k < sizeof alpha / sizeof *alpha; k++)
            if (caps.supportedCompositeAlpha & alpha[k]) { ci.compositeAlpha = alpha[k]; break; }
    }
    {
        static bool logged;
        if (!logged) {
            logged = true;
            LOG("[vk] PS5 display surface: %ux%u (min/max images %u/%u, transform %#x of %#x, alpha %#x), present mode %d\n", ext.width,
                ext.height, caps.minImageCount, caps.maxImageCount, (unsigned)ci.preTransform, (unsigned)caps.supportedTransforms,
                (unsigned)ci.compositeAlpha, (int)ci.presentMode);
        }
    }
#endif
#ifdef _WIN32
    // Windowed / Borderless with VSync Off (immediate): never exclusive. Left to itself NVIDIA's driver takes the display
    // for a tearing swapchain whose window covers the monitor (Alt+Tab minimises, the mode switches); told not to, it
    // still shows it as Independent Flip, tearing, ~1.7 ms present to screen (PresentMon, RTX 5080, 240 Hz). With
    // VSync On / Fast / Adaptive it stays a window anyway (Independent Flip), and forbidding exclusive there costs a
    // refresh of latency (composed: 7-8 ms instead of 2-3 at 60 FPS, RTX 4090, 144 Hz): the driver decides, as before.
    // Exclusive fullscreen: as before. vk_frame_begin remakes the swapchain when the display mode changes (VSync: the menu).
    VkSurfaceFullScreenExclusiveInfoEXT fse = {.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT,
                                               .fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT};
    g_vk.sc_fse = g_settings.window_mode == EXCLUSIVE_FULLSCREEN;
    bool no_fse = g_vk.fse_ext && !g_vk.sc_fse && ci.presentMode == VK_PRESENT_MODE_IMMEDIATE_KHR;
    if (no_fse) ci.pNext = &fse;
    {
        static int logged = -1;
        if (logged != (int)no_fse) LOG("[vk] exclusive full screen: %s\n", no_fse ? "not allowed (window, VSync Off)" :
                                       g_vk.fse_ext ? "the driver decides" : "the driver decides (no VK_EXT_full_screen_exclusive)");
        logged = no_fse;
    }
#endif
    for (uint32_t i = 0; i < g_vk.sc_count; i++) vkDestroyImageView(g_vk.dev, g_vk.sc_views[i], NULL);
    g_vk.sc_count = 0;
    bool fg_made = false;
#ifdef _WIN32
    {   // FSR frame generation on / off (the setting, Display tab: a swapchain remake)
        bool want = vk_fg_wanted();
        if (!want && vk_fg_active()) {
            vk_fg_teardown(&g_vk.swapchain);
            old = ci.oldSwapchain = VK_NULL_HANDLE;
        }
        if (want) {
            g_vk.sc_format = sf.format;  // (its context's back buffer format)
            VkSwapchainKHR sc = old;
            if (old && !vk_fg_active()) vk_pacing_retire();
            fg_made = vk_fg_swapchain(&ci, &sc) == VK_SUCCESS;
            if (fg_made) g_vk.swapchain = sc;
            else if (!vk_fg_active()) old = ci.oldSwapchain = g_vk.swapchain = sc;  // (failed: a plain one below)
            else { vk_fg_teardown(&g_vk.swapchain); old = ci.oldSwapchain = VK_NULL_HANDLE; }  // (remade badly: plain)
        }
    }
#endif
    if (!fg_made) {
        VK_CHECK(sc_create(&ci, &g_vk.swapchain));
        if (old) vk_pacing_retire(), sc_destroy(old);
    }
    g_vk.sc_format = sf.format;
    g_vk.sc_extent = ext;
    g_vk.sc_count = 8;
    apply_hdr_metadata(true);
#ifdef _WIN32
    if (fg_made) {
        uint32_t n = 0;  // (the count first: its get-images fills as many as asked, not as it has)
        vk_fg_get_images(g_vk.swapchain, &n, NULL);
        g_vk.sc_count = n < 8 ? n : 8;
        VkResult gr = vk_fg_get_images(g_vk.swapchain, &g_vk.sc_count, g_vk.sc_images);
        LOG("[fg] swapchain images: %d, %u (first %p)\n", gr, g_vk.sc_count, (void *)g_vk.sc_images[0]);
    }
    else
#endif
    {   // (the count first, then the images: a proxy - Streamline - fills as many as asked)
        uint32_t n = 0;
        sc_images(&n, NULL);
        g_vk.sc_count = n < 8 ? n : 8;
        sc_images(&g_vk.sc_count, g_vk.sc_images);
    }
#ifdef _WIN32
    vk_sl_swapchain(g_vk.sc_count, sf.format);
#endif
    for (uint32_t i = 0; i < g_vk.sc_count; i++) {
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_vk.sc_images[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = sf.format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VK_CHECK(vkCreateImageView(g_vk.dev, &vi, NULL, &g_vk.sc_views[i]));
    }
    return true;
}

void vk_queue_lock(void), vk_queue_unlock(void);
static bool recreate_swapchain(void) {
    // Check surface availability BEFORE vkDeviceWaitIdle so a minimized / unfocused exclusive-fullscreen window
    // (caps.currentExtent == 0x0 or surface lost) never stalls the GPU or hammers swapchain recreation 120x/sec.
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_vk.phys, g_vk.surface, &caps) != VK_SUCCESS) return false;
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent : (VkExtent2D){(uint32_t)w, (uint32_t)h};
    if (!ext.width || !ext.height) return false;
#ifdef _WIN32
    vk_fg_wait();  // (frame generation's presenter: its queues quiet too)
#endif
    vk_queue_lock();  // (vkDeviceWaitIdle: no submission on the queue meanwhile - exec.c, the presenter)
    device_wait_idle();
    vk_queue_unlock();
    return create_swapchain();
}

// ================================================================== frames
// Acquire semaphores rotate per frame in flight; a slot is reused once the submission that waited on it is done.
#define FRAMES 3
static VkSemaphore acquire_sem[FRAMES], done_sem[8];
static uint64_t slot_seq[FRAMES];
static int slot;

static VkSemaphore binary_semaphore(void) {
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore s;
    VK_CHECK(vkCreateSemaphore(g_vk.dev, &si, NULL, &s));
    return s;
}

static void image_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                               .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                               .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                               .oldLayout = from, .newLayout = to, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
    VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &di);
}

typedef struct { uint32_t image; VkSemaphore acquired; bool ok; } Frame;
static Frame cur_frame;
// One present at a time (the swapchain, its semaphores, cur_frame): vk_frame_begin .. vk_frame_end, and frame
// interpolation's presenter (present_fast), which presents without the render lock. Lock order: render, present, queue.
static pthread_mutex_t g_present_lock;
static void present_lock_init(void) {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_present_lock, &a);
}
static void present_lock(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, present_lock_init);
    pthread_mutex_lock(&g_present_lock);
}
static void present_unlock(void) { pthread_mutex_unlock(&g_present_lock); }
#ifdef __PROSPERO__
#define SC_PLANE 1  // (the swapchain is on the display's plane: VK_SUBOPTIMAL_KHR is not a reason to remake it - nothing resizes)
#else
#define SC_PLANE 0
#endif
static bool g_need_recreate;  // (present lock) the presenter saw the swapchain out of date: the next vk_frame_begin remakes it
void vk_request_swapchain_remake(void) { g_need_recreate = true; }  // (the menu: VSync changed)
// Composing a window image ahead (frame interpolation, compose below): vk_present_draw renders into it as into the
// window's (its post passes suspend and resume that rendering: vk_frame_suspend / vk_frame_resume)
static struct { bool on; VkImageView view; VkExtent2D ext; } comp;
extern int g_present_out;  // (exec.c present_colour: 0 SDR, 1 HDR10, 2 as it is)

// Acquire the next window image and begin rendering into it (cleared to `clear`). Returns false when there is
// nothing to draw into (minimised window).
uint64_t g_pw_wait_ns, g_pw_acquire_ns, g_pw_present_ns;  // (the last present's GPU wait, acquire, present: [hitch])
bool vk_frame_begin(const float clear[4]) {
    present_lock();  // (until vk_frame_end)
    cur_frame.ok = false;
    SDL_WindowFlags wf = SDL_GetWindowFlags(window);
    bool has_focus = (wf & SDL_WINDOW_INPUT_FOCUS) != 0;
    static bool sc_occluded, had_focus;
    static uint64_t sc_retry_ns;
    bool focus_regained = has_focus && !had_focus;
    had_focus = has_focus;
    int w, h;
    SDL_GetWindowSizeInPixels(window, &w, &h);
#ifdef __PROSPERO__
    // (a display plane has one size, the surface's: whatever the window layer reports, it is not a resize - comparing it to
    // the swapchain's extent below would remake the swapchain at every frame if the two were ever to differ)
    if (g_vk.swapchain && g_vk.sc_extent.width && g_vk.sc_extent.height) w = (int)g_vk.sc_extent.width, h = (int)g_vk.sc_extent.height;
    wf &= ~(SDL_WindowFlags)SDL_WINDOW_MINIMIZED;
#endif
    if ((wf & SDL_WINDOW_MINIMIZED) || !w || !h) { sc_occluded = true; present_unlock(); return false; }
#ifdef _WIN32
    // (Borderless <-> Exclusive fullscreen at the same size: no resize, but the swapchain's exclusive full screen
    // permission - create_swapchain - must follow the display mode)
    if (g_vk.fse_ext && g_vk.swapchain && g_vk.sc_fse != (g_settings.window_mode == EXCLUSIVE_FULLSCREEN)) g_need_recreate = true;
#endif
    // When exclusive fullscreen loses focus, SDL can still report the old pixel dimensions while Vulkan's surface
    // is occluded (0x0 extent or VK_ERROR_OUT_OF_DATE_KHR). Back off retries to 100 ms until focus returns instead
    // of calling vkDeviceWaitIdle + recreate_swapchain + sc_acquire 120 times per second.
    if (sc_occluded) {
        uint64_t now = plat_now_ns();
        if (!focus_regained && !g_need_recreate && now < sc_retry_ns) { present_unlock(); return false; }
        g_need_recreate = false;
        if (!recreate_swapchain()) {
            sc_retry_ns = now + 100000000ull;
            present_unlock();
            return false;
        }
        sc_occluded = false;
    } else if (!g_vk.swapchain || (uint32_t)w != g_vk.sc_extent.width || (uint32_t)h != g_vk.sc_extent.height || g_need_recreate) {
        g_need_recreate = false;
        if (!recreate_swapchain()) {
            sc_occluded = true;
            sc_retry_ns = plat_now_ns() + 100000000ull;
            present_unlock();
            return false;
        }
    }
    if (!g_vk.swapchain) { present_unlock(); return false; }
    static int trace = -1;
    if (trace < 0) trace = getenv("ODYSSEY_VK_TRACE") != NULL;
    if (trace) LOG("[vk] frame begin %dx%d (swapchain %ux%u)\n", w, h, g_vk.sc_extent.width, g_vk.sc_extent.height);
    slot = (slot + 1) % FRAMES;
    if (!acquire_sem[slot]) acquire_sem[slot] = binary_semaphore();
    uint64_t pw0 = plat_now_ns();
    vk_wait_seq(slot_seq[slot]);
    uint64_t pw1 = plat_now_ns();
    VkResult r = sc_acquire(acquire_sem[slot], &cur_frame.image);
    g_pw_wait_ns = pw1 - pw0, g_pw_acquire_ns = plat_now_ns() - pw1;
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        if (recreate_swapchain()) r = sc_acquire(acquire_sem[slot], &cur_frame.image);
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {  // (out of date again: window resizing / occluded exclusive fullscreen)
        sc_occluded = true;
        sc_retry_ns = plat_now_ns() + 100000000ull;
        static uint64_t nfail;
        if (nfail++ % 600 == 0) LOG("[vk] acquire failed: %d (%llu times)\n", r, (unsigned long long)nfail);
        present_unlock();
        return false;
    }
    cur_frame.acquired = acquire_sem[slot];
    slot_seq[slot] = vk_pending_seq();
    VkCommandBuffer cb = vk_cmd();
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    vk_begin_color_pass(cb, g_vk.sc_format, g_vk.sc_views[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        g_vk.sc_extent, VK_ATTACHMENT_LOAD_OP_CLEAR, clear);
    VkViewport vp = {0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, 0, 1};
    VkRect2D sc = {{0, 0}, g_vk.sc_extent};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    cur_frame.ok = true;
    apply_hdr_metadata(false);
    return true;
}

// Passes of their own between vk_frame_begin and vk_frame_end (exec.c post passes): end the window image's
// rendering, and begin it again keeping what was drawn.
void vk_frame_suspend(void) {
    if (cur_frame.ok || comp.on) vk_end_color_pass(vk_cmd());
}
void vk_frame_resume(void) {
    if (!cur_frame.ok && !comp.on) return;
    VkCommandBuffer cb = vk_cmd();
    VkExtent2D ext = comp.on ? comp.ext : g_vk.sc_extent;
    vk_begin_color_pass(cb, g_vk.sc_format, comp.on ? comp.view : g_vk.sc_views[cur_frame.image],
                        comp.on ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        ext, VK_ATTACHMENT_LOAD_OP_LOAD, NULL);
    VkViewport vp = {0, 0, (float)ext.width, (float)ext.height, 0, 1};
    VkRect2D sc = {{0, 0}, ext};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
}

VkExtent2D vk_frame_extent(void) { return g_vk.sc_extent; }
void *vk_frame_cmd(void) { return (void *)vk_cmd(); }

static void save_window_image(VkCommandBuffer cb, VkSpan *out) {
    uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
    *out = vk_readback((uint64_t)w * h * 4);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    VkBufferImageCopy rg = {.bufferOffset = out->off, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {w, h, 1}};
    vkCmdCopyImageToBuffer(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out->buf, 1, &rg);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
}

// A window image read back for a shot (4 bytes a pixel) into RGBA bytes. An HDR10 window (10-bit PQ, BT.2020) is
// decoded to nits and shown as SDR at UI brightness (what is brighter clips white), and its highlights are logged:
// the brightest pixel's nits and the share of the picture above the game's white - the tests' view of HDR.
static void shot_to_rgba(uint8_t *px, uint32_t w, uint32_t h, const char *path) {
    uint64_t n = (uint64_t)w * h;
    if (!g_vk.sc_hdr) {
        bool bgr = g_vk.sc_format == VK_FORMAT_B8G8R8A8_UNORM || g_vk.sc_format == VK_FORMAT_B8G8R8A8_SRGB;
        for (uint64_t i = 0; i < n; i++) {
            if (bgr) { uint8_t t = px[i * 4]; px[i * 4] = px[i * 4 + 2]; px[i * 4 + 2] = t; }
            px[i * 4 + 3] = 255;
        }
        return;
    }
    static float lut[1024];  // (PQ code -> nits)
    if (!lut[1023]) {
        for (int c = 0; c < 1024; c++) {
            double e = pow(c / 1023.0, 1.0 / 78.84375), y = fmax(e - 0.8359375, 0) / (18.8515625 - 18.6875 * e);
            lut[c] = (float)(10000.0 * pow(y, 1.0 / 0.1593017578125));
        }
    }
    bool argb = g_vk.sc_format == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    float ui = (float)g_settings.hdr_ui_white, game = (float)g_settings.hdr_game_white, top = 0;
    uint64_t above = 0;
    // (a heat map beside it, <shot>.nits.png: grey below the game's white, then yellow -> red up to the peak)
    uint8_t *map = path ? malloc(n * 4) : NULL;
    float peak = (float)g_settings.hdr_peak;
    for (uint64_t i = 0; i < n; i++) {
        uint32_t v;
        memcpy(&v, px + i * 4, 4);
        float r = lut[(v >> (argb ? 20 : 0)) & 1023], g = lut[(v >> 10) & 1023], b = lut[(v >> (argb ? 0 : 20)) & 1023];
        float c[3] = {1.6604910f * r - 0.5876411f * g - 0.0728499f * b,  // (BT.2020 -> BT.709)
                      -0.1245505f * r + 1.1328999f * g - 0.0083494f * b,
                      -0.0181508f * r - 0.1005789f * g + 1.1187297f * b};
        float y = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
        if (y > top) top = y;
        if (y > game * 1.05f) above++;
        if (map) {
            float f = y <= game ? 0 : fminf((y - game) / fmaxf(peak - game, 1), 1);
            uint8_t gr = (uint8_t)lrintf(fminf(y / game, 1) * 160);
            map[i * 4 + 0] = f > 0 ? 255 : gr;
            map[i * 4 + 1] = f > 0 ? (uint8_t)lrintf(255 * (1 - f)) : gr;
            map[i * 4 + 2] = f > 0 ? 0 : gr;
            map[i * 4 + 3] = 255;
        }
        for (int k = 0; k < 3; k++) {
            float l = fminf(fmaxf(c[k] / ui, 0), 1);
            float e = l <= 0.0031308f ? l * 12.92f : 1.055f * powf(l, 1 / 2.4f) - 0.055f;
            px[i * 4 + k] = (uint8_t)lrintf(e * 255);
        }
        px[i * 4 + 3] = 255;
    }
    LOG("[hdr] shot: brightest %.0f nits, %.2f%% of the picture above the game's white (%.0f nits)\n", top,
        n ? 100.0 * above / n : 0, game);
    if (map) {
        char mp[1100];
        snprintf(mp, sizeof mp, "%s.nits.png", path);
        vk_save_png(mp, map, w, h);
        free(map);
    }
}

// End rendering into the window image and present it. shot_path: also save the window image as PNG.
void vk_frame_end(const char *shot_path) {
    if (!cur_frame.ok) return;
    VkCommandBuffer cb = vk_cmd();
    vk_checkpoint(cb, "frame end (window image %u)", cur_frame.image);
    vk_end_color_pass(cb);
    VkSpan shot = {0};
    if (shot_path) save_window_image(cb, &shot);
    image_barrier(cb, g_vk.sc_images[cur_frame.image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    uint32_t img = cur_frame.image;
    if (!done_sem[img]) done_sem[img] = binary_semaphore();
    uint64_t seq = vk_pending_seq();
    vk_submit_extra(cur_frame.acquired, done_sem[img], VK_NULL_HANDLE);
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done_sem[img],
                           .swapchainCount = 1, .pSwapchains = &g_vk.swapchain, .pImageIndices = &img};
    uint64_t pp0 = plat_now_ns();
    VkPresentIdKHR pid;
    uint64_t pidv = 0;
    vk_pacing_tag(&pi, &pid, &pidv);
    vk_queue_lock();
    bool sent = !atomic_load(&g_no_present);
    VkResult r = !sent ? VK_SUCCESS : sc_present(g_vk.queue, &pi);
    vk_queue_unlock();
    vk_pacing_presented(pidv, sent && (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR));
    g_pw_present_ns = plat_now_ns() - pp0;
    if (r == VK_ERROR_OUT_OF_DATE_KHR || (r == VK_SUBOPTIMAL_KHR && !SC_PLANE)) g_need_recreate = true;
    cur_frame.ok = false;
    if (shot_path) {
        vk_wait_seq(seq);
        uint32_t w = g_vk.sc_extent.width, h = g_vk.sc_extent.height;
        uint8_t *px = shot.ptr;
        shot_to_rgba(px, w, h, shot_path);
        vk_save_png(shot_path, px, w, h);
    }
    present_unlock();  // (vk_frame_begin's)
}

void vk_save_png(const char *path, const uint8_t *rgba, uint32_t w, uint32_t h) {
    SDL_Surface *s = SDL_CreateSurfaceFrom((int)w, (int)h, SDL_PIXELFORMAT_ABGR8888, (void *)rgba, (int)w * 4);
    // ODYSSEY_SHOT_FAST=1 (tests): uncompressed BMP data under the same name - a PNG took ~165 ms and a series of shots
    // ran the game at 3 fps, where it behaves differently (no compute dispatches); image readers sniff the format
    static int fast = -1;
    if (fast < 0) fast = getenv("ODYSSEY_SHOT_FAST") != NULL;
    if (!s || !(fast ? SDL_SaveBMP(s, path) : SDL_SavePNG(s, path))) LOG("[vk] saving %s failed: %s\n", path, SDL_GetError());
    else LOG("[vk] saved %s (%ux%u)\n", path, w, h);
    SDL_DestroySurface(s);
}

// ================================================================== game presentation (metal.m backend_present)
// Draws the game's image into the window with the widescreen crop, then the overlay menu.
extern void vk_present_draw(VkCommandBuffer cb, TexBackend *b, float vx, float vy, float vw, float vh, const float pv[8]);
void renderer_submit(void);
void renderer_set_scale(float sx, float sy);
uint64_t renderer_present_count(void);
void renderer_save_texture_tex(TexBackend *b, const char *path);

static uint64_t frames, held_frames, total_frames, g_frame_counter;
uint64_t renderer_present_count(void) { return total_frames; }
uint64_t vk_frame_counter(void) { return g_frame_counter; }
static float g_shot_crop[4] = {0, 0, 1, 1};
static double last_fps_time;
static NvnTexture *g_last_presented;

const float *vk_shot_crop(void) { return g_shot_crop; }

void backend_present(NvnTexture *t);
void backend_represent(void) {
    extern void rq_drain(void);
    rq_drain();  // (after what the render thread has queued: runtime/nvn/rqueue.c)
    if (g_last_presented) backend_present(g_last_presented);
    else SDL_Delay(16);
}

// ---- frame interpolation (runtime/nvn/interp.c): images between the game's frames
// One of our images made like a texture's (2D, one level), for a copy of it.
static void hold_make(const TexBackend *src, TexBackend *dst) {
    if (dst->image && dst->width == src->width && dst->height == src->height && dst->format == src->format) return;
    if (dst->image) { vk_views_forget(dst); vk_defer_image(dst->image, dst->mem); }
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                            .imageType = VK_IMAGE_TYPE_2D, .format = src->format, .extent = {src->width, src->height, 1},
                            .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    *dst = (TexBackend){.format = src->format, .base_type = VK_IMAGE_VIEW_TYPE_2D, .width = src->width, .height = src->height,
                        .depth = 1, .layers = 1, .levels = 1, .samples = 1, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .scalable = src->scalable,
                        .sx = src->sx, .sy = src->sy, .gpu_owned = true, .uploaded = true};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &dst->image, &dst->mem, NULL));
    vk_image_init_layout(vk_cmd(), dst->image, VK_IMAGE_ASPECT_COLOR_BIT);
}
static void image_copy(const TexBackend *src, const TexBackend *dst) {
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                     .extent = {src->width, src->height, 1}};
    vkCmdCopyImage(cb, src->image, VK_IMAGE_LAYOUT_GENERAL, dst->image, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
    vk_full_barrier(cb);
}

// The display's refresh rate (0: unknown): in-betweens only pay off at twice the game's 60 or more - at 60 Hz they
// would replace each other before the display shows them.
static float display_hz(void) {
    SDL_DisplayID d = window ? SDL_GetDisplayForWindow(window) : 0;
    const SDL_DisplayMode *m = d ? SDL_GetCurrentDisplayMode(d) : NULL;
    return m ? m->refresh_rate : 0;
}

// The presenter: shows queued images at their times, in order. They are window images composed ahead (compose: the
// game's image placed, post-processed and letterboxed at the window's size, as a present draws it), which the presenter
// copies into the swapchain's and presents with command buffers of its own (present_fast) - without the render lock,
// which the game holds ~4.5 ms a frame for its command list and a replay ~3.5 ms: waiting for it, presents came up to
// 6 ms late (17% of them over 1 ms), unevenly spaced. With the menu open (it takes input and runs its actions under the
// render lock) or the swapchain to remake, a present goes the usual way (present_full). An image older than the latest
// present is dropped (never a step back: the game thread presents itself again when interpolation stops or skips a
// frame). Order: 2 x the game's frame for its own image, one less for the in-between before it.
// ODYSSEY_LOG_PRESENTS=1: each present, how late it was and how long it waited for the locks (ms; "slow": the usual way).
typedef struct { TexBackend *img; uint64_t at, order; const char *what; } PJob;
static PJob pjobs[8];
static int npjobs;
static pthread_mutex_t pres_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t pres_cv = PTHREAD_COND_INITIALIZER;
static uint64_t g_present_order;  // (present lock) the latest present's order

// (render lock) one of our window images: the swapchain's format and size, in the general layout like the game's
static bool winimg_make(TexBackend *w) {
    VkExtent2D e = g_vk.sc_extent;
    if (!g_vk.swapchain || !e.width || !e.height) return false;
    if (w->image && w->width == e.width && w->height == e.height && w->format == g_vk.sc_format) return true;
    if (w->image) { vk_views_forget(w); vk_defer_image(w->image, w->mem); }
    VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = g_vk.sc_format,
                            .extent = {e.width, e.height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
    *w = (TexBackend){.format = g_vk.sc_format, .base_type = VK_IMAGE_VIEW_TYPE_2D, .width = e.width, .height = e.height,
                      .depth = 1, .layers = 1, .levels = 1, .samples = 1, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .sx = 1, .sy = 1,
                      .gpu_owned = true, .uploaded = true};
    VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &w->image, &w->mem, NULL));
    vk_image_init_layout(vk_cmd(), w->image, VK_IMAGE_ASPECT_COLOR_BIT);
    return true;
}

// (render lock) src as a present draws it into the window (placement v, parameters pv: vk_present_draw), into the window
// image w - what the presenter copies into the swapchain's
// the game picture's shape as last presented (width / height of its place in the window; 0 before the first)
static float g_picture_aspect;
float renderer_picture_aspect(void) { return g_picture_aspect; }

static bool compose(TexBackend *w, TexBackend *src, const float v[4], const float pv[8]) {
    if (!src || !src->image || !winimg_make(w)) return false;
    vk_end_pass();
    VkCommandBuffer cb = vk_cmd();
    vk_full_barrier(cb);
    VkImageView view = vk_image_view(w, VK_IMAGE_VIEW_TYPE_2D, w->format, 0, 1, 0, 1, (VkComponentMapping){0}, VK_IMAGE_ASPECT_COLOR_BIT);
    VkExtent2D ext = {w->width, w->height};
    static const float black4[4] = {0, 0, 0, 1};
    vk_begin_color_pass(cb, w->format, view, VK_IMAGE_LAYOUT_GENERAL, ext, VK_ATTACHMENT_LOAD_OP_CLEAR, black4);
    VkViewport vp = {0, 0, (float)ext.width, (float)ext.height, 0, 1};
    VkRect2D sc = {{0, 0}, ext};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    comp.on = true, comp.view = view, comp.ext = ext;
    g_present_out = g_vk.sc_hdr ? 1 : 0;
    vk_present_draw(cb, src, v[0], v[1], v[2], v[3], pv);
    comp.on = false;
    cb = vk_cmd();
    vk_end_color_pass(cb);
    vk_full_barrier(cb);
    return true;
}

// The menu and overlays over the window, inside its rendering (vk_frame_begin's). With HDR output they are drawn into
// an SDR image of their own first (ImGui's colours are sRGB) and put over the HDR10 window at UI brightness
// (exec.c vk_ui_hdr_draw); the window's rendering is open again afterwards, as the caller expects.
extern int g_present_out;  // (exec.c present_colour: 0 SDR, 1 HDR10, 2 as it is)
extern void vk_ui_hdr_prepare(void);
extern void vk_ui_hdr_draw(VkCommandBuffer cb, VkImageView ui, uint32_t w, uint32_t h);
static void overlay_draw(VkCommandBuffer cb) {
    VkExtent2D e = g_vk.sc_extent;
    if (!g_vk.sc_hdr) { menu_render((void *)cb, e.width, e.height); return; }
    static TexBackend ui;
    vk_end_color_pass(cb);
    if (!ui.image || ui.width != e.width || ui.height != e.height || ui.format != g_vk.ui_format) {
        if (ui.image) { vk_views_forget(&ui); vk_defer_image(ui.image, ui.mem); }
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = g_vk.ui_format,
                                .extent = {e.width, e.height, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                                .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        ui = (TexBackend){.format = g_vk.ui_format, .base_type = VK_IMAGE_VIEW_TYPE_2D, .width = e.width, .height = e.height,
                          .depth = 1, .layers = 1, .levels = 1, .samples = 1, .aspect = VK_IMAGE_ASPECT_COLOR_BIT, .sx = 1, .sy = 1,
                          .gpu_owned = true, .uploaded = true};
        VK_CHECK(vmaCreateImage(g_vk.vma, &ci, &ai, &ui.image, &ui.mem, NULL));
        vk_image_init_layout(cb, ui.image, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    vk_ui_hdr_prepare();
    vk_full_barrier(cb);
    VkImageView view = vk_image_view(&ui, VK_IMAGE_VIEW_TYPE_2D, ui.format, 0, 1, 0, 1, (VkComponentMapping){0}, VK_IMAGE_ASPECT_COLOR_BIT);
    static const float clear0[4] = {0, 0, 0, 0};
    vk_begin_color_pass(cb, ui.format, view, VK_IMAGE_LAYOUT_GENERAL, e, VK_ATTACHMENT_LOAD_OP_CLEAR, clear0);
    VkViewport vp = {0, 0, (float)e.width, (float)e.height, 0, 1};
    VkRect2D sc = {{0, 0}, e};
    vkCmdSetViewport(cb, 0, 1, &vp);
    vkCmdSetScissor(cb, 0, 1, &sc);
    menu_render((void *)cb, e.width, e.height);
    vk_end_color_pass(cb);
    vk_full_barrier(cb);
    vk_frame_resume();
    vk_ui_hdr_draw(cb, view, e.width, e.height);
}

// Entry point for Setup, Start Screen, and --configure (runtime/ui/setup.mm): ensures ImGui is routed through
// overlay_draw() (SDR offscreen buffer + PQ BT.2020 composite) whenever the swapchain is HDR10 (#253).
void vk_overlay_draw(void *cb) {
    vk_queue_lock();
    overlay_draw((VkCommandBuffer)cb);
    vk_queue_unlock();
}

// (render lock) the usual way: a window image over the whole window, the overlay (the menu) over it
static bool present_full(TexBackend *w) {
    static const float black[4] = {0, 0, 0, 1}, pv[8] = {0, 0, 0, 0, 0, 0, 1, 1};  // (composed: no flip, no crop)
    vk_end_pass();
    if (!vk_frame_begin(black)) return false;
    VkCommandBuffer cb = vk_cmd();
    g_present_out = 2;  // (a composed window image: already in the window's form)
    vk_present_draw(cb, w, 0, 0, (float)g_vk.sc_extent.width, (float)g_vk.sc_extent.height, pv);
    g_present_out = g_vk.sc_hdr ? 1 : 0;
    vk_queue_lock();  // (ImGui's first frame uploads its fonts through the queue)
    overlay_draw(cb);
    vk_queue_unlock();
    vk_frame_end(NULL);
    return true;
}

// (present lock) the presenter's own submission: the window image copied into the swapchain's, the FPS counter over it
// (menu_overlay_lockfree: nothing else open), presented. false: the usual way instead.
#define FAST_N 4
static VkCommandPool fast_pool;
static VkCommandBuffer fast_cb[FAST_N];
static VkFence fast_fence[FAST_N];
static VkSemaphore fast_acq[FAST_N];
static int fast_i;
static bool present_fast(TexBackend *w) {
    if (!menu_overlay_lockfree() || g_need_recreate || !g_vk.swapchain) return false;
    if (g_vk.sc_hdr && menu_stats_visible()) return false;  // (HDR: the overlay needs its own pass - the usual way)
    int ww, wh;
    SDL_GetWindowSizeInPixels(window, &ww, &wh);
    VkExtent2D e = g_vk.sc_extent;
    if (!ww || !wh || (uint32_t)ww != e.width || (uint32_t)wh != e.height) return false;
    if (!fast_pool) {
        VkCommandPoolCreateInfo pi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                      .queueFamilyIndex = g_vk.qfam};
        VK_CHECK(vkCreateCommandPool(g_vk.dev, &pi, NULL, &fast_pool));
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = fast_pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = FAST_N};
        VK_CHECK(vkAllocateCommandBuffers(g_vk.dev, &ai, fast_cb));
        for (int i = 0; i < FAST_N; i++) {
            VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
            VK_CHECK(vkCreateFence(g_vk.dev, &fi, NULL, &fast_fence[i]));
            fast_acq[i] = binary_semaphore();
        }
    }
    int k = fast_i = (fast_i + 1) % FAST_N;
    vkWaitForFences(g_vk.dev, 1, &fast_fence[k], VK_TRUE, UINT64_MAX);  // (its semaphore and command buffer free again)
    uint32_t img;
    VkResult r = sc_acquire(fast_acq[k], &img);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { g_need_recreate = true; return false; }
    if (r == VK_SUBOPTIMAL_KHR && !SC_PLANE) g_need_recreate = true;  // (this one still goes out)
    vkResetFences(g_vk.dev, 1, &fast_fence[k]);
    VkCommandBuffer cb = fast_cb[k];
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK_CHECK(vkBeginCommandBuffer(cb, &bi));
    vk_full_barrier(cb);  // (after the compose, submitted before)
    VkImage si_ = g_vk.sc_images[img];
    image_barrier(cb, si_, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    if (w->width == e.width && w->height == e.height) {
        VkImageCopy c = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                         .extent = {e.width, e.height, 1}};
        vkCmdCopyImage(cb, w->image, VK_IMAGE_LAYOUT_GENERAL, si_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
    } else {  // (composed before the window changed size)
        VkImageBlit bl = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int32_t)w->width, (int32_t)w->height, 1}},
                          .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {(int32_t)e.width, (int32_t)e.height, 1}}};
        vkCmdBlitImage(cb, w->image, VK_IMAGE_LAYOUT_GENERAL, si_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl, VK_FILTER_LINEAR);
    }
    bool stats = menu_stats_visible();
    if (stats) {
        image_barrier(cb, si_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        vk_begin_color_pass(cb, g_vk.sc_format, g_vk.sc_views[img], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            e, VK_ATTACHMENT_LOAD_OP_LOAD, NULL);
        VkViewport vp = {0, 0, (float)e.width, (float)e.height, 0, 1};
        VkRect2D sc = {{0, 0}, e};
        vkCmdSetViewport(cb, 0, 1, &vp);
        vkCmdSetScissor(cb, 0, 1, &sc);
        vk_queue_lock();
        menu_render((void *)cb, e.width, e.height);
        vk_queue_unlock();
        vk_end_color_pass(cb);
    }
    VkImageLayout lay = stats ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    // ODYSSEY_WINDOW_SHOT=<frame>[:<n>] (tests): what the first n presents from that frame on put into the window ->
    // build/window.png (n > 1: build/window_<i>.png), as a direct present does (backend_present_locked)
    static long ws_at = -1, ws_n;
    static int ws_i;
    if (ws_at < 0) {
        const char *ev = getenv("ODYSSEY_WINDOW_SHOT");
        ws_at = ev ? atol(ev) : 0;
        ws_n = ev && strchr(ev, ':') ? atol(strchr(ev, ':') + 1) : 1;
    }
    VkBuffer sbuf = VK_NULL_HANDLE;
    VmaAllocation smem = NULL;
    VmaAllocationInfo sinfo = {0};
    // (a test script's "frame:shot:<name>" - runtime/hle/input.c - asks for this present too)
    extern char g_window_shot_request[256];
    char req[256] = "";
    if (g_window_shot_request[0]) snprintf(req, sizeof req, "%s", g_window_shot_request), g_window_shot_request[0] = 0;
    if (req[0] || (ws_at && (long)total_frames + 1 >= ws_at && ws_i < ws_n)) {
        VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)e.width * e.height * 4,
                                  .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo aci = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                       .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        if (vmaCreateBuffer(g_vk.vma, &bci, &aci, &sbuf, &smem, &sinfo) == VK_SUCCESS) {
            image_barrier(cb, si_, lay, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            VkBufferImageCopy rg = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {e.width, e.height, 1}};
            vkCmdCopyImageToBuffer(cb, si_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, sbuf, 1, &rg);
            lay = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        } else sbuf = VK_NULL_HANDLE;
    }
    image_barrier(cb, si_, lay, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    VK_CHECK(vkEndCommandBuffer(cb));
    if (!done_sem[img]) done_sem[img] = binary_semaphore();
    VkCommandBufferSubmitInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
    VkSemaphoreSubmitInfo wt = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = fast_acq[k],
                                .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkSemaphoreSubmitInfo sg = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = done_sem[img],
                                .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = 1, .pWaitSemaphoreInfos = &wt,
                        .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbi, .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &sg};
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &done_sem[img],
                           .swapchainCount = 1, .pSwapchains = &g_vk.swapchain, .pImageIndices = &img};
    VkPresentIdKHR pid;
    uint64_t pidv = 0;
    vk_pacing_tag(&pi, &pid, &pidv);
    vk_queue_lock();
    VkResult sr = vkQueueSubmit2(g_vk.queue, 1, &si, fast_fence[k]);
    bool sent = sr == VK_SUCCESS && !atomic_load(&g_no_present);
    VkResult pr = sr != VK_SUCCESS ? sr : !sent ? VK_SUCCESS : sc_present(g_vk.queue, &pi);
    vk_queue_unlock();
    vk_pacing_presented(pidv, sent && (pr == VK_SUCCESS || pr == VK_SUBOPTIMAL_KHR));
    VK_CHECK(sr);
    static int log_gpu = -1;  // ODYSSEY_LOG_PRESENT_GPU=1: when its copy finished on the GPU, in the [display] log
    if (log_gpu < 0) log_gpu = getenv("ODYSSEY_LOG_PRESENT_GPU") != NULL;
    if (log_gpu && pidv) {
        vkWaitForFences(g_vk.dev, 1, &fast_fence[k], VK_TRUE, UINT64_MAX);
        vk_pacing_gpu_done(pidv, plat_now_ns());
    }
    if (pr == VK_ERROR_OUT_OF_DATE_KHR || (pr == VK_SUBOPTIMAL_KHR && !SC_PLANE)) g_need_recreate = true;
    if (sbuf) {
        vkWaitForFences(g_vk.dev, 1, &fast_fence[k], VK_TRUE, UINT64_MAX);
        uint8_t *px = sinfo.pMappedData;
        shot_to_rgba(px, e.width, e.height, NULL);
        char path[1024];
        if (req[0]) snprintf(path, sizeof path, "%s", req);
        else if (ws_n > 1) snprintf(path, sizeof path, "build/window_%02d.png", ws_i);
        else snprintf(path, sizeof path, "%s", getenv("ODYSSEY_WINDOW_SHOT_PATH") ? getenv("ODYSSEY_WINDOW_SHOT_PATH") : "build/window.png");
        vk_save_png(path, px, e.width, e.height);
        vmaDestroyBuffer(g_vk.vma, sbuf, smem);
        if (req[0]) return true;
        if (++ws_i == ws_n && getenv("ODYSSEY_EXIT_AFTER_SHOT")) { extern void sampler_flush(void); sampler_flush(); SL_TEST_EXIT(); fflush(stderr); _exit(0); }
    }
    return true;
}

extern __thread const char *g_lock_role;  // (exec.c: ODYSSEY_LOG_LOCKS)
static void *presenter_thread(void *arg) {
    (void)arg;
    g_lock_role = "presenter";
    plat_thread_realtime(0);  // (on time: the images' spacing is the point)
    for (;;) {
        pthread_mutex_lock(&pres_mx);
        while (!npjobs) pthread_cond_wait(&pres_cv, &pres_mx);
        PJob j = pjobs[0];
        memmove(pjobs, pjobs + 1, (size_t)--npjobs * sizeof pjobs[0]);
        pthread_mutex_unlock(&pres_mx);
        plat_sleep_until_ns(j.at);
        uint64_t t0 = plat_now_ns();
        present_lock();
        uint64_t t1 = plat_now_ns();
        bool stale = j.order <= g_present_order, fast = !stale && present_fast(j.img), slow = false;
        if (fast) g_present_order = j.order;
        present_unlock();
        if (!stale && !fast) {
            vk_render_lock();
            t1 = plat_now_ns();
            present_lock();
            if (j.order > g_present_order && present_full(j.img)) g_present_order = j.order, slow = true;
            present_unlock();
            vk_render_unlock();
        }
        if ((fast || slow) && getenv("ODYSSEY_LOG_PRESENTS")) {
            uint64_t t2 = plat_now_ns();
            LOG("[present] %.3f %s late %.2f lock %.2f%s\n", t2 / 1e6, j.what, ((int64_t)t2 - (int64_t)j.at) / 1e6, (t1 - t0) / 1e6,
                slow ? " slow" : "");
        }
    }
    return NULL;
}
static void presenter_queue(TexBackend *img, uint64_t at, uint64_t order, const char *what) {
    static bool started;
    if (!started) {
        started = true;
        pthread_t th;
        if (pthread_create(&th, NULL, presenter_thread, NULL) == 0) pthread_detach(th);
    }
    pthread_mutex_lock(&pres_mx);
    if (npjobs < 8) pjobs[npjobs++] = (PJob){.img = img, .at = at, .order = order, .what = what};
    pthread_cond_signal(&pres_cv);
    pthread_mutex_unlock(&pres_mx);
}

// The interpolation thread (runtime/nvn/interp.c): a frame's matching, its replay and the presents of its images run
// here. The game hands a frame over as soon as it is complete - its present call, before the wait for the vsync that
// paces it (backend_frame_done) - with its own image composed for the window; this thread matches it against the
// frames before (no locks), replays it with blended uniforms into the game's targets (the render lock; lists the game
// submits meanwhile wait for it - interp_wait_replay - so two frames' draws never interleave), composes the in-between
// too (the game's next frame may draw into the presented texture before the presenter shows it) and queues both: the
// in-between at a delay from the time the game's present is due - the recent replays' latest finish + 1.5 ms, at
// least half a game frame early (the game's own image never shows before its time) - and the game's image half a game
// frame after it: evenly spaced whatever a replay took. In busy views the game thread works ~5 ms of its 16.7 and
// waits for the vsync the rest; the matching and the replay (~7 ms with ~1700 draws) fit in that wait. Started after
// the present instead, they held up the game's next frame (~5 ms a frame): it missed vsyncs and the brake turned
// in-betweens off nearly everywhere.
typedef struct {
    InterpFrame *f;
    NvnTexture *t;          // the presented texture: the replay draws the in-between into it
    TexBackend *game;       // the game's own image (a window image, composed); NULL: the game thread presents it (matching only)
    float v[4], pv[8];
    uint64_t at, frame;     // when the game's present is due, and its number
    double period;          // the game's frame period (ns)
    uint32_t epoch;         // (textures.c g_tex_epoch) the frame's: its images' frame-start copies
} IJob;
static IJob ijobs[2];
static int nijobs, replay_pending;  // (ij_mx) handed-over frames whose replay hasn't run: the game's next lists wait
static int interp_pending;  // (ij_mx) handed-over frames not processed yet, replays included: a reboot waits for these
static pthread_mutex_t ij_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ij_cv = PTHREAD_COND_INITIALIZER, ij_done_cv = PTHREAD_COND_INITIALIZER;
static _Atomic uint64_t g_interp_waited_ns;  // (stats) the game's waits for a replay
static _Atomic int replay_waiters;  // game threads waiting for one now: the replay not started yet is left out

void interp_wait_replay(void) {
    if (!__atomic_load_n(&replay_pending, __ATOMIC_ACQUIRE)) return;
    uint64_t t0 = plat_now_ns();
    atomic_fetch_add(&replay_waiters, 1);
    pthread_mutex_lock(&ij_mx);
    while (replay_pending) pthread_cond_wait(&ij_done_cv, &ij_mx);
    pthread_mutex_unlock(&ij_mx);
    atomic_fetch_sub(&replay_waiters, 1);
    atomic_fetch_add(&g_interp_waited_ns, plat_now_ns() - t0);
}
bool interp_replay_busy(void) { return __atomic_load_n(&replay_pending, __ATOMIC_ACQUIRE) > 0; }  // (rqueue.c)
static void replay_done(void) {
    pthread_mutex_lock(&ij_mx);
    if (replay_pending) __atomic_store_n(&replay_pending, replay_pending - 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&ij_done_cv);
    pthread_mutex_unlock(&ij_mx);
}

static void *interp_thread(void *arg) {
    (void)arg;
    extern void renderer_interp_replay(void);
    g_lock_role = "interp";
    double done[64], delay = 0;  // when recent replays were done, from their frame's present (ns; < 0: before it)
    int nd = 0;
    uint64_t last_log = 0, njobs = 0, nskipped = 0;
    double done_sum = 0;
    // ODYSSEY_INTERP_SHOT=<frame>[:<n>] (tests, videos): the in-betweens before frames frame .. frame + n - 1 ->
    // build/frames/frame_<n>_mid.png (numbered as ODYSSEY_SHOT_AT numbers the frame it precedes); none is left out then
    const char *se = getenv("ODYSSEY_INTERP_SHOT");
    long shot = se ? atol(se) : 0, shot_n = se && strchr(se, ':') ? atol(strchr(se, ':') + 1) : 1;
    for (;;) {
        pthread_mutex_lock(&ij_mx);
        while (!nijobs) pthread_cond_wait(&ij_cv, &ij_mx);
        IJob j = ijobs[0];
        memmove(ijobs, ijobs + 1, (size_t)--nijobs * sizeof ijobs[0]);
        pthread_mutex_unlock(&ij_mx);
        bool blend = interp_frame_begin(j.f);
        if (j.game) {
            TexBackend *mid = NULL;
            // (the game's present is past and it already waits to draw its next frame - a busy scene, a cutscene: this
            // in-between is left out rather than cost the game its vsync; before the present only the game's other
            // threads can wait - a list of theirs, off the frame's path)
            bool waited = blend && !shot && atomic_load(&replay_waiters) > 0 && plat_now_ns() > j.at;
            nskipped += waited;
            if (blend && !waited && interp_replays_allowed(j.frame, total_frames) && interp_prepare(0.5f) && interp_replay_lock()) {
                extern uint32_t g_interp_replay_epoch;
                g_interp_replay_epoch = j.epoch;
                // ODYSSEY_INTERP_DEBUG=<n> (research): the replay making the in-between before frame n runs as a debug
                // frame - its draws logged ([draw]), with ODYSSEY_PROBE the texel's changes ([probe])
                static long dbg_replay = -2;
                if (dbg_replay == -2) { const char *e = getenv("ODYSSEY_INTERP_DEBUG"); dbg_replay = e ? atol(e) : -1; }
                extern bool g_debug_frame;
                bool dbg = dbg_replay >= 0 && (long)j.frame + 1 == dbg_replay;
                bool dbg_was = g_debug_frame;  // (the game's next frame may be one: ODYSSEY_DEBUG_FRAME)
                if (dbg) g_debug_frame = true, LOG("===== replay debug (in-between before %ld) =====\n", dbg_replay);
                renderer_interp_replay();
                if (dbg) g_debug_frame = dbg_was, LOG("===== replay debug end =====\n");
                interp_replay_unlock();
                vk_render_lock();
                extern TexBackend *vk_tex_replayed(NvnTexture *t);
                TexBackend *b = vk_tex_replayed(j.t);  // (textures.c: the replay drew into a twin of the window image)
                static TexBackend mids[3];
                static int mi;
                mid = &mids[mi = (mi + 1) % 3];
                if (shot && (long)j.frame + 1 >= shot && (long)j.frame + 1 < shot + shot_n) {
                    char path[256];
                    mkdir("build/frames", 0755);
                    snprintf(path, sizeof path, "build/frames/frame_%05llu_mid.png", (unsigned long long)j.frame + 1);
                    renderer_save_texture_tex(b, path);
                }
                if (!compose(mid, b, j.v, j.pv)) mid = NULL;
                vk_submit_extra(VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE);  // (the GPU starts on it)
                vk_render_unlock();
            } else {
                renderer_submit();  // (the game image's compose: on the GPU before the presenter's copy of it)
            }
            replay_done();
            double fin = (double)((int64_t)plat_now_ns() - (int64_t)j.at);
            done[nd++ % 64] = fin;
            done_sum += fin, njobs++;
            double w = -1e18;
            for (int i = 0; i < 64 && i < nd; i++) if (done[i] > w) w = done[i];
            // (up at once when a replay finished later; down slowly - a step back in the images' timeline is a stutter)
            double want = w + 1.5e6;
            if (want < -j.period / 2) want = -j.period / 2;
            if (want > 14e6) want = 14e6;
            delay = want > delay ? want : delay - fmin(delay - want, 0.05e6);
            int64_t due = (int64_t)j.at + (int64_t)delay;
            uint64_t order = 2 * (j.frame + 1);
            if (mid) presenter_queue(mid, (uint64_t)due, order - 1, "in-between");
            presenter_queue(j.game, (uint64_t)(due + (int64_t)(j.period / 2)), order, "game image");
        }
        interp_frame_rotate();
        interp_log_stats();
        uint64_t now = plat_now_ns();
        if (getenv("ODYSSEY_INTERP_LOG") && now - last_log > 2000000000ull && njobs) {
            LOG("[interp-thread] replays done %.1f ms after (- before) the game's present was due; in-betweens shown %.1f ms after it; "
                "the game waited %.2f ms a frame for replays; %llu left out for it\n", done_sum / njobs / 1e6, delay / 1e6,
                atomic_exchange(&g_interp_waited_ns, 0) / 1e6 / (double)njobs, (unsigned long long)nskipped);
            last_log = now, njobs = 0, done_sum = 0, nskipped = 0;
        }
        // (a reboot waits for this one: runtime/main.c's quiesce)
        pthread_mutex_lock(&ij_mx);
        interp_pending--;
        pthread_cond_broadcast(&ij_done_cv);
        pthread_mutex_unlock(&ij_mx);
    }
    return NULL;
}
// (game thread) a closed frame to the interpolation thread; false: its queue is full (the frame is the caller's to drop)
static bool interp_hand_over(const IJob *job) {
    static int started;  // 1: the thread runs; -1: it couldn't be made (no frame is handed over then)
    if (!started) {
        pthread_t th;
        started = pthread_create(&th, NULL, interp_thread, NULL) == 0 ? (pthread_detach(th), 1) : -1;
        if (started < 0) LOG("[interp] no interpolation thread; in-betweens off\n");
    }
    if (started < 0) return false;
    pthread_mutex_lock(&ij_mx);
    bool ok = nijobs < 2;
    if (ok) {
        ijobs[nijobs++] = *job;
        interp_pending++;
        if (job->game) __atomic_store_n(&replay_pending, replay_pending + 1, __ATOMIC_RELEASE);
        pthread_cond_signal(&ij_cv);
    }
    pthread_mutex_unlock(&ij_mx);
    return ok;
}

// Reboot (runtime/main.c's quiesce, before the renderer drops the guest heap): the interpolation thread reads the
// game's buffers while it matches a frame and replays it. No frame is handed over once the guest threads are stopped
// and the render queue is drained, so waiting for the ones queued and running is enough.
void interp_quiesce(void) {
    pthread_mutex_lock(&ij_mx);
    while (interp_pending > 0) pthread_cond_wait(&ij_done_cv, &ij_mx);
    pthread_mutex_unlock(&ij_mx);
}

// The game's frame: what is shown and how, decided once - when the game hands it over complete (backend_frame_done,
// before its vsync wait) or else at its present.
static struct {
    bool done;             // for frame `frame`
    uint64_t frame;
    bool skip, placed;     // not shown (a full-screen pass still building) / the window has a size
    float v[4], pv[8];     // where in the window (runtime/nvn/output_scale.c), the present pass's parameters
    TexBackend *b;         // the presented texture's image
    TexBackend *game_w;    // with in-betweens: the game's image composed for the window - the interpolation thread presents it
    TexBackend *game_img;  // (screenshots: ODYSSEY_SHOT_AT, ODYSSEY_SCREENSHOT_EVERY) a copy of the game's image - b gets the in-between
} fd;
static double game_period = 16.67e6;  // the game's frame period (present to present, smoothed): the images' spacing
static uint64_t brake_until;          // the brake (present_brake): no in-betweens before this frame

// Render scale + placement in the window: runtime/nvn/output_scale.c (Video tab "Internal resolution"), from the window
// image's size (vk_frame_begin remakes it when the window changed); no GPU timer here (-1): dynamic resolution goes by
// the frame time. The image is 16:9 (bars in other window shapes), or fills a wider window when "Aspect ratio" says so:
// the game widens its view by the factor in effect (runtime/hle/odyssey_wide.c; it takes the window's between game
// frames). ODYSSEY_WIDE_TEST=<f>[@<frame>]: that factor whatever the window (from that frame on: a change while playing).
static bool frame_placement(float v[4], float pv[8]) {
    {   // (Frame rate: Match display - settings.c) the display's refresh, now and then (the window may move)
        static unsigned n;
        if (!(n++ % 60)) g_display_hz = (int)(display_hz() + 0.5f);
    }
    double dw = g_vk.sc_extent.width, dh = g_vk.sc_extent.height;
    memset(v, 0, 4 * sizeof *v);
    memset(pv, 0, 8 * sizeof *pv);
    if (dw <= 0 || dh <= 0) return false;
    static double wide_test = -1;
    static long wide_from;
    if (wide_test < 0) {
        const char *e = getenv("ODYSSEY_WIDE_TEST");
        wide_test = e ? atof(e) : 0;
        wide_from = e && strchr(e, '@') ? atol(strchr(e, '@') + 1) : 0;
    }
    double win = (dw / dh) / (16.0 / 9.0);
    extern void odyssey_wide_want(float k);
    extern float odyssey_wide_shape(void);
    if (wide_test > 0) odyssey_wide_want((long)total_frames >= wide_from ? (float)wide_test : 1.0f);
    else {
        int a = g_settings.aspect >= 0 && g_settings.aspect < ASPECT_COUNT ? g_settings.aspect : ASPECT_16_9;
        double k = a == ASPECT_FILL ? (fabs(win - 1.0) > 0.005 ? win : 1.0) : ASPECT_K[a];
        // (a fixed shape within 3% of the window's is the window's: 21:9 is 64:27 = 2.37, a 3840x1600 screen 2.40 - the
        // picture was 3793 wide with bars at the sides, #93)
        if (a != ASPECT_FILL && fabs(k / win - 1.0) < 0.03) k = fabs(win - 1.0) > 0.005 ? win : 1.0;
        odyssey_wide_want((float)k);
    }
    OutScale os;
    output_scale(dw, dh, odyssey_wide_shape(), SDL_GetTicksNS() / 1e9, -1, &os);
    {   // (the mouse pointer in the game's menus: where the picture is - runtime/hle/input.c)
        extern void input_set_picture(double vx, double vy, double vw, double vh, double dw, double dh);
        input_set_picture(os.vx, os.vy, os.vw, os.vh, dw, dh);
    }
#ifndef __APPLE__  // (the temporal upscalers: every Vulkan build)
    // Only the automatic choices (Match display, 100%) let an upscaler's mode pick the input resolution - any picture
    // shape (the Steam Deck's 16:10): the targets' scale from the picture's size in the window. Not in handheld mode:
    // its scene is the 1280x720 corner of the 1600x900 window texture, which the upscalers don't take (yet) - a lower
    // resolution there would only be blurrier.
    double dlss_scale = vk_temporal_scale();
    // Apply the upscaler's per-axis scale (Quality 66.7%, Balanced 58.8%, Performance 50%, DLAA 100%) whenever
    // Internal resolution is Match display, 100%, or a fixed mode whose size equals the display picture (the menu
    // deduplicates fixed twins like 1440p on a 1440p screen onto 100%).
    bool at_display = g_settings.res_mode == RES_MATCH || g_settings.res_mode == RES_DISPLAY ||
                      (fabs(GAME_W * os.sx - os.vw) <= 2.0 && fabs(GAME_H * os.sy - os.vh) <= 2.0);
    if (at_display && dlss_scale && os.vh >= 480 && !settings_handheld()) {
        double rw = 0, rh = 0;
        vk_temporal_render_size(os.vw, os.vh, dlss_scale, &rw, &rh);
        os.sx = rw / GAME_W;
        os.sy = rh / GAME_H;
    }
#endif
    // (uv origin and size: the game's window crop - in handheld mode the 1280x720 corner of its window texture)
    extern void renderer_present_crop(float crop[4]);
    float crop[4];
    renderer_present_crop(crop);
    renderer_set_scale((float)os.sx, (float)os.sy);
    vk_overlay_resolution((unsigned)(GAME_W * os.sx + 0.5), (unsigned)(GAME_H * os.sy + 0.5), (unsigned)(os.vw + 0.5),
                          (unsigned)(os.vh + 0.5));  // (the performance overlay's "1600 x 900 -> 3840 x 2160")
    v[0] = (float)os.vx, v[1] = (float)os.vy, v[2] = (float)os.vw, v[3] = (float)os.vh;
    pv[0] = renderer_origin_lower_left() ? 1.0f : 0.0f;
    memcpy(pv + 4, crop, sizeof crop);
    memcpy(g_shot_crop, crop, sizeof crop);
    return true;
}

// (render lock) Frame interpolation (runtime/nvn/interp.c): the frame logged while its lists ran is closed and handed to
// the interpolation thread (above) - with its image when it makes in-betweens; ODYSSEY_INTERP=measure only matches it
// (stats). present_at: when its present is due (host ns).
static void frame_decide(NvnTexture *t, uint64_t present_at) {
    TexBackend *b = vk_tex(t, true);
    vk_end_pass();
    g_interp_present_frame = total_frames;
    int interp_want = odyssey_native_120_enabled() ? INTERP_OFF : interp_wanted();
#ifndef __APPLE__  // (the temporal upscalers: every Vulkan build)
    if (vk_temporal_enabled()) interp_want = INTERP_OFF;
#endif
    if (interp_want == INTERP_ON && total_frames < brake_until) interp_want = INTERP_OFF;
    // (in-betweens need a display at 90 Hz or more - ODYSSEY_INTERP=on: any; below, not even the logging)
    bool hz_ok = display_hz() >= 90 || getenv("ODYSSEY_INTERP");
    if (interp_want == INTERP_ON && !hz_ok) {
        static bool said;
        if (!said) { said = true; LOG("[interp] the display runs at %.0f Hz: no in-betweens (they need 90 Hz or more)\n", display_hz()); }
        interp_want = INTERP_OFF;
    }
    InterpFrame *closed = interp_frame_close(interp_want != INTERP_OFF, total_frames);
    extern bool renderer_take_frame_incomplete(void);
    fd.skip = renderer_take_frame_incomplete();  // (a full-screen pass still building: the window keeps the last frame)
    if (fd.skip && getenv("ODYSSEY_LOG_SHADER_TIME"))
        LOG("[shtime] frame %llu not shown (a full-screen pass is building)\n", (unsigned long long)total_frames);
    fd.placed = frame_placement(fd.v, fd.pv);
    fd.b = b;
    fd.game_w = fd.game_img = NULL;
    // With in-betweens the game's image is composed for the window now (the replay draws the in-between into b) and the
    // interpolation thread presents both; three of each, as the presenter may still show an earlier one.
    if (closed && interp_want == INTERP_ON && !fd.skip && fd.placed) {
        static TexBackend wins[3], hold[3];
        static int wi;
        TexBackend *w = &wins[wi = (wi + 1) % 3];
        if (compose(w, b, fd.v, fd.pv)) {
            if (getenv("ODYSSEY_SHOT_AT") || getenv("ODYSSEY_SCREENSHOT_EVERY")) {
                hold_make(b, &hold[wi]);
                image_copy(b, &hold[wi]);
                fd.game_img = &hold[wi];
            }
            extern uint32_t g_tex_epoch;
            IJob job = {.f = closed, .t = t, .game = w, .at = present_at, .frame = total_frames, .period = game_period, .epoch = g_tex_epoch};
            memcpy(job.v, fd.v, sizeof job.v);
            memcpy(job.pv, fd.pv, sizeof job.pv);
            if (interp_hand_over(&job)) fd.game_w = w, closed = NULL;
            else fd.game_img = NULL;
        }
    }
    if (closed) {  // (matching only - measure mode, a frame not shown - or the interpolation thread's queue was full)
        IJob job = {.f = closed, .frame = total_frames};
        if (!interp_hand_over(&job)) interp_frame_drop(closed);
    }
    fd.done = true, fd.frame = total_frames;
    extern uint32_t g_tex_epoch;
    g_tex_epoch++;  // (the next frame's lists: textures.c tracks their reads and first writes under the next number)
}

// (game thread) its frame is complete: the in-between starts while it waits for its present's vsync
void backend_frame_done(NvnTexture *t, uint64_t present_at) {
    vk_render_lock();
    frame_decide(t, present_at);
    vk_render_unlock();
}

// The game's frame period, and the brake: when the game misses its vsync too often with in-betweens - 12 of its last 120
// frames over 18 ms (a hitch counts once) - they pause (the game's own frames at full speed instead) for 2 s, longer
// each time in a row (up to 20 s), and come back; 30 s without: short pauses again. (A smoothed period over 17.4 ms was
// the rule: one late frame pushed it over - the game catching up right after it doesn't pull it back - and the brake
// held in-betweens off in busy views at 60 fps.)
static void present_brake(uint64_t now, bool interp) {
    static uint64_t last, last_brake;
    static uint8_t slow[120];
    static int n, nslow, backoff = 120;
    if (last && now > last) {
        double d = (double)(now - last);
        game_period += ((d < 8e6 ? 8e6 : d > 50e6 ? 50e6 : d) - game_period) * 0.05;
        static int shots = -1;  // (ODYSSEY_INTERP_SHOT: saving images makes frames late - no brake for the series)
        if (shots < 0) shots = getenv("ODYSSEY_INTERP_SHOT") != NULL;
        if (interp && !shots) {
            int k = n++ % 120;
            nslow += (d > 18e6) - slow[k];
            slow[k] = d > 18e6;
            if (nslow >= 12) {
                brake_until = total_frames + (uint64_t)backoff;
                LOG("[interp] the game missed its vsync in %d of its last %d frames with in-betweens: paused for %d frames\n",
                    nslow, n < 120 ? n : 120, backoff);
                backoff = backoff * 2 > 1200 ? 1200 : backoff * 2;
                memset(slow, 0, sizeof slow);
                n = nslow = 0;
                last_brake = total_frames;
            }
        }
    }
    last = now;
    if (backoff > 120 && total_frames > last_brake + 1800) backoff = 120;
}

// The native frame rate's brake (frame rates above 60: odyssey_120.c's extra draws). Where the game's code and the
// translation of its lists together take longer than a frame - the New Donk City power lines at 120 FPS: ~2,400 draws,
// ~14 ms of the game's code and ~9 ms of translation, back to back (the game waits for each frame's translation:
// nvnSyncWait) - the extra frames missed their time in bursts: 20-28 ms frames, 80-110 FPS, a stutter. When 12 of the
// last 120 frames take over 1.5x their period, the game plays at 60 for 2 s - an even 60 instead of an uneven 80-110 -
// longer each time in a row (up to 20 s), and 30 s without: short pauses again. Frames already at 60 (loads, scenes
// without extra-draw preparation) aren't counted. ODYSSEY_FRAME_BRAKE=1: on (off by default: on the power line the
// switches to 60 felt worse to the owner than the uneven frames).
static _Atomic uint64_t native_brake_until_ns;
bool vk_native_brake(void) { return plat_now_ns() < atomic_load(&native_brake_until_ns); }
static void native_brake(uint64_t now) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ODYSSEY_FRAME_BRAKE"); on = e && *e && atoi(e) != 0; }  // (off: owner, 2026-11-17 - dropping to 60 felt worse than the stutter)
    static uint64_t last, last_brake_ns;
    static uint8_t slow[120];
    static int n, nslow;
    static uint64_t backoff_ns = 2000000000ull;
    extern int odyssey_native_hz(void);
    int hz = odyssey_native_hz();
    uint64_t prev = last;
    last = now;
    if (!on || !prev || now <= prev || hz <= 60 || vk_native_brake()) return;
    double d = (double)(now - prev), period = 1e9 / hz;
    int k = n++ % 120;
    bool late = d > period * 1.5;
    nslow += late - slow[k];
    slow[k] = late;
    if (backoff_ns > 2000000000ull && now > last_brake_ns + 30000000000ull) backoff_ns = 2000000000ull;
    if (nslow >= 12) {
        atomic_store(&native_brake_until_ns, now + backoff_ns);
        LOG("[frame-rate] %d of the last %d frames took over %.1f ms: %d FPS for %.0f s\n", nslow, n < 120 ? n : 120,
            period * 1.5 / 1e6, 60, backoff_ns / 1e9);
        last_brake_ns = now;
        backoff_ns = backoff_ns * 2 > 20000000000ull ? 20000000000ull : backoff_ns * 2;
        memset(slow, 0, sizeof slow);
        n = nslow = 0;
    }
}

// Adaptive frame rate (settings.ini adaptive_frame_rate = 1, or ODYSSEY_RATE_CONTROL=1; off by default): above 60, when
// frames miss their time the game draws at the next lower step instead of unevenly - 240 -> 120 -> 60 on a 240 Hz
// display - and goes back up when there is room again. The steps: the rates below the chosen one that the display's
// refresh is a whole multiple of (each frame on screen equally long), and 60; ODYSSEY_RATE_TIERS=all: every rate
// (a variable refresh display). Gameplay stays at 60 throughout (odyssey_120.c: a rate change starts a new cadence).
//   down: the frame time's average (2% a frame, a frame counted as 3 periods at most) over 1.15 of the step's period
//         - under 104 FPS of 120; at 1.08 it left 120 for 60 at an average of 110 FPS -, at most every 2 s
//   up:   the game loop's own work (odyssey_120.c, without its waits) under 0.85 of the faster step's period, after 5 s
//         at the step - 10, 20 .. 60 s when the last climb fell back within 10 s (the work measure doesn't see a busy
//         GPU: this keeps it from going up and down), 5 s again after a minute without falling
// Frames over 100 ms (loads, the window in the background) and frames the game draws at 60 for its own reasons
// (loading, scenes without extra draws) aren't counted.
_Atomic uint64_t g_native_work_ns;
static _Atomic int rate_limit_hz;
int vk_rate_limit(void) { return atomic_load_explicit(&rate_limit_hz, memory_order_relaxed); }
static int rate_step(int from, int set, bool up) {
    static const int all[] = {240, 180, 165, 144, 120, 100, 90, 80, 72, 60};
    static int any = -1;
    if (any < 0) { const char *e = getenv("ODYSSEY_RATE_TIERS"); any = e && !strcmp(e, "all"); }
    int disp = g_display_hz, best = from;
    for (int i = 0; i < (int)(sizeof all / sizeof all[0]); i++) {
        int r = all[i];
        if (r > set || !(r == 60 || r == set || any || !disp || disp % r == 0)) continue;
        if (up ? r > from && (best == from || r < best) : r < from && (best == from || r > best)) best = r;
    }
    return best;
}
static void rate_control(uint64_t now) {
    static int env = -1;
    if (env < 0) { const char *e = getenv("ODYSSEY_RATE_CONTROL"); env = e && *e ? atoi(e) != 0 : 2; }
    static uint64_t last, dwell_until, last_up_ns, last_down_ns, up_dwell = 5000000000ull;
    static double avg_ms;
    static int tier, set_seen, nlog;
    uint64_t prev = last;
    last = now;
    int set = settings_game_hz();
    if (!(env == 2 ? g_settings.adaptive_fps : env) || set <= 60) {
        atomic_store(&rate_limit_hz, 0);
        tier = set_seen = 0;
        return;
    }
    if (set != set_seen) tier = set_seen = set, avg_ms = 0, dwell_until = now + 2000000000ull, atomic_store(&rate_limit_hz, 0);
    extern int odyssey_native_hz(void);
    if (!prev || now <= prev || now - prev > 100000000ull) return;
    if (odyssey_native_hz() != tier) {  // (the game at its own 60 meanwhile: the average starts again after it)
        avg_ms = 0;
        if (dwell_until < now + 1000000000ull) dwell_until = now + 1000000000ull;
        return;
    }
    // (a step above the display's refresh can't be shown faster than the display: judged by the display's period)
    int disp = g_display_hz, shown = disp > 0 && tier > disp ? disp : tier;
    double d = (double)(now - prev) / 1e6, period = 1000.0 / shown;
    if (d > period * 3) d = period * 3;  // (one long frame - a hitch - isn't a rate the game can't hold)
    avg_ms = avg_ms > 0 ? avg_ms + (d - avg_ms) * 0.02 : d;
    if (now < dwell_until) return;
    int to = tier;
    double work_ms = (double)atomic_load(&g_native_work_ns) / 1e6;
    if (avg_ms > period * 1.15) {
        to = rate_step(tier, set, false);
        if (to != tier) {
            if (last_up_ns && now - last_up_ns < 10000000000ull) up_dwell = up_dwell * 2 > 60000000000ull ? 60000000000ull : up_dwell * 2;
            last_down_ns = now;
            dwell_until = now + 2000000000ull;
        }
    } else if (tier < set && now > last_down_ns + up_dwell) {
        int up = rate_step(tier, set, true);
        // (not to a step the display can't show any faster than this one)
        if (up != tier && !(disp > 0 && tier >= disp) && work_ms > 0 && work_ms < 1000.0 / up * 0.85)
            to = up, last_up_ns = now, dwell_until = now + 2000000000ull;
    }
    if (last_down_ns && now > last_down_ns + 60000000000ull) up_dwell = 5000000000ull;
    if (to == tier) return;
    if (nlog++ < 200)
        LOG("[frame-rate] adaptive: %d -> %d FPS (frames %.1f ms on average, the game loop's work %.1f ms; chosen %d)\n", tier, to,
            avg_ms, work_ms, set);
    tier = to;
    avg_ms = 0;
    atomic_store(&rate_limit_hz, to < set ? to : 0);
}

static void backend_present_locked(NvnTexture *t, bool handed);
void backend_present(NvnTexture *t) {
    plat_heap_check("present");
    // (a frame the interpolation thread presents needs no render lock here: its replay may hold it, and the game's
    // next frame starts without waiting for that - lists it submits meanwhile wait, interp_wait_replay)
    bool handed = fd.done && fd.frame == total_frames && fd.game_w;
    if (!handed) vk_render_lock();
    backend_present_locked(t, handed);
    if (!handed) { extern void vk_tex_prefetch(void); vk_tex_prefetch(); }
    if (!handed) vk_astc_gpu_check_run();  // (ODYSSEY_ASTC_CHECK only)
    if (!handed) vk_render_unlock();
}
static void backend_present_locked(NvnTexture *t, bool handed) {
    extern void debug_tex_trace(const char *what);
    if (!handed) debug_tex_trace("present");  // (ODYSSEY_TEX_TRACE: exec.c)
    g_last_presented = t;
    uint64_t present_ns = plat_now_ns();
    if (!handed) {
        vk_tex(t, true);
        vk_end_pass();
        if (!fd.done || fd.frame != total_frames) frame_decide(t, present_ns);
    }
    fd.done = false;
    TexBackend *b = fd.b, *game_img = fd.game_img;
    b->presented = true;
    present_brake(present_ns, fd.game_w != NULL);
    native_brake(present_ns);
    { extern void vk_stall_watch_start(void); vk_stall_watch_start(); }
    rate_control(present_ns);
    static const float black[4] = {0, 0, 0, 1};
    uint64_t t0 = SDL_GetTicksNS();
    pcache_autosave();
    float v[4], pv[8];
    memcpy(v, fd.v, sizeof v);
    memcpy(pv, fd.pv, sizeof pv);
    {   // ODYSSEY_TEST_REMAKE_AT=<frame>[,<frame>...] (tests): the swapchain remade there, as a VSync change does;
        // ODYSSEY_TEST_FG_OFF_AT=<frame>: frame generation turned off there (the setting), on again 300 frames later
        static const char *ra = (const char *)1, *fo = (const char *)1;
        if (ra == (const char *)1) ra = getenv("ODYSSEY_TEST_REMAKE_AT"), fo = getenv("ODYSSEY_TEST_FG_OFF_AT");
        for (const char *p = ra; p && *p;) {
            long at = strtol(p, (char **)&p, 10);
            if (at == (long)total_frames) { LOG("[test] swapchain remake at frame %ld\n", at); g_need_recreate = true; }
            if (*p == ',') p++; else break;
        }
        if (fo && (atol(fo) == (long)total_frames || atol(fo) + 300 == (long)total_frames)) {
            g_settings.frame_gen = atol(fo) != (long)total_frames ? FG_FSR : FG_OFF;
            LOG("[test] frame generation %s at frame %llu\n", g_settings.frame_gen ? "on" : "off", (unsigned long long)total_frames);
            g_need_recreate = true;
        }
    }
    static long menu_at = -1;  // ODYSSEY_MENU_AT=<frame> (tests): the menu opens there
    if (menu_at < 0) menu_at = getenv("ODYSSEY_MENU_AT") ? atol(getenv("ODYSSEY_MENU_AT")) : 0;
    if (menu_at && (long)total_frames + 1 == menu_at) { extern void menu_test_open(void); menu_test_open(); }
    bool have = false, async_done = false;
    // The present on the presenter thread (ODYSSEY_ASYNC_PRESENT=1/0; on by default on Linux): the window's picture is
    // composed here into an image of its own and submitted, and the presenter thread acquires a window image, copies it
    // in (with the FPS counter / performance overlay) and presents it - off the render thread. On the Steam Deck the
    // acquire and the present took ~4.5 ms each there (waits in the window system, not the GPU): ~9 ms of every frame
    // in which the render thread couldn't run the next one's lists, 41 FPS in Bonneton's town instead of 60. With the
    // menu open (its input and fonts go with the render lock) or a debug frame (F9): the direct way below.
    static int async_present = -1;
    if (async_present < 0) {
        const char *e = getenv("ODYSSEY_ASYNC_PRESENT");
#ifdef __linux__
        async_present = !e || atoi(e) != 0;
#else
        async_present = e && atoi(e) != 0;
#endif
        if (async_present) LOG("[vk] presents on their own thread (ODYSSEY_ASYNC_PRESENT=0: on the render thread)\n");
    }
    extern bool g_debug_frame;
    if (async_present && !handed && !fd.game_w && !fd.skip && fd.placed && menu_overlay_lockfree() && !g_debug_frame) {
        static TexBackend aw[4];  // (four: the presenter may still be copying an earlier one)
        static int ai;
        TexBackend *w = &aw[ai = (ai + 1) % 4];
        if (compose(w, b, v, pv)) {
            renderer_submit();
            presenter_queue(w, plat_now_ns(), 2 * (total_frames + 1), "game image (async)");
            async_done = true;
        }
    }
    if (!async_done && !fd.game_w && !fd.skip && fd.placed) {
        have = vk_frame_begin(black);
        uint64_t nd = SDL_GetTicksNS() - t0;
        if (nd > 30000000) {
            static int warned;
            if (warned++ < 20) LOG("[vk] acquire blocked %llums\n", (unsigned long long)(nd / 1000000));
        }
    }
    if (have) {
        VkCommandBuffer cb = vk_cmd();
        vk_checkpoint(cb, "present draw %p %ux%u -> window %.0fx%.0f", (void *)b->image, b->width, b->height, v[2], v[3]);
        g_present_out = g_vk.sc_hdr ? 1 : 0;
        {   // (the settings menu open: it covers the whole window but its live picture, drawn below from the same
            // finished picture - the picture's draw across the window would only be painted over; skipped, its
            // post-processing still made for the live picture. owner 2026-11-23)
            extern bool menu_live_picture_px(float r[4]);
            extern bool g_present_hidden;
            float lp[4];
            g_present_hidden = menu_live_picture_px(lp) && lp[2] > lp[0] + 4 && lp[3] > lp[1] + 4;
            vk_present_draw(cb, b, v[0], v[1], v[2], v[3], pv);
            g_present_hidden = false;
        }
        g_picture_aspect = v[3] > 0 ? v[2] / v[3] : 0;
        {   // the settings menu's live picture (branch menu-odyssey-look): the game's picture - as placed in the window,
            // without the window's bars - smaller, filling the rectangle the menu leaves open in its shape (16:9, or
            // 21:9 with Aspect ratio Fill on an ultrawide screen)
            extern bool menu_live_picture_px(float r[4]);
            extern void vk_present_draw_again(VkCommandBuffer cb, float vx, float vy, float vw, float vh);
            float h[4];
            if (menu_live_picture_px(h) && h[2] > h[0] + 4 && h[3] > h[1] + 4 && g_vk.sc_extent.width && g_vk.sc_extent.height) {
                VkClearAttachment ca = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = 0,
                                        .clearValue.color.float32 = {0, 0, 0, 1}};
                int32_t x0 = (int32_t)fmaxf(0, h[0]), y0 = (int32_t)fmaxf(0, h[1]);
                uint32_t x1 = (uint32_t)fminf(h[2], (float)g_vk.sc_extent.width), y1 = (uint32_t)fminf(h[3], (float)g_vk.sc_extent.height);
                if (x1 > (uint32_t)x0 && y1 > (uint32_t)y0) {
                    VkClearRect cr = {.rect = {{x0, y0}, {x1 - x0, y1 - y0}}, .baseArrayLayer = 0, .layerCount = 1};
                    vkCmdClearAttachments(cb, 1, &ca, 1, &cr);
                    vk_present_draw_again(cb, h[0], h[1], h[2] - h[0], h[3] - h[1]);
                }
            }
        }
        vk_checkpoint(cb, "menu overlay");
        vk_queue_lock();  // (ImGui's first frame uploads its fonts through the queue)
        overlay_draw(cb);
        vk_queue_unlock();
        static long win_shot = -1, shot_count = 1, shot_index;
        if (win_shot < 0) {
            const char *spec = getenv("ODYSSEY_WINDOW_SHOT");
            win_shot = 0;
            if (spec) sscanf(spec, "%ld:%ld", &win_shot, &shot_count);
        }
        bool shot = win_shot && (long)total_frames + 1 >= win_shot && shot_index < shot_count;
        char shot_path[1024];
        if (shot) {
            if (shot_count == 1) snprintf(shot_path, sizeof shot_path, "%s",
                getenv("ODYSSEY_WINDOW_SHOT_PATH") ? getenv("ODYSSEY_WINDOW_SHOT_PATH") : "build/window.png");
            else snprintf(shot_path, sizeof shot_path, "build/window_%02ld.png", shot_index);
            shot_index++;
        }
        {   // (a test script's "frame:shot:<name>": runtime/hle/input.c)
            extern char g_window_shot_request[256];
            if (!shot && g_window_shot_request[0]) {
                snprintf(shot_path, sizeof shot_path, "%s", g_window_shot_request);
                g_window_shot_request[0] = 0;
                shot = true;
            }
        }
        extern bool g_debug_frame;
        if (g_debug_frame && !shot) {  // (a debug frame, F9: the window as shown, next to its passes and probe lines)
            snprintf(shot_path, sizeof shot_path, "build/debug_window.png");
            shot = true;
        }
        g_present_order = 2 * (total_frames + 1);  // (the present lock: vk_frame_begin's, until vk_frame_end)
        vk_frame_end(shot ? shot_path : NULL);
        if (getenv("ODYSSEY_LOG_PRESENTS")) LOG("[present] %.3f game image (direct)\n", plat_now_ns() / 1e6);
        if (shot && shot_index == shot_count && getenv("ODYSSEY_EXIT_AFTER_SHOT")) { extern void sampler_flush(void); sampler_flush(); SL_TEST_EXIT(); fflush(stderr); _exit(0); }
    } else if (!handed && !async_done) {  // (an async present submitted already)
        renderer_submit();
    }
    odyssey_pose_render_frame(NULL);
    extern void vk_prof_frame(uint64_t frame, uint64_t present_ns);
    vk_prof_frame(total_frames, SDL_GetTicksNS() - t0);
    frames++;
    if (fd.skip) held_frames++;
    total_frames++;
    g_frame_counter++;
    extern void vk_pace_frame(void);
    vk_pace_frame();  // (exec.c: the game's 30 fps mode when frames don't fit 60)
    extern void input_frame(uint64_t frame);
    input_frame(total_frames);
    static long slow_ms = -1;
    if (slow_ms < 0) slow_ms = getenv("ODYSSEY_SLOW_FRAME_MS") ? atol(getenv("ODYSSEY_SLOW_FRAME_MS")) : 0;
    static long slow_until = -1;  // ODYSSEY_SLOW_FRAME_UNTIL=<frame>: the stall ends there (frame pacing recovery tests)
    if (slow_until < 0) slow_until = getenv("ODYSSEY_SLOW_FRAME_UNTIL") ? atol(getenv("ODYSSEY_SLOW_FRAME_UNTIL")) : 0;
    if (slow_ms > 0 && total_frames > 2600 && (!slow_until || (long)total_frames < slow_until)) SDL_Delay((Uint32)slow_ms);
    extern void fnprof_frame(uint64_t frame);
    fnprof_frame(total_frames);
    extern void reboot_test_frame(uint64_t frame);  // runtime/main.c (ODYSSEY_REBOOT_AT)
    reboot_test_frame(total_frames);
    static long shot_every = -1;
    if (shot_every < 0) { const char *e = getenv("ODYSSEY_SCREENSHOT_EVERY"); shot_every = e ? atol(e) : 0; }
    extern bool g_debug_frame;
    static long debug_at = -1;
    if (debug_at < 0) { const char *e = getenv("ODYSSEY_DEBUG_FRAME"); debug_at = e ? atol(e) : 0; }
    extern volatile int g_debug_frame_request;
    if (g_debug_frame_request) { g_debug_frame_request = 0; debug_at = (long)total_frames + 1; }
    // ODYSSEY_DEBUG_FRAMES=<n> (with ODYSSEY_DEBUG_FRAME / F9): dump n consecutive frames (build/pass_<frame>_NNN.png)
    static long debug_n = -1;
    if (debug_n < 0) { const char *e = getenv("ODYSSEY_DEBUG_FRAMES"); debug_n = e && atol(e) > 1 ? atol(e) : 1; }
    g_debug_frame = debug_at && total_frames >= (uint64_t)debug_at && total_frames < (uint64_t)debug_at + (uint64_t)debug_n;
    {   // ODYSSEY_GPUPROF_AT=<frame>[,<frame>...]: GPU time per pass of those frames ("[gpuprof]" in the log)
        extern bool g_gpuprof_frame;
        extern void vk_gpuprof_report(void);
        if (g_gpuprof_frame) { g_gpuprof_frame = false; vk_gpuprof_report(); }
        extern bool g_gpuprof_next;
        if (g_gpuprof_next) { g_gpuprof_next = false; g_gpuprof_frame = true; }
        const char *e = getenv("ODYSSEY_GPUPROF_AT");
        for (const char *p = e; p && *p;) {
            long at = strtol(p, (char **)&p, 10);
            if (at == (long)total_frames) { g_gpuprof_frame = true; break; }
            if (*p == ',') p++; else break;
        }
    }
    if (g_debug_frame) LOG("===== debug frame %llu =====\n", (unsigned long long)total_frames);
    {   // ODYSSEY_SHOT_AT=<frame>,<frame>,... (ascending): the game image at those frames -> build/frames/frame_N.png
        static const char *next;
        static int init;
        if (!init) { init = 1; next = getenv("ODYSSEY_SHOT_AT"); if (next) mkdir("build/frames", 0755); }
        while (next && *next) {
            long at = strtol(next, (char **)&next, 10);
            if ((long)total_frames < at) { while (next > getenv("ODYSSEY_SHOT_AT") && next[-1] != ',') next--; break; }
            if ((long)total_frames == at) {
                char path[256];
                snprintf(path, sizeof path, "build/frames/frame_%05llu.png", (unsigned long long)total_frames);
                vk_render_lock();  // (a frame the interpolation thread presents comes here without it)
                renderer_save_texture_tex(game_img ? game_img : b, path);
                vk_render_unlock();
            }
            if (*next == ',') next++;
        }
    }
    static long shot_from = -1;
    if (shot_from < 0) { const char *e = getenv("ODYSSEY_SCREENSHOT_FROM"); shot_from = e ? atol(e) : 0; }
    if (shot_every && total_frames % shot_every == 0 && (long)total_frames >= shot_from) {
        char path[256];
        if (shot_from) mkdir("build/frames", 0755);
        snprintf(path, sizeof path, shot_from ? "build/frames/frame_%05llu.png" : "build/frame_%05llu.png",
                 (unsigned long long)total_frames);
        vk_render_lock();  // (a frame the interpolation thread presents comes here without it)
        renderer_save_texture_tex(game_img ? game_img : b, path);
        vk_render_unlock();
        // a series (SCREENSHOT_FROM) runs on until ODYSSEY_WINDOW_SHOT exits
        if (getenv("ODYSSEY_EXIT_AFTER_SHOT") && !shot_from) { extern void sampler_flush(void); sampler_flush(); SL_TEST_EXIT(); fflush(stderr); _exit(0); }
    }
    double now = SDL_GetTicks() / 1000.0;
    static double fps_iv = -1, prev_present, max_gap;
    if (fps_iv < 0) fps_iv = getenv("ODYSSEY_FPS_INTERVAL") ? atof(getenv("ODYSSEY_FPS_INTERVAL")) : 2.0;
    if (prev_present > 0 && now - prev_present > max_gap) max_gap = now - prev_present;
    {   // ODYSSEY_LOG_SLOW_FRAMES=<ms>: each present gap longer than that (hitches; next to [shtime] lines)
        static double slow = -2;
        if (slow == -2) slow = getenv("ODYSSEY_LOG_SLOW_FRAMES") ? atof(getenv("ODYSSEY_LOG_SLOW_FRAMES")) : -1;
        if (slow >= 0 && prev_present > 0 && (now - prev_present) * 1000.0 >= slow)
            LOG("[slow] frame %llu: %.0f ms since the last present\n", (unsigned long long)total_frames, (now - prev_present) * 1000.0);
    }
    prev_present = now;
    if (now - last_fps_time >= fps_iv) {
        if (held_frames)
            LOG("[vk] shader builds held %llu of %llu frames through frame %llu\n",
                (unsigned long long)held_frames, (unsigned long long)frames, (unsigned long long)total_frames);
        if (last_fps_time > 0) {  // ("level -": the field the log tools expect)
            uint64_t st0 = plat_now_ns();
            const char *stats = renderer_stats();
            uint64_t st1 = plat_now_ns();
            // (one write: stderr is unbuffered, and a log redirected to a pipe or file by another program took each
            // character of this long line as a write of its own - 60 ms every 2 s on the presenting thread)
            char line[2048];
            int ln = snprintf(line, sizeof line, "[vk] t=%.1f frame %llu %.1f fps max %.0fms level - (%s)\n", now,
                              (unsigned long long)total_frames, frames / (now - last_fps_time), max_gap * 1000.0, stats);
            if (ln > 0) fwrite(line, 1, ln < (int)sizeof line ? (size_t)ln : sizeof line - 1, stderr);
            {   // A plain status line a minute (players' logs: where, how smooth, how much memory - at a glance)
                static double minute_t0, minute_low = 1e9, minute_worst;
                static uint64_t minute_f0;
                double fps = frames / (now - last_fps_time);
                if (fps < minute_low) minute_low = fps;
                if (max_gap > minute_worst) minute_worst = max_gap;
                if (!minute_t0) minute_t0 = now, minute_f0 = total_frames;
                if (now - minute_t0 >= 60.0) {
                    extern const char *odyssey_stage_name(void);
                    extern void vk_cached_ram_bytes(uint64_t *priv_out, uint64_t *res_out);
                    uint64_t rpriv = 0, rres = 0;
                    vk_cached_ram_bytes(&rpriv, &rres);
                    LOG("[status] %.0f min: %s, %.1f FPS (lowest 2 s: %.1f), worst frame %.0f ms, memory %.1f GB in RAM, "
                        "%.1f GB committed\n", now / 60.0, odyssey_stage_name(), (total_frames - minute_f0) / (now - minute_t0),
                        minute_low, minute_worst * 1000.0, rres / 1073741824.0, rpriv / 1073741824.0);
                    minute_t0 = now, minute_f0 = total_frames, minute_low = 1e9, minute_worst = 0;
                }
            }
            uint64_t st2 = plat_now_ns();
            if (st2 - st0 > 5000000ull) {  // (the stats line itself: memory queries, the log write)
                static int nlog;
                if (nlog++ < 10) LOG("[vk] that stats line took %.1f ms (%.1f ms to gather)\n", (st2 - st0) / 1e6, (st1 - st0) / 1e6);
            }
        }
        max_gap = 0;
        frames = held_frames = 0;
        last_fps_time = now;
    }
}

// ================================================================== UI thread
void vk_exec_init(void);

// exit() from any thread: let the GPU finish, keep the pipeline cache, then end the process without the DLL
// teardown (driver / validation-layer threads can stall it for minutes while the game's threads still run).
static void quick_exit_handler(void) {
#ifdef _WIN32
    input_haptics_shutdown();
#endif
    static int trace = -1;
    if (trace < 0) trace = getenv("ODYSSEY_VK_TRACE") != NULL;
    { extern void sampler_flush(void); sampler_flush(); }  // (a sampling session still going: written out)
    { extern void vk_census_report(void); if (!g_vk.headless) vk_census_report(); }
    vk_validation_summary();  // (ODYSSEY_VK_VALIDATION: the distinct messages)
    if (trace) LOG("[vk] exit: waiting for the GPU\n");
    if (g_vk.dev) {
        vk_fg_wait();
        vk_queue_lock();
        device_wait_idle();
        vk_queue_unlock();
        // (NVIDIA Streamline is NOT shut down here: the render thread still calls its Reflex / latency markers each
        // frame, and slShutdown unloads those plugins - the next call jumped into freed code, a crash at every quit
        // with DLSS frame generation on, issue #70. Nothing needs it: plat_terminate below ends every thread at once
        // without the DLL teardown, the device is never destroyed.)
        if (trace) LOG("[vk] exit: saving the pipeline cache\n");
        vk_pipeline_cache_save();
        vk_pipeline_recipes_save();
        extern void vk_drawn_programs_save(void);
        vk_drawn_programs_save();
    }
    vk_start_ok();
    if (trace) LOG("[vk] exit: terminating\n");
    fflush(stdout);
    fflush(stderr);
#if defined(_WIN32) || defined(__linux__)
    plat_terminate();
#endif
}

// Quitting: the quick exit above first, not exit()'s other handlers. exit() runs the handlers registered after ours
// first - the Vulkan layers' (Steam's fossilize layer on a Steam Deck) tore down their state while the shader workers
// still called through them: a crash at every quit there ("signal 11 accessing 0x18" in libVkLayer_steam_fossilize,
// then std::system_error). The game's own quit requests and the window's close button come here.
void vk_exit_now(void) {
    quick_exit_handler();  // (ends the process on Windows and Linux)
    exit(0);
}

void ui_window_init(void) {
    if (window) return;
    atexit(quick_exit_handler);
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    settings_load();
    if (!plat_configure_mode()) updater_auto_check();  // (in the background; the menu's Updates page shows it)
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) FATAL("SDL_Init: %s\n", SDL_GetError());
    int win_w = 1280, win_h = plat_configure_mode() ? 800 : 720;
    if (getenv("ODYSSEY_WINDOW")) sscanf(getenv("ODYSSEY_WINDOW"), "%dx%d", &win_w, &win_h);
    SDL_WindowFlags wflags = SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (getenv("ODYSSEY_HIDDEN")) wflags |= SDL_WINDOW_HIDDEN;
    {   // scripted test runs (user input ignored: runtime/hle/input.c input_user_blocked) open without taking the
        // keyboard focus from whatever the player is doing
        const char *v = getenv("ODYSSEY_NO_USER_INPUT");
        bool scripted = v ? atoi(v) != 0 : (getenv("ODYSSEY_INPUT") || getenv("ODYSSEY_DOORJUMP_TEST") || getenv("ODYSSEY_PLACE") ||
                                            getenv("ODYSSEY_HOST_INPUT") || getenv("ODYSSEY_BIND_TEST"));
        if (scripted) SDL_SetHint(SDL_HINT_WINDOW_ACTIVATE_WHEN_SHOWN, "0");
    }
    window = SDL_CreateWindow(RT_APP_NAME, win_w, win_h, wflags);
    if (!window) FATAL("SDL_CreateWindow: %s\n", SDL_GetError());
    rt_window_icon(window);
    // the Fullscreen setting applies from the first frame on; test windows stay windows
    // (the configuration program: a window of its own, whatever the game's window setting)
    if (!getenv("ODYSSEY_WINDOW") && !getenv("ODYSSEY_HIDDEN") && !plat_configure_mode()) menu_apply_window_requests(window);
    create_instance();
    bool surface = false;
#ifdef _WIN32
    if (vk_sl_active()) {
        PFN_vkCreateWin32SurfaceKHR p = (PFN_vkCreateWin32SurfaceKHR)vk_sl_instance_proc(g_vk.inst, "vkCreateWin32SurfaceKHR");
        HWND hwnd = (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
        VkWin32SurfaceCreateInfoKHR si = {.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
                                          .hinstance = GetModuleHandleW(NULL), .hwnd = hwnd};
        surface = p && hwnd && p(g_vk.inst, &si, NULL, &g_vk.surface) == VK_SUCCESS;
    }
#endif
    if (!surface && !SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface)) FATAL("SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
    pick_device();
    create_device();
#ifdef _WIN32
    {   // NVIDIA NGX's start (the DLSS check) takes ~1.7 s of every start (RTX 4090, 2026-11-16): on a thread of its own,
        // the game starts meanwhile - DLSS becomes available when it is done (vk_temporal_enabled reads its flag).
        // ODYSSEY_DLSS_PROBE_SYNC=1: before the game, as before.
        static pthread_t probe;
        if (getenv("ODYSSEY_DLSS_PROBE_SYNC") || pthread_create(&probe, NULL, vk_dlss_probe_thread, NULL))
            vk_dlss_probe_run();
        else pthread_detach(probe);
    }
    vk_astc_gpu_selftest();  // (ODYSSEY_ASTC_SELFTEST only: the GPU and CPU ASTC decoders on random blocks)
    {
        extern void vk_fsr3_init(void);
        static pthread_t fsr_probe;
        if (getenv("ODYSSEY_FSR3_PROBE_SYNC") ||
            pthread_create(&fsr_probe, NULL, (void *(*)(void *))vk_fsr3_init, NULL))
            vk_fsr3_init();
        else pthread_detach(fsr_probe);
    }
#endif
    create_swapchain();
    vk_exec_init();
    vk_shaders_init();
    if (!plat_configure_mode()) {  // (the configuration program draws no game: nothing to warm up)
        vk_shader_cache_migrate();  // (cache/spirv into cache/shaders.pack, in the background)
        // A shader preparation due: the start page prepares, then the game starts again in a new process (setup.mm
        // restart_after_prep) - a warm-up here was for nothing, and on Windows this process waits for the new one with
        // all it built: #206, a second "Super Odyssey PC Recomp" holding 3.2 GB beside the game (1,042 pipelines and
        // 757 libraries, 51 s of compiles before the page showed). It waits for vk_prepare_before_start: run there
        // if the game goes on in this process (Later, or no restart). ODYSSEY_PREWARM_BEFORE_PREP=1: at once, as before.
        if (prep_due_at_start && !getenv("ODYSSEY_PREWARM_BEFORE_PREP")) {
            prewarm_held = true;
            LOG("[vk] warm-up held: a shader preparation is due (it runs if the game goes on in this process)\n");
        } else vk_pipeline_prewarm(!recovering_pipeline_cache);
    }
    vk_start_ok();
}

SDL_Window *ui_window(void) { return window; }

// Show the progress of a full shader preparation round. Closing the window leaves the cache entries already saved.
static int prep_run(SDL_Renderer *r, uint64_t t0, const char *pass, const char *log) {
    char exe[1024];
    if (!plat_exe_path(exe, sizeof exe)) return -2;
    const char *argv[] = {exe, "--prepare-shaders", pass, "--data-root", rt_data_root(), NULL};
    PlatProc pr = plat_spawn(argv, log, true);
    if (!pr) { LOG("[prep] the preparation's process didn't start\n"); return -2; }
    int code = -1, done = 0, total = 0, phase = !strcmp(pass, "recorded") ? 2 : 1;
    while ((code = plat_proc_wait(pr, false)) < 0) {
        SDL_Event ev;
        bool skip = false;
        while (SDL_PollEvent(&ev)) skip |= ev.type == SDL_EVENT_QUIT || ev.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED;
        if (skip) { plat_proc_kill(pr); LOG("[prep] skipped (window closed)\n"); return -1; }
        FILE *f = fopen("cache/prepare.progress", "r");
        if (f) { int d = 0, n = 0, ph = 1; if (fscanf(f, "%d %d %d", &d, &n, &ph) >= 2 && n > 0) done = d, total = n, phase = ph; fclose(f); }
        if (r) {
            float sec = (float)((plat_now_ns() - t0) / 1e9);
            const char *phase_text = phase == 0 ? "Translating shaders" :
                                     phase == 2 ? "Compiling pipelines" : "Compiling shaders";
            extern void prep_window_draw(SDL_Renderer *r, const char *phase, int done, int total, float sec);
            prep_window_draw(r, phase_text, done, total, sec);  // (the menu's look and font: runtime/ui/prep_window.mm)
            static const char *shot = (const char *)1;  // (test, ODYSSEY_PREP_SHOT=<file>: the window as a BMP, once)
            if (shot == (const char *)1) shot = getenv("ODYSSEY_PREP_SHOT");
            if (shot && done > 0) {
                SDL_Surface *s = SDL_RenderReadPixels(r, NULL);
                bool saved = s && SDL_SaveBMP(s, shot);
                LOG("[prep] window shot %s: %s\n", shot, saved ? "saved" : SDL_GetError());
                if (s) SDL_DestroySurface(s);
                shot = NULL;
            }
            SDL_RenderPresent(r);
        }
        SDL_Delay(50);
    }
    LOG("[prep] %s: %d of %d (exit %d)\n", pass, done, total, code);
    return code;
}

// The menu's Compile shaders (Video, Shaders): a full pass at the next start, asked for by this file
#define PREPARE_REQUEST "cache/prepare.request"
bool vk_prepare_requested(void) {
    struct stat st;
    return stat(PREPARE_REQUEST, &st) == 0;
}
void vk_prepare_request(bool on) {
    if (!on) { remove(PREPARE_REQUEST); return; }
    mkdir("cache", 0755);
    FILE *f = fopen(PREPARE_REQUEST, "w");
    if (f) { fprintf(f, "compile all shaders at the next start (the menu's Compile shaders)\n"); fclose(f); }
    LOG("[prep] full shader preparation %s for the next start\n", f ? "requested" : "could not be requested");
}

// Do a full pass on a fresh profile. On later starts the existing cache is reused, even after an interrupted
// preparation or a new executable. ODYSSEY_PRECOMPILE=1 opts into a full pass once per executable; the menu's
// Compile shaders (cache/prepare.request) into one at the next start, whatever was done before.
// Whether this start has a full preparation due (vk_prepare_before_start's checks, without doing it): the configuration
// page (runtime/ui/setup.mm) asks the player then and runs it on its own page, with a progress bar.
static bool g_prepare_skipped;  // (the player said Later: not this start)
// What a prepared cache was made for: the GPU, its driver and what makes the shaders (the PREPARED_MARK's second
// line). A driver update makes the driver refuse the saved pipeline binaries, and a changed translator makes other
// shaders: either way the cache no longer matches and every effect would build while playing - the stutters players
// saw after updating. A different identity (or a mark from before it was kept) makes the preparation due again.
// Until 0.4.7 the identity held the program's version, so every update prepared everything again - 65 s on an RTX
// 4090 with every cache warm, ~8 minutes on a Steam Deck (the owner's, 0.4.2 -> 0.4.5) - although most updates
// change nothing a shader is made from. Now: PREP_ID (the Makefile's hash of the translator, the SPIR-V compile and
// pack, and the list of prepared shaders) and PREP_REV below.
// PREP_REV: raise it with any change, outside PREP_ID's files, to what the preparation makes or to how the game then
// looks it up - the pipeline libraries' creation (exec.c), the pipeline binaries / pipeline cache format, the
// recorded pipeline states. Forgetting it costs first-use compiles while playing (draws wait a few frames), not a
// wrong picture.
#ifndef PREP_ID
#define PREP_ID "dev"
#endif
#define PREP_REV 4  // (3: VK_EXT_extended_dynamic_state3 / VK_EXT_vertex_input_dynamic_state pipeline libraries;
                    //  4: the story cutscenes in the pipeline seed, merged into lists players have - prep_seed)
// (a mark written the old way for the same shader sources: {PREP_ID "." PREP_REV, its "app <version>"} - 0.4.7 was
// released from these sources, so its players are not prepared once more; void as soon as either changes)
static const char *const prep_same_as[][2] = {{"50739c27e9a1.1", "0.4.7"}};
static void prep_identity(char out[128]) {
    static char id[128];
    static bool done;
    if (!done) {  // (reuses probe_best_gpu: avoids a duplicate throwaway VkInstance on startup)
        done = true;
        VkPhysicalDeviceProperties best = {0};
        if (probe_best_gpu(&best) && best.vendorID)
            snprintf(id, sizeof id, "gpu %04x:%04x driver %u shaders %s.%d pbin %d dyn %d%s", best.vendorID, best.deviceID, best.driverVersion,
                     PREP_ID, PREP_REV, pbin_wanted(best.vendorID), (int)dyn_state_wanted(best.vendorID, best.apiVersion, best.driverVersion),
                     legacy_renderpass_wanted(best.vendorID, best.apiVersion, best.driverVersion) ? " rp 1" : "");
    }
    memcpy(out, id, 128);
}
static void prep_mark_write(const char *key) {
    char id[128];
    prep_identity(id);
    FILE *f = fopen(PREPARED_MARK, "w");
    if (f) { fprintf(f, "%s\n%s\n", key, id); fclose(f); }
}
// The settings' shader variants (exec.c variants_load: the release's list and the ones this install's play recorded):
// which list the last preparation made (VARIANTS_MARK). A prepared install whose list has changed since - an update
// with a longer list, or a setting the player turned on that asked for a version not made yet - gets a short pass of
// those only at its next start (ODYSSEY_PREP_VARIANTS_ONLY for the pass's process), not the full one.
// The programs' shadow-map / line-mode libraries (exec.c FillRec) have a mark of their own (FILLS_MARK), and the short
// pass makes only the list that changed: with one mark for both, the first shadow-map list (an update from 1.0.6) had
// the Steam Deck remake all 599 variants too - 85 s before the game started.
#define VARIANTS_MARK "cache/variants-prepared"
#define FILLS_MARK "cache/fills-prepared"
extern uint64_t vk_variants_hash(void), vk_fills_hash(void);
static bool g_prep_variants_only, g_prep_skip_variants, g_prep_skip_fills;
bool vk_prepare_variants_only(void) { return g_prep_variants_only; }
static uint64_t mark_read(const char *path) {
    unsigned long long h = 0;
    FILE *f = fopen(path, "r");
    if (f) { if (fscanf(f, "%llx", &h) != 1) h = 0; fclose(f); }
    return h;
}
static void mark_write(const char *path, uint64_t h) {
    FILE *f = fopen(path, "w");
    if (f) { fprintf(f, "%016llx\n", (unsigned long long)h); fclose(f); }
}
static void variants_mark_write(void) {
    mark_write(VARIANTS_MARK, vk_variants_hash());
    mark_write(FILLS_MARK, vk_fills_hash());
}
static void prep_env_set(const char *name, bool on) {
#ifdef _WIN32
    _putenv_s(name, on ? "1" : "");
#else
    if (on) setenv(name, "1", 1); else unsetenv(name);
#endif
}
static void prep_variants_env(bool on) {
    prep_env_set("ODYSSEY_PREP_VARIANTS_ONLY", on);
    // (the short pass: the list that hasn't changed is left out - exec.c precompile_collect)
    prep_env_set("ODYSSEY_PREP_SKIP_VARIANTS", on && g_prep_skip_variants);
    prep_env_set("ODYSSEY_PREP_SKIP_FILLS", on && g_prep_skip_fills);
}
static bool prepare_due(bool log, char key[64]) {
    key[0] = 0;
    g_prep_variants_only = false;  // (set below when only the variants are due)
#ifdef __PROSPERO__
    // PS5: no preparation, ever - not at the start, not from the menu. The console has no shader compiler and a game
    // that waited for one would wait for nothing: every SPIR-V module is in cache/shaders.pack, built on a PC before
    // the game was put on the console (ps5/build_shader_pack.py; shaders.c vk_shaders_init says what it found), and
    // the driver's own pipeline cache fills as the game is played.
    if (log) LOG("[prep] PS5: no on-console shader preparation (the SPIR-V pack is built offline)\n");
    return false;
#endif
    damaged_pack_aside();
    // (each way of not preparing says so when asked to log: a Recomp Launcher player's 0.5.1 log, 2026-11-20, had it
    // due at the start page and never run, with no line saying why - ~1,000 shader builds while playing)
    if (g_prepare_skipped) { if (log) LOG("[prep] not this start: put off (Later)\n"); return false; }
    const char *e = getenv("ODYSSEY_PREPARE");
    if (e && !atoi(e)) { if (log) LOG("[prep] not this start: ODYSSEY_PREPARE=%s\n", e); return false; }
    const char *pe = getenv("ODYSSEY_PRECOMPILE");
    if (pe && !atoi(pe)) { if (log) LOG("[prep] not this start: ODYSSEY_PRECOMPILE=%s\n", pe); return false; }
    struct stat st;
    // A recovery boot runs with fresh driver caches. The cache guard clears the completion marker so the
    // next normal boot prepares the shaders again.
    if (recovering_pipeline_cache || cache_start_interrupted_count() >= 2) { if (log) LOG("[prep] not this start: two consecutive starts ended early (a recovery start; the next one prepares)\n"); return false; }
    bool requested = vk_prepare_requested();
    bool cached = vk_spirv_cache_available();
    // (PREPARED_MARK: a full pass finished, or was closed by the player - written below. A cache without it was
    // only filled while playing, e.g. a test run with ODYSSEY_PREPARE=0: the full pass still runs once.)
    bool prepared = stat(PREPARED_MARK, &st) == 0;
    bool stale = false;
    if (cached && prepared && !pe && !requested) {
        char want[128], have_id[128] = "", line[128];
        prep_identity(want);
        FILE *f = fopen(PREPARED_MARK, "r");
        if (f) {
            if (fgets(line, sizeof line, f) && fgets(have_id, sizeof have_id, f)) have_id[strcspn(have_id, "\r\n")] = 0;
            fclose(f);
        }
        bool same = !want[0] || !strcmp(have_id, want);
        for (size_t i = 0; !same && i < sizeof prep_same_as / sizeof prep_same_as[0]; i++) {
            char now[40], old[160], *sh = strstr(want, " shaders ");
            snprintf(now, sizeof now, "%s.%d", PREP_ID, PREP_REV);
            if (!sh || strcmp(now, prep_same_as[i][0])) continue;
            const char *pb = strstr(sh, " pbin ");
            snprintf(old, sizeof old, "%.*s app %s%s", (int)(sh - want), want, prep_same_as[i][1], pb ? pb : "");
            same = !strcmp(have_id, old);
        }
        if (same) {
            uint64_t vh = vk_variants_hash(), fh = vk_fills_hash();
            bool vchg = vh && vh != mark_read(VARIANTS_MARK), fchg = fh && fh != mark_read(FILLS_MARK);
            g_prep_variants_only = (vchg || fchg) && !getenv("ODYSSEY_PREP_NO_VARIANTS");
            g_prep_skip_variants = !vchg, g_prep_skip_fills = !fchg;
            if (g_prep_variants_only) {
                if (log) LOG("[prep] shader cache found; %s changed: a short pass of those\n",
                             vchg && fchg ? "the settings' shader variants and the shadow-map shaders"
                                          : vchg ? "the settings' shader variants" : "the shadow-map shaders");
                return true;
            }
            if (log) LOG("[prep] shader cache found; using quick startup\n");
            return false;
        }
        stale = true;
        if (log) LOG("[prep] the shader cache was prepared for %s; now %s: full pass\n", have_id[0] ? have_id : "an earlier version", want);
    }
    if (log && cached && !prepared) LOG("[prep] shader cache never fully prepared: full pass\n");
    if (log && requested) LOG("[prep] full shader preparation (asked for in the menu)\n");
    char exe[1024], have[64] = "";
    if (plat_exe_path(exe, sizeof exe) && stat(exe, &st) == 0) snprintf(key, 64, "%lld %lld", (long long)st.st_size, (long long)st.st_mtime);
    if (cached && key[0] && !requested && !stale) {
        FILE *f = fopen(PREPARED_MARK, "r");
        if (f) { if (!fgets(have, sizeof have, f)) have[0] = 0; fclose(f); }
        have[strcspn(have, "\r\n")] = 0;
        if (!strcmp(have, key)) return false;
    }
    return true;
}
bool vk_gpu_is_nvidia(void) { return g_vk.props.vendorID == 0x10de; }  // (the menu: Reflex, Multithreaded rendering Auto)
bool vk_gpu_is_amd(void) { return g_vk.props.vendorID == 0x1002; }     // (the menu: Multithreaded rendering, exec.c dq_enabled)
bool vk_prepare_due(void) { char key[64]; return prepare_due(false, key); }
void vk_prepare_skip_this_start(void) { g_prepare_skipped = true; LOG("[prep] shader preparation put off (Later)\n"); }

// The release's pipeline seed (data/pipeline-seed.bin.zst, ~8,300 pipeline states recorded while playing) as the
// "recorded" pass's list, unless this PC has recorded its own already - before every full preparation, not only the
// setup's first install: a game folder whose files were already set up was prepared without it (the owner's new-user
// test, 2026-11-19: "no compatible recorded pipeline states", ~1,900 libraries built while playing, some ~120 ms).
// A PC that has its own list gets the seed's recipes it lacks merged in (exec.c vk_seed_merge): what a release adds to
// the seed reaches players who played before (PREP_REV makes their preparation due again).
static void prep_seed(void) {
    char seed[1100];
    struct stat st;
    mkdir("cache", 0755);
    if (!rt_resource("pipeline-seed.bin.zst", "data/pipeline-seed.bin.zst", seed, sizeof seed)) {
        LOG("[prep] no pipeline seed in this build\n");
        return;
    }
    if (stat("cache/graphics-pipelines.bin", &st) != 0 || st.st_size < 64) {
        LOG("[prep] pipeline seed: %s\n", vk_seed_unpack(seed, "cache/graphics-pipelines.bin") ? "unpacked" : "unpacking failed");
        return;
    }
    extern int vk_seed_merge(const char *seed_path, const char *dst);
    int added = vk_seed_unpack(seed, "cache/pipeline-seed.unpacked") ? vk_seed_merge("cache/pipeline-seed.unpacked", "cache/graphics-pipelines.bin") : -1;
    remove("cache/pipeline-seed.unpacked");
    if (added < 0) LOG("[prep] pipeline seed: merging into this PC's list failed (the list kept as it was)\n");
    else LOG("[prep] pipeline seed: %d recipes this PC's list lacked merged in\n", added);
}

void vk_prepare_take_cache(void);  // (below)
static void prepare_before_start(void);
void vk_prepare_before_start(void) {
    prepare_before_start();
    // (the game goes on in this process - the start page's preparation would have started a new one: the warm-up held
    // at the device's start runs now, with what the preparation made)
    if (prewarm_held) {
        prewarm_held = false;
        LOG("[vk] the held warm-up runs now\n");
        vk_pipeline_prewarm(!recovering_pipeline_cache);
    }
}
static void prepare_before_start(void) {
    char key[64];
    if (!prepare_due(true, key)) return;
    prep_seed();
    remove("cache/prepare.progress");
    uint64_t t0 = plat_now_ns();
    LOG("[prep] precompiling the game's shaders\n");
    SDL_Window *w = SDL_Init(SDL_INIT_VIDEO) ? SDL_CreateWindow(RT_APP_NAME, 640, 210, getenv("ODYSSEY_HIDDEN") ? SDL_WINDOW_HIDDEN : 0) : NULL;
    SDL_Renderer *r = w ? SDL_CreateRenderer(w, "software") : NULL;
    if (w) rt_window_icon(w);
    int code = 0;
    bool vonly = g_prep_variants_only;  // (the settings' shader variants only: one short pass, see VARIANTS_MARK)
    prep_variants_env(vonly);
    for (int round = 0; round < 1000 && (code = prep_run(r, t0, "all", "cache/prepare.log")) == 2; round++)
        remove("cache/prepare.progress");
    prep_variants_env(false);
    if (vonly && code == 3) code = 0;
    if ((code == 0 || code == 3) && !vonly) {
        for (int round = 0; round < 1000; round++) {
            remove("cache/prepare.progress");
            code = prep_run(r, t0, "recorded", "cache/prepare-pipelines.log");
            if (code != 2) break;
        }
    }
    if ((code == 0 || code == -1) && key[0]) {  // (done, or skipped by closing its window: not asked again)
        prep_mark_write(key);
    }
    if (code == 0 || code == -1) variants_mark_write();
    if (code == 0 || code == -1) remove(PREPARE_REQUEST);  // (done, or skipped by closing its window)
    { extern void prep_window_close(void); prep_window_close(); }
    if (r) SDL_DestroyRenderer(r);
    if (w) SDL_DestroyWindow(w);
    LOG("[prep] before the start: %.1f s\n", (plat_now_ns() - t0) / 1e9);
    // (a device made before it - the setup page's, when the game code was built first in this process: its pipeline
    // cache and recorded-pipeline list were read before the preparation wrote them, so the game played without the
    // prepared pipelines and its exit saved its small cache and list over them - 2026-11-27: 304 MB replaced by 5 MB,
    // the list by 1 pipeline, and the first play stuttered on ~1,150 driver compiles. As the start page does
    // (runtime/ui/setup.mm restart_after_prep): the game starts again in a new process, which reads them all.)
    if ((code == 0 || code == -1) && g_vk.dev) {
        LOG("[prep] shaders prepared after the device was made: the game starts again in a new process\n");
        plat_exec(NULL);
        LOG("[prep] the new process didn't start: the prepared pipeline cache taken in here\n");
        vk_prepare_take_cache();
    }
}

// The setup's last step (runtime/ui/setup.mm): the same full preparation as vk_prepare_before_start - every shader of
// the game's archives, then every recorded (or seeded) pipeline - from the setup's worker thread, its progress to the
// setup page instead of a window of its own. Marks the cache done, so later starts go straight to the game. cancel
// (may be NULL): stops it (the entries done so far stay). 0 = done.
static int vk_prepare_install_passes(const char *exe, void (*progress)(int phase, int done, int total), volatile int *cancel);
void vk_prepare_take_cache(void) {  // (the game going on in the process that prepared: see vk_prepare_install)
    if (!g_vk.dev || !g_vk.pcache || g_vk.headless) return;
    uint64_t t0 = plat_now_ns();
    vk_pcache_load_headless();
    LOG("[prep] the prepared pipeline cache taken into this process: %.0f ms\n", (plat_now_ns() - t0) / 1e6);
}
int vk_prepare_install(void (*progress)(int phase, int done, int total), volatile int *cancel) {
    char exe[1024], key[64] = "";
    struct stat st;
    if (!plat_exe_path(exe, sizeof exe)) return -2;
    if (stat(exe, &st) == 0) snprintf(key, sizeof key, "%lld %lld", (long long)st.st_size, (long long)st.st_mtime);
    prep_seed();
    // The game's own process (the setup's or the start page's preparation): its pipeline cache was made before the
    // preparation wrote cache/vk_pipelines.bin, so it isn't saved meanwhile - the owner's new-user test (2026-11-19)
    // played with the empty one and saved it over the 313 MB file. Nor does the driver see what the preparation put in
    // its own disk cache (read when the device is made): the game starts again in a new process after it
    // (runtime/ui/setup.mm restart_after_prep), or takes the file in (vk_prepare_take_cache) when it can't.
    // The file is taken in at once, before saves are allowed again, whatever the passes' result (a stopped one wrote
    // the part it did): without it, quitting from the start page after a preparation - not Play, which starts a new
    // process - saved this process's old cache over the prepared file at the exit (quick_exit_handler) or at an
    // autosave.
    pcache_preparing = true;
    int code = vk_prepare_install_passes(exe, progress, cancel);
    if (!getenv("ODYSSEY_PREP_NO_TAKE")) {
        pthread_mutex_lock(&pcache_save_lock);  // (an autosave on its thread waits for the merge)
        vk_prepare_take_cache();
        pthread_mutex_unlock(&pcache_save_lock);
    }
    pcache_preparing = false;
    if (code == 0) variants_mark_write();
    if (code == 0 && key[0]) {
        prep_mark_write(key);
        remove(PREPARE_REQUEST);
    }
    return code;
}
static int vk_prepare_install_passes(const char *exe, void (*progress)(int phase, int done, int total), volatile int *cancel) {
    static const char *const passes[] = {"all", "recorded"};
    static const char *const logs[] = {"cache/prepare.log", "cache/prepare-pipelines.log"};
    int code = 0;
    bool vonly = g_prep_variants_only;  // (the settings' shader variants only: the first pass, see VARIANTS_MARK)
    prep_variants_env(vonly);
    for (int pass = 0; pass < (vonly ? 1 : 2) && code == 0; pass++) {
        for (int round = 0; round < 1000; round++) {
            remove("cache/prepare.progress");
            const char *argv[] = {exe, "--prepare-shaders", passes[pass], "--data-root", rt_data_root(), NULL};
            PlatProc pr = plat_spawn(argv, logs[pass], true);
            if (!pr) { LOG("[prep] the preparation's process didn't start\n"); prep_variants_env(false); return -2; }
            while ((code = plat_proc_wait(pr, false)) < 0) {
                if (cancel && *cancel) { plat_proc_kill(pr); LOG("[prep] install pass cancelled\n"); prep_variants_env(false); return -1; }
                FILE *f = fopen("cache/prepare.progress", "r");
                int d = 0, n = 0, ph = pass ? 2 : 1;
                if (f) {
                    if (fscanf(f, "%d %d %d", &d, &n, &ph) >= 2 && n > 0 && progress) progress(ph, d, n);
                    fclose(f);
                }
                SDL_Delay(100);
            }
            LOG("[prep] install pass %s round %d: exit %d\n", passes[pass], round, code);
            if (code != 2) break;  // 2: a memory budget was reached, the next round goes on where it stopped
        }
        if (pass == 0 && code == 3) code = 0;  // (3: done, some programs unavailable on this GPU)
    }
    prep_variants_env(false);
    return code;
}

// The shader preparation's process (exec.c vk_prepare_main): the game's instance, GPU and device - pipeline binaries
// only fit those - on a hidden window, without a swapchain.
void vk_headless_init(void) {
    settings_load();
    if (!SDL_Init(SDL_INIT_VIDEO)) FATAL("SDL_Init: %s\n", SDL_GetError());
    window = SDL_CreateWindow(RT_APP_NAME, 64, 64, SDL_WINDOW_VULKAN | SDL_WINDOW_HIDDEN);
    if (!window) FATAL("SDL_CreateWindow: %s\n", SDL_GetError());
    g_vk.headless = true;
    create_instance();
    if (!SDL_Vulkan_CreateSurface(window, g_vk.inst, NULL, &g_vk.surface)) FATAL("SDL_Vulkan_CreateSurface: %s\n", SDL_GetError());
    pick_device();
    create_device();
}

void backend_init(void) {
    while (!atomic_load(&ui_ready)) SDL_Delay(1);
    LOG("[vk] %s, swapchain %ux%u\n", g_vk.props.deviceName, g_vk.sc_extent.width, g_vk.sc_extent.height);
}

#ifdef __linux__
// Called at the first SetHeapSize, before the game can use its heap. Waiting
// here lets the UI finish device creation without relocating live guest data.
void backend_prepare_guest_heap(uint64_t size) {
    const char *e = getenv("ODYSSEY_VK_PLACED_HEAP");
    const char *off = getenv("ODYSSEY_VK_NO_GMEM");
    if ((e && !atoi(e)) || !size || (off && atoi(off))) return;
    backend_init();
    extern bool vk_prepare_placed_heap(void);
    if (!g_vk.placed_heap || !vk_prepare_placed_heap())
        LOG("[vk] placed guest heap unavailable; retaining host import\n");
}
#endif

// ---- in-place reboot (runtime/main.c teardown; main thread, guest threads stopped)
void backend_reset(void) {
    odyssey_pose_render_frame(NULL);
    if (!g_vk.dev) return;
    vkDeviceWaitIdle(g_vk.dev);
    extern void vk_textures_reset(void);
    extern void vk_exec_reset(void);
    vk_textures_reset();
    vk_exec_reset();
    g_last_presented = NULL;
}
void backend_guest_memory_reset(void) {  // (exec.c re-imports the heap on first use)
    extern void vk_shader_jobs_resume(void);
    vk_shader_jobs_resume();  // (the reboot's quiesce dropped them; the new boot's may read the new game's code)
}
void backend_clear_window(void) {
    static const float black[4] = {0, 0, 0, 1};
    if (g_vk.dev && vk_frame_begin(black)) vk_frame_end(NULL);
}

int ui_run(void) {
    ui_window_init();
    atomic_store(&ui_ready, true);
    for (;;) {
        if (rt_reboot_requested()) return rt_reboot_requested();  // (runtime/main.c tears the game down)
        SDL_Event e;
        unsigned event_count = 0;
        while (ui_next_event(&e, &event_count)) {
            if (e.type == SDL_EVENT_QUIT ||
                (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED && e.window.windowID == SDL_GetWindowID(window))) {
                LOG("window closed\n");
                // No present after this (the queue lock: one under way finishes first): hiding the window ends its
                // surface under Steam's gamescope, and the presenter and render threads went on presenting while the
                // exit waited for the GPU and saved the caches - gamescope's layer aborted ("surface already
                // destroyed"), a crash report at every quit on a Steam Deck.
                atomic_store(&g_no_present, true);
                vk_queue_lock();
                vk_queue_unlock();
                SDL_HideWindow(window);  // Return the desktop immediately, including in exclusive fullscreen.
                vk_exit_now();
            }
            extern bool input_user_blocked(const SDL_Event *e);
            if (input_user_blocked(&e)) continue;  // scripted test runs: the real keyboard / mouse / pads do nothing (as metal.m)
            extern bool input_motion_only_event(const SDL_Event *e);
            if (input_motion_only_event(&e)) continue;  // (the Steam Deck's own controller under Steam Input: its gyro only)
            if (menu_handle_event(&e)) continue;
            input_handle_event(&e);
        }
        menu_apply_window_requests(window);
        extern void input_mouse_window(SDL_Window *w);
        input_mouse_window(window);  // (the mouse camera: the pointer held while the game has it)
        {   // ODYSSEY_RESIZE_TEST=<frame>:<w>x<h>[,<frame>:<w>x<h>...] (tests): the window changes size at those frames
            static const char *next;
            static bool init;
            if (!init) { init = true; next = getenv("ODYSSEY_RESIZE_TEST"); }
            long at;
            int w, h, n = 0;
            if (next && *next && sscanf(next, "%ld:%dx%d%n", &at, &w, &h, &n) == 3 && (long)total_frames >= at) {
                LOG("[vk] resize test: %dx%d at frame %llu\n", w, h, (unsigned long long)total_frames);
                SDL_SetWindowSize(window, w, h);
                next += n;
                if (*next == ',') next++;
            }
        }
    }
}

// ---- Vulkan 1.2 compatibility dispatchers (sync2 -> sync1, dynamic rendering -> 1-color VkRenderPass)
#undef vkCmdPipelineBarrier2
#undef vkQueueSubmit2
#undef vkCmdWriteTimestamp2
#undef vkCmdBeginRendering
#undef vkCmdEndRendering
#undef vkCmdSetCullMode
#undef vkCmdSetFrontFace
#undef vkCmdSetPrimitiveTopology
#undef vkCmdSetDepthTestEnable
#undef vkCmdSetDepthWriteEnable
#undef vkCmdSetDepthCompareOp
#undef vkCmdSetStencilTestEnable
#undef vkCmdSetStencilOp
#undef vkCmdSetDepthBiasEnable
#undef vkCmdSetPrimitiveRestartEnable

void vk_cmd_set_cull_mode(VkCommandBuffer cb, VkCullModeFlags mode) {
    if (g_vk.vk13) vkCmdSetCullMode(cb, mode); else if (g_vk.fn_set_cull_mode) g_vk.fn_set_cull_mode(cb, mode);
}
void vk_cmd_set_front_face(VkCommandBuffer cb, VkFrontFace face) {
    if (g_vk.vk13) vkCmdSetFrontFace(cb, face); else if (g_vk.fn_set_front_face) g_vk.fn_set_front_face(cb, face);
}
void vk_cmd_set_prim_topo(VkCommandBuffer cb, VkPrimitiveTopology topo) {
    if (g_vk.vk13) vkCmdSetPrimitiveTopology(cb, topo); else if (g_vk.fn_set_prim_topo) g_vk.fn_set_prim_topo(cb, topo);
}
void vk_cmd_set_depth_test(VkCommandBuffer cb, VkBool32 en) {
    if (g_vk.vk13) vkCmdSetDepthTestEnable(cb, en); else if (g_vk.fn_set_depth_test) g_vk.fn_set_depth_test(cb, en);
}
void vk_cmd_set_depth_write(VkCommandBuffer cb, VkBool32 en) {
    if (g_vk.vk13) vkCmdSetDepthWriteEnable(cb, en); else if (g_vk.fn_set_depth_write) g_vk.fn_set_depth_write(cb, en);
}
void vk_cmd_set_depth_cmp(VkCommandBuffer cb, VkCompareOp op) {
    if (g_vk.vk13) vkCmdSetDepthCompareOp(cb, op); else if (g_vk.fn_set_depth_cmp) g_vk.fn_set_depth_cmp(cb, op);
}
void vk_cmd_set_stencil_test(VkCommandBuffer cb, VkBool32 en) {
    if (g_vk.vk13) vkCmdSetStencilTestEnable(cb, en); else if (g_vk.fn_set_stencil_test) g_vk.fn_set_stencil_test(cb, en);
}
void vk_cmd_set_stencil_op(VkCommandBuffer cb, VkStencilFaceFlags face, VkStencilOp fail, VkStencilOp pass, VkStencilOp dfail, VkCompareOp cmp) {
    if (g_vk.vk13) vkCmdSetStencilOp(cb, face, fail, pass, dfail, cmp);
    else if (g_vk.fn_set_stencil_op) g_vk.fn_set_stencil_op(cb, face, fail, pass, dfail, cmp);
}
void vk_cmd_set_depth_bias_en(VkCommandBuffer cb, VkBool32 en) {
    if (g_vk.vk13) vkCmdSetDepthBiasEnable(cb, en); else if (g_vk.fn_set_depth_bias_en) g_vk.fn_set_depth_bias_en(cb, en);
}
void vk_cmd_set_prim_restart(VkCommandBuffer cb, VkBool32 en) {
    if (g_vk.vk13) vkCmdSetPrimitiveRestartEnable(cb, en); else if (g_vk.fn_set_prim_restart) g_vk.fn_set_prim_restart(cb, en);
}

static VkPipelineStageFlags stage2_to_1(VkPipelineStageFlags2 s, bool is_src) {
    VkPipelineStageFlags out = (VkPipelineStageFlags)(s & 0x0001FFFFull);
    if (s & (VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT |
             VK_PIPELINE_STAGE_2_RESOLVE_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT))
        out |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (s & VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT) out |= VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT;
    if (s & VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT) out |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (!out) out = is_src ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    return out;
}

static VkAccessFlags access2_to_1(VkAccessFlags2 a) {
    VkAccessFlags out = (VkAccessFlags)(a & 0x0001FFFFull);
    if (a & (VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT))
        out |= VK_ACCESS_SHADER_READ_BIT;
    if (a & VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT)
        out |= VK_ACCESS_SHADER_WRITE_BIT;
    return out;
}

void vk_cmd_barrier2(VkCommandBuffer cb, const VkDependencyInfo *di) {
    if (g_vk.vk13) { vkCmdPipelineBarrier2(cb, di); return; }
    if (g_vk.has_sync2 && g_vk.fn_barrier2) { g_vk.fn_barrier2(cb, di); return; }
    VkPipelineStageFlags src = 0, dst = 0;
    VkMemoryBarrier mb[8];
    VkBufferMemoryBarrier bmb[8];
    VkImageMemoryBarrier imb[8];
    uint32_t nm = di->memoryBarrierCount < 8 ? di->memoryBarrierCount : 8;
    uint32_t nb = di->bufferMemoryBarrierCount < 8 ? di->bufferMemoryBarrierCount : 8;
    uint32_t ni = di->imageMemoryBarrierCount < 8 ? di->imageMemoryBarrierCount : 8;
    for (uint32_t i = 0; i < nm; i++) {
        const VkMemoryBarrier2 *m = &di->pMemoryBarriers[i];
        src |= stage2_to_1(m->srcStageMask, true);
        dst |= stage2_to_1(m->dstStageMask, false);
        mb[i] = (VkMemoryBarrier){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                  .srcAccessMask = access2_to_1(m->srcAccessMask),
                                  .dstAccessMask = access2_to_1(m->dstAccessMask)};
    }
    for (uint32_t i = 0; i < nb; i++) {
        const VkBufferMemoryBarrier2 *b = &di->pBufferMemoryBarriers[i];
        src |= stage2_to_1(b->srcStageMask, true);
        dst |= stage2_to_1(b->dstStageMask, false);
        bmb[i] = (VkBufferMemoryBarrier){.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                                         .srcAccessMask = access2_to_1(b->srcAccessMask),
                                         .dstAccessMask = access2_to_1(b->dstAccessMask),
                                         .srcQueueFamilyIndex = b->srcQueueFamilyIndex,
                                         .dstQueueFamilyIndex = b->dstQueueFamilyIndex,
                                         .buffer = b->buffer, .offset = b->offset, .size = b->size};
    }
    for (uint32_t i = 0; i < ni; i++) {
        const VkImageMemoryBarrier2 *im = &di->pImageMemoryBarriers[i];
        src |= stage2_to_1(im->srcStageMask, true);
        dst |= stage2_to_1(im->dstStageMask, false);
        imb[i] = (VkImageMemoryBarrier){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                        .srcAccessMask = access2_to_1(im->srcAccessMask),
                                        .dstAccessMask = access2_to_1(im->dstAccessMask),
                                        .oldLayout = im->oldLayout, .newLayout = im->newLayout,
                                        .srcQueueFamilyIndex = im->srcQueueFamilyIndex,
                                        .dstQueueFamilyIndex = im->dstQueueFamilyIndex,
                                        .image = im->image, .subresourceRange = im->subresourceRange};
    }
    if (!src) src = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    if (!dst) dst = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    vkCmdPipelineBarrier(cb, src, dst, di->dependencyFlags, nm, nm ? mb : NULL, nb, nb ? bmb : NULL, ni, ni ? imb : NULL);
}

VkResult vk_queue_submit2(VkQueue q, uint32_t count, const VkSubmitInfo2 *si, VkFence fence) {
    if (g_vk.vk13) return vkQueueSubmit2(q, count, si, fence);
    if (g_vk.has_sync2 && g_vk.fn_submit2) return g_vk.fn_submit2(q, count, si, fence);
    VkSubmitInfo out[4];
    VkTimelineSemaphoreSubmitInfo ts[4];
    VkSemaphore wsem[4][8], ssem[4][8];
    VkPipelineStageFlags wstage[4][8];
    uint64_t wval[4][8], sval[4][8];
    VkCommandBuffer cbs[4][8];
    uint32_t n = count < 4 ? count : 4;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t nw = si[i].waitSemaphoreInfoCount < 8 ? si[i].waitSemaphoreInfoCount : 8;
        uint32_t nc = si[i].commandBufferInfoCount < 8 ? si[i].commandBufferInfoCount : 8;
        uint32_t ns = si[i].signalSemaphoreInfoCount < 8 ? si[i].signalSemaphoreInfoCount : 8;
        bool need_ts = false;
        for (uint32_t j = 0; j < nw; j++) {
            wsem[i][j] = si[i].pWaitSemaphoreInfos[j].semaphore;
            wval[i][j] = si[i].pWaitSemaphoreInfos[j].value;
            wstage[i][j] = stage2_to_1(si[i].pWaitSemaphoreInfos[j].stageMask, false);
            if (wval[i][j]) need_ts = true;
        }
        for (uint32_t j = 0; j < nc; j++) cbs[i][j] = si[i].pCommandBufferInfos[j].commandBuffer;
        for (uint32_t j = 0; j < ns; j++) {
            ssem[i][j] = si[i].pSignalSemaphoreInfos[j].semaphore;
            sval[i][j] = si[i].pSignalSemaphoreInfos[j].value;
            if (sval[i][j]) need_ts = true;
        }
        ts[i] = (VkTimelineSemaphoreSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
            .waitSemaphoreValueCount = nw, .pWaitSemaphoreValues = nw ? wval[i] : NULL,
            .signalSemaphoreValueCount = ns, .pSignalSemaphoreValues = ns ? sval[i] : NULL};
        out[i] = (VkSubmitInfo){
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .pNext = need_ts ? &ts[i] : NULL,
            .waitSemaphoreCount = nw, .pWaitSemaphores = nw ? wsem[i] : NULL, .pWaitDstStageMask = nw ? wstage[i] : NULL,
            .commandBufferCount = nc, .pCommandBuffers = nc ? cbs[i] : NULL,
            .signalSemaphoreCount = ns, .pSignalSemaphores = ns ? ssem[i] : NULL};
    }
    return vkQueueSubmit(q, n, out, fence);
}

void vk_cmd_write_timestamp2(VkCommandBuffer cb, VkPipelineStageFlags2 stage, VkQueryPool pool, uint32_t query) {
    if (g_vk.vk13) { vkCmdWriteTimestamp2(cb, stage, pool, query); return; }
    if (g_vk.has_sync2 && g_vk.fn_timestamp2) { g_vk.fn_timestamp2(cb, stage, pool, query); return; }
    VkPipelineStageFlagBits s = stage == VK_PIPELINE_STAGE_2_NONE ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    vkCmdWriteTimestamp(cb, s, pool, query);
}

void vk_cmd_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo *ri) {
    if (g_vk.vk13) { vkCmdBeginRendering(cb, ri); return; }
    if (g_vk.has_dyn_rendering && g_vk.fn_begin_rendering) { g_vk.fn_begin_rendering(cb, ri); return; }
}

void vk_cmd_end_rendering(VkCommandBuffer cb) {
    if (g_vk.vk13) { vkCmdEndRendering(cb); return; }
    if (g_vk.has_dyn_rendering && g_vk.fn_end_rendering) { g_vk.fn_end_rendering(cb); return; }
}

// Single-color-attachment VkRenderPass + VkFramebuffer cache for fullscreen present/post/UI passes on Vulkan 1.2
// devices without VK_KHR_dynamic_rendering (or ODYSSEY_VK_12=1).
static pthread_mutex_t crp_lock = PTHREAD_MUTEX_INITIALIZER;
VkRenderPass vk_color_render_pass(VkFormat fmt, VkImageLayout layout, VkAttachmentLoadOp load_op) {
    static struct { VkFormat fmt; VkImageLayout lay; VkAttachmentLoadOp op; VkRenderPass rp; } tab[64];
    static int ntab;
    pthread_mutex_lock(&crp_lock);
    for (int i = 0; i < ntab; i++)
        if (tab[i].fmt == fmt && tab[i].lay == layout && tab[i].op == load_op) {
            VkRenderPass rp = tab[i].rp;
            pthread_mutex_unlock(&crp_lock);
            return rp;
        }
    VkAttachmentDescription att = {
        .format = fmt, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = load_op, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = layout, .finalLayout = layout};
    VkAttachmentReference ref = {0, layout};
    VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &ref};
    VkRenderPassCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &att,
                                 .subpassCount = 1, .pSubpasses = &sub};
    VkRenderPass rp = VK_NULL_HANDLE;
    VK_CHECK(vkCreateRenderPass(g_vk.dev, &ci, NULL, &rp));
    if (ntab < 64) tab[ntab++] = (typeof(tab[0])){fmt, layout, load_op, rp};
    pthread_mutex_unlock(&crp_lock);
    return rp;
}

static VkFramebuffer color_fb_get(VkRenderPass rp_compat, VkImageView view, VkExtent2D ext) {
    static struct { VkRenderPass rp; VkImageView view; uint32_t w, h; VkFramebuffer fb; } tab[64];
    static uint32_t gen;
    static int next;
    extern uint32_t vk_view_gen;
    pthread_mutex_lock(&crp_lock);
    if (gen != vk_view_gen) {
        for (int i = 0; i < 64; i++) {
            if (tab[i].fb) vk_defer_framebuffer(tab[i].fb);
            tab[i].fb = VK_NULL_HANDLE;
            tab[i].view = VK_NULL_HANDLE;
        }
        gen = vk_view_gen;
        next = 0;
    }
    for (int i = 0; i < 64; i++)
        if (tab[i].fb && tab[i].rp == rp_compat && tab[i].view == view && tab[i].w == ext.width && tab[i].h == ext.height) {
            VkFramebuffer fb = tab[i].fb;
            pthread_mutex_unlock(&crp_lock);
            return fb;
        }
    VkFramebufferCreateInfo fbci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp_compat,
        .attachmentCount = 1, .pAttachments = &view, .width = ext.width, .height = ext.height, .layers = 1};
    VkFramebuffer fb = VK_NULL_HANDLE;
    VK_CHECK(vkCreateFramebuffer(g_vk.dev, &fbci, NULL, &fb));
    if (tab[next].fb) vk_defer_framebuffer(tab[next].fb);
    tab[next] = (typeof(tab[0])){rp_compat, view, ext.width, ext.height, fb};
    next = (next + 1) & 63;
    pthread_mutex_unlock(&crp_lock);
    return fb;
}

void vk_begin_color_pass(VkCommandBuffer cb, VkFormat fmt, VkImageView view, VkImageLayout layout,
                         VkExtent2D ext, VkAttachmentLoadOp load_op, const float clear[4]) {
    if (g_vk.has_dyn_rendering) {
        VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view,
                                        .imageLayout = layout, .loadOp = load_op, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        if (clear) memcpy(ca.clearValue.color.float32, clear, 16);
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, ext},
                              .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &ca};
        vk_cmd_begin_rendering(cb, &ri);
        return;
    }
    VkRenderPass rp_compat = vk_color_render_pass(fmt, layout, VK_ATTACHMENT_LOAD_OP_LOAD);
    VkRenderPass rp = load_op == VK_ATTACHMENT_LOAD_OP_LOAD ? rp_compat : vk_color_render_pass(fmt, layout, load_op);
    VkFramebuffer fb = color_fb_get(rp_compat, view, ext);
    VkClearValue cv = {0};
    if (clear) memcpy(cv.color.float32, clear, 16);
    VkRenderPassBeginInfo rpbi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp, .framebuffer = fb,
        .renderArea = {{0, 0}, ext},
        .clearValueCount = load_op == VK_ATTACHMENT_LOAD_OP_CLEAR ? 1 : 0,
        .pClearValues = load_op == VK_ATTACHMENT_LOAD_OP_CLEAR ? &cv : NULL};
    vkCmdBeginRenderPass(cb, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
}

void vk_end_color_pass(VkCommandBuffer cb) {
    if (g_vk.has_dyn_rendering) vk_cmd_end_rendering(cb);
    else vkCmdEndRenderPass(cb);
}

// ---- PS5 Vulkan dispatch (__PROSPERO__; vk.h says why)
// One trampoline symbol per Vulkan command (vk_ps5_funcs.h, made by ps5/gen_vk_funcs.py): `vkFoo: jmp *vk_ps5_fn_vkFoo(%rip)`,
// the pointer filled through RADV's vk_icdGetInstanceProcAddr. Written in assembly because the commands' signatures
// don't matter to a jump - the callers' registers and stack go through untouched. This must stay after the #undefs
// above (a compat macro would rename its command here). A command the driver doesn't have jumps into
// vk_ps5_missing, which stops with a message instead of a jump to 0 (the code asks for the extension functions it
// uses through vkGetDeviceProcAddr and checks them, as on the desktop).
#ifdef __PROSPERO__
#include "vk_ps5_funcs.h"
PFN_vkVoidFunction vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);  // (RADV, linked in)

static void vk_ps5_missing(void) {
    FATAL("a Vulkan command this PS5 driver doesn't have was called (see the backtrace)\n");
}
#define VK_PS5_DEFINE(name, lvl)                                                                                      \
    __attribute__((used, visibility("hidden"))) void *vk_ps5_fn_##name = (void *)vk_ps5_missing;                    \
    __asm__(".text\n.globl " #name "\n.type " #name ",@function\n" #name ":\n\tjmp *vk_ps5_fn_" #name "(%rip)\n"     \
            ".size " #name ", .-" #name "\n");
VK_PS5_FUNCS(VK_PS5_DEFINE)
#undef VK_PS5_DEFINE

enum { VK_PS5_LVL_G, VK_PS5_LVL_I, VK_PS5_LVL_D };
static int vk_ps5_loaded;  // (how much: 1 global, 2 + instance, 3 + device)

void vk_ps5_load_global(void) {
    if (vk_ps5_loaded >= 1) return;
    vk_ps5_loaded = 1;
    // vkGetInstanceProcAddr is the driver's own entry point
    vk_ps5_fn_vkGetInstanceProcAddr = (void *)vk_icdGetInstanceProcAddr;
#define L(name, lvl) \
    if (VK_PS5_LVL_##lvl == VK_PS5_LVL_G && (void *)vk_ps5_fn_##name == (void *)vk_ps5_missing) { \
        void *p = (void *)vk_icdGetInstanceProcAddr(NULL, #name); if (p) vk_ps5_fn_##name = p; }
    VK_PS5_FUNCS(L)
#undef L
    if ((void *)vk_ps5_fn_vkCreateInstance == (void *)vk_ps5_missing) FATAL("the PS5 driver has no vkCreateInstance\n");
}

void vk_ps5_load_instance(VkInstance instance) {
    vk_ps5_load_global();
    if (!instance) return;
    // (also the device-level commands, through the instance: what a call before the device's own lookup would need)
#define L(name, lvl) \
    if (VK_PS5_LVL_##lvl != VK_PS5_LVL_G) { \
        void *p = (void *)vk_icdGetInstanceProcAddr(instance, #name); if (p) vk_ps5_fn_##name = p; }
    VK_PS5_FUNCS(L)
#undef L
    if (vk_ps5_loaded < 2) vk_ps5_loaded = 2;
}

void vk_ps5_load_device(VkDevice device) {
    if (!device) return;
    PFN_vkGetDeviceProcAddr get = (PFN_vkGetDeviceProcAddr)vk_ps5_fn_vkGetDeviceProcAddr;
    if (!get || (void *)get == (void *)vk_ps5_missing) return;
#define L(name, lvl) \
    if (VK_PS5_LVL_##lvl == VK_PS5_LVL_D) { \
        void *p = (void *)get(device, #name); if (p) vk_ps5_fn_##name = p; }
    VK_PS5_FUNCS(L)
#undef L
    vk_ps5_loaded = 3;
}
#endif
