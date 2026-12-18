// The game's "Shake the Pro Controller to ..." lines for the controller in the player's hands (#149; 1.0.0 and 1.4.1).
//
// The game takes the controller's name from one text (SystemMessage PadStyle: FullKeyJoyCon), and a few lines say what to
// do with it (Tutorial: "Shake the ... to High Jump"). With a controller that has a gyro the name becomes that
// controller's. Without one nothing can be shaken: where a button or key is set for Shake (Controls), the lines say to
// press it; and the lines about looking around with the controller become the game's own ones for play without a gyro
// (its "..._NoGyro" texts). The sentences stay the game's, in its language: only their verb and the name are exchanged.
//
// The texts are changed where the game has them loaded, in place: each is as long as the game's or shorter (else it stays),
// and the original is kept and put back when the controller changes. A line already on screen keeps its words until the
// game shows it again. Controls > Button prompts > Switch, and playing as a pair of Joy-Cons, leave the game's texts alone.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../rt.h"
#include "../input_bind.h"
#include "../settings.h"

typedef __CHAR16_TYPE__ Char16;

// runtime/hle/input.c: what player 1 holds - the name's kind (HINT_PAD_*), whether its motion reaches the game
#include "../input_hints.h"
int game_page_wide(const char *s, Char16 *out, int cap);  // runtime/ui/game_page.mm: -1 where the game's font lacks a letter

enum { MAX_TEXT = 400 };
typedef struct { const Char16 *from, *to; } Swap;
// Per language: the name with another maker's controller (the rest of the text stays, its icon too), then the sentences
typedef struct {
    const char *lang;      // al::getLanguageString's end ("USen": "en"; or all of it where two regions differ)
    const Char16 *pro;     // the part of PadStyle's name that says "Pro Controller"
    const Char16 *plain, *dualsense, *dualshock, *deck;
    Swap s[10];            // "Shake the" -> "Press" ...
} Lang;
static const Lang k_langs[] = {
    {"en", u"Pro Controller", u"controller", u"DualSense", u"DUALSHOCK 4", u"Steam Deck",
     {{u"Shake the ", u"Press "}, {u"shake the ", u"press "}, {u"Snap the ", u"Press "}, {u" to\nthe side to do", u" to\ndo"}}},
    {"fr", u"la manette Pro", u"la manette", u"la DualSense", u"la DUALSHOCK 4", u"le Steam Deck",
     {{u"Secouer ", u"Appuyer sur "}, {u"secouer ", u"appuyer sur "}, {u"Secouez ", u"Appuyez sur "}, {u"Inclinez ", u"Appuyez sur "}}},
    {"de", u"Pro Controller", u"Controller", u"DualSense", u"DUALSHOCK 4", u"Steam Deck",
     {{u"Schüttle ", u"Drücke "}, {u"schüttle ", u"drücke "}, {u"Bewege ", u"Drücke "}, {u" ruckartig\nseitwärts, um", u",\num"}}},
    {"USes", u"el Control Pro", u"el control", u"el DualSense", u"el DUALSHOCK 4", u"el Steam Deck",
     {{u"Agita ", u"Presiona "}, {u"agita ", u"presiona "}, {u"agitar ", u"presionar "}, {u" a los lados para", u" para"}}},
    {"es", u"el mando Pro", u"el mando", u"el DualSense", u"el DUALSHOCK 4", u"la Steam Deck",
     {{u"Agita ", u"Pulsa "}, {u"agitar ", u"pulsar "}, {u"Mueve rápidamente ", u"Pulsa "}, {u" hacia un lado\n", u"\n"}}},
    {"it", u"il Pro Controller", u"il controller", u"il DualSense", u"il DUALSHOCK 4", u"lo Steam Deck",
     {{u"Agita ", u"Premi "}, {u"agitare ", u"premere "}, {u"Muovi lateralmente ", u"Premi "}}},
    {"nl", u"Pro-controller", u"controller", u"DualSense", u"DUALSHOCK 4", u"Steam Deck",
     {{u"Schud de ", u"Druk op "}, {u"schud de ", u"druk op "}, {u"ook de ", u"ook op "}, {u"Blijf de ", u"Blijf op "},
      {u" door de ", u" door op "}, {u" schudden", u" drukken"}, {u"Beweeg de ", u"Druk op "}, {u" snel naar\nde zijkant voor", u"\nvoor"}}},
    {"ru", u"контроллер Pro", u"контроллер", u"DualSense", u"DUALSHOCK 4", u"Steam Deck",
     {{u"Встряхните ", u"Нажмите "}, {u"встряхните ", u"нажмите "}, {u"встряхнув ", u"нажав "},
      {u"Трясите ", u"Держите "}, {u"трясти ", u"нажать "}, {u"Резко отведите ", u"Нажмите "}, {u" вбок,", u","}}},
    {"ja", u"Proコントローラー", u"コントローラー", u"DualSense", u"DUALSHOCK 4", u"Steam Deck",
     {{u"をふると", u"をおすと"}, {u"をふっても", u"をおしても"}, {u" を ふっても", u" を おしても"}, {u"連続ふり", u"連続おし"}}},
    {"ko", u"Pro 컨트롤러", u"컨트롤러", u"DualSense", u"DUALSHOCK 4", u"Steam Deck",
     {{u"옆으로 흔들면", u"누르면"}, {u"흔들면", u"누르면"}, {u"흔들어도", u"눌러도"}}},
    {"CNzh", u"Pro手柄", u"手柄", u"DualSense", u"DUALSHOCK 4", u"Steam Deck", {{u"横着挥动", u"按下"}, {u"挥动", u"按下"}}},
    {"TWzh", u"Pro控制器", u"控制器", u"DualSense", u"DUALSHOCK 4", u"Steam Deck", {{u"橫向揮動", u"按下"}, {u"揮動", u"按下"}}},
};

