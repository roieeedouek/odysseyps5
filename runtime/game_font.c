// The game's message font (runtime/game_font.h): LocalizedData/<region>/LayoutData/FontData.szs holds
// MessageFont38*.bffnt - FFNT with its sections FINF, TGLP (the glyph sheets, a BNTX texture: BC4, block linear), CWDH
// (widths) and CMAP (characters to glyphs).
#include "game_font.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "romfs_read.h"
#include "rt.h"

static uint16_t u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t u32(const uint8_t *p) { return (uint32_t)u16(p) | (uint32_t)u16(p + 2) << 16; }
static uint64_t u64(const uint8_t *p) { return (uint64_t)u32(p) | (uint64_t)u32(p + 4) << 32; }

// Every section tag in turn (*at: 0 to start); its size in *n
static const uint8_t *section(const GameFont *f, const char *tag, uint32_t *at, uint32_t *n) {
    uint32_t p = *at ? *at : u16(f->file + 6);
    while (p + 8 <= f->size) {
        uint32_t len = u32(f->file + p + 4);
        if (len < 8 || len > f->size - p) return NULL;
        const uint8_t *s = f->file + p;
        p += len;
        if (!memcmp(s, tag, 4)) { *at = p, *n = len; return s; }
    }
    return NULL;
}

// One BC4 sheet, block linear (8 bytes per 4 x 4 pixels; 1 << bh GOBs per block), to 8-bit pixels
static void sheet_pixels(const uint8_t *src, size_t n, int w, int h, int bh, uint8_t *out) {
    int bw = w / 4, rows = h / 4, pitch_gobs = (bw * 8 + 63) / 64;
    for (int y = 0; y < rows; y++)
        for (int x = 0; x < bw; x++) {
            uint32_t xb = (uint32_t)x * 8, gx = xb / 64, gy = (uint32_t)y / 8, blk = gy >> bh;
            uint32_t gob = blk * ((uint32_t)pitch_gobs << bh) + (gx << bh) + (gy & ((1u << bh) - 1));
            uint32_t ix = xb & 63, iy = (uint32_t)y & 7;
            uint32_t in = ((ix & 32) << 3) | ((iy & 6) << 5) | ((ix & 16) << 1) | ((iy & 1) << 4) | (ix & 15);
            size_t at = (size_t)gob * 512 + in;
            if (at + 8 > n) continue;
            const uint8_t *b = src + at;
            int v[8] = {b[0], b[1]};
            if (v[0] > v[1]) for (int i = 1; i < 7; i++) v[i + 1] = ((7 - i) * v[0] + i * v[1]) / 7;
            else { for (int i = 1; i < 5; i++) v[i + 1] = ((5 - i) * v[0] + i * v[1]) / 5; v[6] = 0, v[7] = 255; }
            uint64_t bits = 0;
            for (int i = 0; i < 6; i++) bits |= (uint64_t)b[2 + i] << (8 * i);
            for (int i = 0; i < 16; i++)  // (the sheets are stored upside down)
                out[(h - 1 - (y * 4 + i / 4)) * w + x * 4 + i % 4] = (uint8_t)v[bits >> (3 * i) & 7];
        }
}

static bool parse(GameFont *f) {
    if (f->size < 0x14 || memcmp(f->file, "FFNT", 4) || u16(f->file + 4) != 0xFEFF) return false;
    uint32_t at = 0, n = 0;
    const uint8_t *t = section(f, "TGLP", &at, &n);
    if (!t || n < 32) return false;
    f->cell_w = t[8], f->cell_h = t[9], f->sheets = t[10];
    f->baseline = u16(t + 16), f->cols = u16(t + 20), f->rows = u16(t + 22);
    f->sheet_w = u16(t + 24), f->sheet_h = u16(t + 26);
    uint32_t off = u32(t + 28);
    int fmt = u16(t + 18);
    if (fmt != 12 || !f->cols || !f->rows || !f->sheets || f->sheets > 16 || f->sheet_w > 4096 || f->sheet_h > 4096 ||
        f->sheet_w % 64 || f->sheet_h % 64 || f->cols * (f->cell_w + 1) > f->sheet_w || f->rows * (f->cell_h + 1) > f->sheet_h ||
        off >= f->size || f->size - off < 0x200 || memcmp(f->file + off, "BNTX", 4))
        return false;
    const uint8_t *b = f->file + off, *end = f->file + f->size;
    const uint8_t *ri = NULL, *rd = NULL;  // (the texture's description, and its data block)
    for (const uint8_t *p = b; p + 0x60 <= end && !(ri && rd); p += 8) {
        if (!ri && !memcmp(p, "BRTI", 4)) ri = p;
        if (!rd && !memcmp(p, "BRTD", 4)) rd = p;
    }
    if (!ri || !rd || u32(ri + 0x1c) != 0x1d01 || (int)u32(ri + 0x24) != f->sheet_w || (int)u32(ri + 0x28) != f->sheet_h) return false;
    int bh = (int)(u32(ri + 0x34) & 7);
    uint32_t total = u32(ri + 0x50), each = total / (uint32_t)f->sheets;
    const uint8_t *px = rd + 16;
    if (bh > 5 || (uint64_t)(end - px) < total) return false;
    size_t sheet = (size_t)f->sheet_w * f->sheet_h;
    f->pixels = calloc((size_t)f->sheets, sheet);
    if (!f->pixels) return false;
    for (int i = 0; i < f->sheets; i++)
        sheet_pixels(px + (size_t)each * i, each, f->sheet_w, f->sheet_h, bh, f->pixels + sheet * i);
    return true;
}

