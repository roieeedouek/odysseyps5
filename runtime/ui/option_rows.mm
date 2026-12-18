// Two-pane settings pages (see option_rows.h): rows on the left, the selected / hovered row's description on the right.
#include <set>
#include <functional>
#include <vector>
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>

#include "imgui.h"
#include "imgui_internal.h"  // (SetKeyOwner, NavCursorVisible)

#include "option_rows.h"
#include "option_notes.h"
#include "game_page.h"  // (feed_*: the rows as data for the game's own lists)
#include "../rt.h"  // (LOG)
#include "../settings.h"  // (reduce_motion)
#include "i18n.h"
#include "osk.h"
#include "theme.h"
#include "ui_anim.h"
extern "C" void menu_rec(const char *fmt, ...);  // (menu.mm: the menu recorder)

// The look (theme.h): the game's Options screen's
const Theme k_theme_game = {
    .game = true, .round = 0,
    .panel = THEME_RGB(216, 215, 211, 1.0f), .sidebar = THEME_RGB(228, 227, 224, 1.0f),
    .surface = THEME_RGB(216, 215, 211, 1.0f), .surface_hover = THEME_RGB(255, 255, 255, 1.0f),
    .box = THEME_RGB(204, 203, 198, 1.0f), .box_hot = THEME_RGB(236, 235, 231, 1.0f),
    .accent = THEME_RGB(230, 0, 18, 1.0f), .accent_hot = THEME_RGB(255, 45, 60, 1.0f),
    .accent_deep = THEME_RGB(176, 0, 14, 1.0f), .accent_rest = THEME_RGB(200, 20, 36, 0.9f),
    .accent_tint = THEME_RGB(230, 0, 18, 0.12f), .accent_soft = THEME_RGB(140, 106, 0, 1.0f),
    .gold = THEME_RGB(230, 0, 18, 1.0f), .coin = THEME_RGB(176, 138, 0, 1.0f),
    .restart_bg = THEME_RGB(255, 214, 110, 0.55f),
    .text = THEME_RGB(44, 44, 44, 1.0f), .text_dim = THEME_RGB(92, 91, 88, 1.0f), .text_off = THEME_RGB(158, 157, 152, 1.0f),
    .line = THEME_RGB(0, 0, 0, 0.20f), .rim = THEME_RGB(0, 0, 0, 0.14f),
    .warn = THEME_RGB(140, 84, 0, 1.0f),
    .footer = THEME_RGB(255, 255, 255, 1.0f), .footer_ink = THEME_RGB(184, 151, 0, 1.0f),
    .glass = THEME_RGB(0, 0, 0, 1.0f),
};
// Dark mode: the same shapes on a charcoal page - the selected row a lighter bar, the red and the gold a little brighter
const Theme k_theme_dark = {
    .game = true, .dark = true, .round = 0,
    .panel = THEME_RGB(30, 30, 32, 1.0f), .sidebar = THEME_RGB(22, 22, 24, 1.0f),
    .surface = THEME_RGB(30, 30, 32, 1.0f), .surface_hover = THEME_RGB(66, 66, 70, 1.0f),
    .box = THEME_RGB(46, 46, 49, 1.0f), .box_hot = THEME_RGB(84, 84, 89, 1.0f),
    .accent = THEME_RGB(236, 36, 50, 1.0f), .accent_hot = THEME_RGB(255, 72, 84, 1.0f),
    .accent_deep = THEME_RGB(176, 12, 26, 1.0f), .accent_rest = THEME_RGB(214, 40, 54, 0.9f),
    .accent_tint = THEME_RGB(236, 36, 50, 0.20f), .accent_soft = THEME_RGB(240, 200, 84, 1.0f),
    .gold = THEME_RGB(236, 36, 50, 1.0f), .coin = THEME_RGB(240, 196, 60, 1.0f),
    .restart_bg = THEME_RGB(96, 68, 12, 0.75f),
    .text = THEME_RGB(238, 238, 236, 1.0f), .text_dim = THEME_RGB(176, 176, 174, 1.0f), .text_off = THEME_RGB(112, 112, 114, 1.0f),
    .line = THEME_RGB(255, 255, 255, 0.16f), .rim = THEME_RGB(255, 255, 255, 0.12f),
    .warn = THEME_RGB(255, 196, 92, 1.0f),
    .footer = THEME_RGB(18, 18, 20, 1.0f), .footer_ink = THEME_RGB(222, 186, 52, 1.0f),
    .glass = THEME_RGB(255, 255, 255, 1.0f),
};
const Theme *g_theme = &k_theme_game;
bool theme_pick(bool light) {
    const Theme *want = g_settings.menu_dark && !light ? &k_theme_dark : &k_theme_game, *was = g_theme;
    g_theme = want;
    return want != was;
}

static bool g_only;  // (opt_native: the game's page)
static bool g_cap_want;  // (the game's page: the selected row's cap, glided there by opt_end)
static ImVec2 g_cap_at;
static float g_cap_h;
void opt_native(bool on) { g_only = on; }
bool opt_native_on(void) { return g_only; }
void opt_native_section(const char *title) {  // (a grey bar across the column, the title in white - as the game's)
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x, fs = ImGui::GetFontSize(), h = fs * 1.35f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), theme_u32(ImVec4(112 / 255.0f, 112 / 255.0f, 110 / 255.0f, 0.9f)));
    dl->AddText(ImVec2(p.x + fs * 0.3f, p.y + (h - fs) * 0.5f), theme_u32(ImVec4(1, 1, 1, 1)), tr(title));
    ImGui::Dummy(ImVec2(w, h));
}

// (the game's look) the selected row's cursor, where the game has its cap: a small red cap in a box `h` high at p
// The game's cursor cap (#130: the game's Options cursor next to PC Settings' did not look the same): its outline,
// traced from the game's own at 1280 x 720 (53 x 28 pixels), pure red over a soft shadow; it rocks a little, as the
// game's does. x, y: 0..1 of its box, y down.
static const float k_cap_outline[][2] = {
    {0.000f, 0.536f}, {0.019f, 0.464f}, {0.057f, 0.429f}, {0.151f, 0.429f}, {0.170f, 0.464f}, {0.321f, 0.214f},
    {0.453f, 0.071f}, {0.560f, 0.020f}, {0.660f, 0.000f}, {0.755f, 0.071f}, {0.792f, 0.143f}, {0.830f, 0.571f},
    {0.887f, 0.571f}, {0.981f, 0.643f}, {1.000f, 0.714f}, {0.887f, 0.857f}, {0.623f, 0.960f}, {0.400f, 0.964f},
    {0.170f, 0.964f}, {0.094f, 0.929f}, {0.038f, 0.821f}, {0.019f, 0.714f}};
static void game_cap(ImDrawList *dl, ImVec2 c, float h, float tilt) {
    float w = h * 53.0f / 28.0f, cs = cosf(tilt), sn = sinf(tilt);
    const int n = sizeof k_cap_outline / sizeof *k_cap_outline;
    ImVec2 pts[n];
    for (int pass = 0; pass < 2; pass++) {
        float dy = pass ? 0 : h * 0.08f;
        for (int i = 0; i < n; i++) {
            float x = (k_cap_outline[i][0] - 0.5f) * w, y = (k_cap_outline[i][1] - 0.5f) * h;
            pts[i] = ImVec2(c.x + x * cs - y * sn, c.y + dy + x * sn + y * cs);
        }
        dl->AddConcavePolyFilled(pts, n, pass ? IM_COL32(255, 0, 0, 255) : IM_COL32(0, 0, 0, 46));
    }
}
static void cap_cursor(ImDrawList *dl, ImVec2 c, float h) {
    if (g_theme->game) {
        float rock = g_settings.reduce_motion ? 0 : sinf((float)ImGui::GetTime() * 3.2f) * 0.07f;
        game_cap(dl, c, h, rock);
        return;
    }
    ImU32 red = theme_u32(kAccentV), deep = theme_u32(kAccentDeepV);
    float u = h * 0.5f;
    dl->PathArcTo(ImVec2(c.x - 0.1f * u, c.y + 0.35f * u), u * 0.8f, 3.14159f, 6.28318f, 20);
    dl->PathFillConvex(red);
    dl->AddEllipseFilled(ImVec2(c.x + 0.45f * u, c.y + 0.38f * u), ImVec2(u * 0.75f, u * 0.2f), deep, 0, 20);
    dl->AddEllipseFilled(ImVec2(c.x - 0.1f * u, c.y + 0.34f * u), ImVec2(u * 0.8f, u * 0.17f), red, 0, 20);
}

