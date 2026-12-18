// "PC Settings" in the game's own Options screen (#130; 1.0.0 and 1.4.1): a fifth row under Language that opens the
// port's settings menu. The screen's layout (LayoutData/OptionSelect) has 14 row slots and the game uses 4, so the row
// needs no layout or text file: StageSceneStateOption's constructor hands its CommonVerticalList four strings, and the
// hook on the state's appear() hands it five (the game's four and ours), before the screen comes up. The row is drawn,
// selected and scrolled by the game; only choosing it is ours.
//
// Both hooks are virtual functions (the state's vtable, its top list's nerve), reached through the dispatch table:
// nothing in the generated game code changes.
//
// StageSceneStateOption (the same in both versions, from their code): its scene at +0x18 (the IUseSceneObjHolder at
// +0x20 in it), the top list's layout at +0x68 and the list at +0x70. CommonVerticalList: the selected index at +0x3c,
// its string arrays at +0x70 (how many: +0x98), the item count at +0x9c, its row slots at +0x18. A string is a
// sead::WFixedSafeString<512>, 0x418 bytes: vtable, char16 *, size, buffer.
#include <math.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../rt.h"
#include "../ui/game_page.h"

void menu_request_open(void);  // runtime/ui/menu.mm
bool input_menu_click(float *x, float *y);  // runtime/hle/input.c

typedef __CHAR16_TYPE__ Char16;  // (no <uchar.h> on macOS)

