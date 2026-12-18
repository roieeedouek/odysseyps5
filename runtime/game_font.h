// The game's own message font, read from the player's game files (nothing of it is shipped), for the settings menu in
// the game's look (theme.h k_theme_game, #130).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    int cell_w, cell_h, baseline, cols, rows, sheets, sheet_w, sheet_h;  // a glyph's cell in a sheet, its baseline's height in it
    uint8_t *pixels;  // sheets x sheet_h x sheet_w, 8-bit coverage
    uint8_t *file;    // (the font file: widths and character maps)
    uint32_t size;
} GameFont;
typedef struct { int sheet, x, y, w, h, left, advance; } GameGlyph;  // its pixels in the sheet, and its place on the line

// lang: the menu's language code ("en", "ko"...). False: no game files yet, or not a font this reads.
bool game_font_load(GameFont *f, const char *lang);
bool game_font_glyph(const GameFont *f, uint32_t ch, GameGlyph *g);  // false: the font doesn't have it
void game_font_free(GameFont *f);
#ifdef __cplusplus
}
#endif