extern "C" float renderer_picture_aspect(void);  // (runtime/nvn/vulkan/device.c)
static float g_scale = 1;
static std::string g_desc_hover, g_desc_focus, g_desc_shown;  // this frame's hovered / selected row, and the last shown
static std::string g_desc_first;  // the page's first row (shown until a row is selected or hovered)
const char *opt_native_desc(void) { return g_desc_shown.c_str(); }
static std::string g_title_hover, g_title_focus, g_title_shown, g_title_first;  // their rows' labels (the card's title)
static int g_row_toggle = -1;  // (opt_toggle -> row: the toggle's state)
static float g_row_slider = -1;  // (opt_int_slider -> row: the value's place on its track, 0..1; -1 not a slider)
static bool g_next_dropdown;     // (opt_next_dropdown -> the next opt_choice / opt_choice_avail: a dropdown list)
static std::string g_row_note;   // (opt_next_note -> the next row: a line under its description, already in the menu's language)
void opt_next_note(const char *note) { g_row_note = note ? note : ""; }
static bool g_row_chevron;       // (-> row: a dropdown's chevron in the box instead of the arrows)
static const char *g_row_seg[2]; // (opt_choice with two choices -> row: drawn as a switch with their names, like On | Off)
static ImVec2 g_row_min, g_row_max;  // (the last row's rectangle, before the gap under it: dropdown_list)
static int g_dropdown_frame = -10;   // (the last frame a dropdown's list was open)
// (B / Esc closing a dropdown's list closes it before the menu looks: the menu leaves that B / Esc alone)
bool opt_dropdown_recent(void) { return ImGui::GetFrameCount() - g_dropdown_frame <= 2; }
static float g_slider_drag = -1;  // (row -> opt_int_slider: where the mouse holds the track, 0..1; -1 not dragged)
static bool g_slider_reset;       // (row -> opt_*slider: Y or right-click resets slider to default)
static std::string g_page, g_page_shown;  // this page's id, and the page g_desc_shown belongs to
static bool g_next_disabled;
void opt_disable_next(void) { g_next_disabled = true; }
static bool g_next_restart;
void opt_next_restart(void) { g_next_restart = true; }
static char g_filter[96];
void opt_set_filter(const char *query) { snprintf(g_filter, sizeof g_filter, "%s", query ? query : ""); }
bool opt_filter_active(void) { return g_filter[0] != 0; }
static bool contains_ci(const char *hay, const char *needle) {
    if (!needle || !*needle) return true;
    if (!hay || !*hay) return false;
    size_t nl = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nl) return true;
    }
    return false;
}
static int g_indent;
static bool g_focus_req, g_take_first;  // (opt_focus_first: requested / this page's first row takes it)
static bool g_take_next;  // (opt_focus_next)
void opt_focus_next(void) { g_take_next = true; }
void opt_focus_first(bool on) { g_focus_req = on; }
static bool g_held;  // the last row's left / right has been held a while (steppers go faster)
void opt_indent(int step) { g_indent = g_indent + step < 0 ? 0 : g_indent + step; }

static int g_lr_block_until = -1;  // (frame count) left / right don't change a row until then
static ImGuiID g_down_from;      // (opt_end) Down pressed on this item of the page, in this window, at this frame:
static ImGuiWindow *g_down_win;   // opt_begin puts the cursor back on it if the move left the page
static int g_down_frame = -10;
static bool g_last_row_focused;
static ImGuiID g_row_focus_id;    // (row) the row with the cursor  // (row) the row drawn last has the cursor: after a page's rows, its last one
void opt_begin(const char *id, float scale) {
    if (feed_on()) { g_next_disabled = g_next_restart = g_next_dropdown = false, g_row_note.clear(); return; }
    g_scale = scale;
    g_take_first = g_focus_req;
    g_focus_req = false;
    if (g_take_first) {
        ImGui::NavMoveRequestCancel();  // (this frame's Down goes to the first row instead)
        // (the Right / A that came into the page from the sidebar isn't also the first row's change - it flipped
        // "Early frame hand-off" when entering Performance)
        g_lr_block_until = ImGui::GetFrameCount() + 1;
    }
    {   // (opt_end) a Down that took the cursor out of the page (to the tab bar): back to where it was
        ImGuiContext *g = ImGui::GetCurrentContext();
        int age = ImGui::GetFrameCount() - g_down_frame;
        bool inside = false;  // (the new place in the page or a child of it: an ordinary move)
        for (ImGuiWindow *w = g->NavWindow; w; w = w->ParentWindow) if (w == g_down_win) inside = true;
        if (age >= 1 && age <= 3 && g_down_win && g->NavWindow && !inside &&
            g->NavWindow->RootWindow == g_down_win->RootWindow && g->NavId != g_down_from) {
            ImGui::SetFocusID(g_down_from, g_down_win);
            ImGui::SetNavCursorVisible(true);
            g_down_frame = -10;
            menu_rec("Down at the page's end: the cursor stays");
        }
    }
    g_indent = 0;
    g_desc_hover.clear(), g_desc_focus.clear(), g_title_hover.clear(), g_title_focus.clear();
    g_page = id;
    if (g_only) {  // (the native page: its rows in the page's own column)
        ImGui::PushID(id);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 0));
        return;
    }
    ImVec2 avail = ImGui::GetContentRegionAvail();
    ImGui::PushID(id);
    // (on an ultrawide screen the rows stop growing - about as wide as the page is tall - and the picture takes the rest)
    ImGui::BeginChild("##rows", ImVec2(fminf(avail.x * 0.52f, avail.y * 1.05f), avail.y), ImGuiChildFlags_None, ImGuiWindowFlags_NavFlattened);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(ImGui::GetStyle().ItemSpacing.x, 6 * scale));  // (rows close)
    g_desc_first.clear(), g_title_first.clear();
}

void opt_section(const char *title) {
    if (feed_on()) { feed_heading(title); return; }
    if (g_filter[0]) return;  // hide section headers during active search filtering
    if (g_only) { opt_native_section(title); return; }  // (the game's page: its grey bar)
    std::string n = tr(title);  // (as written, centred between two hairlines)
    if (ImGui::GetCursorPosY() > ImGui::GetStyle().WindowPadding.y + 1) ImGui::Dummy(ImVec2(0, 10 * g_scale));
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x, fs = ImGui::GetFontSize(), tw = ImGui::CalcTextSize(n.c_str()).x;
    float cy = p.y + fs * 0.55f, mid = p.x + w * 0.5f, g = fs * 0.6f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    dl->AddLine(ImVec2(p.x, cy), ImVec2(mid - tw * 0.5f - g, cy), theme_u32(kLineV), fmaxf(1, g_scale));
    dl->AddLine(ImVec2(mid + tw * 0.5f + g, cy), ImVec2(p.x + w, cy), theme_u32(kLineV), fmaxf(1, g_scale));
    dl->AddText(ImVec2(mid - tw * 0.5f, p.y), kTextDim, n.c_str());
    ImGui::Dummy(ImVec2(w, fs * 1.15f));
}

