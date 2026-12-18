// Screen shape (Video tab "Aspect ratio": Fill window). In a window wider than 16:9 the game shows more of its scene at
// the sides (Hor+) and keeps its HUD's shape in the middle; in a narrower one (a Steam Deck's 16:10) its view keeps its
// height and cuts the sides, or (setting "Narrow picture view": Full width) keeps its width and shows more above and
// below (its field of view widened, odyssey_wide_camera); the HUD keeps its 16:9 shape, fitted to the width (a little
// shorter, centred). The recompiler multiplies the game's own screen values (tools/odyssey_patches.py WIDE_SITES): its camera's
// aspect (odyssey_wide_camera: the shape), and the layout width where it sizes the screen (the layouts' projection, the
// life gauge and Cappy's off-screen marker kept on screen, the 2D effects: odyssey_wide / odyssey_wide_drawinfo - the
// shape when wider, 1 when narrower). The renderer allocates the screen targets in the shape (nvn/output_scale.c,
// odyssey_wide_shape).
//
// The shape the window asks for (odyssey_wide_want, render thread) takes effect between game frames, at the camera's
// update (game thread), so everything the game computes in a frame agrees. The layouts' projections are made once per
// scene (al::initDrawInfoDefault): a change rescales them in place - nn::ui2d::DrawInfo's projection matrix (+0x10, 4x4
// column-major; a centred orthographic / perspective one): its x row (offsets 0, 16, 32, 48) scales with 1 / the layout
// width, its y row (offsets 4, 20, 36, 52) by the shape when narrower (the HUD made shorter to keep its shape).
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../settings.h"

static volatile float g_want = 1.0f;  // (render thread) the window's aspect / 16:9 when the image fills it, else 1
static float g_wide = 1.0f;           // (game thread) the shape in effect

static float layout_k(float shape) { return shape > 1.0f ? shape : 1.0f; }  // the layout width's factor
static float hud_y(float shape) {  // the HUD's height factor (ODYSSEY_WIDE_KY=1, tests: never shorter)
    static int off = -1;
    if (off < 0) off = getenv("ODYSSEY_WIDE_KY") && atoi(getenv("ODYSSEY_WIDE_KY")) == 1;
    return shape < 1.0f && !off ? shape : 1.0f;
}

#define NDI 16
static struct {
    uint64_t di;      // nn::ui2d::DrawInfo made by al::initDrawInfoDefault
    bool known;       // its rows read (after the init finished)
    float x[4], y[4]; // its x and y rows as last seen / written
    float k;          // the shape it was made / last rescaled for
    float ky;         // the y factor applied to it so far (1: as the game made it)
} g_di[NDI];
static int g_ndi;
static atomic_flag g_di_busy = ATOMIC_FLAG_INIT;  // (a camera's update and a layout's draw may be on different threads)
static void di_lock(void) { while (atomic_flag_test_and_set_explicit(&g_di_busy, memory_order_acquire)) {} }
static void di_unlock(void) { atomic_flag_clear_explicit(&g_di_busy, memory_order_release); }

// (WIDE_SITES other than the camera's update) the layout width's factor: the shape when wider than 16:9, else 1
float odyssey_wide(void) { return layout_k(g_wide); }
// (renderer) the image's aspect / 16:9
float odyssey_wide_shape(void) { return g_wide; }

void odyssey_wide_want(float k) { g_want = k >= 0.5f && k < 8.0f ? k : 1.0f; }

static float *di_x(uint64_t di, int i) { return (float *)(uintptr_t)(di + 0x10 + 16 * i); }
static float *di_y(uint64_t di, int i) { return (float *)(uintptr_t)(di + 0x14 + 16 * i); }

// (WIDE_SITES: al::initDrawInfoDefault, x20 = the DrawInfo) a layouts' projection made for the shape in effect
float odyssey_wide_drawinfo(uint64_t di) {
    di_lock();
    int i = 0;
    while (i < g_ndi && g_di[i].di != di) i++;
    if (i == g_ndi) {
        if (g_ndi < NDI) g_ndi++;
        else memmove(g_di, g_di + 1, (NDI - 1) * sizeof g_di[0]), i = NDI - 1;  // (the oldest goes)
    }
    g_di[i].di = di;
    g_di[i].known = false;
    g_di[i].k = g_wide;
    g_di[i].ky = 1.0f;
    di_unlock();
    {   // ODYSSEY_LOG_WIDE=1: each layouts' projection made (which ones the shape reaches)
        static int lg = -1;
        if (lg < 0) lg = getenv("ODYSSEY_LOG_WIDE") != NULL;
        Cpu *c = lg ? kernel_current_cpu() : NULL;
        if (lg) LOG("[wide] drawinfo %llx made (slot %d of %d, shape %.3f, lr %llx)\n", (unsigned long long)di, i, g_ndi, g_wide,
                    c ? (unsigned long long)c->x[30] : 0ull);
    }
    return layout_k(g_wide);
}

