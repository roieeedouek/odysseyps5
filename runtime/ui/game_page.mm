// PC Settings' rows as data for the game's own Options lists (game_page.h).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "game_page.h"
#include "i18n.h"
extern "C" {
#include "../game_font.h"
#include "../platform.h"
#include "../rt.h"
#include "../settings.h"
}

namespace {
struct Row {
    int kind;
    bool off, loop;
    int cur;
    std::string key;  // (its label in English: the row a change is for, wherever it has moved)
    std::u16string label;
    std::vector<std::u16string> names;
    bool resets = false;
    bool operator==(const Row &o) const {
        return kind == o.kind && off == o.off && loop == o.loop && cur == o.cur && key == o.key && label == o.label && names == o.names && resets == o.resets;
    }
};
struct Page : GamePage {
    std::vector<Row> r;
    std::vector<GamePageRow> view;
    std::vector<std::vector<const PageChar *>> ptrs;
};
struct Change { uint32_t seq; std::string key; int op, value; };
}  // namespace

static std::atomic<int> g_want{-1};
static std::atomic<unsigned> g_asked{0};  // (each ask is answered, also when nothing changed since the last)
static std::atomic<Page *> g_ready{NULL};
static std::mutex g_mx;  // (g_changes, g_seq)
static std::vector<Change> g_changes;
static uint32_t g_seq;

// (the render thread, while a page runs)
static bool g_feeding;
static std::vector<Row> g_rows;
static const Change *g_change;
static bool g_changed;

// The characters the game's font has: its Japanese, Chinese and Korean ones hold only what the game's own texts use
static std::vector<bool> g_has;  // (empty: not known - then all of them)
static bool has(uint32_t c) { return g_has.empty() || (c < g_has.size() && g_has[c]); }
void game_page_prepare(void) {
    const char *l = settings_language();
    char lang[3] = {l[0], l[1], 0};
    bool whole = !strncmp(l, "zh", 2) || !strcmp(l, "es-419");
    GameFont f;
    if (!game_font_load(&f, whole ? l : lang)) return;
    GameGlyph g;
    std::vector<bool> have(0x10000);
    for (uint32_t c = 0x20; c < have.size(); c++) have[c] = game_font_glyph(&f, c, &g);
    game_font_free(&f);
    if (have['A'] || have[0xFF21]) g_has = std::move(have);
}
static std::u16string wide(const char *s, bool *all = NULL) {
    std::u16string o;
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p;) {
        uint32_t c = *p++;
        int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
        if (more) c &= 0x3F >> more;
        while (more-- && (*p & 0xC0) == 0x80) c = c << 6 | (*p++ & 0x3F);
        if (c >= 0x10000) c = '?';
        if (!has(c) && c > 0x20 && c < 0x7F && has(c + 0xFEE0)) c += 0xFEE0;  // (its wide form)
        if (!has(c) && c == '%') continue;
        if (!has(c) && c > 0x20 && all) *all = false;
        o += (char16_t)c;
    }
    return o;
}
extern "C" int game_page_wide(const char *s, char16_t *out, int cap) {  // (runtime/hle/odyssey_hints.c) -1: a letter is missing
    bool all = true;
    std::u16string t = wide(s, &all);
    if (!all || t.empty() || (int)t.size() >= cap) return -1;
    memcpy(out, t.c_str(), (t.size() + 1) * sizeof *out);
    return (int)t.size();
}
// A text in the menu's language - in English where the game's font can't write it
static bool texts_english(void);
static std::u16string shown_text(const char *en) {
    bool all = true;
    i18n_english(texts_english());
    std::u16string t = wide(tr(en), &all);
    i18n_english(g_feeding);
    return all ? t : wide(en);
}

// The texts' language: the menu's, when the game runs in it too - its fonts have only its own language's letters -
// else English
static bool texts_english(void) {
    if (g_settings.menu_language <= 0) return false;  // (Auto: the game's)
    const char *m = i18n_lang(), *g = settings_language();
    return strncmp(m, g, !strncmp(m, "zh", 2) ? strlen(m) : 2) != 0;
}