// (a fed page, game_page.h) the flags set for the next row, used up by it
static bool fed_values(const char *label, const char *const *names, int n, int cur, int def, bool loop, int *pick) {
    bool off = g_next_disabled, restart = g_next_restart;
    g_next_disabled = g_next_restart = g_next_dropdown = false;
    g_row_note.clear();
    return feed_values(label, names, n, cur, def, loop, off, restart, pick);
}
// a slider's values, one by one (the value set outside its steps is shown as it is, in its nearest one's place)
static bool fed_steps(const char *label, double *v, double lo, double hi, double step, double def, const char *lo_name,
                      const std::function<std::string(double)> &text) {
    int n = (int)floor((hi - lo) / step + 1.5), pick = 0;
    auto at = [&](double x) { int i = (int)lround((x - lo) / step); return i < 0 ? 0 : i >= n ? n - 1 : i; };
    int cur = at(*v);
    std::vector<std::string> s(n);
    std::vector<const char *> p(n);
    for (int i = 0; i < n; i++) {
        s[i] = i == cur && fabs(lo + i * step - *v) > step * 0.01 ? text(*v) : i == 0 && lo_name ? lo_name : text(lo + i * step);
        p[i] = s[i].c_str();
    }
    if (!fed_values(label, p.data(), n, cur, at(def), false, &pick)) return false;
    *v = lo + pick * step;
    return true;
}
static std::string fmt_int(const char *fmt, double v) {
    char b[64];
    snprintf(b, sizeof b, fmt, (int)lround(v));
    return b;
}

