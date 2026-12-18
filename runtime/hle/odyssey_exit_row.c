// "Exit Game" in the game's own title menu and pause menu (1.0.0 and 1.4.1): a sixth row under Options that asks
// "Quit game?" (runtime/ui/menu.mm, menu_request_quit) and closes the game to the desktop.
//
// Both menus are one MenuSelectParts (StageSceneStatePauseMenu builds it with six item parts, LayoutData/Menu's
// ParList00..05, 1.4.1 also 06 for Playing in VR; the byte at +0x58 picks the title's order, 0 1 2 3 5, or the pause
// menu's, 0 1 3 4 5; 1.4.1: 0 1 2 6 3 5 / 0 1 6 3 4 5). One part is free in both versions: ParList02 in the pause
// menu (a big part - SelectMenuParts), ParList04 on the title (a small one - SelectMenuMiniParts). The menu's animation
// (Menu_SelectPause / _SelectTitle) hides the free part; the row shows it, moves it under Options at the small rows'
// spacing, gives it its text and, in the pause menu, the small rows' font, text size and bar height (from Options'
// part: nn::ui2d::TextBox's font at +0xf8, its size at +0x100), without the big part's grey "Deactive" text over it.
//
// The game's list keeps its five (1.4.1: six); the row is around it, in the Select nerve (runtime/hle/odyssey_pointer.c's hook
// calls odyssey_exit_row_select in place of the game's exeSelect): a step past Options, or up from Continue, lands on
// the row (the game's own step is undone); on the row the game still runs its list on Options, unseen, and a step
// from there is turned into the step the row makes (up: Options; down: Continue). A on the row: the game's decide
// reaction (its sound and rumble) and the question. B / + close the menu as from any row (exeSelect then puts the
// index on Continue: not a step, rs::isTriggerUiCancel / isTriggerUiPause tell it apart).
//
// MenuSelectParts (the same in both versions): its layout actor at +0x10, the count +0x18, the selected index +0x1c,
// the parts +0x28 (by part number), the cursor's layout actor +0x30.
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../rt.h"

void menu_request_quit(void);  // runtime/ui/menu.mm

typedef __CHAR16_TYPE__ Char16;  // (no <uchar.h> on macOS)

