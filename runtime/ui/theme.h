// Super Odyssey PC Recomp's look (runtime/ui): unified obsidian + Mario Red + Coin Gold palette
// across the start page, in-game settings menu, option rows, controls page, and on-screen keyboard.
// (The icon keeps its pipe green: tools/make_icon.py.)
#pragma once
#include "imgui.h"

#define THEME_RGB(r, g, b, a) ImVec4((r) / 255.0f, (g) / 255.0f, (b) / 255.0f, (a))

// The colours in use: the game's Options screen's (#130, owner 2026-12-11: the black look is gone) - a light page, dark
// text, square white bars, a gold-lined white footer - or the same look dark (System > "Dark mode", menu_dark).
struct Theme {
    bool game;              // the game's look
    bool dark;              // its dark version
    float round;            // corner radii, times this
    ImVec4 panel;           // main menu canvas & start card
    ImVec4 sidebar;         // tab bar, description card, info boxes
    ImVec4 surface;         // option rows, secondary buttons
    ImVec4 surface_hover;   // hovered / focused row band
    ImVec4 box, box_hot;    // value control pill, and hovered / focused
    ImVec4 accent, accent_hot, accent_deep, accent_rest, accent_tint;  // primary (CTAs, highlights, sliders): rest, hover, pressed, muted, subtle
    ImVec4 accent_soft;     // text for non-default bindings
    ImVec4 gold;            // focus ring, active underline, slider fill
    ImVec4 coin;            // badges & modified marks
    ImVec4 restart_bg;      // restart banner fill
    ImVec4 text, text_dim, text_off;  // text; secondary text, inactive tabs; greyed-out controls
    ImVec4 line, rim;       // separators; 1px card rim
    ImVec4 warn;            // warnings, conflicts, restart notice
    ImVec4 footer, footer_ink;  // (the game's look) the hint bar's white and its gold line, icons and words
    ImVec4 glass;           // a light film over the surface: hovered tab, alternate table rows, scroll bars
};
extern const Theme *g_theme;                       // option_rows.mm
extern const Theme k_theme_game, k_theme_dark;
// Takes the look the player chose (light: a page drawn as one of the game's own, always light); true when it changed
bool theme_pick(bool light);
#define kPanelV        (g_theme->panel)
#define kSidebarV      (g_theme->sidebar)
#define kSurfaceV      (g_theme->surface)
#define kSurfaceHoverV (g_theme->surface_hover)
#define kBoxV          (g_theme->box)
#define kBoxHotV       (g_theme->box_hot)
#define kAccentV       (g_theme->accent)
#define kAccentHotV    (g_theme->accent_hot)
#define kAccentDeepV   (g_theme->accent_deep)
#define kAccentRestV   (g_theme->accent_rest)
#define kAccentTintV   (g_theme->accent_tint)
#define kAccentSoftV   (g_theme->accent_soft)
#define kGoldV         (g_theme->gold)
#define kCoinV         (g_theme->coin)
#define kRestartBgV    (g_theme->restart_bg)
#define kTextV         (g_theme->text)
#define kTextDimV      (g_theme->text_dim)
#define kTextOffV      (g_theme->text_off)
#define kLineV         (g_theme->line)
#define kRimV          (g_theme->rim)
#define kWarnV         (g_theme->warn)
#define kRound         (g_theme->round)

static inline ImU32 theme_u32(ImVec4 c, float alpha = -1) {  // (faded with the window: the style's Alpha)
    if (alpha >= 0) c.w = alpha;
    if (ImGui::GetCurrentContext()) c.w *= ImGui::GetStyle().Alpha;
    return ImGui::ColorConvertFloat4ToU32(c);
}
#define kAccent theme_u32(kAccentV)
#define kAccentDim theme_u32(kAccentV, 0.43f)
#define kText theme_u32(kTextV)
#define kTextDim theme_u32(kTextDimV)
#define kTextOff theme_u32(kTextOffV)
#define kGold theme_u32(kGoldV)
#define kCoin theme_u32(kCoinV)
#define kRim theme_u32(kRimV)

// The icon's pipe (tools/make_icon.py) in a square of `size` at p: a green pipe with its wider lip, a light stripe and
// a dark shade, and a small gold star above it. bg: the colour behind it (unused, kept for the callers).
static inline void theme_logo(ImDrawList *dl, ImVec2 p, float size, ImU32 col, ImU32 bg) {
    (void)bg;
    float u = size / 16;  // the icon's 16-pixel grid
    auto r = [&](float x, float y, float w, float h, ImU32 c) {
        dl->AddRectFilled(ImVec2(p.x + x * u, p.y + y * u), ImVec2(p.x + (x + w) * u, p.y + (y + h) * u), c);
    };
    ImU32 dark = IM_COL32(16, 80, 36, 255), light = IM_COL32(150, 236, 130, 255), edge = IM_COL32(8, 40, 18, 255);
    ImU32 gold = IM_COL32(245, 197, 66, 255);
    r(4, 9, 8, 7, edge), r(5, 9, 6, 7, col), r(6, 9, 1, 7, light), r(9, 9, 2, 7, dark);  // the body
    r(3, 6, 10, 4, edge), r(3.5f, 6.5f, 9, 3, col), r(4.5f, 6.5f, 1, 3, light), r(10, 6.5f, 2.5f, 3, dark);  // the lip
    r(7, 1, 2, 4, gold), r(6, 2, 4, 2, gold), r(5, 2.5f, 6, 1, gold);  // the star
}