// One row: draws it, handles A / click and left / right while selected. Returns 2 (A / click), -1 / +1 (left / right) or 0.
// arrows: ◀ value ▶ (a choice of several, or a stepper): left / right step it, and the arrows click too
// Look (theme.h): a flat dark row, the label as written; selected / hovered: lighter, with a red bar on its left.
static int row(const char *label_en, const std::string &value_en, bool changed, const char *desc_en, bool upper = false,
               bool arrows = false, bool repeat = false) {
    if (feed_on()) {  // (an action; the rows with values: fed_values)
        bool off = g_next_disabled;
        g_next_disabled = g_next_restart = false;
        g_row_note.clear(), g_row_toggle = -1, g_row_slider = -1, g_row_chevron = false;
        return feed_action(label_en, value_en.c_str(), off) ? 2 : 0;
    }
    // Active search filter: skip non-matching rows cleanly while consuming single-row flags.
    if (g_filter[0]) {
        const char *l_tr = tr(label_en);
        const char *d_tr = desc_en ? tr(desc_en) : "";
        if (!contains_ci(label_en, g_filter) && !contains_ci(l_tr, g_filter) &&
            !contains_ci(desc_en, g_filter) && !contains_ci(d_tr, g_filter)) {
            g_next_disabled = false;
            g_next_restart = false;
            g_row_toggle = -1;
            g_row_chevron = false;
            g_row_slider = -1;
            g_slider_drag = -1;
            g_slider_reset = false;
            g_row_seg[0] = g_row_seg[1] = NULL;
            g_row_note.clear();
            return 0;
        }
    }
    ImGui::PushID(label_en);  // (the English one: the same row whatever the menu's language)
    // (the menu's language: runtime/ui/i18n.h - label, value and description as shown)
    const char *label = tr(label_en), *desc = tr(desc_en);
    static std::string with_note;  // (opt_next_note: a live line under the description - the memory a choice takes)
    if (!g_row_note.empty()) {
        with_note = g_row_note + (desc && *desc ? std::string("\n\n") + desc : std::string());  // (first: long ones scroll)
        desc = with_note.c_str();
        g_row_note.clear();
    }
    // (the option's plain-English note on top: what it does, what is recommended - option_notes.h)
    std::string noted;
    if (const OptionNote *n = option_note(label_en)) {
        const char *sum = tr(n->summary);  // (left out when the description already starts with it: "The game's volume.")
        if (sum[0] && !(desc && !strncmp(desc, sum, strlen(sum)))) noted = std::string(sum) + "\n";
        noted += std::string(tr("Recommended:")) + " " + tr(n->recommended);
        if (desc && *desc) noted += std::string("\n\n") + desc;
        desc = noted.c_str();
    }
    std::string value = tr(value_en.c_str());
    // "(Recommended)" beside the recommended value (option_notes.h tagged): smaller and dimmer than the value, and
    // dropped - never squeezing the label - where the row has no room for it
    const char *tag = NULL;
    if (const OptionNote *n = option_note(label_en); n && n->tagged && value_en == n->tagged) tag = tr("(Recommended)");
    if (g_indent) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + g_indent * 28 * g_scale);  // (an option of the row above)
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x, h = ImGui::GetFontSize() * (g_only ? 1.75f : 1.9f);
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // (the row's own border shows the selection)
    bool clicked = ImGui::InvisibleButton("##row", ImVec2(w, h), ImGuiButtonFlags_EnableNav);
    ImGuiID row_id = ImGui::GetItemID();
    ImGui::PopStyleColor();
    if (g_take_first || g_take_next) {  // (opt_focus_first / opt_focus_next)
        ImGui::SetFocusID(row_id, ImGui::GetCurrentWindow());
        ImGui::SetNavCursorVisible(true);
        if (g_take_first) ImGui::SetScrollY(0);  // (the page's top: its first section's heading stays in view)
        g_take_first = g_take_next = false;
    }
    bool off = g_next_disabled;  // (greyed out: still selectable, so its description shows, but it can't change)
    g_next_disabled = false;
    bool restart_badge = g_next_restart;
    g_next_restart = false;
    bool hov = ImGui::IsItemHovered(), foc = ImGui::IsItemFocused() && ImGui::GetCurrentContext()->NavCursorVisible;
    g_last_row_focused = ImGui::IsItemFocused();
    if (g_last_row_focused) g_row_focus_id = row_id;  // (opt_end's recorder: a row logs itself)
    bool blocked = ImGui::GetFrameCount() <= g_lr_block_until;
    int step = clicked && !off && !blocked ? 2 : 0;
    g_held = false;
    g_slider_reset = false;
    if (foc && !off && !blocked) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft, repeat) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickLeft, repeat) ||
            ImGui::IsKeyPressed(ImGuiKey_LeftArrow, repeat))
            step = -1;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, repeat) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight, repeat) ||
            ImGui::IsKeyPressed(ImGuiKey_RightArrow, repeat))
            step = 1;
        for (ImGuiKey k : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickLeft,
                           ImGuiKey_GamepadLStickRight, ImGuiKey_LeftArrow, ImGuiKey_RightArrow})
            if (ImGui::GetKeyData(k)->DownDuration > 1.0f) g_held = true;
    }
    // left / right belong to the selected row - every row: greyed-out ones, buttons, and on the frame it is entered
    // (navigation would otherwise move sideways: with the tabs on top that jumped to a tab or to the far side of the
    // page, owner 2026-11-20)
    if (foc)
        for (ImGuiKey k : {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickLeft,
                           ImGuiKey_GamepadLStickRight, ImGuiKey_LeftArrow, ImGuiKey_RightArrow})
            ImGui::SetKeyOwner(k, row_id);
    if (foc) g_desc_focus = desc ? desc : "", g_title_focus = label;
    if (foc) {  // (diagnosis 2026-11-21: the menu opened on its last option on a Steam Deck - which row the cursor lands on)
        static std::string last;
        static int nlog;
        if (last != label && nlog++ < 300) LOG("[menufocus] %s (ImGui frame %d)\n", label, ImGui::GetFrameCount());
        if (last != label) menu_rec("cursor on \"%s\"", label_en);
        last = label;
    }
    if (hov) g_desc_hover = desc ? desc : "", g_title_hover = label;
    if (g_desc_first.empty() && desc) g_desc_first = desc, g_title_first = label;

    ImDrawList *dl = ImGui::GetWindowDrawList();
    int tog = g_row_toggle;  // (opt_toggle: 1 On, 0 Off; -1 not a toggle)
    g_row_toggle = -1;
    bool chev = g_row_chevron;  // (a dropdown: a chevron at the box's right end)
    g_row_chevron = false;
    float sl = g_row_slider;  // (opt_int_slider: a track filled to the value, dragged with the mouse)
    g_row_slider = -1;
    g_slider_drag = -1;
    if (sl >= 0 && !off && ((foc && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false)) ||
                            (hov && !g_only && ImGui::IsMouseClicked(ImGuiMouseButton_Right)))) {  // (the game's page: back)
        g_slider_reset = true;
    }
    bool has_box = tog >= 0 || !value.empty();
    if (g_only) {  // the game's own page: label, then < value >; the selected row a white bar with the cap beside it
        g_row_seg[0] = g_row_seg[1] = NULL;
        // one row lit, as in the game's menus (#130: the cap's row and the one under the mouse were both lit): the
        // pointer moved onto a row selects it
        ImGuiIO &io = ImGui::GetIO();
        if (hov && !foc && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0) && !ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
            ImGui::SetFocusID(row_id, ImGui::GetCurrentWindow());
            ImGui::SetNavCursorVisible(true);
            foc = true;
        }
        bool lit = foc;
        float fs = ImGui::GetFontSize(), lit_t = ui_anim_float(row_id ^ 0x101u, lit ? 1.0f : 0.0f, 18.0f, lit ? 1.0f : 0.0f);
        if (lit_t > 0.02f) dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), theme_u32(kSurfaceHoverV, lit_t));
        dl->AddLine(ImVec2(p.x, p.y + h - 1), ImVec2(p.x + w, p.y + h - 1), theme_u32(kLineV), fmaxf(1, g_scale));
        if (foc) g_cap_want = true, g_cap_at = ImVec2(p.x - h * 0.56f, p.y + h * 0.5f), g_cap_h = h * 0.62f;  // (drawn by opt_end)
        float vx0 = p.x + w * 0.62f, vx1 = p.x + w - fs * 0.4f, aw = fs * 0.32f, cy = p.y + h * 0.5f;
        ImU32 ink = off ? kTextOff : kText;
        dl->PushClipRect(p, ImVec2(has_box ? vx0 - fs * 0.3f : p.x + w, p.y + h), true);
        dl->AddText(ImGui::GetFont(), fs, ImVec2(p.x + fs * 0.3f, p.y + (h - fs) * 0.5f), ink, label);
        dl->PopClipRect();
        bool steps = tog >= 0 || arrows || sl >= 0;  // (a value to step; an action's value - "Check now" - has no arrows)
        if (has_box) {
            ImU32 arrow = off ? theme_u32(kTextOffV, 0.4f) : theme_u32(kTextV, foc ? 0.95f : 0.18f);
            float th = fmaxf(1.5f, fs * 0.11f);
            ImVec2 l[3] = {{vx0 + aw, cy - aw}, {vx0, cy}, {vx0 + aw, cy + aw}}, r[3] = {{vx1 - aw, cy - aw}, {vx1, cy}, {vx1 - aw, cy + aw}};
            if (steps) dl->AddPolyline(l, 3, arrow, 0, th), dl->AddPolyline(r, 3, arrow, 0, th);
            float room = vx1 - vx0 - 2 * aw - fs, vw = ImGui::CalcTextSize(value.c_str()).x, vs = vw > room && vw > 0 ? fmaxf(0.6f, room / vw) : 1;
            dl->PushClipRect(ImVec2(vx0 + aw, p.y), ImVec2(vx1 - aw, p.y + h), true);
            dl->AddText(ImGui::GetFont(), fs * vs, ImVec2((vx0 + vx1 - vw * vs) * 0.5f, p.y + (h - fs * vs) * 0.5f), ink, value.c_str());
            dl->PopClipRect();
            if (steps && clicked && !off && !blocked && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {  // (a click on an arrow)
                float mx = ImGui::GetIO().MousePos.x;
                if (mx >= vx0 - fs * 0.3f && mx < vx0 + (vx1 - vx0) * 0.35f) step = -1;
                else if (mx > vx1 - (vx1 - vx0) * 0.35f) step = 1;
            }
        }
        (void)tog, (void)sl, (void)chev, (void)restart_badge, (void)tag;
        ImGui::PopID();
        if (step) menu_rec("native row \"%s\": %d", label_en, step);
        return step;
    }
    float r = 6 * g_scale * kRound, pad = (g_theme->game ? 46 : 18) * g_scale, fs = ImGui::GetFontSize(), gapx = 6 * g_scale;
    float split = has_box ? floorf(w * 0.54f) : w;  // (the band's width; the box takes the rest)
    bool lit = hov || foc;
    float lit_t = ui_anim_float(row_id ^ 0x101u, lit ? 1.0f : 0.0f, 18.0f, lit ? 1.0f : 0.0f);
    ImVec2 b0(p.x + split + (has_box ? gapx : 0), p.y), b1(p.x + w, p.y + h);  // the value box
    float bw = b1.x - b0.x;
    ImVec4 band_col = ui_lerp_col(kSurfaceV, kSurfaceHoverV, lit_t);
    if (g_theme->game) {  // the game's rows: a hairline under each, the selected one a white bar over the whole row
        if (lit_t > 0.02f) dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), theme_u32(kSurfaceHoverV, lit_t));
        dl->AddLine(ImVec2(p.x, p.y + h + 1), ImVec2(p.x + w, p.y + h + 1), theme_u32(kLineV), fmaxf(1, g_scale));
        if (foc) cap_cursor(dl, ImVec2(p.x + pad * 0.5f, p.y + h * 0.5f), h * 0.5f);
    } else
        dl->AddRectFilled(p, ImVec2(p.x + split, p.y + h), theme_u32(band_col), r);
    // Subtle Mario Red left indicator bar smoothly appearing on hovered/focused rows
    if (lit_t > 0.02f && !off && !g_theme->game) {
        float bar_h = (h - 10 * g_scale) * (0.4f + 0.6f * lit_t);
        float by0 = p.y + (h - bar_h) * 0.5f;
        dl->AddRectFilled(ImVec2(p.x + 2 * g_scale, by0), ImVec2(p.x + 5.5f * g_scale, by0 + bar_h),
                          theme_u32(kAccentV, 0.9f * lit_t), 2 * g_scale);
    }
    if (changed && !off) {  // Odyssey Coin Gold non-default corner accent
        float t = fs * 0.38f;
        dl->AddTriangleFilled(ImVec2(p.x + 1, p.y + 1), ImVec2(p.x + 1 + t, p.y + 1), ImVec2(p.x + 1, p.y + 1 + t),
                              theme_u32(kCoinV, 0.85f));
    }
    std::string t = label;
    if (upper)
        for (char &c : t) c = (char)toupper((unsigned char)c);
    ImU32 label_col = off ? kTextOff : kText;
    ImFont *font = ImGui::GetFont();
    float badge_w = 0;
    const char *badge_txt = restart_badge ? tr("Restart") : NULL;
    if (badge_txt) {
        ImVec2 bsz = font->CalcTextSizeA(fs * 0.68f, FLT_MAX, 0, badge_txt);
        badge_w = bsz.x + 14 * g_scale;
        float bx1 = p.x + split - 10 * g_scale, bx0 = bx1 - badge_w;
        float by0 = p.y + (h - (bsz.y + 6 * g_scale)) * 0.5f, by1 = by0 + bsz.y + 6 * g_scale;
        dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), theme_u32(kRestartBgV, 0.9f), 4 * g_scale);
        dl->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1), theme_u32(kWarnV, 0.7f), 4 * g_scale, 0, fmaxf(1.0f, g_scale));
        dl->AddText(font, fs * 0.68f, ImVec2(bx0 + 7 * g_scale, by0 + 3 * g_scale), theme_u32(kWarnV), badge_txt);
        badge_w += 8 * g_scale;
    }
    float lw = ImGui::CalcTextSize(t.c_str()).x, lroom = split - 2 * pad - badge_w, ls = 1;
    if (lw > lroom && lw > 0 && lroom > 0) {
        ls = fmaxf(0.7f, lroom / lw);
        static std::set<std::string> logged;
        if (logged.insert(t).second)
            LOG("[menu] fitted: \"%s\" (%.0f%%)%s\n", t.c_str(), ls * 100, lw * ls > lroom + 0.5f ? " - STILL OVERLAPS" : "");
    }
    dl->PushClipRect(p, ImVec2(p.x + split - pad * 0.5f - badge_w, p.y + h), true);
    dl->AddText(font, fs * ls, ImVec2(p.x + pad * (g_theme->game ? 1.1f : 1), p.y + (h - fs * ls) * 0.5f), label_col, t.c_str());
    dl->PopClipRect();
    ImVec4 box_col = ui_lerp_col(kBoxV, kBoxHotV, lit_t);
    if (tog >= 0) {  // Animated gliding segmented switch: pill slides smoothly between On and Off
        float hw = bw * 0.5f;
        const char *names[2] = {tr("On"), tr("Off")};
        if (g_row_seg[0]) names[0] = tr(g_row_seg[0]), names[1] = tr(g_row_seg[1]);
        g_row_seg[0] = g_row_seg[1] = NULL;
        dl->AddRectFilled(b0, b1, theme_u32(g_theme->game ? kBoxV : kSidebarV), r);
        dl->AddRect(b0, b1, theme_u32(kRimV), r, 0, fmaxf(1.0f, g_scale));
        float slide = ui_anim_float(row_id ^ 0x202u, tog == 1 ? 0.0f : 1.0f, 20.0f, tog == 1 ? 0.0f : 1.0f);
        float px0 = b0.x + slide * hw, px1 = px0 + hw;
        dl->AddRectFilled(ImVec2(px0 + 2 * g_scale, b0.y + 2 * g_scale), ImVec2(px1 - 2 * g_scale, b1.y - 2 * g_scale),
                          theme_u32(off ? kSurfaceV : g_theme->game ? kSurfaceHoverV : box_col), fmaxf(0, r - 1 * g_scale));
        if (!off) {
            float uw = hw * 0.52f, ly = b1.y - fmaxf(3, 4.5f * g_scale);
            float lx0 = (px0 + px1 - uw) * 0.5f;
            dl->AddRectFilled(ImVec2(lx0, ly), ImVec2(lx0 + uw, ly + fmaxf(2, 2.5f * g_scale)), theme_u32(kAccentV), 2 * g_scale);
        }
        for (int k = 0; k < 2; k++) {
            ImVec2 a(b0.x + k * hw, b0.y), z(b0.x + (k + 1) * hw, b1.y);
            bool chosen = (k == 0) == (tog == 1);
            ImVec2 ts = ImGui::CalcTextSize(names[k]);
            float tx = (a.x + z.x - ts.x) * 0.5f, ty = p.y + (h - fs) * 0.5f;
            dl->AddText(ImVec2(tx, ty), off ? kTextOff : chosen ? kText : theme_u32(kTextDimV, 0.58f), names[k]);
        }
        if (clicked && !off && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
            float mx = ImGui::GetIO().MousePos.x;
            if (mx >= b0.x && ((mx < b0.x + hw) == (tog == 1))) step = 0;
        }
    } else if (has_box && sl >= 0) {  // Animated slider track with Mario Red fill and glowing thumb halo
        dl->AddRectFilled(b0, b1, off ? theme_u32(kSurfaceV) : theme_u32(box_col), r);
        float m = fs * 0.55f, x0 = b0.x + m, x1 = b1.x - m;
        float target_f = fminf(fmaxf(sl, 0), 1);
        float f = ImGui::IsItemActive() ? target_f : ui_anim_float(row_id ^ 0x303u, target_f, 22.0f, target_f);
        float hx = x0 + (x1 - x0) * f;
        float ty = p.y + h * 0.74f, th = fmaxf(3.5f, 4.5f * g_scale);
        dl->AddRectFilled(ImVec2(x0, ty - th * 0.5f), ImVec2(x1, ty + th * 0.5f), theme_u32(kSidebarV), th);
        if (!off) dl->AddRectFilled(ImVec2(x0, ty - th * 0.5f), ImVec2(hx, ty + th * 0.5f), theme_u32(kAccentV, 0.85f + 0.15f * lit_t), th);
        float thumb_r = fs * (0.30f + 0.06f * lit_t);
        if (!off && lit_t > 0.05f)
            dl->AddCircleFilled(ImVec2(hx, ty), thumb_r + 4.5f * g_scale * lit_t, theme_u32(kAccentV, 0.25f * lit_t));
        dl->AddCircleFilled(ImVec2(hx, ty), thumb_r, off ? kTextOff : kText);
        dl->AddCircle(ImVec2(hx, ty), thumb_r, theme_u32(kSidebarV), 0, fmaxf(1, 1.5f * g_scale));
        ImVec2 vs = ImGui::CalcTextSize(value.c_str());
        float vx = (b0.x + b1.x - vs.x) * 0.5f, vy = p.y + h * 0.08f;
        dl->AddText(font, fs * 0.8f, ImVec2(vx + vs.x * 0.1f, vy), off ? kTextOff : kText, value.c_str());
        if (!off && ImGui::IsItemActive() && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
            float mx = ImGui::GetIO().MousePos.x, cx = ImGui::GetIO().MouseClickedPos[ImGuiMouseButton_Left].x;
            if (cx >= b0.x) g_slider_drag = fminf(fmaxf((mx - x0) / fmaxf(x1 - x0, 1), 0), 1);
        }
        if (clicked && ImGui::IsMouseReleased(ImGuiMouseButton_Left)) step = 0;
    } else if (has_box) {
        dl->AddRectFilled(b0, b1, off ? theme_u32(kSurfaceV) : theme_u32(box_col), r);
        float aw = fs * 0.36f, agap = fs * 0.5f, cy = p.y + h * 0.5f;
        float inner = bw - (arrows ? 2 * (aw + agap * 1.4f) : agap * 2);
        float vw0 = ImGui::CalcTextSize(value.c_str()).x, vs = 1;
        const float tag_s = 0.78f;
        float tagw = tag ? ImGui::CalcTextSize(tag).x * tag_s + fs * 0.35f : 0;
        if (tag && vw0 + tagw > inner) tag = NULL, tagw = 0;
        if (vw0 > inner && vw0 > 0) vs = fmaxf(0.7f, inner / vw0);
        if (chev) {
            ImU32 ac = off ? kTextOff : theme_u32(kTextV, 0.7f + 0.25f * lit_t);
            float cx = b1.x - agap - aw;
            dl->AddTriangleFilled(ImVec2(cx - aw * 0.9f, cy - aw * 0.45f), ImVec2(cx + aw * 0.9f, cy - aw * 0.45f),
                                  ImVec2(cx, cy + aw * 0.6f), ac);
        }
        if (arrows) {
            ImU32 ac = off ? kTextOff : theme_u32(kTextV, 0.7f + 0.25f * lit_t);
            float lx = b0.x + agap, rx = b1.x - agap - aw;
            dl->AddTriangleFilled(ImVec2(lx, cy), ImVec2(lx + aw, cy - aw * 0.8f), ImVec2(lx + aw, cy + aw * 0.8f), ac);
            dl->AddTriangleFilled(ImVec2(rx + aw, cy), ImVec2(rx, cy - aw * 0.8f), ImVec2(rx, cy + aw * 0.8f), ac);
            if (clicked && !off && ImGui::IsMouseReleased(ImGuiMouseButton_Left) &&
                ImGui::IsItemHovered(ImGuiHoveredFlags_NoNavOverride)) {
                float mx = ImGui::GetIO().MousePos.x;
                if (mx >= b0.x && mx < b0.x + bw * 0.25f) step = -1;
                else if (mx > b1.x - bw * 0.25f) step = 1;
            }
        }
        float tot = vw0 * vs + tagw * vs, vx = (b0.x + b1.x - tot) * 0.5f;
        dl->PushClipRect(ImVec2(b0.x + agap, b0.y), ImVec2(b1.x - agap, b1.y), true);
        dl->AddText(font, fs * vs, ImVec2(vx, p.y + (h - fs * vs) * 0.5f), off ? kTextOff : kText, value.c_str());
        if (tag) {
            float ts = fs * vs * tag_s, tx = vx + vw0 * vs + fs * 0.35f * vs;
            dl->AddText(font, ts, ImVec2(tx, p.y + (h - fs * vs) * 0.5f + (fs * vs - ts) * 0.8f),
                        off ? kTextOff : theme_u32(kCoinV, 0.92f), tag);
        }
        dl->PopClipRect();
    }
    if (foc && !g_theme->game) {  // Pulsing Switch-style Mario Red focus outline around the control
        float pulse = ui_focus_pulse();
        float th = fmaxf(1.5f, 2.0f * g_scale);
        ImVec2 f0 = has_box ? ImVec2(b0.x - 1, b0.y - 1) : ImVec2(p.x - 1, p.y - 1);
        ImVec2 f1 = has_box ? ImVec2(b1.x + 1, b1.y + 1) : ImVec2(p.x + w + 1, p.y + h + 1);
        if (!off) dl->AddRect(ImVec2(f0.x - 2 * g_scale, f0.y - 2 * g_scale), ImVec2(f1.x + 2 * g_scale, f1.y + 2 * g_scale),
                              theme_u32(kAccentV, 0.28f * pulse), r + 2.5f * g_scale, 0, th * 1.4f);
        dl->AddRect(f0, f1, off ? theme_u32(kGoldV, 0.4f) : theme_u32(kGoldV, pulse), r + 1, 0, th);
    }
    g_row_min = p, g_row_max = ImVec2(p.x + w, p.y + h);  // (the row's rectangle: a dropdown opens under it)
    ImGui::Dummy(ImVec2(w, 4 * g_scale));  // (a gap between rows: their boxes read as separate, owner 2026-11-23)
    ImGui::PopID();
    if (step || (clicked && (off || blocked)))  // (the menu recorder: what a press did to this row)
        menu_rec("row \"%s\" (value \"%s\"): %s%s", label_en, value_en.c_str(),
                 step == 2 ? "pressed" : step > 0 ? "right" : step < 0 ? "left" : "click ignored",
                 off ? " (greyed out)" : blocked ? " (left/right blocked this frame)" : clicked ? " - by a click or A" : "");
    return step;
}