bool game_font_load(GameFont *f, const char *lang) {
    memset(f, 0, sizeof *f);
    static const struct { const char *lang, *region, *suffix; } map[] = {
        {"ja", "JPja", ""}, {"ko", "KRko", "KRko"}, {"zh-CN", "CNzh", "CNzh"}, {"zh-TW", "TWzh", "TWzh"}, {"ru", "EUru", ""},
        {"es", "EUes", ""}, {"es-419", "USes", ""}, {"fr", "EUfr", ""}, {"de", "EUde", ""}, {"it", "EUit", ""}, {"nl", "EUnl", ""},
    };
    const char *region = "USen", *suffix = "";
    for (size_t i = 0; i < sizeof map / sizeof *map; i++)
        if (!strcmp(lang, map[i].lang)) region = map[i].region, suffix = map[i].suffix;
    char path[128], name[64];
    snprintf(path, sizeof path, "LocalizedData/%s/LayoutData/FontData.szs", region);
    size_t n = 0, un = 0, fn = 0;
    uint8_t *raw = romfs_read_file("extracted/romfs.bin", path, &n);
    uint8_t *arc = raw ? yaz0_decode(raw, n, &un) : NULL;
    free(raw);
    const uint8_t *file = NULL;
    if (arc) {
        snprintf(name, sizeof name, "MessageFont38%s.bffnt", suffix);
        file = sarc_find(arc, un, name, &fn);
        if (!file) file = sarc_find(arc, un, "MessageFont38.bffnt", &fn);
    }
    if (file && fn < 64u << 20 && (f->file = malloc(fn))) memcpy(f->file, file, fn), f->size = (uint32_t)fn;
    free(arc);
    if (f->file && parse(f)) return true;
    if (raw || f->file) LOG("[menu] the game's font for %s isn't one this reads\n", region);
    game_font_free(f);
    return false;
}

static int glyph_index(const GameFont *f, uint32_t ch) {
    uint32_t at = 0, n;
    for (const uint8_t *s; (s = section(f, "CMAP", &at, &n));) {
        if (n < 24) continue;
        uint32_t lo = u32(s + 8), hi = u32(s + 12), method = u16(s + 16);
        if (ch < lo || ch > hi) continue;
        const uint8_t *d = s + 24;
        uint32_t room = n - 24;
        if (method == 0) return room >= 2 ? (int)(u16(d) + (ch - lo)) : -1;
        if (method == 1) {
            if ((ch - lo) * 2 + 2 <= room && u16(d + (ch - lo) * 2) != 0xFFFF) return u16(d + (ch - lo) * 2);
        } else if (method == 2 && room >= 4) {
            uint32_t count = u16(d);
            for (uint32_t i = 0; i < count && 4 + (i + 1) * 8 <= room; i++)
                if (u32(d + 4 + i * 8) == ch) return u16(d + 8 + i * 8) == 0xFFFF ? -1 : u16(d + 8 + i * 8);
        }
    }
    return -1;
}

bool game_font_glyph(const GameFont *f, uint32_t ch, GameGlyph *g) {
    int i = glyph_index(f, ch), per = f->cols * f->rows;
    if (i < 0 || i >= per * f->sheets) return false;
    uint32_t at = 0, n;
    for (const uint8_t *s; (s = section(f, "CWDH", &at, &n));) {
        if (n < 16) continue;
        int lo = u16(s + 8), hi = u16(s + 10);
        if (i < lo || i > hi || 16 + (uint32_t)(i - lo) * 3 + 3 > n) continue;
        const uint8_t *e = s + 16 + (i - lo) * 3;
        int k = i % per;
        *g = (GameGlyph){.sheet = i / per, .x = k % f->cols * (f->cell_w + 1) + 1, .y = k / f->cols * (f->cell_h + 1) + 1,
                         .w = e[1], .h = f->cell_h, .left = (int8_t)e[0], .advance = e[2]};
        if (g->w > f->cell_w) g->w = f->cell_w;
        return true;
    }
    return false;
}

void game_font_free(GameFont *f) {
    free(f->pixels), free(f->file);
    memset(f, 0, sizeof *f);
}