typedef struct {
    uint64_t show_pane, hide_pane;  // al::showPane / hidePane(IUseLayout *, const char *)
    uint64_t set_pane_trans;     // al::setPaneLocalTrans(IUseLayout *, const char *, const sead::Vector2f &)
    uint64_t set_pane_scale;     // al::setPaneLocalScale(IUseLayout *, const char *, const sead::Vector2f &)
    uint64_t set_pane_string;    // al::setPaneString(IUseLayout *, const char *, const char16_t *, u16)
    uint64_t calc_pane_trans;    // al::calcPaneTrans(sead::Vector2f *, const IUseLayout *, const char *)
    uint64_t set_local_trans;    // al::setLocalTrans(IUseLayout *, const sead::Vector2f &)
    uint64_t start_action;       // al::startAction(IUseLayoutAction *, const char *, const char *)
    uint64_t set_font, set_font_size;  // nn::ui2d::TextBox::SetFont(const nn::font::Font *), ::SetFontSize(const Size &)
    uint64_t trigger_decide;     // rs::isTriggerUiDecide(const al::IUseSceneObjHolder *)
    uint64_t trigger_cancel, trigger_pause;  // rs::isTriggerUiCancel / isTriggerUiPause (B / +: exeSelect leaves)
    uint64_t hit_reaction;       // al::startHitReaction(const al::LayoutActor *, const char *, const char *)
    uint64_t mario_index;        // MenuSelectParts::startActionMarioSelectIndex (Mario's pose for the selected row)
    uint64_t language;           // al::getLanguageString()
    uint64_t order_pause, order_title;  // the item order tables (the byte at +0x58 0 / not 0)
    uint64_t str_wait, str_select, str_cursor, str_decide;  // the game's "Wait", "Select", "Cursor", the decide reaction
    uint64_t nrv_appear;         // MenuSelectParts' Appear nerve (its execute: "ldr x0, [x1]; b exeAppear")
} ExitAddrs;
static const ExitAddrs k_v100 = {
    MAIN_ADDR(0x8b2a24), MAIN_ADDR(0x8b2a68), MAIN_ADDR(0x8b264c), MAIN_ADDR(0x8b2774), MAIN_ADDR(0x8b3820), MAIN_ADDR(0x8b22e4), MAIN_ADDR(0x8b2110), MAIN_ADDR(0x8b0b0c),
    MAIN_ADDR(0xb0e6c4), MAIN_ADDR(0xb0e864), MAIN_ADDR(0x575ba8), MAIN_ADDR(0x575c40), MAIN_ADDR(0x575d18), MAIN_ADDR(0x8b1684), MAIN_ADDR(0x1f978c), MAIN_ADDR(0x9388bc),
    MAIN_ADDR(0x18af570), MAIN_ADDR(0x18af55c), MAIN_ADDR(0x181c5bc), MAIN_ADDR(0x182b984), MAIN_ADDR(0x182b99b), MAIN_ADDR(0x182c7ac),
    MAIN_ADDR(0x1f9f34),
};
static const ExitAddrs k_v141 = {
    MAIN_ADDR(0x631070), MAIN_ADDR(0x6310c0), MAIN_ADDR(0x630cf0), MAIN_ADDR(0x630e30), MAIN_ADDR(0x6314e0), MAIN_ADDR(0x630be0), MAIN_ADDR(0x630a30), MAIN_ADDR(0x62f120),
    MAIN_ADDR(0x908464), MAIN_ADDR(0x908604), MAIN_ADDR(0x51d1e0), MAIN_ADDR(0x51d280), MAIN_ADDR(0x51d320), MAIN_ADDR(0x62fb50), MAIN_ADDR(0x1d7290), MAIN_ADDR(0x6a5ab0),
    MAIN_ADDR(0xec8288), MAIN_ADDR(0xec8270), MAIN_ADDR(0xe75a89), MAIN_ADDR(0xe846ee), MAIN_ADDR(0xe846f5), MAIN_ADDR(0xe53f83),
    MAIN_ADDR(0x1d7a10),
};
static const ExitAddrs *g_a;
static GuestFn g_appear;

#define U64(a) (*(uint64_t *)(uintptr_t)(a))
#define I32(a) (*(int32_t *)(uintptr_t)(a))
#define U8(a) (*(uint8_t *)(uintptr_t)(a))

static uint64_t guest_fn(Cpu *c, uint64_t fn, uint64_t a, uint64_t b, uint64_t d, uint64_t e) {  // (registers kept)
    Cpu saved = *c;
    c->sp = (c->sp - 0x200) & ~0xFull;
    c->x[0] = a, c->x[1] = b, c->x[2] = d, c->x[3] = e;
    guest_call(c, fn);
    uint64_t r = c->x[0];
    *c = saved;
    return r;
}

// Our strings and vectors in guest memory (one block, made once)
enum { S_TEXT = 0, S_PANE = 0x200, S_NAME = 0x240, S_VEC = 0x280, S_VEC2 = 0x290, S_SIZE = 0x2a0 };
static uint64_t g_mem;
static uint64_t gstr(int at, const char *s) {
    strcpy((char *)(uintptr_t)(g_mem + at), s);
    return g_mem + at;
}
static uint64_t gvec(int at, float x, float y) {
    float *v = (float *)(uintptr_t)(g_mem + at);
    v[0] = x, v[1] = y;
    return g_mem + at;
}

