// Code mods: the live sites (runtime/codemod_sites.c; docs/smoo-plus.md). The game code the generator
// writes for a mod's manifest calls these by name, a module's <module>_sites.c registering what it checks (the original
// word at each address) in a constructor. runtime/codemod_sites.c explains the two kinds of site and what each does.
//
// The game code library is built with -fvisibility=hidden and calls these by name; the runtime's is the app's own
// library (-rdynamic), so these are found as they are.
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct __attribute__((aligned(16))) Cpu Cpu;  // runtime/cpu.h: the guest's registers
typedef void (*GuestFn)(Cpu *);

// kind: an entry site (a function's first instruction: the check wraps its lifted body) or a mid site (an instruction
// inside a function).
#define CODEMOD_SITE_ENTRY 0
#define CODEMOD_SITE_MID 1

// A module's sites, from its constructor: addr (guest address), orig (the word the game code has there), kind, and an
// entry site's lifted body (f_<addr>_original; NULL for a mid site). module: the module's name ("main", "sdk", ...), a
// string constant, for what says where a site is when one fails.
void codemod_register_site(uint64_t addr, uint32_t orig, int kind, GuestFn original, const char *module)
    __attribute__((visibility("default")));
int codemod_site_count(void) __attribute__((visibility("default")));  // (the log)
uint64_t codemod_site_module_of(uint64_t addr) __attribute__((visibility("default")));  // 0: no site at addr
// An entry site's lifted original (for the trampoline resolver, docs/smoo-plus.md); NULL: none there.
GuestFn codemod_site_original(uint64_t addr) __attribute__((visibility("default")));
bool codemod_site_orig_word(uint64_t addr, uint32_t *w);  // an entry site's original word (trampoline backups)

// The word at an entry site that isn't the original's: run it (B imm26 as a tail call, or the far form LDR/BR/.quad).
// The lifted code calls it only from the check's taken branch (tools/gen.py Sites.wrap_entry) and returns after it.
void codemod_enter(Cpu *c, uint64_t addr, uint32_t w) __attribute__((visibility("default")));
// The word at a mid site that isn't the original's: 1 if control left the lifted function, else 0 and it goes on.
int codemod_exec(Cpu *c, uint64_t addr, uint32_t w) __attribute__((visibility("default")));

// (tests/codemod_sites_test.c: the same two, handed words a mod writes, which the lifted code would never pass them.)
void codemod_site_test_enter(Cpu *c, uint64_t addr, uint32_t w);
int codemod_site_test_exec(Cpu *c, uint64_t addr, uint32_t w);

// Whether a word is one of the forms codemod_enter and codemod_exec run.
int codemod_site_check_word(uint32_t w) __attribute__((visibility("default")));
// The tail call every jump a site makes goes through: rt_dispatch(c), where c->pc leads (it doesn't return).
void codemod_site_tail(Cpu *c) __attribute__((visibility("default")));