typedef struct {
    uint64_t appear, top_execute;       // StageSceneStateOption::appear, its OptionTop nerve's execute
    uint64_t init_data, add_strings;    // CommonVerticalList::initDataNoResetSelected(n), ::addStringData(strings, pane)
    uint64_t trigger_decide;            // rs::isTriggerUiDecide(const al::IUseSceneObjHolder *)
    uint64_t less_step;                 // al::isLessStep(const al::IUseNerve *, int)
    uint64_t hit_reaction;              // al::startHitReaction(const al::LayoutActor *, const char *, const char *)
    uint64_t language;                  // al::getLanguageString()
    uint64_t start_se;                  // al::tryStartSe(const al::IUseAudioKeeper *, const sead::SafeStringBase<char> &)
    uint64_t vt_string;                 // sead::SafeStringBase<char>'s vtable
    uint64_t str_content, str_decide;   // "TxtContent" (a row's text pane), the decide rumble's name (the game's strings)
    // the pages as the game's own (below)
    uint64_t str_cancel, str_reset;     // the cancel and reset reactions' names
    uint64_t config_execute, data_execute, config_end;  // the Controls and Data pages' nerves' execute; endConfig
    uint64_t nrv_top, nrv_data, nrv_config, nrv_wait_end;  // the nerves: Options, Data, Controls, the change between two
    uint64_t set_nerve, start_appear;   // al::setNerve(host, nerve), SimpleLayoutMenu::startAppear(action)
    uint64_t activate, deactivate, decide, update, appear_cursor, hide_cursor, end_cursor;  // CommonVerticalList::
    uint64_t set_selected, up, down, jump_top, jump_bottom, roll_left, roll_right;  // (set_selected(index, first shown))
    uint64_t list_input;                // the up / down of the game's plain lists (list, IUseSceneObjHolder)
    uint64_t trigger_cancel, trigger_y;
    uint64_t system_message, footer_text;  // al::getSystemMessageString(file, name), FooterParts::tryChangeTextFade(text)
    uint64_t sep_reset, sep_update, sep_trig_up, sep_trig_down, sep_hold_up, sep_hold_down, sep_rep_up, sep_rep_down;
    uint64_t sep_trig_left, sep_trig_right, sep_rep_left, sep_rep_right;  // InputSeparator:: (one direction at a time)
    uint64_t set_pane_string, set_pane_message, pane_scale, pane_alpha, text_size;  // al::setPaneString ...
} OptionAddrs;
static const OptionAddrs k_v100 = {
    MAIN_ADDR(0x4e5af0), MAIN_ADDR(0x4e9bf8), MAIN_ADDR(0x1e25d8), MAIN_ADDR(0x1e28c8), MAIN_ADDR(0x575ba8),
    MAIN_ADDR(0x959cf0), MAIN_ADDR(0x8b1684), MAIN_ADDR(0x9388bc), MAIN_ADDR(0x9e0454), MAIN_ADDR(0x1c4e0e8), MAIN_ADDR(0x182b9f2), MAIN_ADDR(0x182c7ac),
    MAIN_ADDR(0x182c79c), MAIN_ADDR(0x1825077), MAIN_ADDR(0x4e9bc8), MAIN_ADDR(0x4e9bc0), MAIN_ADDR(0x4e9bd0),
    MAIN_ADDR(0x1d906f8), MAIN_ADDR(0x1d906d8), MAIN_ADDR(0x1d90038), MAIN_ADDR(0x1d90770), MAIN_ADDR(0x959af4), MAIN_ADDR(0x20a984),
    MAIN_ADDR(0x1e33d4), MAIN_ADDR(0x1e3388), MAIN_ADDR(0x1e2cdc), MAIN_ADDR(0x1e2b14), MAIN_ADDR(0x1e3a34), MAIN_ADDR(0x1e3a44), MAIN_ADDR(0x1e3a54),
    MAIN_ADDR(0x1e295c), MAIN_ADDR(0x1e2b18), MAIN_ADDR(0x1e2be4), MAIN_ADDR(0x1e342c), MAIN_ADDR(0x1e3488), MAIN_ADDR(0x1e3798), MAIN_ADDR(0x1e36f8),
    MAIN_ADDR(0x4e5e5c), MAIN_ADDR(0x575c40), MAIN_ADDR(0x576244), MAIN_ADDR(0x93a268), MAIN_ADDR(0x1eb458),
    MAIN_ADDR(0x5535cc), MAIN_ADDR(0x5535d8), MAIN_ADDR(0x553788), MAIN_ADDR(0x5537bc), MAIN_ADDR(0x553850), MAIN_ADDR(0x553884), MAIN_ADDR(0x553918), MAIN_ADDR(0x55394c),
    MAIN_ADDR(0x5536e8), MAIN_ADDR(0x553758), MAIN_ADDR(0x5538b8), MAIN_ADDR(0x5538e8),
    MAIN_ADDR(0x8b3820), MAIN_ADDR(0x8b44ac), MAIN_ADDR(0x8b2774), MAIN_ADDR(0x8b2830), MAIN_ADDR(0x8b29bc),
};
static const OptionAddrs k_v141 = {
    MAIN_ADDR(0x4913e0), MAIN_ADDR(0x495130), MAIN_ADDR(0x1c5910), MAIN_ADDR(0x1c5b80), MAIN_ADDR(0x51d1e0),
    MAIN_ADDR(0x6c7cf0), MAIN_ADDR(0x62fb50), MAIN_ADDR(0x6a5ab0), MAIN_ADDR(0x759750), MAIN_ADDR(0x119a0e8), MAIN_ADDR(0xe87074), MAIN_ADDR(0xe53f83),
    MAIN_ADDR(0xe53f73), MAIN_ADDR(0xe790b6), MAIN_ADDR(0x4950d0), MAIN_ADDR(0x4950c0), MAIN_ADDR(0x4950e0),
    MAIN_ADDR(0x12c9f90), MAIN_ADDR(0x12c9f70), MAIN_ADDR(0x12c98d8), MAIN_ADDR(0x12ca008), MAIN_ADDR(0x6c7b20), MAIN_ADDR(0x1e5ee0),
    MAIN_ADDR(0x1c6710), MAIN_ADDR(0x1c66c0), MAIN_ADDR(0x1c6030), MAIN_ADDR(0x1c5e10), MAIN_ADDR(0x1c6c30), MAIN_ADDR(0x1c6c40), MAIN_ADDR(0x1c6c50),
    MAIN_ADDR(0x1c5c20), MAIN_ADDR(0x1c5e20), MAIN_ADDR(0x1c5f20), MAIN_ADDR(0x1c6770), MAIN_ADDR(0x1c6800), MAIN_ADDR(0x1c6b60), MAIN_ADDR(0x1c6ab0),
    MAIN_ADDR(0x491750), MAIN_ADDR(0x51d280), MAIN_ADDR(0x51d890), MAIN_ADDR(0x6a7300), MAIN_ADDR(0x1cba80),
    MAIN_ADDR(0x4f7b10), MAIN_ADDR(0x4f7b20), MAIN_ADDR(0x4f7cb0), MAIN_ADDR(0x4f7ce0), MAIN_ADDR(0x4f7d10), MAIN_ADDR(0x4f7d40), MAIN_ADDR(0x4f7dd0), MAIN_ADDR(0x4f7e00),
    MAIN_ADDR(0x4f7c50), MAIN_ADDR(0x4f7c80), MAIN_ADDR(0x4f7d70), MAIN_ADDR(0x4f7da0),
    MAIN_ADDR(0x6314e0), MAIN_ADDR(0x631840), MAIN_ADDR(0x630e30), MAIN_ADDR(0x630ef0), MAIN_ADDR(0x631000),
};
static const OptionAddrs *g_a;
static GuestFn g_appear, g_top;

enum { GAME_ROWS = 4, ROWS = GAME_ROWS + 1, STR_SIZE = 0x418, STR_CHARS = 0x200 };
#define U64(a) (*(uint64_t *)(uintptr_t)(a))
#define I32(a) (*(int32_t *)(uintptr_t)(a))

// The row's text in the game's language (al::getLanguageString: region + language), in words its fonts have - not
// tr(): the menu can be in another language than the game, whose font then lacks its letters.
static const Char16 *row_text(const char *lang) {
    static const struct { const char *lang; const Char16 *text; } map[] = {
        {"ja", u"PC設定"}, {"fr", u"Paramètres PC"}, {"de", u"PC-Einstellungen"}, {"it", u"Impostazioni PC"},
        {"es", u"Ajustes de PC"}, {"nl", u"Pc-instellingen"}, {"ru", u"Настройки ПК"}, {"ko", u"PC 설정"},
    };
    if (!strcmp(lang, "CNzh")) return u"PC设置";
    if (!strcmp(lang, "TWzh")) return u"PC設定";
    if (strlen(lang) == 4)
        for (size_t i = 0; i < sizeof map / sizeof *map; i++)
            if (!strcmp(lang + 2, map[i].lang)) return map[i].text;
    return u"PC Settings";
}