// The row's text in the game's language (al::getLanguageString), in words its fonts have. The title's free part has room
// for 10 characters ("Esci dal gioco" came out as "Esci dal", #296), and more can't be had: the layout library has its
// allocator only while the game makes a layout. So the title's words are short ones.
static const Char16 *row_text(const char *lang, bool title) {
    static const struct { const char *lang; const Char16 *text, *brief; } map[] = {
        {"ja", u"ゲームを終了", u"ゲームを終了"}, {"fr", u"Quitter le jeu", u"Quitter"}, {"de", u"Spiel beenden", u"Beenden"},
        {"it", u"Esci dal gioco", u"Esci"}, {"es", u"Salir del juego", u"Salir"}, {"nl", u"Spel afsluiten", u"Afsluiten"},
        {"ru", u"Выйти из игры", u"Выйти"}, {"ko", u"게임 종료", u"게임 종료"},
    };
    if (!strcmp(lang, "CNzh")) return u"退出游戏";
    if (!strcmp(lang, "TWzh")) return u"退出遊戲";
    if (strlen(lang) == 4)
        for (size_t i = 0; i < sizeof map / sizeof *map; i++)
            if (!strcmp(lang + 2, map[i].lang)) return title ? map[i].brief : map[i].text;
    return u"Exit Game";
}

// A layout's pane by name: IUseLayout -> its LayoutKeeper (vtable slot 1) -> nn::ui2d::Layout (+0x10) -> the root
// pane (+0x18) -> Pane::FindPaneByName(name, recursive) (vtable +0x60), as al::setPaneString finds its text box
static uint64_t find_pane(Cpu *c, uint64_t use_layout, const char *name) {
    if (!use_layout) return 0;
    uint64_t keeper = guest_fn(c, U64(U64(use_layout) + 8), use_layout, 0, 0, 0);
    uint64_t lay = keeper ? U64(keeper + 0x10) : 0, root = lay ? U64(lay + 0x18) : 0;
    return root ? guest_fn(c, U64(U64(root) + 0x60), root, gstr(S_NAME, name), 1, 0) : 0;
}

static int our_part(uint64_t self) { return U8(self + 0x58) ? 4 : 2; }
static uint64_t part_at(uint64_t self, int part) { return U64(U64(self + 0x28) + 8 * (uint64_t)part); }
static uint64_t item(uint64_t self, int index) {  // the part showing the list's index-th item
    const int32_t *order = (const int32_t *)(uintptr_t)(U8(self + 0x58) ? g_a->order_title : g_a->order_pause);
    return part_at(self, order[index]);
}
static void action(Cpu *c, uint64_t part, uint64_t name) {
    if (part) guest_fn(c, g_a->start_action, part + 0x10, name, 0, 0);
}
static void cursor_to(Cpu *c, uint64_t self, uint64_t part) {  // the cap cursor at a part's "Cursor" pane, as exeSelect
    uint64_t cur = U64(self + 0x30);
    if (!part || !cur) return;
    gvec(S_VEC2, 0, 0);
    guest_fn(c, g_a->calc_pane_trans, g_mem + S_VEC2, part + 8, g_a->str_cursor, 0);
    guest_fn(c, g_a->set_local_trans, cur + 8, g_mem + S_VEC2, 0, 0);
}

static uint64_t g_self;  // the menu the row was set up in (one exists: the pause state's)
static bool g_ready, g_mine;

static const char *list_pane(int part) {  // the menu layout's pane of a part: ParList00..06
    static char name[8][16];
    snprintf(name[part & 7], 16, "ParList0%d", part & 7);
    return name[part & 7];
}

// The row under Options at the small rows' spacing (44: pause Options at -192, the title's at -202; 1.4.1 the same),
// from where Options is (nn::ui2d::Pane's translation at +0x30)
static void place(Cpu *c, uint64_t self) {
    uint64_t lay = U64(self + 0x10);
    const int32_t *order = (const int32_t *)(uintptr_t)(U8(self + 0x58) ? g_a->order_title : g_a->order_pause);
    uint64_t opt = find_pane(c, lay + 8, list_pane(order[I32(self + 0x18) - 1]));
    if (!opt) return;
    float x = *(float *)(uintptr_t)(opt + 0x30), y = *(float *)(uintptr_t)(opt + 0x34);
    guest_fn(c, g_a->set_pane_trans, lay + 8, gstr(S_PANE, list_pane(our_part(self))), gvec(S_VEC, x, y - 44.0f), 0);
}

