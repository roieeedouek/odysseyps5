// Control remapping editor (runtime/input_bind.h), shared by the in-game menu's Controls tab (menu.mm) and the start
// screen's Controls page (launcher.mm): a table of Switch inputs with the controller button and the key bound to
// each. Select a binding, then press the new button / key (Esc or 5 s without a press cancels; a button already in
// use swaps over). Drawn in whichever ImGui context is current.
#include <SDL3/SDL.h>
#include <stdio.h>

#include "imgui.h"
#include "theme.h"
#include "i18n.h"
#include "game_page.h"

extern "C" {
#include "../input_bind.h"
#include "../input_players.h"
#include "../settings.h"
}

extern float g_pixel_density;
extern "C" void input_reset(void);

// The same two tables as rows of the game's own page (game_page.h), the controller's and then the keyboard's: choose one,
// then press the new button or key. (A value in a row is as wide as the game's: short words while it waits.)
extern "C" void controls_feed(void) {
    int fam = bind_label_family(), cd, cs, rdev, rslot, rother, serial;
    static int seen = -1;
    bind_capture_active(&cd, &cs, NULL);
    bind_last_result(&rdev, &rslot, &rother, &serial);
    if (seen >= 0 && serial != seen) settings_save();
    seen = serial;
    // in the order a player thinks of them: face buttons, shoulders, Plus / Minus, d-pad, sticks
    static const int order[] = {BIND_A, BIND_B, BIND_X, BIND_Y, BIND_L, BIND_R, BIND_ZL, BIND_ZR, BIND_PLUS,
                                BIND_MINUS, BIND_UP, BIND_DOWN, BIND_LEFT, BIND_RIGHT, BIND_LSTICK, BIND_RSTICK,
                                BIND_LS_UP, BIND_LS_DOWN, BIND_LS_LEFT, BIND_LS_RIGHT, BIND_RS_UP, BIND_RS_DOWN,
                                BIND_RS_LEFT, BIND_RS_RIGHT};
    auto line = [&](const char *name, int dev, int slot, const char *now) {
        if (feed_action(name, cd == dev && cs == slot ? "Press it now..." : now, false))
            input_reset(), bind_capture_begin(dev, slot);  // (what chose it is let go for the game)
        else if (feed_reset()) bind_slot_reset(dev, slot);
    };
    feed_heading("Controller");
    for (int s : order) if (s < BIND_PAD_COUNT) line(bind_input_name(s), BIND_DEV_PAD, s, g_bind_pad[s] >= 0 ? bind_pad_label(g_bind_pad[s], fam) : "None");
    for (int a = 0; a < BIND_ACT_COUNT; a++) line(bind_action_name(a), BIND_DEV_ACT_PAD, a, *bind_action_pad(a) >= 0 ? bind_pad_label(*bind_action_pad(a), fam) : "None");
    {
        int count = 0, cur = 0, pick;
        SDL_JoystickID *pads = SDL_GetGamepads(&count);
        const char *names[17] = {"Not assigned"};
        if (count > 16) count = 16;
        for (int i = 0; i < count; i++) {
            const char *n = SDL_GetGamepadNameForID(pads[i]);
            names[i + 1] = n ? n : "Controller";
            if (pads[i] == input_cappy_id()) cur = i + 1;
        }
        if (count && feed_values("Cappy controller", names, count + 1, cur, 0, true, false, false, &pick)) input_cappy_assign(pick ? pads[pick - 1] : 0);
        SDL_free(pads);
    }
    if (feed_action("Reset controller to defaults", "", bind_is_default(BIND_DEV_PAD))) bind_reset(BIND_DEV_PAD);
    feed_heading("Keyboard");
    for (int s : order) line(bind_input_name(s), BIND_DEV_KEY, s, g_bind_key[s] > 0 ? bind_key_label(g_bind_key[s]) : "None");
    for (int a = 0; a < BIND_ACT_COUNT; a++) line(bind_action_name(a), BIND_DEV_ACT_KEY, a, *bind_action_key(a) > 0 ? bind_key_label(*bind_action_key(a)) : "None");
    if (feed_action("Reset keyboard to defaults", "", bind_is_default(BIND_DEV_KEY))) bind_reset(BIND_DEV_KEY);
}