static uint64_t g_vt_wstring;  // (sead::WFixedSafeString<512>'s vtable, from the game's own rows)
static uint64_t guest_fn(Cpu *c, uint64_t fn, uint64_t a, uint64_t b, uint64_t d) {  // (the caller's registers kept)
    Cpu saved = *c;
    c->sp = (c->sp - 0x200) & ~0xFull;
    c->x[0] = a, c->x[1] = b, c->x[2] = d;
    guest_call(c, fn);
    uint64_t r = c->x[0];
    *c = saved;
    return r;
}

static const Char16 *page_title(Cpu *c) {
    uint64_t lang = guest_fn(c, g_a->language, 0, 0, 0);
    return row_text(lang ? (const char *)(uintptr_t)lang : "");
}

static void add_row(Cpu *c, uint64_t list) {
    if (!list || I32(list + 0x9c) != GAME_ROWS || I32(list + 0x98) != 1 || I32(list + 0x18) < ROWS + 1) return;
    uint64_t from = U64(U64(list + 0x70));
    for (int i = 0; from && i < GAME_ROWS; i++)
        if (U64(from + i * STR_SIZE) != U64(from) || I32(from + i * STR_SIZE + 0x10) != STR_CHARS) from = 0;
    if (!from) {
        LOG("[options] the game's Options rows aren't as expected: no PC Settings row\n");
        return;
    }
    g_vt_wstring = U64(from);
    static uint64_t strings;  // (one array: the title's and the stage's screens hold the same text, and never both are up)
    if (!strings) strings = (uint64_t)(uintptr_t)hle_alloc(ROWS * STR_SIZE);
    for (int i = 0; i < ROWS; i++) {
        uint64_t s = strings + i * STR_SIZE, buf = s + 0x14;
        U64(s) = U64(from), U64(s + 8) = buf, I32(s + 0x10) = STR_CHARS;
        memset((void *)(uintptr_t)buf, 0, STR_CHARS * 2);
        if (i < GAME_ROWS) {
            memcpy((void *)(uintptr_t)buf, (const void *)(uintptr_t)U64(from + i * STR_SIZE + 8), (STR_CHARS - 1) * 2);
            continue;
        }
        const Char16 *t = page_title(c);
        for (int k = 0; t[k] && k < STR_CHARS - 1; k++) ((Char16 *)(uintptr_t)buf)[k] = t[k];
    }
    guest_fn(c, g_a->init_data, list, ROWS, 0);
    guest_fn(c, g_a->add_strings, list, strings, g_a->str_content);
    LOG("[options] PC Settings row added to the game's Options\n");
}

// The menu's sounds while it is up in the game's look (runtime/ui/menu.mm): 1 the cursor, 2 decide, 4 cancel. The game
// runs on behind the menu, so the Options screen plays its own, at its next frame.
static void start_se(Cpu *c, uint64_t actor, const char *name) {  // (SeDataBase's names: ListOptionParts, OptionSelect)
    static uint64_t str;
    if (!str) str = (uint64_t)(uintptr_t)hle_alloc(64);
    if (!actor) return;
    U64(str) = g_a->vt_string, U64(str + 8) = str + 16;
    strcpy((char *)(uintptr_t)(str + 16), name);
    guest_fn(c, g_a->start_se, actor + 0x28, str, 0);  // (a LayoutActor's IUseAudioKeeper)
}
static uint64_t first_row(uint64_t list) {  // (a ListOptionParts)
    uint64_t slots = U64(list + 0x20);
    return slots && I32(list + 0x18) > 0 ? U64(slots) : 0;
}
static _Atomic int g_sounds;
void odyssey_options_sound(int which) { atomic_fetch_or(&g_sounds, which); }
static void play_sounds(Cpu *c, uint64_t self, uint64_t list) {
    int which = atomic_exchange(&g_sounds, 0);
    if (!which) return;
    if (which & 4) start_se(c, U64(self + 0x68), "LeftOut");
    else start_se(c, first_row(list), which & 2 ? "Decide" : "Active");
}