// The row shown under Options: its part, place, text and (pause menu) the small rows' look
static void set_up(Cpu *c, uint64_t self) {
    uint64_t lay = U64(self + 0x10);
    int part = our_part(self);
    uint64_t pa = part_at(self, part), small = part_at(self, 5);
    if (!lay || !pa || !small) return;
    bool title = U8(self + 0x58);
    gstr(S_PANE, list_pane(part));
    guest_fn(c, g_a->show_pane, lay + 8, g_mem + S_PANE, 0, 0);
    place(c, self);
    uint64_t lang = guest_fn(c, g_a->language, 0, 0, 0, 0);
    const Char16 *t = row_text(lang ? (const char *)(uintptr_t)lang : "", title);
    Char16 *buf = (Char16 *)(uintptr_t)(g_mem + S_TEXT);
    int k = 0;
    for (; t[k] && k < 0xff; k++) buf[k] = t[k];
    buf[k] = 0;
    if (!title) {  // the big part as a small one: the text's font and size, the bars' height (64 -> 56)
        uint64_t from = find_pane(c, small + 8, "TxtContent");
        for (int i = 0; i < 2 && from; i++) {
            uint64_t tb = find_pane(c, pa + 8, i ? "TxtDeactive" : "TxtContent");
            if (!tb) continue;
            guest_fn(c, g_a->set_font, tb, U64(from + 0xf8), 0, 0);
            memcpy((void *)(uintptr_t)(g_mem + S_SIZE), (void *)(uintptr_t)(from + 0x100), 8);
            guest_fn(c, g_a->set_font_size, tb, g_mem + S_SIZE, 0, 0);
        }
        static const char *const wins[] = {"WinSelect", "WinSh", "WinDeactive"};
        for (int i = 0; i < 3; i++)
            guest_fn(c, g_a->set_pane_scale, pa + 8, gstr(S_PANE, wins[i]), gvec(S_VEC, 1.0f, 0.5f * 56.0f / 64.0f), 0);
    }
    guest_fn(c, g_a->set_pane_string, pa + 8, gstr(S_PANE, "TxtContent"), g_mem + S_TEXT, 0);
    // (the part's grey "can't be chosen" look stays off: with the small font, the big part drew it over the text)
    guest_fn(c, g_a->hide_pane, pa + 8, gstr(S_PANE, "Deactive"), 0, 0);
    action(c, pa, g_a->str_wait);
    g_self = self, g_ready = true, g_mine = false;
}

// MenuSelectParts' Appear nerve: the row comes in with the list
static void appear(Cpu *c) {
    uint64_t self = U64(c->x[1]);
    if (self && I32(self + 0x18) >= 3 && I32(self + 0x18) <= 6) set_up(c, self);  // (each opening: the animation hid it)
    g_appear(c);
}

static void select_row(Cpu *c, uint64_t self, bool on) {
    uint64_t pa = part_at(self, our_part(self));
    action(c, pa, on ? g_a->str_select : g_a->str_wait);
    if (on) cursor_to(c, self, pa);
    g_mine = on;
}

bool odyssey_exit_row_point(Cpu *c, uint64_t self, float *y) {  // (the mouse: where the row is, layout coordinates)
    if (!g_a || !g_ready || self != g_self) return false;
    uint64_t pa = part_at(self, our_part(self));
    if (!pa) return false;
    gvec(S_VEC2, 0, 0);
    guest_fn(c, g_a->calc_pane_trans, g_mem + S_VEC2, pa + 8, g_a->str_cursor, 0);
    *y = ((float *)(uintptr_t)(g_mem + S_VEC2))[1];
    return true;
}
void odyssey_exit_row_pick(Cpu *c, uint64_t self) {  // (the mouse over the row)
    if (!g_a || !g_ready || self != g_self || g_mine) return;
    int n = I32(self + 0x18), sel = I32(self + 0x1c);
    action(c, item(self, sel), g_a->str_wait);
    I32(self + 0x1c) = n - 1;
    guest_fn(c, g_a->mario_index, self, 0, 0, 0);
    select_row(c, self, true);
}

