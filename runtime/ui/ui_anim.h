// Lightweight framerate-independent UI animations, gliding focus/tab pills, and toast notifications.
// Respects g_settings.reduce_motion so users who prefer instant transitions get zero easing.
#pragma once
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "imgui.h"
#include "theme.h"
#ifdef __cplusplus
extern "C" {
#endif
#include "../settings.h"
#ifdef __cplusplus
}
#endif

static inline float ui_anim_dt(void) {
    float dt = ImGui::GetIO().DeltaTime;
    if (dt <= 0.0f) return 1.0f / 60.0f;
    return dt > 0.05f ? 0.05f : dt;
}

static inline float ui_damp(float cur, float target, float speed) {
    if (g_settings.reduce_motion || fabsf(target - cur) < 0.0005f) return target;
    float alpha = 1.0f - expf(-speed * ui_anim_dt());
    return cur + (target - cur) * alpha;
}

static inline ImVec4 ui_lerp_col(const ImVec4 &a, const ImVec4 &b, float t) {
    if (t <= 0.0f) return a;
    if (t >= 1.0f) return b;
    return ImVec4(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t);
}

// Per-widget damped float state (fixed 256-slot open-addressed cache, zero heap allocations).
static inline float ui_anim_float(ImGuiID id, float target, float speed, float init_val = -1.0f) {
    enum { CAP = 256 };
    struct Slot { ImGuiID id; float val; int last_frame; };
    static Slot tab[CAP];
    int frame = ImGui::GetFrameCount();
    unsigned h = (id * 2654435761u) & (CAP - 1);
    int stale = -1;
    for (int i = 0; i < CAP; i++) {
        unsigned idx = (h + (unsigned)i) & (CAP - 1);
        if (tab[idx].id == id) {
            if (frame - tab[idx].last_frame > 4) tab[idx].val = init_val >= 0.0f ? init_val : target;
            else tab[idx].val = ui_damp(tab[idx].val, target, speed);
            tab[idx].last_frame = frame;
            return tab[idx].val;
        }
        if (tab[idx].id == 0) {
            tab[idx] = {id, init_val >= 0.0f ? init_val : target, frame};
            return tab[idx].val;
        }
        if (stale < 0 && frame - tab[idx].last_frame > 180) stale = (int)idx;
    }
    if (stale >= 0) {
        tab[stale] = {id, init_val >= 0.0f ? init_val : target, frame};
        return tab[stale].val;
    }
    return target;
}

// Gentle Mario Red breathing pulse for controller/keyboard focus outline (static when reduce_motion is on).
static inline float ui_focus_pulse(void) {
    if (g_settings.reduce_motion) return 1.0f;
    return 0.72f + 0.28f * sinf((float)ImGui::GetTime() * 4.5f);
}

// Shared toast notification queue (rendered in the foreground draw list, bottom-right corner).
struct UiToastState {
    struct Entry { char text[160]; double born; };
    Entry items[4];
    int count;
};

static inline UiToastState &ui_toast_state(void) {
    static UiToastState s;
    return s;
}

static inline void ui_toast_push(const char *msg) {
    if (!msg || !*msg) return;
    UiToastState &s = ui_toast_state();
    double now = ImGui::GetCurrentContext() ? ImGui::GetTime() : 0.0;
    if (s.count >= 4) {
        memmove(&s.items[0], &s.items[1], 3 * sizeof(s.items[0]));
        s.count = 3;
    }
    snprintf(s.items[s.count].text, sizeof s.items[s.count].text, "%s", msg);
    s.items[s.count].born = now;
    s.count++;
}

static inline void ui_toast_draw(float scale) {
    UiToastState &s = ui_toast_state();
    if (!s.count || !ImGui::GetCurrentContext()) return;
    double now = ImGui::GetTime();
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    float fs = ImGui::GetFontSize(), pad_x = 18 * scale, pad_y = 11 * scale, gap = 8 * scale;
    float y = ds.y - 24 * scale;
    int dst = 0;
    for (int i = 0; i < s.count; i++) {
        double age = now - s.items[i].born;
        if (age < 0.0) { s.items[i].born = now; age = 0.0; }
        if (age > 3.2) continue;
        s.items[dst++] = s.items[i];
    }
    s.count = dst;
    for (int i = s.count - 1; i >= 0; i--) {
        double age = now - s.items[i].born;
        float alpha = 1.0f;
        float slide = 0.0f;
        if (!g_settings.reduce_motion) {
            if (age < 0.18) {
                float t = (float)(age / 0.18);
                alpha = t;
                slide = (1.0f - t) * (1.0f - t) * 18.0f * scale;
            } else if (age > 2.65) {
                alpha = fmaxf(0.0f, (float)((3.2 - age) / 0.55));
            }
        }
        ImVec2 ts = ImGui::CalcTextSize(s.items[i].text);
        float bw = ts.x + 2 * pad_x + 8 * scale;
        float bh = ts.y + 2 * pad_y;
        ImVec2 a(ds.x - 24 * scale - bw, y - bh + slide);
        ImVec2 b(ds.x - 24 * scale, y + slide);
        dl->AddRectFilled(a, b, theme_u32(kSidebarV, 0.96f * alpha), 8 * scale);
        dl->AddRect(a, b, theme_u32(kRimV, 0.20f * alpha), 8 * scale, 0, fmaxf(1.0f, scale));
        dl->AddRectFilled(ImVec2(a.x, a.y + 4 * scale), ImVec2(a.x + 4 * scale, b.y - 4 * scale),
                          theme_u32(kAccentV, alpha), 2 * scale);
        dl->AddText(ImVec2(a.x + pad_x + 4 * scale, a.y + pad_y), theme_u32(kTextV, alpha), s.items[i].text);
        y -= bh + gap;
    }
}