// ---- PC Settings as the game's own pages (#292): its category list and its settings pages drawn by the game from the
// player's own files - nothing of the game's is in this program. Each is one of the Options' own pages, borrowed while
// ours is up: the list of categories is the Data page (a layout of the Options' kind, 14 rows), a settings page is the
// Controls page (13 slots, its rows: a text, a value that rolls between two arrows, or a grey heading). Their lists take
// their rows as plain data, so ours are handed over and the game's put back when our pages are left. The pages' steps
// are the game's own, in its order (exeOptionTop, exeDataManager, exeConfig): its layouts slide, its cursor, sounds and
// rumble play as on its own pages. The rows and what a change does: runtime/ui/game_page.h.
//
// StageSceneStateOption: the next page's nerve +0x28, the layout being left +0x30 (killed by the next page's first step),
// the list being left +0x38, the next layout's and the leaving one's actions +0x40 / +0x48, FooterParts +0x58, the
// Controls page's layout and list +0xa8 / +0xb0, the Data page's +0xb8 / +0xc0, the InputSeparator +0x190.
// CommonVerticalList also: shown slots +0x38, first shown +0x40, the move's timer +0x50, the first row that can be
// chosen +0x68, a byte per row +0x90 (0: a heading), RollPartsData per row +0xb8 (count, names, default, loops), the
// chosen values +0xc0 (room for 110 rows), the texts to be set again +0xcc.
enum { MAX_ROWS = 100, MAX_SLOTS = 20 };
typedef struct { int32_t n, pad; const Char16 *const *names; int32_t def; uint8_t loop, pad2[3]; } RollData;
_Static_assert(sizeof(RollData) == 24, "RollPartsData");
typedef struct {
    uint64_t list, strings, enable, roll;
    int count, first, sel, top, vals[16];
} Borrowed;
enum { P_NONE, P_CATS, P_PAGE };
static GuestFn g_config, g_data, g_config_end;
static int g_pg, g_step, g_waited, g_cat;
static uint64_t g_self;
static Borrowed g_b_cats, g_b_page;
static GamePage *g_page;
static uint32_t g_sent;  // (the last change sent: rows that don't have it yet don't set the values back)
static int g_arrows[MAX_SLOTS], g_held;
static float g_fit[MAX_SLOTS];

static uint64_t guest_fn4(Cpu *c, uint64_t fn, uint64_t a, uint64_t b, uint64_t d, uint64_t e, float *s0, float *s1) {
    Cpu saved = *c;
    c->sp = (c->sp - 0x400) & ~0xFull;
    c->x[0] = a, c->x[1] = b, c->x[2] = d, c->x[3] = e;
    if (s0) memcpy(&c->v[0], s0, 4);
    guest_call(c, fn);
    uint64_t r = c->x[0];
    if (s0) memcpy(s0, &c->v[0], 4);
    if (s1) memcpy(s1, &c->v[1], 4);
    *c = saved;
    return r;
}
#define G(fn, a) guest_fn(c, g_a->fn, (a), 0, 0)
#define STR(s) ((uint64_t)(uintptr_t)(s))

// A page's texts, values and flags, as the game's lists hold them; two, so a value still rolling keeps its old names
typedef struct {
    uint8_t str[MAX_ROWS * STR_SIZE];
    RollData roll[MAX_ROWS];
    uint8_t enable[MAX_ROWS];
} PageData;
static PageData *new_data(void) {
    static PageData *d[3];  // (the list of categories, and a page's two)
    static int k;
    int i = g_pg == P_CATS ? 0 : 1 + (k ^= 1);
    if (!d[i]) d[i] = calloc(1, sizeof *d[i]);
    return d[i];
}
static void set_text(PageData *d, int i, const Char16 *t) {
    uint64_t s = STR(d->str + i * STR_SIZE), buf = s + 0x14;
    U64(s) = g_vt_wstring, U64(s + 8) = buf, I32(s + 0x10) = STR_CHARS;
    memset((void *)(uintptr_t)buf, 0, STR_CHARS * 2);
    for (int k = 0; t[k] && k < STR_CHARS - 1; k++) ((Char16 *)(uintptr_t)buf)[k] = t[k];
}

