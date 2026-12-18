// The game's text drawn while a letter isn't ready (#287, 1.0.0 and 1.4.1). Its font library (nn::font::ScalableFont)
// keeps the drawn letters in a texture; for one that isn't there yet it uses the space of the same size, or the font's
// stand-in letter ("alternate character"), and reads that glyph without checking that it is there itself. It can be
// missing - the library drops letters it found no room for - and the game then crashed reading address 0x4c, as the
// kingdom's map (its smallest text) opened. On the Switch the system's own fonts are there; here they are the
// computer's, with other letters and sizes.
//
// The three functions that use a stand-in, done here as the game does them, with an empty glyph (of the letter's own
// width, when known) in place of a missing one. The letters come in once they are drawn, as always: the text box lays
// its text out again then. They are only called through the class's vtable, so overriding them reaches every call, and
// the code and the layouts are the same in both versions.
//
// ODYSSEY_FONT_DROP=1 (testing): no stand-in is ever found; =2: and every other letter isn't ready either.
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../rt.h"

typedef struct {
    uint64_t get_glyph, get_char_width, get_char_widths;  // nn::font::ScalableFont:: (this, Glyph *, code) / (this, code)
    uint64_t find_node;   // nn::font::TextureCache::FindGlyphNode(this, code, u16 size, u16 face)
    uint64_t exists;      // TextureCache::IsGlyphExistInFont(this, code, u16 face)
    uint64_t calc_width;  // TextureCache::CalculateCharWidth(this, code, size, u16 face)
} FontAddrs;
static const FontAddrs k_v100 = {MAIN_ADDR(0xaf0000), MAIN_ADDR(0xaefe78), MAIN_ADDR(0xaeff28), MAIN_ADDR(0xaf3824), MAIN_ADDR(0xaf3270), MAIN_ADDR(0xaf3364)};
static const FontAddrs k_v141 = {MAIN_ADDR(0x8decd0), MAIN_ADDR(0x8deb48), MAIN_ADDR(0x8debf8), MAIN_ADDR(0x8e16dc), MAIN_ADDR(0x8e1144), MAIN_ADDR(0x8e1238)};
static const FontAddrs *g_a = &k_v100;
static int g_drop;

// ScalableFont: the texture cache +0x10, the size +0x18, how a stand-in is picked +0x2f (2: always the alternate
// character), U+2011 drawn as "-" +0x30, the face +0x32, the alternate character +0x34
typedef struct { uint64_t cache; uint32_t size, alternate; uint16_t face; uint8_t pick; } Font;

static Font font_of(uint64_t self) {
    Font f = {LD64(self + 0x10), LD32(self + 0x18), LD32(self + 0x34), LD16(self + 0x32), LD8(self + 0x2f)};
    return f;
}

static uint32_t code_of(uint64_t self, uint32_t code) { return code == 0x2011 && LD8(self + 0x30) ? '-' : code; }

static uint64_t find_node(Cpu *c, const Font *f, uint32_t code) {
    c->x[0] = f->cache, c->x[1] = code, c->x[2] = f->size, c->x[3] = f->face;
    guest_call(c, g_a->find_node);
    return c->x[0];
}

static bool in_font(Cpu *c, const Font *f, uint32_t code) {
    if (f->pick == 2) return false;
    c->x[0] = f->cache, c->x[1] = code, c->x[2] = f->face;
    guest_call(c, g_a->exists);
    return c->x[0] & 1;
}

static uint32_t width_of(Cpu *c, const Font *f, uint32_t code) {
    c->x[0] = f->cache, c->x[1] = code, c->x[2] = f->size, c->x[3] = f->face;
    guest_call(c, g_a->calc_width);
    return (uint32_t)c->x[0];
}

// A glyph node: its place in the texture +0x40/+0x42, sizes +0x44 .. +0x4c, state +0x38 (0x2: being drawn, 0x40: not
// in the font), in use +0x3c
static uint64_t letter(Cpu *c, const Font *f, uint32_t code) {
    if (g_drop == 2 && (code & 1)) return 0;
    uint64_t n = find_node(c, f, code);
    return n && !(LD8(n + 0x38) & 0x42) ? n : 0;
}