// While a binding waits for its press: its button, and "None" next to it, which leaves the input without a button / key
// (#298; Delete does the same). The capture takes the click itself (bind_capture_none_at), so this only draws it.
// Returns true when the waiting button was pressed.
static bool waiting_cell(const char *text, int ms_left, int dev, int slot) {
    const ImGuiStyle &st = ImGui::GetStyle();
    char lbl[128];
    float none_w = ImGui::CalcTextSize(tr("None")).x + st.FramePadding.x * 2;
    float room = ImGui::GetContentRegionAvail().x - none_w - st.ItemSpacing.x;
    snprintf(lbl, sizeof lbl, "%s  %d", text, (ms_left + 999) / 1000);
    if (ImGui::CalcTextSize(lbl).x + st.FramePadding.x * 2 > room) snprintf(lbl, sizeof lbl, "...  %d", (ms_left + 999) / 1000);
    size_t n = strlen(lbl);
    snprintf(lbl + n, sizeof lbl - n, "###%d_%d", dev, slot);
    const ImGuiCol cols[] = {ImGuiCol_Button, ImGuiCol_ButtonHovered, ImGuiCol_ButtonActive};
    for (ImGuiCol c : cols) ImGui::PushStyleColor(c, kAccentDeepV);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
    bool hit = ImGui::Button(lbl, ImVec2(room, 0));
    ImGui::PopStyleColor(4);
    ImGui::SameLine();
    snprintf(lbl, sizeof lbl, "%s##none", tr("None"));
    ImGui::Button(lbl, ImVec2(none_w, 0));
    ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
    float d = g_pixel_density > 0 ? g_pixel_density : 1;
    bind_capture_none_at(a.x / d, a.y / d, (b.x - a.x) / d, (b.y - a.y) / d);
    if (!ImGui::IsItemVisible()) ImGui::SetScrollHereY(0.5f);  // (a capture started by a test hook)
    return hit;
}

static void cell(int dev, int slot, int fam, int cap_dev, int cap_slot, int ms_left) {
    char lbl[96];
    if (cap_dev == dev && cap_slot == slot) {
        if (waiting_cell(tr(dev == BIND_DEV_PAD ? "Press a button (or a key)..." : "Press a key or mouse button..."), ms_left, dev, slot))
            bind_capture_cancel();
        return;
    }
    snprintf(lbl, sizeof lbl, "%s###%d_%d", dev == BIND_DEV_PAD ? (g_bind_pad[slot] >= 0 ? bind_pad_label(g_bind_pad[slot], fam) : tr("None")) :
                                                 g_bind_key[slot] > 0 ? bind_key_label(g_bind_key[slot]) : tr("None"), dev, slot);
    // changed from the default: light red text; the same button / key on two inputs
    // (a hand-edited settings.ini): amber
    const int16_t *t = dev == BIND_DEV_PAD ? g_bind_pad : g_bind_key;
    int n = dev == BIND_DEV_PAD ? BIND_PAD_COUNT : BIND_KEY_COUNT, pushed = 0;
    bool dup = false;
    for (int i = 0; i < n; i++) dup |= i != slot && t[i] == t[slot] && t[slot] > (dev == BIND_DEV_PAD ? -1 : 0);
    if (dup) { ImGui::PushStyleColor(ImGuiCol_Button, kRestartBgV); pushed++; }
    if (!bind_is_default_slot(dev, slot)) { ImGui::PushStyleColor(ImGuiCol_Text, kAccentSoftV); pushed++; }
    if (ImGui::Button(lbl, ImVec2(-FLT_MIN, 0))) bind_capture_begin(dev, slot);
    ImGui::PopStyleColor(pushed);
}