static void borrow(Borrowed *b, uint64_t list) {
    if (b->list) return;
    *b = (Borrowed){.list = list, .strings = U64(U64(list + 0x70)), .enable = U64(list + 0x90), .roll = U64(list + 0xb8),
                    .count = I32(list + 0x9c), .first = I32(list + 0x68), .sel = I32(list + 0x3c), .top = I32(list + 0x40)};
    if (b->roll && U64(list + 0xc0))
        for (int i = 0; i < 16 && i < b->count; i++) b->vals[i] = I32(U64(list + 0xc0) + 4 * i);
}
static void fill(Cpu *c, uint64_t list, int n, uint64_t strings, uint64_t enable, uint64_t roll, int first, int sel, int top) {
    int shown = I32(list + 0x38);
    if (sel >= n) sel = n - 1;
    if (sel < first) sel = first;
    // (the selected row in sight, and no empty rows at the end)
    if (top < sel + 3 - shown) top = sel + 3 - shown;
    if (top > sel) top = sel;
    if (top > n + 3 - shown) top = n + 3 - shown;
    if (top < 0) top = 0;
    I32(list + 0x68) = first;  // (before init_data: it puts the cursor on the selected row's slot)
    I32(list + 0x3c) = I32(list + 0x44) = sel, I32(list + 0x40) = I32(list + 0x48) = top;
    guest_fn(c, g_a->init_data, list, n, 0);
    guest_fn(c, g_a->add_strings, list, strings, g_a->str_content);
    U64(list + 0x90) = enable, U64(list + 0xb8) = roll;
    guest_fn(c, g_a->set_selected, list, sel, top);
}
// A row's arrows (no size rather than hidden: its animations show and hide them; the selected row has its own two), and
// its texts faded on one that can't be changed now
static void row_look(Cpu *c, uint64_t item, bool arrows, bool grey) {
    static const char *const pics[] = {"PicArrowL", "PicArrowR", "PicLoopL", "PicLoopR"};
    float v[2] = {arrows, arrows}, alpha = grey ? 120 : 255;
    for (int i = 0; i < 4; i++) guest_fn(c, g_a->pane_scale, item + 8, STR(pics[i]), STR(v));
    guest_fn4(c, g_a->pane_alpha, item + 8, STR("TxtContent"), 0, 0, &alpha, NULL);
    alpha = grey ? 120 : 255;  // (guest_fn4 gives a float back in it)
    guest_fn4(c, g_a->pane_alpha, item + 8, STR("TxtRoll"), 0, 0, &alpha, NULL);
}
static void give_back(Cpu *c, Borrowed *b) {
    if (!b->list) return;
    for (int s = 0; b->roll && s < I32(b->list + 0x18) && s < MAX_SLOTS; s++) {  // (its arrows and value sizes)
        uint64_t item = U64(U64(b->list + 0x20) + 8 * s);
        float one[2] = {1, 1};
        if (!item) continue;
        row_look(c, item, true, false);
        guest_fn(c, g_a->pane_scale, item + 8, STR("TxtRoll"), STR(one));
    }
    fill(c, b->list, b->count, b->strings, b->enable, b->roll, b->first, b->sel, b->top);
    if (b->roll)
        for (int i = 0; i < 16 && i < b->count; i++) I32(U64(b->list + 0xc0) + 4 * i) = b->vals[i];
    b->list = 0;
}

// The title's pane takes a text of ours; the game's own pages get theirs back from its message files
static void set_title(Cpu *c, uint64_t layout, const Char16 *t) {
    guest_fn4(c, g_a->set_pane_string, layout + 8, STR("TxtOption"), STR(t), 0, NULL, NULL);
}
static void game_title(Cpu *c, uint64_t layout, const char *name) {
    guest_fn4(c, g_a->set_pane_message, layout, STR("TxtOption"), STR("MenuOption"), STR(name), NULL, NULL);
}
static void footer(Cpu *c, uint64_t self, const char *name) {
    uint64_t t = guest_fn(c, g_a->system_message, self + 0x20, STR("Footer"), STR(name));
    guest_fn(c, g_a->footer_text, U64(self + 0x58), t, 0);
}
// A page's first step: the layout before it gone, its own up
static void enter(Cpu *c, uint64_t self, uint64_t layout, uint64_t list) {
    uint64_t left = U64(self + 0x30);
    if (left) guest_fn(c, U64(U64(left) + 0x10), left, 0, 0);
    U64(self + 0x30) = 0;
    guest_fn(c, g_a->start_appear, layout, U64(self + 0x40), 0);
    U64(self + 0x40) = 0;
    G(activate, list);
}
// To another page, as the game's own go: the decide / cancel reaction, the cursor, the two layouts' slides
static void leave(Cpu *c, uint64_t self, uint64_t layout, uint64_t list, uint64_t nerve, bool in) {
    guest_fn(c, g_a->hit_reaction, layout, in ? g_a->str_decide : g_a->str_cancel, 0);
    if (in) G(end_cursor, list); else G(hide_cursor, list);
    U64(self + 0x40) = STR(in ? "RightIn" : "LeftIn"), U64(self + 0x48) = STR(in ? "RightOut" : "LeftOut");
    if (in) G(decide, list); else G(deactivate, list);
    U64(self + 0x28) = nerve, U64(self + 0x30) = layout, U64(self + 0x38) = list;
    guest_fn(c, g_a->set_nerve, self, g_a->nrv_wait_end, 0);
}

// Rows the game's parts may still hold the names of (a value rolling as its page changed): freed only once they have
// been out of use for 3 s. (1.4.6 - 1.4.10 freed them four pages later: a value held left or right makes a page per
// step, ever faster, so the game's RollParts (exeRollIn -> al::setPaneString) read a value's name from a freed page -
// crashes scrolling DLSS sharpness (#323) and Walk speed (#328) on the d-pad.) ODYSSEY_OPTIONS_RETIRE=4: the old count.
static void retire(GamePage *p) {
    enum { N = 512 };
    static GamePage *old[N];
    static uint64_t at[N];
    static int k, env = -2;
    if (env == -2) env = getenv("ODYSSEY_OPTIONS_RETIRE") ? atoi(getenv("ODYSSEY_OPTIONS_RETIRE")) : 0;
    if (!p) return;
    uint64_t now = plat_now_ns();
    if (env > 0) {  // (test: the old ring of that many)
        int i = k % (env < N ? env : N);
        game_page_free(old[i]), old[i] = p, k++;
        return;
    }
    for (int i = 0; i < N; i++)  // (the ones out of use long enough)
        if (old[i] && now - at[i] > 3000000000ull) game_page_free(old[i]), old[i] = NULL;
    // (the ring full - more than ~8 s of steps at the fastest: the oldest goes)
    game_page_free(old[k]), old[k] = p, at[k] = now, k = (k + 1) % N;
}