enum { T_NAME, T_SHAKE, T_SPIN, T_LOOK };
typedef struct {
    const char *file, *name;
    int kind;
    uint64_t at;            // where the game has it
    int len;                // of the game's own text, its closing 0 not counted
    Char16 own[MAX_TEXT], now[MAX_TEXT];
} Text;
static Text g_texts[] = {
    {"PadStyle", "FullKeyJoyCon", T_NAME}, {"PadStyle", "FullKeyJoyConR", T_NAME},
    {"GlossaryAction", "Shake", T_SHAKE}, {"GlossaryAction", "Shake_02", T_SHAKE}, {"Tutorial", "CapThrowAppend", T_SHAKE},
    {"Tutorial", "CapThrowSpiral", T_SPIN},
    {"Tutorial", "Frog", T_SHAKE}, {"Tutorial", "BrosCommon", T_SHAKE}, {"Tutorial", "KaronWing", T_SHAKE},
    {"Tutorial", "Bubble", T_SHAKE}, {"Tutorial", "Kuribo", T_SHAKE}, {"Tutorial", "Killer", T_SHAKE},
    {"Tutorial", "Senobi", T_SHAKE}, {"Tutorial", "Pukupuku", T_SHAKE}, {"Tutorial", "ElectricWire", T_SHAKE},
    {"Tutorial", "Hosui", T_SHAKE}, {"Tutorial", "Koopa", T_SHAKE}, {"Tutorial", "KoopaCap", T_SHAKE},
    {"Tutorial", "JugemFishing_Fishing", T_SHAKE}, {"Tutorial", "BossKnuckleHand", T_SHAKE},
    {"Tutorial", "Byugo", T_SHAKE}, {"Tutorial", "Packun", T_SHAKE}, {"Tutorial", "TRex", T_SHAKE},
    {"Tutorial", "Imomu", T_SHAKE}, {"Tutorial", "Seed", T_SHAKE}, {"Tutorial", "Radish", T_SHAKE},
    {"Tutorial", "MayorItem", T_SHAKE}, {"Tutorial", "Yukimaru", T_SHAKE}, {"Tutorial", "Pole", T_SHAKE},
    {"Tutorial", "KuriboWing", T_SHAKE}, {"Tutorial", "KillerMagnum", T_SHAKE}, {"Tutorial", "CapThrow", T_SHAKE},
    {"Tutorial", "Yoshi", T_SHAKE}, {"Tutorial", "Gamane", T_SHAKE}, {"Tutorial", "Rolling", T_SHAKE},
    {"Tutorial", "ClimbPole", T_SHAKE}, {"Tutorial", "AnagramAlphabetCharacter", T_SHAKE},
    {"Tutorial", "Tank", T_LOOK}, {"Tutorial", "Fukankun", T_LOOK}, {"Tutorial", "PlayerCameraSubjective", T_LOOK},
};