// (the mouse over one of the game's own rows) The row lets go: without it every row the mouse crossed after Exit Game
// lit up and stayed lit, the list held on Exit Game (#286). true: it had the selection.
bool odyssey_exit_row_leave(Cpu *c, uint64_t self) {
    if (!g_a || !g_ready || self != g_self || !g_mine) return false;
    select_row(c, self, false);
    return true;
}

// In place of the game's exeSelect (the Select nerves' execute; orig runs it)
void odyssey_exit_row_select(Cpu *c, uint64_t self, GuestFn orig) {
    int n = self ? I32(self + 0x18) : 0;
    if (!g_a || n < 3 || n > 6 || I32(self + 0x1c) < 0 || I32(self + 0x1c) >= n) {
        orig(c);
        return;
    }
    if (!g_ready || self != g_self) set_up(c, self);
    if (!g_ready) {
        orig(c);
        return;
    }
    place(c, self);  // (each frame: 1.4.1 moves its rows as Playing in VR shows or not)
    int before = I32(self + 0x1c);
    if (!g_mine) {
        // B or + leaves the menu: exeSelect puts the index on Continue (its +0x38) and decides it. From Options that
        // looked like a step down past the end - the row was selected and the game "decided" Options: B opened Options
        // instead of closing the menu (Deck, 2026-12-12). Only a step is a wrap.
        uint64_t lay = U64(self + 0x10);
        bool leaving = lay && ((guest_fn(c, g_a->trigger_cancel, lay + 0x38, 0, 0, 0) & 1) ||
                               (guest_fn(c, g_a->trigger_pause, lay + 0x38, 0, 0, 0) & 1));
        orig(c);
        int after = I32(self + 0x1c);
        bool down_wrap = before == n - 1 && after == 0, up_wrap = before == 0 && after == n - 1;
        if (!leaving && (down_wrap || up_wrap)) {  // past the ends: the row (the game's index stays on Options, unseen)
            action(c, item(self, after), g_a->str_wait);
            I32(self + 0x1c) = n - 1;
            guest_fn(c, g_a->mario_index, self, 0, 0, 0);
            select_row(c, self, true);
        }
        return;
    }
    uint64_t lay = U64(self + 0x10);
    if (lay && (guest_fn(c, g_a->trigger_decide, lay + 0x38, 0, 0, 0) & 1)) {  // A on the row
        guest_fn(c, g_a->hit_reaction, lay, g_a->str_decide, 0, 0);
        menu_request_quit();
        return;
    }
    I32(self + 0x1c) = n - 1;
    orig(c);  // (B / +, and the steps)
    int after = I32(self + 0x1c);
    if (after == n - 1) {  // nothing: the cursor back on the row (the game put it on Options)
        cursor_to(c, self, part_at(self, our_part(self)));
        return;
    }
    if (after == n - 2) {  // up from the row: Options, not the row above it
        action(c, item(self, n - 2), g_a->str_wait);
        I32(self + 0x1c) = n - 1;
        action(c, item(self, n - 1), g_a->str_select);
        guest_fn(c, g_a->mario_index, self, 0, 0, 0);
        cursor_to(c, self, item(self, n - 1));
    }
    select_row(c, self, false);  // (down: the game's wrap to Continue is the row's step too)
}

void odyssey_exit_row_boot(void) {
    static bool done;
    if (done) return;
    done = true;
    const char *e = getenv("ODYSSEY_EXIT_ROW");  // (=0: the game's menus as they are)
    if (e && !atoi(e)) return;
    const ExitAddrs *a = loader_main_is_v141() ? &k_v141 : &k_v100;
    g_mem = (uint64_t)(uintptr_t)hle_alloc(0x400);
    if (!g_mem || !(g_appear = dispatch_lookup(a->nrv_appear))) {
        LOG("[exit row] the title / pause menu wasn't found: no Exit Game row\n");
        return;
    }
    hle_override(a->nrv_appear, appear, "pause menu: Exit Game row");
    g_a = a;
}