static void cats_step(Cpu *c, uint64_t self) {
    uint64_t layout = U64(self + 0xb8), list = U64(self + 0xc0), holder = U64(self + 0x18) + 0x20;
    if (g_step == 0) {
        bool back = g_b_page.list != 0;  // (from a settings page)
        enter(c, self, layout, list);
        give_back(c, &g_b_page);
        if (back) game_title(c, U64(self + 0xa8), "Config");
        retire(g_page), g_page = NULL;
        borrow(&g_b_cats, list);
        PageData *d = new_data();
        int n = game_page_cats();
        for (int i = 0; i < n; i++) set_text(d, i, game_page_cat_name(i));
        fill(c, list, n, STR(d->str), 0, 0, 0, back ? g_cat : 0, 0);
        set_title(c, layout, page_title(c));
        footer(c, self, "Choice_Back_Decide");
    }
    G(update, list);
    if (g_step == 6) G(appear_cursor, list);
    int sel = I32(list + 0x3c);
    if (sel != g_cat || g_step == 0) g_cat = sel, game_page_want(game_page_cat_rows(sel) ? sel : -1);  // (its rows, ready when it opens)
    if (g_step++ < 6) return;
    guest_fn(c, g_a->list_input, list, holder, 0);
    if (G(trigger_decide, holder) & 1) {
        sel = g_cat = I32(list + 0x3c);
        if (!game_page_cat_rows(sel)) {  // (more than rows: the menu's page, over this one)
            guest_fn(c, g_a->hit_reaction, layout, g_a->str_decide, 0);
            start_se(c, first_row(list), "Decide");
            menu_request_open_cat(sel);
            return;
        }
        game_page_want(sel);
        leave(c, self, layout, list, g_a->nrv_config, true);
        g_pg = P_PAGE, g_step = 0, g_waited = 0;
    } else if (G(trigger_cancel, holder) & 1) {
        game_page_want(-1);
        leave(c, self, layout, list, g_a->nrv_top, false);
        g_pg = P_NONE;  // (the list given back once it is gone: option_top)
    }
}

// The rows as the game's list wants them. fresh: the page's first; else the same page's, changed
static void page_fill(Cpu *c, uint64_t list, bool fresh) {
    int n = g_page->n > MAX_ROWS ? MAX_ROWS : g_page->n, first = 0;
    PageData *d = new_data();
    static const Char16 none[] = u"";
    static const Char16 *const no_names[] = {none};
    for (int i = 0; i < n; i++) {
        const GamePageRow *r = &g_page->rows[i];
        set_text(d, i, r->label);
        d->enable[i] = r->kind != PAGE_HEADING;
        d->roll[i] = (RollData){.n = r->n ? r->n : 1, .names = r->n ? r->names : no_names, .def = r->cur, .loop = r->loop};
    }
    while (first < n - 1 && !d->enable[first]) first++;
    fill(c, list, n, STR(d->str), STR(d->enable), STR(d->roll), first, fresh ? first : I32(list + 0x3c), fresh ? 0 : I32(list + 0x40));
    for (int i = 0; i < n; i++) I32(U64(list + 0xc0) + 4 * i) = g_page->rows[i].cur;
    for (int s = 0; s < MAX_SLOTS; s++) g_arrows[s] = -1, g_fit[s] = -1;
}
static bool same_rows(const GamePage *a, const GamePage *b) {  // (but for the values chosen and what is greyed)
    if (a->n != b->n) return false;
    for (int i = 0; i < a->n; i++) {
        const GamePageRow *x = &a->rows[i], *y = &b->rows[i];
        if (x->kind != y->kind || x->n != y->n || x->loop != y->loop) return false;
        for (int k = -1; k < x->n; k++) {
            const Char16 *s = k < 0 ? x->label : x->names[k], *t = k < 0 ? y->label : y->names[k];
            while (*s && *s == *t) s++, t++;
            if (*s != *t) return false;
        }
    }
    return true;
}
static bool steps(const GamePageRow *r) { return r->kind == PAGE_VALUES && !r->off && r->n > 1; }

// Each shown row's arrows (none on a row that can't be changed, or an action) and its value's size (a long one fits
// between them)
static void page_looks(Cpu *c, uint64_t list) {
    int top = I32(list + 0x40), shown = I32(list + 0x38);
    for (int s = 0; s < shown && s < MAX_SLOTS; s++) {
        int i = top + s - 1;
        uint64_t item = U64(U64(list + 0x20) + 8 * s);
        if (i < 0 || i >= g_page->n || !item) continue;
        int want = g_page->rows[i].off ? 2 : steps(&g_page->rows[i]);
        if (want != g_arrows[s]) {
            row_look(c, item, want == 1, want == 2);
            g_arrows[s] = want;
        }
        float w = 0, h = 0, k;
        guest_fn4(c, g_a->text_size, item + 8, STR("TxtRoll"), 0, 0, &w, &h);
        k = w > 200 ? 200 / w : 1;
        if (fabsf(k - g_fit[s]) > 0.002f) {
            float v[2] = {k, k < 1 ? fminf(1, k * 1.2f) : 1};  // (narrower rather than small)
            guest_fn(c, g_a->pane_scale, item + 8, STR("TxtRoll"), STR(v));
            g_fit[s] = k;
        }
    }
}