static int len16(const Char16 *s) { int n = 0; while (s[n]) n++; return n; }
// A text's length in characters, its tags (0xE, group, type, bytes, the bytes) stepped over: they hold zeros. -1: too long
static int text_len(const Char16 *s) {
    int n = 0;
    while (n < MAX_TEXT - 1 && s[n]) n += s[n] == 0xE ? 4 + s[n + 3] / 2 : 1;
    return n < MAX_TEXT - 1 ? n : -1;
}
static int find(const Char16 *s, int n, const Char16 *what) {  // (outside of tags)
    int k = len16(what);
    for (int i = 0; i + k <= n; i += s[i] == 0xE ? 4 + s[i + 3] / 2 : 1)
        if (!memcmp(s + i, what, (size_t)k * 2)) return i;
    return -1;
}
static int put(Char16 *s, int n, int at, int old, const Char16 *what, int k) {  // the new length, -1 without room
    if (n - old + k >= MAX_TEXT) return -1;
    memmove(s + at + k, s + at + old, (size_t)(n - at - old) * 2);
    memcpy(s + at, what, (size_t)k * 2);
    return n - old + k;
}

static uint64_t ask(Cpu *c, uint64_t fn, uint64_t a, const char *b, const char *d) {
    Cpu saved = *c;
    c->sp = (c->sp - 0x200) & ~0xFull;
    c->x[0] = a, c->x[1] = (uint64_t)(uintptr_t)b, c->x[2] = (uint64_t)(uintptr_t)d;
    guest_call(c, fn);
    uint64_t r = c->x[0];
    *c = saved;
    return r;
}

typedef struct { int pad, shake, spin; bool motion, keys, game; } Hold;
static const Lang *lang_of(const char *l) {
    if (!l || strlen(l) != 4) return NULL;
    for (size_t i = 0; i < sizeof k_langs / sizeof *k_langs; i++)
        if (!strcmp(k_langs[i].lang, l) || !strcmp(k_langs[i].lang, l + 2)) return &k_langs[i];
    return NULL;
}

// The text for what the player holds, in t->now's layout: its length, or -1: the game's own
static int build(const Text *t, const Lang *l, const Hold *h, const Char16 *no_gyro, Char16 *o) {
    if (h->game || !l) return -1;
    int n = t->len;
    memcpy(o, t->own, (size_t)n * 2);
    if (t->kind == T_NAME) {
        const Char16 *name = !h->motion || h->keys ? l->plain : h->pad == HINT_PAD_DUALSENSE ? l->dualsense
                           : h->pad == HINT_PAD_DUALSHOCK ? l->dualshock : h->pad == HINT_PAD_DECK ? l->deck
                           : h->pad == HINT_PAD_NINTENDO ? NULL : l->plain;
        int at = name ? find(o, n, l->pro) : -1;
        if (at < 0) return -1;
        n = put(o, n, at, len16(l->pro), name, len16(name));
        if (!strcmp(l->lang, "de") && h->pad == HINT_PAD_DECK && name == l->deck && (at = find(o, n, u"den ")) == 0) memcpy(o, u"das", 6);
        if (n > t->len) {  // (no room: without the picture of a Pro Controller next to it)
            for (int i = 0; i < n; i++)
                if (o[i] == 0xE) {
                    int k = 4 + o[i + 3] / 2;
                    if (i >= 2 && o[i - 1] == '(' && o[i + k] == ')') i -= 2, k += 3;
                    else if (i && o[i - 1] == ' ') i--, k++;
                    else if (o[i + k] == ' ') k++;
                    n = put(o, n, i, k, u"", 0);
                    break;
                }
        }
        return n;
    }
    if (h->motion && !h->keys) return -1;
    if (t->kind == T_LOOK) {
        int k = no_gyro ? text_len(no_gyro) : -1;
        if (k > 0) memcpy(o, no_gyro, (size_t)k * 2);
        return k > 0 ? k : -1;
    }
    int host = t->kind == T_SPIN ? h->spin : h->shake;
    if (host < 0 || (h->keys && !host)) return -1;  // (none set)
    Char16 label[48];
    int k = game_page_wide(h->keys ? bind_key_label(host) : bind_pad_label(host, bind_label_family()), label, 48);
    if (k <= 0) return -1;
    bool any = false;
    for (int i = 0; i < 10 && l->s[i].from; i++) {
        int at = find(o, n, l->s[i].from);
        if (at >= 0) n = put(o, n, at, len16(l->s[i].from), l->s[i].to, len16(l->s[i].to)), any = true;
        if (n < 0) return -1;
    }
    for (int i = 0; any && i < n; i += o[i] == 0xE ? 4 + o[i + 3] / 2 : 1)
        if (o[i] == 0xE && o[i + 1] == 6 && o[i + 2] == 22) return put(o, n, i, 4 + o[i + 3] / 2, label, k);  // (the name's tag)
    return -1;
}