bool opt_toggle(const char *label, bool *v, bool def, const char *desc) {
    if (feed_on()) {
        static const char *const names[2] = {"On", "Off"};
        int pick;
        if (!fed_values(label, names, 2, *v ? 0 : 1, def ? 0 : 1, true, &pick)) return false;
        *v = pick == 0;
        return true;
    }
    g_row_toggle = *v ? 1 : 0;  // (drawn as an On | Off switch)
    if (!row(label, *v ? "On" : "Off", *v != def, desc)) return false;  // (any step flips it)
    *v = !*v;
    return true;
}

void opt_next_dropdown(void) { g_next_dropdown = true; }

// A dropdown row's list, under its value box (the row is the last item): open = a click or A on the row this frame.
// The mouse or up / down and A choose, B / Esc closes it; avail (may be NULL) greys choices this PC can't use.
// Returns the chosen index, or -1.
static int dropdown_list(const char *label, int cur, const char *const *names, int n, const bool *avail, bool open) {
    ImVec2 r0 = g_row_min, r1 = g_row_max;
    float w = r1.x - r0.x, bx = r0.x + floorf(w * 0.54f) + 6 * g_scale, bw = r1.x - bx;
    ImGui::PushID(label);
    if (open) ImGui::OpenPopup("##dropdown");
    int pick = -1;
    // (its own look, owner 2026-11-23: a charcoal panel the value box's width just under it, a thin border, the
    // choices centred as in the box, the hovered one lighter, the current one marked with a red bar)
    // (each choice a small rounded box with a gap under it, as the rows are; owner 2026-11-23: better spacing)
    float rowh = (r1.y - r0.y) * 0.85f, pad = 6 * g_scale, gap = 4 * g_scale, igap = 3 * g_scale;
    float avail_h = ImGui::GetIO().DisplaySize.y - r1.y - gap - 48 * g_scale;  // (above the hint bar)
    float want_h = (rowh + igap) * n - igap + 2 * pad;
    bool above = avail_h < rowh * fminf((float)n, 4.0f);  // (no room below: it opens upward)
    float max_h = above ? fmaxf(rowh + 2 * pad, r0.y - gap - 12 * g_scale) : fmaxf(avail_h, rowh + 2 * pad);
    float list_h = fminf(want_h, max_h);
    ImGui::SetNextWindowPos(above ? ImVec2(bx, fmaxf(8 * g_scale, r0.y - list_h - gap)) : ImVec2(bx, r1.y + gap));
    ImGui::SetNextWindowSize(ImVec2(bw, list_h));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, theme_u32(kBoxV));
    ImGui::PushStyleColor(ImGuiCol_Border, g_theme->game ? theme_u32(kLineV) : IM_COL32(255, 255, 255, 40));
    ImGui::PushStyleColor(ImGuiCol_Header, IM_COL32(0, 0, 0, 0));  // (the choices' boxes are drawn below, rounded)
    ImGui::PushStyleColor(ImGuiCol_HeaderHovered, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_HeaderActive, IM_COL32(0, 0, 0, 0));
    ImGui::PushStyleColor(ImGuiCol_NavCursor, theme_u32(kGoldV));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupRounding, 5 * g_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, fmaxf(1, g_scale));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(pad, pad));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0, igap));
    ImGui::PushStyleVar(ImGuiStyleVar_SelectableTextAlign, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopup("##dropdown")) {
        g_dropdown_frame = ImGui::GetFrameCount();
        for (int i = 0; i < n; i++) {
            bool en = !avail || avail[i];
            if (!en) ImGui::BeginDisabled();
            ImGui::PushID(i);
            {   // (its box: rounded, lighter under the mouse, the current one lighter still)
                ImVec2 a = ImGui::GetCursorScreenPos(), b(a.x + ImGui::GetContentRegionAvail().x, a.y + rowh);
                bool hov = en && ImGui::IsWindowHovered() && ImGui::IsMouseHoveringRect(a, b);
                ImU32 bg = i == cur ? theme_u32(kBoxHotV) : hov ? theme_u32(kSurfaceHoverV) : theme_u32(kSurfaceV);
                ImGui::GetWindowDrawList()->AddRectFilled(a, b, bg, 4 * g_scale);
            }
            if (ImGui::Selectable(tr(names[i]), i == cur, 0, ImVec2(0, rowh))) pick = i;
            if (i == cur) {  // (the current choice: a short red bar at its left)
                ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                float bh = (b.y - a.y) * 0.5f;
                ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(a.x + 2 * g_scale, a.y + bh * 0.5f),
                                                          ImVec2(a.x + 5 * g_scale, b.y - bh * 0.5f), theme_u32(kGoldV), 2 * g_scale);
            }
            if (i == cur && ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus(), ImGui::SetScrollHereY(0.5f);
            ImGui::PopID();
            if (!en) ImGui::EndDisabled();
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(5);
    ImGui::PopStyleColor(6);
    ImGui::PopID();
    if (pick >= 0) menu_rec("dropdown \"%s\": chose \"%s\"", label, names[pick]);
    return pick;
}

// (a two-choice row is a switch unless asked to be a dropdown, or a name doesn't fit its half of the value box - two
// graphics cards' names overlapped there)
static bool seg_fits(const char *const *names) {
    float half = ImGui::GetContentRegionAvail().x * 0.46f * 0.5f - 16 * g_scale;
    return ImGui::CalcTextSize(tr(names[0])).x <= half && ImGui::CalcTextSize(tr(names[1])).x <= half;
}

// (owner 2026-11-23: no left / right rows - two choices are a switch like On | Off, more are a dropdown)
bool opt_choice(const char *label, int *v, const char *const *names, int n, int def, const char *desc, bool wrap) {
    int cur = *v >= 0 && *v < n ? *v : 0;
    if (feed_on()) return fed_values(label, names, n, cur, def, wrap, v);
    bool want_dd = g_next_dropdown;
    g_next_dropdown = false;
    if (n == 2 && !want_dd && seg_fits(names)) {  // (a switch: a click on the other half, A, left / right choose the other)
        g_row_toggle = cur == 0 ? 1 : 0;
        g_row_seg[0] = names[0], g_row_seg[1] = names[1];
        if (!row(label, names[cur], cur != def, desc)) return false;
        *v = 1 - cur;
        return true;
    }
    bool dd = n >= 2 && !g_only;  // (two only when it isn't a switch: above; the game's page steps, A the next one)
    g_row_chevron = dd;
    int step = row(label, names[cur], cur != def, desc, false, !dd);
    if (dd) {
        int pick = dropdown_list(label, cur, names, n, NULL, step == 2);
        if (step == 2) return false;  // (the list opened instead)
        if (pick >= 0) {
            if (pick == cur) return false;
            *v = pick;
            return true;
        }
    }
    if (!step) return false;
    int nv = cur + (step == 2 ? 1 : step);
    nv = wrap ? (nv + n) % n : nv < 0 ? 0 : nv >= n ? n - 1 : nv;
    if (nv == cur) return false;
    *v = nv;
    return true;
}

// opt_choice whose choices this machine may not support (avail[i] false): left / right / A skip those, and the
// description names them ("Not available on this PC: ...") so they read as greyed out rather than missing. A choice
// saved earlier that isn't available here stays selectable away from (the row isn't disabled).
bool opt_choice_avail(const char *label, int *v, const char *const *names, int n, int def, const char *desc, const bool *avail) {
    int cur = *v >= 0 && *v < n ? *v : 0;
    if (feed_on()) {  // (only those it can use, and the one set)
        std::vector<const char *> p;
        std::vector<int> at;
        int c = 0, d = 0, pick;
        for (int i = 0; i < n; i++) {
            if (!avail[i] && i != cur) continue;
            if (i == cur) c = (int)at.size();
            if (i == def) d = (int)at.size();
            p.push_back(names[i]), at.push_back(i);
        }
        if (!fed_values(label, p.data(), (int)p.size(), c, d, true, &pick)) return false;
        *v = at[pick];
        return true;
    }
    std::string d = desc ? tr(desc) : "";
    std::string missing;
    for (int i = 0; i < n; i++)
        if (!avail[i]) missing += (missing.empty() ? "" : ", ") + std::string(tr(names[i]));
    if (!missing.empty()) d += "\n\n" + std::string(tr("Not available on this PC (greyed out):")) + " " + missing + ".";
    bool want_dd = g_next_dropdown;
    g_next_dropdown = false;
    if (n == 2 && !want_dd && seg_fits(names)) {  // (a switch, as opt_choice: only to an available choice)
        g_row_toggle = cur == 0 ? 1 : 0;
        g_row_seg[0] = names[0], g_row_seg[1] = names[1];
        if (!row(label, names[cur], cur != def, d.c_str()) || !avail[1 - cur]) return false;
        *v = 1 - cur;
        return true;
    }
    bool dd = n >= 2 && !g_only;  // (two only when it isn't a switch: above; not on the game's page)
    g_row_chevron = dd;
    int step = row(label, names[cur], cur != def, d.c_str(), false, !dd);
    if (dd) {
        int pick = dropdown_list(label, cur, names, n, avail, step == 2);
        if (step == 2) return false;  // (the list opened instead)
        if (pick >= 0) {
            if (pick == cur || !avail[pick]) return false;
            *v = pick;
            return true;
        }
    }
    if (!step) return false;
    int dir = step == 2 ? 1 : step, nv = cur;
    for (int k = 0; k < n; k++) {  // (the next available one that way, wrapping)
        nv = (nv + dir + n) % n;
        if (avail[nv]) break;
    }
    if (nv == cur || !avail[nv]) return false;
    *v = nv;
    return true;
}

bool opt_slider(const char *label, float *v, float lo, float hi, float step, float def, const char *fmt, const char *desc) {
    if (feed_on()) {
        double d = *v;
        if (!fed_steps(label, &d, lo, hi, step, def, NULL, [&](double x) {
                char b[64];
                snprintf(b, sizeof b, fmt, x);
                return std::string(b);
            })) return false;
        *v = (float)d;
        return true;
    }
    // Mouse drags the track, left / right step, Y / right-click resets to default (A / Enter does NOT wipe the value).
    char buf[32];
    snprintf(buf, sizeof buf, fmt, *v);
    g_row_slider = hi > lo ? (*v - lo) / (hi - lo) : 0;
    int s = row(label, buf, fabsf(*v - def) > step * 0.01f, desc, false, false, true);
    float n = *v;
    if (g_slider_drag >= 0) n = lo + roundf(g_slider_drag * (hi - lo) / step) * step;
    else if (s == 1 || s == -1) n = roundf(*v / step) * step + s * step;
    else if (g_slider_reset) { n = def; ui_toast_push(tr("Reset to default")); }
    n = n < lo ? lo : n > hi ? hi : n;
    if (fabsf(n - *v) < step * 0.01f) return false;
    *v = n;
    return true;
}

bool opt_int(const char *label, int *v, int lo, int hi, int step, int def, const char *fmt, const char *desc,
             const char *lo_name) {
    if (feed_on()) {
        double d = *v;
        if (!fed_steps(label, &d, lo, hi, step, def, lo_name, [&](double x) { return fmt_int(fmt, x); })) return false;
        *v = (int)lround(d);
        return true;
    }
    // Mouse drags the track, left / right step, Y / right-click resets to default.
    char buf[48];
    if (lo_name && *v == lo) snprintf(buf, sizeof buf, "%s", lo_name);
    else snprintf(buf, sizeof buf, fmt, *v);
    g_row_slider = hi > lo ? (float)(*v - lo) / (float)(hi - lo) : 0;
    int s = row(label, buf, *v != def, desc, false, false, true);
    int n = *v;
    if (g_slider_drag >= 0) n = lo + (int)lroundf(g_slider_drag * (hi - lo) / step) * step;
    else if (s == 1 || s == -1) n = *v + s * step * (g_held && hi - lo > 40 * step ? 10 : 1);
    else if (g_slider_reset) { n = def; ui_toast_push(tr("Reset to default")); }
    n = n < lo ? lo : n > hi ? hi : n;
    if (n == *v) return false;
    *v = n;
    return true;
}

bool opt_int_slider(const char *label, int *v, int lo, int hi, int step, int def, const char *fmt, const char *desc) {
    if (feed_on()) return opt_int(label, v, lo, hi, step, def, fmt, desc, NULL);
    char buf[48];
    snprintf(buf, sizeof buf, fmt, *v);
    g_row_slider = hi > lo ? (float)(*v - lo) / (float)(hi - lo) : 0;
    int s = row(label, buf, *v != def, desc, false, false, true);
    int n = *v;
    if (g_slider_drag >= 0) {
        n = lo + (int)lroundf(g_slider_drag * (hi - lo) / step) * step;
    } else if (s == 1 || s == -1) {
        n = *v + s * step * (g_held && hi - lo > 40 * step ? 10 : 1);
    } else if (g_slider_reset) {
        n = def;
        ui_toast_push(tr("Reset to default"));
    }
    n = n < lo ? lo : n > hi ? hi : n;
    if (n == *v) return false;
    *v = n;
    return true;
}

bool opt_button(const char *label, const char *desc) { return row(label, "", false, desc) == 2; }

bool opt_radio(const char *label, bool selected, const char *desc) {
    bool off = g_next_disabled;
    bool chosen = row(label, "", false, desc) == 2;
    if (feed_on()) return chosen && !selected;
    ImVec2 a = g_row_min, b = g_row_max;  // (the row, not the gap under it)
    float r = ImGui::GetFontSize() * 0.32f, cx = b.x - 16 * g_scale - r, cy = (a.y + b.y) * 0.5f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    ImU32 col = off ? kTextOff : selected ? kText : theme_u32(kTextV, 0.78f);
    dl->AddCircle(ImVec2(cx, cy), r, col, 0, 2.0f);
    if (selected) dl->AddCircleFilled(ImVec2(cx, cy), r * 0.55f, col);
    return chosen && !selected;
}

bool opt_action(const char *label, const char *value, const char *desc, bool upper) {
    return row(label, value ? value : "", false, desc, upper) == 2;
}

static ImGuiID g_text_editing;  // the text row turned into a field (one at a time)
bool opt_text_editing(const char *label) { return !feed_on() && g_text_editing && g_text_editing == ImGui::GetID(label); }

bool opt_text(const char *label, char *buf, size_t cap, const char *hint, const char *desc) {
    if (feed_on()) {  // (typed on the menu's own page, over the game)
        if (row(label, buf[0] ? buf : (hint ? hint : ""), false, desc) == 2) game_page_open_menu();
        return false;
    }
    ImGuiID &editing = g_text_editing;
    static int focus;        // frames left to give it the keyboard focus
    ImGuiID id = ImGui::GetID(label);
    if (editing != id) {
        if (row(label, buf[0] ? buf : (hint ? hint : ""), false, desc) == 2) editing = id, focus = 2;
        return false;
    }
    ImGui::PushID(label);
    ImGui::SetNextItemWidth(-1);
    if (focus > 0) ImGui::SetKeyboardFocusHere(), focus--;
    bool done = ui_input_text("##text", buf, cap, ImGuiInputTextFlags_EnterReturnsTrue, hint, label);
    if (ImGui::IsItemFocused()) g_desc_focus = desc ? desc : "";
    if (done || ui_input_text_cancelled() || (focus == 0 && !ImGui::IsItemActive() && !osk_is_open())) editing = 0;
    ImGui::PopID();
    return done;
}

void opt_end(void) {
    if (feed_on()) return;
    // Down never leaves the page. With nothing below the cursor, ImGui's navigation took the nearest item in any
    // direction - the first category tab - and held Down at the end of Performance switched to Display (owner's
    // recording, 2026-11-22). That was stopped on the page's last row, which on Controls (rows, then the binding grids)
    // trapped the cursor above the grids (owner 2026-11-24). Now Down goes wherever ImGui finds, and opt_begin puts the
    // cursor back if that was outside the page.
    {
        ImGuiContext *g = ImGui::GetCurrentContext();
        if (g->NavCursorVisible && g->NavWindow == ImGui::GetCurrentWindow() &&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown) ||
             ImGui::IsKeyPressed(ImGuiKey_DownArrow)))
            g_down_from = g->NavId, g_down_win = g->NavWindow, g_down_frame = ImGui::GetFrameCount();
    }
    {   // (the recorder) the cursor on something that isn't a row - a binding cell, a button: its id and place
        static ImGuiID last;
        ImGuiContext *g = ImGui::GetCurrentContext();
        if (g->NavId != last) {
            last = g->NavId;
            if (g->NavId && g->NavWindow == ImGui::GetCurrentWindow() && g->NavId != g_row_focus_id)
                menu_rec("cursor on item %08x at y %.0f", (unsigned)g->NavId, g->NavWindow->NavRectRel[0].Min.y);
        }
    }
    g_last_row_focused = false;
    ImGui::PopStyleVar();
    if (g_only) {  // (the native page: the description is the page's to show)
        // the cap glides to the selected row, as the game's cursor does (a new page or Reduce menu animations: there at once)
        static ImVec2 at;
        static int seen_frame = -10;
        static std::string seen_page;
        if (g_cap_want) {
            int f = ImGui::GetFrameCount();
            bool snap = f - seen_frame > 2 || seen_page != g_page || g_settings.reduce_motion;
            float k = 1.0f - expf(-ImGui::GetIO().DeltaTime * 22.0f);
            at = snap ? g_cap_at : ImVec2(at.x + (g_cap_at.x - at.x) * k, at.y + (g_cap_at.y - at.y) * k);
            seen_frame = f, seen_page = g_page;
            float bob = g_settings.reduce_motion ? 0 : sinf((float)ImGui::GetTime() * 4.0f) * g_cap_h * 0.035f;
            cap_cursor(ImGui::GetWindowDrawList(), ImVec2(at.x, at.y + bob), g_cap_h);
        }
        g_cap_want = false;
        if (!g_desc_hover.empty()) g_desc_shown = g_desc_hover;
        else if (!g_desc_focus.empty()) g_desc_shown = g_desc_focus;
        ImGui::PopID();
        return;
    }
    if (const char *t = getenv("ODYSSEY_OPT_SCROLL")) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(t));  // (test)
    ImGui::EndChild();
    // the description: the hovered row (mouse) wins, else the selected one (controller), else the last shown on this
    // page (another page's stayed on every tab: the Display tab's Monitor text on Graphics, Audio, Mods...)
    if (g_page_shown != g_page) g_desc_shown.clear(), g_title_shown.clear(), g_page_shown = g_page;
    if (!g_desc_hover.empty()) g_desc_shown = g_desc_hover, g_title_shown = g_title_hover;
    else if (!g_desc_focus.empty()) g_desc_shown = g_desc_focus, g_title_shown = g_title_focus;
    else if (g_desc_shown.empty()) g_desc_shown = g_desc_first, g_title_shown = g_title_first;
    ImGui::SameLine(0, 0);
    ImVec2 p = ImGui::GetCursorScreenPos(), avail = ImGui::GetContentRegionAvail();
    float gap = 22 * g_scale, r = 8 * g_scale;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float x0 = p.x + gap, x1 = p.x + avail.x, y = p.y;
    // In game: the game itself, live, through a window in the menu (menu.mm leaves that rectangle undimmed and
    // unpainted) - a setting that changes the picture shows there at once, at its real pixels
    {
        extern bool menu_live_picture(float x0, float y0, float x1, float y1);
        // (in the game picture's own shape: 16:9, or as wide as the screen with Aspect ratio Fill - ultrawide too)
        ImVec2 ds = ImGui::GetIO().DisplaySize;
        float asp = renderer_picture_aspect();
        if (asp < 0.5f || asp > 6) asp = ds.x > 0 && ds.y > 0 ? ds.x / ds.y : 16.0f / 9;
        float pw = x1 - x0, ph = pw / asp, maxh = avail.y * 0.6f;
        if (ph > maxh) ph = maxh, pw = ph * asp;
        float ox0 = x0, ox1 = x1;
        x0 = ox0 + (ox1 - ox0 - pw) * 0.5f, x1 = x0 + pw;
        if (menu_live_picture(x0, y, x1, y + ph)) {
            dl->AddRect(ImVec2(x0 - 1, y - 1), ImVec2(x1 + 1, y + ph + 1), theme_u32(kRimV, 0.22f), r, 0, fmaxf(1.5f, 2 * g_scale));
            float lp = 10 * g_scale;
            extern void menu_live_status_text(char *out, size_t cap, float fps);
            char pill[96];
            menu_live_status_text(pill, sizeof pill, ImGui::GetIO().Framerate);
            ImVec2 fsz = ImGui::CalcTextSize(pill);
            dl->AddRectFilled(ImVec2(x1 - fsz.x - 2 * lp, y + ph - fsz.y - lp), ImVec2(x1, y + ph), theme_u32(kPanelV, 0.84f), r,
                              ImDrawFlags_RoundCornersTopLeft | ImDrawFlags_RoundCornersBottomRight);
            dl->AddText(ImVec2(x1 - fsz.x - lp, y + ph - fsz.y - lp * 0.5f), kText, pill);
            y += ph + 14 * g_scale;
        }
        x0 = ox0, x1 = ox1;  // (the card: the pane's whole width)
    }
    // the card: the option's name, a hairline, what it does, with subtle 1px elevated rim
    dl->AddRectFilled(ImVec2(x0, y), ImVec2(x1, p.y + avail.y), theme_u32(kSidebarV), r);
    dl->AddRect(ImVec2(x0, y), ImVec2(x1, p.y + avail.y), theme_u32(kRimV), r, 0, fmaxf(1.0f, g_scale));
    ImGui::SetCursorScreenPos(ImVec2(x0, y));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(20 * g_scale, 14 * g_scale));
    ImGui::BeginChild("##desc", ImVec2(x1 - x0, p.y + avail.y - y), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoNav);
    ImGui::PopStyleVar();
    if (!g_title_shown.empty()) {
        ImGui::SetWindowFontScale(1.3f);
        ImGui::TextUnformatted(g_title_shown.c_str());
        ImGui::SetWindowFontScale(1.0f);
        ImVec2 lp = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddLine(ImVec2(lp.x, lp.y + 2 * g_scale), ImVec2(lp.x + ImGui::GetContentRegionAvail().x, lp.y + 2 * g_scale),
                                            theme_u32(kLineV), fmaxf(1, g_scale));
        ImGui::Dummy(ImVec2(0, 10 * g_scale));
    }
    ImGui::SetWindowFontScale(y > p.y ? 1.05f : 1.15f);  // (the description reads at a glance; under the picture a little smaller)
    ImGui::PushTextWrapPos(0);
    ImGui::TextUnformatted(g_desc_shown.c_str());
    ImGui::PopTextWrapPos();
    ImGui::SetWindowFontScale(1.0f);
    ImGui::EndChild();
    ImGui::PopID();
}
