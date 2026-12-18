// PC Settings drawn by the game itself (#292; runtime/hle/odyssey_options.c): the settings pages' own code (menu.mm
// tab_*, option_rows) run without drawing - "fed" - gives a page's rows as plain data, which the game's own Options
// lists show, and a change made there goes back through the same code, so each setting is applied and saved as from the
// menu. The render thread runs the pages (menu_render -> game_page_feed); the game's thread takes their rows.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef __CHAR16_TYPE__ PageChar;  // (no <uchar.h> on macOS)

enum { PAGE_HEADING, PAGE_VALUES, PAGE_ACTION };
typedef struct {
    int kind;
    bool off, loop, resets;  // off: can't be changed now; loop: past the last value back to the first; resets: an action Y resets
    int n, cur;      // its values (PAGE_ACTION: one, what it says on the right, or none)
    const PageChar *label, *const *names;
} GamePageRow;
typedef struct {
    int cat;
    uint32_t seq;  // the last change (game_page_send) these rows already have
    int n;
    const GamePageRow *rows;
} GamePage;

enum { PAGE_SET, PAGE_RESET, PAGE_PRESS };

#ifdef __cplusplus
extern "C" {
#endif
// (the game's thread)
void game_page_prepare(void);  // once, as the game starts: which characters its font has
void game_page_want(int cat);          // the category whose rows are wanted; -1: none
GamePage *game_page_take(void);        // its newest rows, once each (game_page_free's), or NULL
void game_page_free(GamePage *p);
uint32_t game_page_send(const GamePage *p, int row, int op, int value);  // -> the change's number (GamePage.seq)
int game_page_cats(void);
const PageChar *game_page_cat_name(int cat);
const PageChar *game_page_title(void);
bool game_page_cat_rows(int cat);      // it is all rows; false: only the menu has it (menu_request_open_cat)
void menu_request_open_cat(int cat);   // that category's page of the menu, over the game; back returns to the game
// (the render thread)
bool game_page_up(void);
void game_page_feed(void);
#ifdef __cplusplus
}
// (menu.mm) the categories
const char *native_cat_name(int cat);
bool native_cat_rows(int cat);
void native_cat_run(int cat);
int native_cat_count(void);

// (option_rows.mm) while a page is fed: its rows noted instead of drawn
bool feed_on(void);
void feed_heading(const char *title);
// true: the player chose another value (*pick; PAGE_RESET: def)
bool feed_values(const char *label, const char *const *names, int n, int cur, int def, bool loop, bool off, bool restart, int *pick);
bool feed_action(const char *label, const char *value, bool off);  // true: pressed
bool feed_reset(void);  // the action just given can be reset: true when it was
void game_page_open_menu(void);  // the fed category as the menu has it, over the game
#endif