bool feed_on(void) { return g_feeding; }
static int g_cat_fed;
void feed_heading(const char *title) {
    if (g_rows.empty() && !strcmp(title, native_cat_name(g_cat_fed))) return;  // (the page's title says it)
    g_rows.push_back({PAGE_HEADING, false, false, 0, title, shown_text(title), {}});
}
void game_page_open_menu(void) { menu_request_open_cat(g_cat_fed); }
// A row's name for the changes: its label, numbered where the page has it again (A for the controller and the keyboard,
// two mods of one name)
static std::string key_of(const char *label) {
    int k = 1;
    for (const Row &r : g_rows) k += r.kind != PAGE_HEADING && !r.key.compare(0, r.key.find('\n'), label);
    return k > 1 ? std::string(label) + "\n" + std::to_string(k) : label;
}
static bool mine(const Row &r) { return g_change && !r.off && g_change->key == r.key; }
bool feed_values(const char *label, const char *const *names, int n, int cur, int def, bool loop, bool off, bool restart, int *pick) {
    Row r = {PAGE_VALUES, off, loop, cur < 0 || cur >= n ? 0 : cur, key_of(label), shown_text(label), {}};
    if (restart) r.label += u" (" + shown_text("Restart") + u")";
    r.names.reserve(n);
    for (int i = 0; i < n; i++) {
        const char *s = names[i];  // (a graphics card without its maker, so it fits: "GeForce RTX 4070", "Radeon RX 7800 XT")
        for (const char *maker : {"NVIDIA GeForce", "AMD Radeon", "Intel(R) "})
            if (!strncmp(s, maker, strlen(maker))) s = strchr(s, ' ') + 1;
        r.names.push_back(shown_text(s));
    }
    g_rows.push_back(std::move(r));
    if (!mine(g_rows.back()) || g_change->op == PAGE_PRESS) return false;
    int v = g_change->op == PAGE_RESET ? def : g_change->value;
    if (v < 0 || v >= n || v == cur) return false;
    *pick = v;
    return g_changed = true;
}
bool feed_action(const char *label, const char *value, bool off) {
    if (off && g_cat_fed < 4) return false;  // (a status line on the pages of plain settings: the menu's alone)
    g_rows.push_back({PAGE_ACTION, off, false, 0, key_of(label), shown_text(label), {}});
    if (value && *value) g_rows.back().names.push_back(shown_text(value));
    return mine(g_rows.back()) && g_change->op == PAGE_PRESS ? g_changed = true : false;
}
bool feed_reset(void) {
    g_rows.back().resets = true;
    return mine(g_rows.back()) && g_change->op == PAGE_RESET ? g_changed = true : false;
}

static void run(int cat, const Change *ch) {
    g_rows.clear();
    g_change = ch, g_feeding = true, g_cat_fed = cat;
    i18n_english(true);  // (the page's own texts in English, made-up ones too: each is translated as it is noted)
    native_cat_run(cat);
    i18n_english(false);
    g_feeding = false, g_change = NULL;
}

bool game_page_up(void) { return g_want.load() >= 0; }

void game_page_feed(void) {
    static int was = -1;
    static std::vector<Row> last;
    static uint32_t last_seq;
    static unsigned answered;
    unsigned asked = g_asked.load();  // (before the category: set after it)
    static uint64_t next_ns, changed_ns;
    int cat = g_want.load();
    uint64_t now = plat_now_ns();
    // (saved when the changing has stopped, or the page is left)
    if (changed_ns && (cat != was || now - changed_ns > 1500000000ull)) settings_save(), changed_ns = 0;
    if (cat != was || asked != answered) last.clear(), next_ns = 0, was = cat, answered = asked;
    if (cat < 0 || !native_cat_rows(cat)) return;
    std::vector<Change> todo;
    {
        std::lock_guard<std::mutex> l(g_mx);
        todo.swap(g_changes);
    }
    if (todo.empty() && now < next_ns) return;  // (a few times a second: what else changes - the menu, the displays)
    next_ns = now + 150000000ull;
    for (const Change &c : todo) {
        g_changed = false;
        run(cat, &c);
        if (g_changed) changed_ns = now;
        LOG("[options] \"%s\": %s %d%s\n", c.key.c_str(), c.op == PAGE_SET ? "value" : c.op == PAGE_RESET ? "reset" : "pressed",
            c.value, g_changed ? "" : " (nothing changed)");
        last_seq = c.seq;
    }
    run(cat, NULL);  // (the rows as they are now: a change may grey or add others)
    if (todo.empty() && g_rows == last) return;
    last = g_rows;
    Page *p = new Page;
    p->r = last;
    for (const Row &r : p->r) {
        std::vector<const PageChar *> v;
        for (const std::u16string &s : r.names) v.push_back((const PageChar *)s.c_str());
        p->ptrs.push_back(std::move(v));
    }
    for (size_t i = 0; i < p->r.size(); i++) {
        const Row &r = p->r[i];
        p->view.push_back({r.kind, r.off, r.loop, r.resets, (int)r.names.size(), r.cur, (const PageChar *)r.label.c_str(), p->ptrs[i].data()});
    }
    p->cat = cat, p->seq = last_seq, p->n = (int)p->view.size(), p->rows = p->view.data();
    delete g_ready.exchange(p);
}

// ---- the game's thread
void game_page_want(int cat) { g_want.store(cat), g_asked.fetch_add(1); }
GamePage *game_page_take(void) { return g_ready.load() ? g_ready.exchange(NULL) : NULL; }
void game_page_free(GamePage *p) { delete static_cast<Page *>(p); }
uint32_t game_page_send(const GamePage *p, int row, int op, int value) {
    const std::string &key = static_cast<const Page *>(p)->r[row].key;
    std::lock_guard<std::mutex> l(g_mx);
    if (op == PAGE_SET && !g_changes.empty() && g_changes.back().op == PAGE_SET && g_changes.back().key == key) g_changes.pop_back();
    g_changes.push_back({++g_seq, key, op, value});
    return g_seq;
}
int game_page_cats(void) { return native_cat_count(); }
static const PageChar *shown(const char *en) {
    static std::u16string s[8];  // (copied by the caller at once)
    static int k;
    std::u16string &o = s[k++ % 8] = shown_text(en);
    return (const PageChar *)o.c_str();
}
const PageChar *game_page_cat_name(int cat) { return shown(native_cat_name(cat)); }
const PageChar *game_page_title(void) { return shown("PC Settings"); }
bool game_page_cat_rows(int cat) { return native_cat_rows(cat); }