static uint64_t stand_in(Cpu *c, const Font *f, uint32_t code, uint32_t wanted) {
    uint64_t n = g_drop ? 0 : find_node(c, f, code);
    static unsigned told;
    if (!n && told < 4) {
        told++;
        LOG("[font] size %u, face %u: U+%04X isn't ready and its stand-in U+%04X is missing (pick %u): left empty\n",
            f->size, f->face, wanted, code, f->pick);
    }
    return n;
}

static void get_glyph(Cpu *c) {
    uint64_t self = c->x[0], out = c->x[1];
    uint32_t code = code_of(self, (uint32_t)c->x[2]);
    Font f = font_of(self);
    uint64_t n = letter(c, &f, code);
    if (n && !(LD8(n + 0x38) & 0x35) && !LD32(n + 0x3c)) n = 0;  // (not asked for: it may be dropped while on screen)
    uint32_t width;
    if (n) {
        width = LD16(n + 0x4a);
    } else if (in_font(c, &f, code)) {
        width = width_of(c, &f, code);
        n = stand_in(c, &f, ' ', code);
    } else {
        n = stand_in(c, &f, f.alternate, code);
        width = n ? LD16(n + 0x4a) : 0;
    }
#define NODE(o) (n ? LD16(n + (o)) : 0)
    ST16(out + 0x08, NODE(0x4c));
    ST16(out + 0x0a, NODE(0x46));
    ST16(out + 0x0c, (uint16_t)width);
    ST16(out + 0x0e, NODE(0x44));
    ST16(out + 0x10, (uint16_t)(NODE(0x48) + 1));
    ST16(out + 0x16, (uint16_t)(NODE(0x40) + 1));
    ST16(out + 0x18, NODE(0x42));
#undef NODE
    ST64(out + 0x00, LD64(f.cache + 0x20));
    ST16(out + 0x1c, 0);
    ST16(out + 0x1a, 8);
    ST16(out + 0x12, (uint16_t)LD32(f.cache + 0x28));
    ST16(out + 0x14, (uint16_t)LD32(f.cache + 0x2c));
    ST64(out + 0x20, f.cache + 0x1ba0);
    ST8(out + 0x28, 0);
    if (n) ST8(n + 0x38, LD8(n + 0x38) | 4);
}

static void get_char_width(Cpu *c) {
    uint64_t self = c->x[0];
    uint32_t code = code_of(self, (uint32_t)c->x[1]);
    Font f = font_of(self);
    uint64_t n = letter(c, &f, code);
    if (!n && in_font(c, &f, code)) { c->x[0] = width_of(c, &f, code); return; }
    if (!n) n = stand_in(c, &f, f.alternate, code);
    c->x[0] = n ? LD16(n + 0x4a) : 0;
}

static void get_char_widths(Cpu *c) {  // CharWidths in x0: left, glyph width, char width (a byte each)
    uint64_t self = c->x[0];
    uint32_t code = code_of(self, (uint32_t)c->x[1]);
    Font f = font_of(self);
    uint64_t n = letter(c, &f, code);
    if (!n && in_font(c, &f, code)) {
        uint64_t w = width_of(c, &f, code) & 0xff;
        c->x[0] = w << 8 | w << 16;
        return;
    }
    if (!n) n = stand_in(c, &f, f.alternate, code);
    c->x[0] = n ? LD8(n + 0x4c) | (uint64_t)LD8(n + 0x46) << 8 | (uint64_t)LD8(n + 0x4a) << 16 : 0;
}

void odyssey_font_boot(void) {
    g_a = loader_main_is_v141() ? &k_v141 : &k_v100;
    const char *drop = getenv("ODYSSEY_FONT_DROP");
    g_drop = drop ? atoi(drop) : 0;
    const uint64_t need[] = {g_a->get_glyph, g_a->get_char_width, g_a->get_char_widths, g_a->find_node, g_a->exists, g_a->calc_width};
    for (unsigned i = 0; i < sizeof need / sizeof *need; i++)
        if (!dispatch_lookup(need[i])) {
            LOG("[font] %llx isn't a function of this game: its own letters' stand-ins\n", (unsigned long long)need[i]);
            return;
        }
    hle_override(g_a->get_glyph, get_glyph, "nn::font::ScalableFont::GetGlyph");
    hle_override(g_a->get_char_width, get_char_width, "nn::font::ScalableFont::GetCharWidth");
    hle_override(g_a->get_char_widths, get_char_widths, "nn::font::ScalableFont::GetCharWidths");
}