// (WIDE_SITES: al::CameraPoseUpdater::update, before its projection) the window's shape takes effect
// Narrower than 16:9 (16:10, 4:3, Fill on a Steam Deck), with Display > "Narrow picture view" at Full width
// (narrow_view = full; #112): the view keeps the 16:9 one's width and shows more above and below (Vert+). Cropped sides
// (the default) keeps its height and cuts the sides (Hor-). The projection's arguments are in registers here (s0 near,
// s1 far, s2 the vertical field of view in radians, s3 the aspect, which the caller multiplies by the shape): the field
// of view is widened so tan(fovy / 2) x aspect stays the 16:9 one. Only the register: the camera's own value (and so
// the next frame's) is untouched, and a change in the menu takes effect at the next frame.
static float camera_shape(void);
float odyssey_wide_camera(void) {
    float k = camera_shape();
    Cpu *c;
    extern bool odyssey_pause_menu_open(void);  // (hle/odyssey_120.c: the pause menu's model needs the unwidened view)
    extern uint64_t renderer_present_count(void);
    {   // ODYSSEY_LOG_WIDE=1: the view widened or left as with Cropped sides
        static int lg = -1, was = -1;
        if (lg < 0) lg = getenv("ODYSSEY_LOG_WIDE") != NULL;
        int now = k < 1.0f && g_settings.narrow_full ? (odyssey_pause_menu_open() ? 1 : 2) : 0;
        if (lg && now != was) LOG("[wide] view at frame %llu: %s\n", (unsigned long long)renderer_present_count(), now == 2 ? "widened" : now ? "cropped (pause menu)" : "as it is"), was = now;
    }
    if (k < 1.0f && g_settings.narrow_full && !odyssey_pause_menu_open() && (c = kernel_current_cpu())) {
        float *fovy = (float *)&c->v[2];
        if (*fovy > 0.01f && *fovy < 3.0f) {
            float f = 2.0f * atanf(tanf(*fovy * 0.5f) / k);
            *fovy = f < 3.0f ? f : 3.0f;
        }
    }
    return k;
}

static void di_made(int i) {  // (made since: its rows, and the HUD's height when narrower)
    if (g_di[i].known || g_di[i].k != g_wide) return;
    float ky = hud_y(g_wide);
    for (int j = 0; j < 4; j++) {
        g_di[i].x[j] = *di_x(g_di[i].di, j);
        if (ky != 1.0f) *di_y(g_di[i].di, j) *= ky;
        g_di[i].y[j] = *di_y(g_di[i].di, j);
    }
    g_di[i].ky = ky;
    g_di[i].known = true;
}

// (odyssey_120.c layout_draw) a layout about to be drawn with this projection: a screen without a camera - a new game's
// Start / Start in Assist Mode after a save was loaded - never got its height, its menu stretched (#289)
void odyssey_wide_layout(uint64_t di) {
    if (g_wide >= 1.0f) return;
    di_lock();
    for (int i = 0; i < g_ndi; i++) if (g_di[i].di == di) { di_made(i); break; }
    di_unlock();
}

static float camera_shape(void) {
    float want = g_want;
    di_lock();
    for (int i = 0; i < g_ndi; i++) di_made(i);
    if (want == g_wide) { di_unlock(); return g_wide; }
    LOG("[wide] %.3f -> %.3f\n", g_wide, want);
    for (int i = 0; i < g_ndi; i++) {
        // still the matrix it was (a finished scene's DrawInfo may be gone, its memory reused): else forgotten
        bool same = g_di[i].known && g_di[i].k == g_wide;
        for (int j = 0; same && j < 4; j++)
            same = !memcmp(di_x(g_di[i].di, j), &g_di[i].x[j], 4) && !memcmp(di_y(g_di[i].di, j), &g_di[i].y[j], 4);
        if (!same) { g_di[i--] = g_di[--g_ndi]; continue; }
        float fx = layout_k(g_wide) / layout_k(want), ky = hud_y(want), fy = ky / g_di[i].ky;
        for (int j = 0; j < 4; j++) {
            *di_x(g_di[i].di, j) = g_di[i].x[j] = g_di[i].x[j] * fx;
            *di_y(g_di[i].di, j) = g_di[i].y[j] = g_di[i].y[j] * fy;
        }
        g_di[i].k = want, g_di[i].ky = ky;
    }
    g_wide = want;
    di_unlock();
    return g_wide;
}