// The extra actions (shake, spin throw, screenshot): a controller button and a key each, "click, then press" as above
// (Delete / Backspace clears one). Their buttons and keys no longer also press the game button they're bound to.
extern "C" void controls_actions_draw(void) {
    int fam = bind_label_family();
    int cd, cs, ms;
    bind_capture_active(&cd, &cs, &ms);
    static int seen_serial = -1;
    static char msg[160];
    int rdev, rslot, rother, serial;
    int kind = bind_last_result(&rdev, &rslot, &rother, &serial);
    if (seen_serial < 0) seen_serial = serial;
    if (serial != seen_serial) {
        seen_serial = serial;
        if (rdev >= BIND_DEV_ACT_PAD && rslot >= 0) {
            int pv = *bind_action_pad(rslot), kv = *bind_action_key(rslot);
            const char *now = rdev == BIND_DEV_ACT_PAD ? (pv >= 0 ? bind_pad_label(pv, fam) : tr("None")) : (kv > 0 ? bind_key_label(kv) : tr("None"));
            if (kind == 1) snprintf(msg, sizeof msg, tr_fmt("%s is now %s."), tr(bind_action_name(rslot)), now), settings_save();
            else if (kind == 3) snprintf(msg, sizeof msg, tr_fmt("Cancelled: %s unchanged."), tr(bind_action_name(rslot)));
            else if (kind == 4) snprintf(msg, sizeof msg, tr_fmt("Nothing pressed: %s unchanged."), tr(bind_action_name(rslot)));
        }
    }
    if (msg[0]) ImGui::TextColored(kAccentSoftV, "%s", msg);
    if (!ImGui::BeginTable("##actions", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) return;
    ImGui::TableSetupColumn(tr("Action"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
    ImGui::TableSetupColumn(tr("Controller"), ImGuiTableColumnFlags_WidthStretch, 1.3f);
    ImGui::TableSetupColumn(tr("Keyboard"), ImGuiTableColumnFlags_WidthStretch, 1.3f);
    ImGui::TableHeadersRow();
    for (int act = 0; act < BIND_ACT_COUNT; act++) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(tr(bind_action_name(act)));
        for (int dev = BIND_DEV_ACT_PAD; dev <= BIND_DEV_ACT_KEY; dev++) {
            ImGui::TableNextColumn();
            if (cd == dev && cs == act) {
                if (waiting_cell(tr("Press a button or key (Delete clears)..."), ms, dev, act)) bind_capture_cancel();
                continue;
            }
            char lbl[96];
            int pv = *bind_action_pad(act), kv = *bind_action_key(act);
            snprintf(lbl, sizeof lbl, "%s###%d_%d", dev == BIND_DEV_ACT_PAD ? (pv >= 0 ? bind_pad_label(pv, fam) : tr("None"))
                                                                            : (kv > 0 ? bind_key_label(kv) : tr("None")), dev, act);
            if (ImGui::Button(lbl, ImVec2(-FLT_MIN, 0))) bind_capture_begin(dev, act);
        }
    }
    ImGui::EndTable();
    // An action's controller button stops pressing the game button it is bound to (input.c: bind_action_owns_pad), but
    // the game's prompts still show that button: say so here (#276: the prompt said Circle, Circle did nothing)
    for (int act = 0; act < BIND_ACT_COUNT; act++) {
        int pv = *bind_action_pad(act);
        if (pv < 0) continue;
        for (int slot = 0; slot < BIND_PAD_COUNT; slot++)
            if (g_bind_pad[slot] == pv)
                ImGui::TextColored(kAccentSoftV, tr_fmt("%s uses %s: on the controller, the game's %s no longer reaches the game."),
                                   tr(bind_action_name(act)), bind_pad_label(pv, fam), tr(bind_input_name(slot)));
    }
}

extern "C" void controls_bindings_draw(float scale) {
    (void)scale;
    int fam = bind_label_family();
    static const char *const fam_name[] = {"Nintendo", "Xbox", "PlayStation"};
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    const char *pad_name = SDL_GetGamepadNameForID(input_primary_id());
    char line[200];
    if (n > 0) snprintf(line, sizeof line, tr_fmt("Controller: %s  (%s button names)"), pad_name ? pad_name : tr("connected"), fam_name[fam % 3]);
    else snprintf(line, sizeof line, tr_fmt("No controller connected  (%s button names shown)"), fam_name[fam % 3]);
    SDL_free(ids);
    ImGui::TextUnformatted(line);
    {
        uint32_t selected = input_cappy_id();
        const char *name = selected ? SDL_GetGamepadNameForID(selected) : NULL;
        ImGui::BeginDisabled(n == 0 && !selected);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(tr("Cappy controller"));
        ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.45f);
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##cappy_controller", name ? name : tr("Not assigned"))) {
            if (ImGui::Selectable(tr("Not assigned"), !selected)) input_cappy_assign(0);
            int count = 0;
            SDL_JoystickID *pads = SDL_GetGamepads(&count);
            for (int i = 0; i < count; i++) {  // (Mario's own too: Mario then plays on the keyboard - #286)
                const char *label = SDL_GetGamepadNameForID(pads[i]);
                char item[256];
                if (pads[i] == input_primary_id())
                    snprintf(item, sizeof item, "%s  (%s)##cappy-%u", label ? label : "Controller",
                             tr("Mario's now: Mario moves to the keyboard"), pads[i]);
                else snprintf(item, sizeof item, "%s##cappy-%u", label ? label : "Controller", pads[i]);
                if (ImGui::Selectable(item, pads[i] == selected)) input_cappy_assign(pads[i]);
            }
            SDL_free(pads);
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        ImGui::TextWrapped("%s", tr("Choose Two Players in the game's title or pause menu: a second controller becomes Cappy's by itself, and so does "
                                   "the only controller while Mario plays on the keyboard. Or pick Cappy's controller here. While Cappy sits on Mario's "
                                   "head, his jump button makes Mario jump; his throw button sends him flying. Shaking his controller works as Mario's does. The "
                                   "choice lasts for this session."));
    }
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", tr("Select a binding, then press the new button, key, mouse button or wheel. Esc (or 5 seconds) cancels. A button "
                                 "that's already in use swaps with the old one."));
    ImGui::TextDisabled("%s", tr("Delete, or None next to the binding, leaves it without a button or key."));
    ImGui::PopTextWrapPos();

    int cd, cs, ms;
    bind_capture_active(&cd, &cs, &ms);
    // a finished capture: say what happened, keep larecomp.ini current
    static int seen_serial = -1;
    static char msg[200];
    int rdev, rslot, rother, serial;
    int kind = bind_last_result(&rdev, &rslot, &rother, &serial);
    if (seen_serial < 0) seen_serial = serial;
    if (serial != seen_serial && rdev < BIND_DEV_ACT_PAD) {  // (the extra actions' results: controls_actions_draw)
        seen_serial = serial;
        const char *now = rslot < 0 ? "" : rdev == BIND_DEV_PAD ? bind_pad_label(g_bind_pad[rslot], fam) : bind_key_label(g_bind_key[rslot]);
        if (kind == 5) snprintf(msg, sizeof msg, "%s", tr(rdev == BIND_DEV_PAD ? "Controller bindings reset to the defaults." : "Keyboard bindings reset to the defaults."));
        else if (kind == 1) snprintf(msg, sizeof msg, tr_fmt("%s is now %s."), bind_input_name(rslot), now);
        else if (kind == 2)
            snprintf(msg, sizeof msg, tr_fmt("%s is now %s; %s moved to %s (swapped)."), bind_input_name(rslot), now,
                     bind_input_name(rother), rdev == BIND_DEV_PAD ? bind_pad_label(g_bind_pad[rother], fam) : bind_key_label(g_bind_key[rother]));
        else if (kind == 3) snprintf(msg, sizeof msg, tr_fmt("Cancelled: %s unchanged."), bind_input_name(rslot));
        else if (kind == 4) snprintf(msg, sizeof msg, tr_fmt("Nothing pressed: %s unchanged."), bind_input_name(rslot));
        if (kind == 1 || kind == 2 || kind == 5) settings_save();
    }
    if (msg[0]) ImGui::TextColored(kAccentSoftV, "%s", msg);

    if (ImGui::BeginTable("##binds", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) {
        ImGui::TableSetupColumn(tr("Switch"), ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn(tr("Controller"), ImGuiTableColumnFlags_WidthStretch, 1.3f);
        ImGui::TableSetupColumn(tr("Keyboard"), ImGuiTableColumnFlags_WidthStretch, 1.3f);
        ImGui::TableHeadersRow();
        // in the order a player thinks of them: face buttons, shoulders, Plus / Minus, d-pad, sticks
        static const int order[] = {BIND_A, BIND_B, BIND_X, BIND_Y, BIND_L, BIND_R, BIND_ZL, BIND_ZR, BIND_PLUS,
                                    BIND_MINUS, BIND_UP, BIND_DOWN, BIND_LEFT, BIND_RIGHT, BIND_LSTICK, BIND_RSTICK,
                                    BIND_LS_UP, BIND_LS_DOWN, BIND_LS_LEFT, BIND_LS_RIGHT, BIND_RS_UP, BIND_RS_DOWN,
                                    BIND_RS_LEFT, BIND_RS_RIGHT};
        for (int slot : order) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(bind_input_name(slot));
            ImGui::TableNextColumn();
            if (slot < BIND_PAD_COUNT) cell(BIND_DEV_PAD, slot, fam, cd, cs, ms);
            else ImGui::TextDisabled("%s", tr(slot < BIND_RS_UP ? "Left stick" : "Right stick"));
            ImGui::TableNextColumn();
            cell(BIND_DEV_KEY, slot, fam, cd, cs, ms);
        }
        ImGui::EndTable();
    }
    ImGui::Spacing();
    ImGui::BeginDisabled(bind_is_default(BIND_DEV_PAD));
    if (ImGui::Button(tr("Reset controller to defaults"))) { bind_capture_cancel(); bind_reset(BIND_DEV_PAD); }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(bind_is_default(BIND_DEV_KEY));
    if (ImGui::Button(tr("Reset keyboard to defaults"))) { bind_capture_cancel(); bind_reset(BIND_DEV_KEY); }
    ImGui::EndDisabled();
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", tr("Bindings apply to the game only. Menus keep a fixed layout (A / Cross or Enter selects, "
                                 "B / Circle or Esc goes back), and the in-game menu always opens with F1 or F8, or "
                                 "the controller's Back + Start held together, or its Home / Guide button - so this page "
                                 "can't be locked out. The game's button icons follow the controller bindings."));
    ImGui::PopTextWrapPos();
}