static void page_step(Cpu *c, uint64_t self) {
    uint64_t layout = U64(self + 0xa8), list = U64(self + 0xb0), holder = U64(self + 0x18) + 0x20, sep = U64(self + 0x190);
    GamePage *p = game_page_take();
    if (p && p->cat != g_cat) game_page_free(p), p = NULL;
    if (g_step == 0) {
        if (!p) {  // (its rows on their way; none, with nothing drawn for a while: back)
            if (++g_waited > 120) {
                LOG("[options] no rows for category %d\n", g_cat);
                U64(self + 0x40) = STR("LeftIn");
                guest_fn(c, g_a->set_nerve, self, g_a->nrv_data, 0);
                g_pg = P_CATS;  // (only now: option_config_end)
            }
            return;
        }
        retire(g_page), g_page = p;
        enter(c, self, layout, list);
        give_back(c, &g_b_cats);  // (its title too: the same layout shows ours again, set anew)
        borrow(&g_b_page, list);
        page_fill(c, list, true);
        set_title(c, layout, game_page_cat_name(g_cat));
        G(sep_reset, sep);
        footer(c, self, "Choice_Reset_Back");
    } else if (p) {
        if (same_rows(g_page, p)) {
            GamePage *old = g_page;
            g_page = p;
            RollData *roll = (RollData *)(uintptr_t)U64(list + 0xb8);  // (the same names, the new page's: the old one goes)
            for (int i = 0; i < p->n && i < MAX_ROWS; i++)
                if (p->rows[i].n) roll[i].names = p->rows[i].names;
            p = old;
        } else {
            GamePage *old = g_page;
            g_page = p, p = old;
            page_fill(c, list, false);
        }
        retire(p);
        if (g_page->seq == g_sent || (int32_t)(g_page->seq - g_sent) > 0)
            for (int i = 0; i < g_page->n && i < MAX_ROWS; i++) {
                int32_t *v = &I32(U64(list + 0xc0) + 4 * i);
                if (*v != g_page->rows[i].cur) *v = g_page->rows[i].cur, *(uint8_t *)(uintptr_t)(list + 0xcc) = 1;
            }
    }
    G(update, list);
    page_looks(c, list);
    if (g_step == 6) G(appear_cursor, list);
    if (g_step++ < 6) return;
    G(sep_update, sep);
    int sel = I32(list + 0x3c), n = I32(list + 0x9c);
    const GamePageRow *r = &g_page->rows[sel < g_page->n ? sel : 0];
    int32_t *val = &I32(U64(list + 0xc0) + 4 * sel);
    int dir = 0;
    if ((G(sep_trig_up, sep) & 1) && sel == I32(list + 0x68)) G(jump_bottom, list);
    else if ((G(sep_trig_down, sep) & 1) && sel == n - 1) G(jump_top, list);
    else if (G(sep_hold_up, sep) & 1) {
        if (G(sep_rep_up, sep) & 1) G(up, list);
    } else if (G(sep_hold_down, sep) & 1) {
        if (G(sep_rep_down, sep) & 1) G(down, list);
    } else {
        // (the game's rows step once a press; a long row of values goes on while it is held, ever faster)
        bool tl = G(sep_trig_left, sep) & 1, tr = G(sep_trig_right, sep) & 1, more = r->n > 8;
        bool rl = more && (G(sep_rep_left, sep) & 1), rr = more && (G(sep_rep_right, sep) & 1);
        if (tl || tr) g_held = 0;
        else if (rl || rr) g_held++;
        dir = tl || rl ? -1 : tr || rr ? 1 : 0;
    }
    if ((G(trigger_decide, holder) & 1) && !dir) {
        float px, py;
        if (r->kind == PAGE_ACTION && r->off) {}  // (a status line)
        else if (r->kind == PAGE_ACTION) {
            guest_fn(c, g_a->hit_reaction, layout, g_a->str_decide, 0);
            start_se(c, first_row(U64(self + 0x70)), "Decide");
            g_sent = game_page_send(g_page, sel, PAGE_PRESS, 0);
        } else dir = input_menu_click(&px, &py) && px > 80 && px < 190 ? -1 : 1;  // (a click on the left arrow: back)
    }
    if (dir && steps(r)) {
        int before = *val;
        if (g_held > 8 && r->n > 40) {  // (held for a while: ten at a time)
            int v = before + dir * 10;
            *val = v < 0 ? 0 : v >= r->n ? r->n - 1 : v;
            *(uint8_t *)(uintptr_t)(list + 0xcc) = 1;
        } else if (dir < 0) G(roll_left, list);
        else G(roll_right, list);
        if (*val != before) g_sent = game_page_send(g_page, sel, PAGE_SET, *val);
    }
    if ((G(trigger_y, holder) & 1) && (steps(r) || r->resets)) {  // (the selected row back to its default)
        guest_fn(c, g_a->hit_reaction, layout, g_a->str_reset, 0);
        g_sent = game_page_send(g_page, sel, PAGE_RESET, 0);
    }
    if (G(trigger_cancel, holder) & 1) {
        leave(c, self, layout, list, g_a->nrv_data, false);
        g_pg = P_CATS, g_step = 0;
    }
}