// Each frame of a stage (runtime/hle/odyssey_warp.c stage_scene_control); fresh: the first one of a scene
void odyssey_hints_frame(Cpu *c, uint64_t holder, bool fresh) {
    static int off = -1;  // ODYSSEY_HINTS=0: the game's texts
    static Hold was;
    static bool done;
    if (off < 0) { const char *e = getenv("ODYSSEY_HINTS"); off = e && !atoi(e); }
    if (off || !holder) return;
    Hold h = {0};
    h.pad = input_hint_pad(&h.motion, &h.keys, &h.game);
    h.shake = h.keys ? *bind_action_key(BIND_ACT_SHAKE) : *bind_action_pad(BIND_ACT_SHAKE);
    h.spin = h.keys ? *bind_action_key(BIND_ACT_SPIN) : *bind_action_pad(BIND_ACT_SPIN);
    if (done && !fresh && h.pad == was.pad && h.shake == was.shake && h.spin == was.spin && h.motion == was.motion &&
        h.keys == was.keys && h.game == was.game) return;
    was = h, done = true;
    bool v141 = loader_main_is_v141();
    uint64_t get = v141 ? MAIN_ADDR(0x6a7300) : MAIN_ADDR(0x93a268), language = v141 ? MAIN_ADDR(0x6a5ab0) : MAIN_ADDR(0x9388bc);
    if (!dispatch_lookup(get) || !dispatch_lookup(language)) return;
    uint64_t sys = holder + 8;  // (GameDataHolder is an al::IUseMessageSystem)
    const Lang *l = lang_of((const char *)(uintptr_t)ask(c, language, 0, NULL, NULL));
    int changed = 0;
    for (size_t i = 0; i < sizeof g_texts / sizeof *g_texts; i++) {
        Text *t = &g_texts[i];
        Char16 *p = (Char16 *)(uintptr_t)ask(c, get, sys, t->file, t->name);
        if (!p || (uint64_t)(uintptr_t)p < GUEST_LO || (uint64_t)(uintptr_t)p >= GUEST_HI || !*p) { t->at = 0; continue; }
        if (t->at != (uint64_t)(uintptr_t)p || memcmp(p, t->now, (size_t)t->len * 2)) {  // (new, or loaded again)
            int n = text_len(p);
            t->at = 0;
            if (n <= 0) continue;
            t->at = (uint64_t)(uintptr_t)p, t->len = n;
            memcpy(t->own, p, (size_t)(n + 1) * 2);
            memcpy(t->now, p, (size_t)(n + 1) * 2);
        }
        const Char16 *ng = NULL;
        if (t->kind == T_LOOK) {
            char name[64];
            snprintf(name, sizeof name, "%s_NoGyro", t->name);
            ng = (const Char16 *)(uintptr_t)ask(c, get, sys, t->file, name);
            if ((uint64_t)(uintptr_t)ng < GUEST_LO || (uint64_t)(uintptr_t)ng >= GUEST_HI) ng = NULL;
        }
        Char16 o[MAX_TEXT];
        int n = build(t, l, &h, ng, o);
        if (n <= 0 || n > t->len) n = t->len, memcpy(o, t->own, (size_t)n * 2);
        memset(o + n, 0, (size_t)(MAX_TEXT - n) * 2);
        if (!memcmp(o, t->now, (size_t)t->len * 2)) continue;
        memcpy(t->now, o, sizeof o);
        memcpy(p, o, (size_t)t->len * 2);  // (its closing 0 stays)
        changed++;
    }
    if (changed)
        LOG("[hints] %d of the game's controller lines for %s\n", changed, h.game ? "the game's own controllers" : h.keys ? "the keyboard" :
            !h.motion ? "a controller without motion" : h.pad == HINT_PAD_DUALSENSE ? "a DualSense" : h.pad == HINT_PAD_DUALSHOCK ?
            "a DUALSHOCK 4" : h.pad == HINT_PAD_DECK ? "the Steam Deck" : h.pad == HINT_PAD_NINTENDO ? "a Pro Controller" : "this controller");
}