static void option_config(Cpu *c) {
    uint64_t self = U64(c->x[1]);
    if (g_pg == P_PAGE && self == g_self) page_step(c, self);
    else g_config(c);
}
// The game saves its Controls page as the page is left, from the rows on it - the camera, the rumble: never from ours
static void option_config_end(Cpu *c) {
    if (g_pg == P_PAGE && U64(c->x[1]) == g_self) return;
    g_config_end(c);
}
static void option_data(Cpu *c) {
    uint64_t self = U64(c->x[1]);
    if (g_pg == P_CATS && self == g_self) cats_step(c, self);
    else g_data(c);
}
// The game's own pages as they were (their layouts gone by now)
static void all_back(Cpu *c, uint64_t self) {
    if (!g_b_cats.list && !g_b_page.list) return;
    if (self == g_self) {
        if (g_b_cats.list) give_back(c, &g_b_cats), game_title(c, U64(self + 0xb8), "Data");
        if (g_b_page.list) give_back(c, &g_b_page), game_title(c, U64(self + 0xa8), "Config");
    }
    g_b_cats.list = g_b_page.list = 0;  // (another screen's: the old one went with its scene)
}

static void option_appear(Cpu *c) {
    all_back(c, c->x[0]);
    if (g_pg != P_NONE) g_pg = P_NONE, game_page_want(-1);
    add_row(c, U64(c->x[0] + 0x70));
    g_appear(c);
}

// The top list's nerve, every frame the screen is up. Decide on our row opens the menu and the game doesn't see it (its
// own table of pages has four). Decide on another: only the game's rows can be reached in that frame - exeOptionTop
// moves the selection first and then decides, so a step onto our row in the same frame would index past its table.
static void option_top(Cpu *c) {
    uint64_t self = U64(c->x[1]), list = self ? U64(self + 0x70) : 0, scene = self ? U64(self + 0x18) : 0;
    if (list) play_sounds(c, self, list);
    if (!list || !scene || I32(list + 0x9c) != ROWS || (guest_fn(c, g_a->less_step, self, 6, 0) & 1) ||
        !(guest_fn(c, g_a->trigger_decide, scene + 0x20, 0, 0) & 1)) {
        g_top(c);
        if (self && g_pg == P_NONE && !U64(self + 0x30)) all_back(c, self);  // (ours slid away and gone)
        return;
    }
    if (I32(list + 0x3c) == GAME_ROWS && g_config && g_vt_wstring) {  // (to our list of categories, as to a page of the game's)
        g_self = self, g_pg = P_CATS, g_step = 0, g_cat = -1;
        leave(c, self, U64(self + 0x68), list, g_a->nrv_data, true);
        return;
    }
    if (I32(list + 0x3c) == GAME_ROWS) {
        guest_fn(c, g_a->hit_reaction, U64(self + 0x68), g_a->str_decide, 0);  // (the rumble)
        start_se(c, first_row(list), "Decide");
        menu_request_open();
        return;
    }
    I32(list + 0x9c) = GAME_ROWS;
    g_top(c);
    I32(list + 0x9c) = ROWS;
}

void odyssey_options_boot(void) {
    static bool done;
    if (done) return;
    done = true;
    g_a = loader_main_is_v141() ? &k_v141 : &k_v100;
    const char *e = getenv("ODYSSEY_OPTIONS_ROW");  // (=0: the game's Options as it is)
    if (e && !atoi(e)) return;
    g_appear = dispatch_lookup(g_a->appear), g_top = dispatch_lookup(g_a->top_execute);
    if (!g_appear || !g_top) {
        LOG("[options] the Options screen wasn't found: no PC Settings row\n");
        return;
    }
    hle_override(g_a->appear, option_appear, "options: PC Settings row");
    const char *p = getenv("ODYSSEY_OPTIONS_PAGES");  // (=0: the menu's own page, as before)
    g_config = dispatch_lookup(g_a->config_execute), g_data = dispatch_lookup(g_a->data_execute);
    g_config_end = dispatch_lookup(g_a->config_end);
    if (!g_config || !g_data || !g_config_end || (p && !atoi(p))) g_config = NULL;
    else {
        hle_override(g_a->config_execute, option_config, "options: a PC Settings page");
        hle_override(g_a->config_end, option_config_end, "options: a PC Settings page left");
        hle_override(g_a->data_execute, option_data, "options: PC Settings");
        game_page_prepare();
    }
    hle_override(g_a->top_execute, option_top, "options: PC Settings");
}
