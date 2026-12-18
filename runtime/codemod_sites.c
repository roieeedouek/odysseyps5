// Code mods: the live sites a lifted module checks (docs/smoo-plus.md). LibHakkun, a mod's own module
// (runtime/codemod.h), writes instruction words into the game's code through an RW alias of its .text; the words land in
// guest memory at the original address (guest addresses are host addresses), and the recompiled code only notices the
// ones a check was compiled at (tools/gen.py `--sites <manifest>`, the <module>_sites.c it writes next to the chunks):
//
//   entry  the target is a function's first instruction. The check is the function's outermost code, around its lifted
//          body (f_X_original): the live word is the original's -> the body runs; anything else -> codemod_enter, which
//          runs what the mod wrote instead. The check is three instructions on the way the game goes (a load, a compare,
//          a branch on that same byte), as the random access it guards (allocation, a table scan) is the more expensive
//          of them; nothing else runs per call.
//   mid    an instruction inside a function: codemod_exec runs the word the mod wrote there (NOP, B, BL and the
//          immediates LibHakkun's assembler writes), or returns 0 so the lifted original instruction runs.
//
// A site's word can't change back and forth (the mod writes it once, at load): before the first change every site has
// its original word, and after it every site its own, so the checks need no state of their own.
#include "codemod_sites.h"

#include <stdlib.h>

#include "rt.h"  // FATAL, rt_dispatch (cpu.h)

// ---- the sites the code checks (codemod_register_site, from the generator's constructors)
typedef struct {
    uint64_t addr, orig, module;  // module: the address of its name ("main", "sdk", ...)
    int kind;
    GuestFn original;  // entry: the lifted body, what runs while the word is the original's
} Site;
static Site *g_sites;
static int g_nsites, g_cap;

void codemod_register_site(uint64_t addr, uint32_t orig, int kind, GuestFn original, const char *module) {
    if (!g_cap) {
        g_cap = 128;
        g_sites = malloc((size_t)g_cap * sizeof *g_sites);
        if (!g_sites) FATAL("codemod sites: out of memory\n");
    }
    for (int i = 0; i < g_nsites; i++)
        if (g_sites[i].addr == addr) return;  // (one site per address, whatever number of manifests made it)
    if (g_nsites == g_cap) {
        Site *s = malloc((size_t)2 * g_cap * sizeof *s);
        if (!s) FATAL("codemod sites: out of memory (%d sites)\n", g_nsites);
        for (int i = 0; i < g_nsites; i++) s[i] = g_sites[i];
        free(g_sites), g_sites = s, g_cap *= 2;
    }
    g_sites[g_nsites].addr = addr;
    g_sites[g_nsites].orig = orig;
    g_sites[g_nsites].module = (uint64_t)(uintptr_t)module;
    g_sites[g_nsites].kind = kind;
    g_sites[g_nsites].original = original;
    g_nsites++;
}

int codemod_site_count(void) { return g_nsites; }

uint64_t codemod_site_module_of(uint64_t addr) {
    for (int i = 0; i < g_nsites; i++)
        if (g_sites[i].addr == addr) return g_sites[i].module;
    return 0;
}

// The lifted body of an entry site, for whatever runs a hook's trampoline backup (docs/smoo-plus.md: the
// word at T, then a branch back to T+4). NULL: no entry site there.
GuestFn codemod_site_original(uint64_t addr) {
    for (int i = 0; i < g_nsites; i++)
        if (g_sites[i].addr == addr && g_sites[i].kind == CODEMOD_SITE_ENTRY) return g_sites[i].original;
    return NULL;
}

// An entry site's original word (what a trampoline's backup copies first); false: no entry site at addr
bool codemod_site_orig_word(uint64_t addr, uint32_t *w) {
    for (int i = 0; i < g_nsites; i++)
        if (g_sites[i].addr == addr && g_sites[i].kind == CODEMOD_SITE_ENTRY) {
            *w = (uint32_t)g_sites[i].orig;
            return true;
        }
    return false;
}

// ---- decoding the words a mod writes

static uint64_t sext(uint64_t v, int n) { return (uint64_t)((int64_t)(v << (64 - n)) >> (64 - n)); }

// Where a site's word sends the lifted code: the guest function at c->pc (rt_dispatch runs it and returns when it
// returns, as a lifted blr does). A function of its own, the one call every jump of codemod_enter's and codemod_exec's
// makes, so a test defines rt_dispatch and sees each.
void codemod_site_tail(Cpu *c) {
    __attribute__((musttail)) return rt_dispatch(c);
}

static __attribute__((noreturn)) void site_fatal(const char *what, uint64_t a, uint32_t w) {
    const char *m = (const char *)(uintptr_t)codemod_site_module_of(a);
    FATAL("code mod: %s %#llx (%#x) in %s: the generator's sites don't cover what the mod wrote there\n", what,
          (unsigned long long)a, (unsigned)w, m ? m : "?");
}

// (an int: a field, a mask - the shifts here stay in int, which nothing mistakes for a narrower operation)
// (a mask, not a shift: `w & mask` compiles to one `and`, and a power of two's value as a table of its own)
static __attribute__((noinline)) int bits_of(uint32_t w, int lo, int n) {
    return (int)((w & ((1u << (lo + n)) - 1)) >> lo);
}

// The NZCV a flag-setting instruction leaves (N in bit 31, Z in bit 30): N from the result's sign, Z: it is zero.
// (The shifts are 64-bit ones: with int's, `1u << 31` is undefined - the sign bit shifted into place - and N was lost.)
static uint64_t to_nzcv(uint64_t r, int sf, uint64_t a, uint64_t b, int sub) {
    // (the whole of NZCV, as SUBS/ADDS leave it: N from the result's sign, Z: it is zero, C: no borrow (SUBS) or a carry
    // out (ADDS), V: the sign did not fit the width - a is the first operand, b the second, both already truncated)
    unsigned bits = sf ? 64 : 32;
    uint64_t mask = sf ? ~0ull : 0xFFFFFFFFull, sign = sf ? 1ull << 63 : 1ull << 31;
    uint64_t v = r & mask, x = a & mask, y = b & mask;
    uint64_t n = (v & sign) ? 1u : 0u, z = v ? 0u : 1u;
    uint64_t c, o;
    if (sub) {
        c = (x >= y) ? 1u : 0u;  // (no borrow)
        o = (((x ^ y) & (x ^ v)) & sign) ? 1u : 0u;
    } else {
        uint64_t sum = x + y;
        uint64_t v2 = sum & mask;
        c = (bits == 64) ? ((sum < x) ? 1u : 0u) : ((sum >> 32) != 0 ? 1u : 0u);
        o = (((~(x ^ y)) & (x ^ v2)) & sign) ? 1u : 0u;  // (the result's own sign: not the 65th bit sum carries)
    }
    return n << 31 | z << 30 | c << 29 | o << 28;
}

// A 32/64-bit SUBS/ADDS (immediate or register): CMP / CMN with Rd = zr. 1: run (its flags set), 0: not one of those.
static int compare(Cpu *c, uint32_t w, int imm_form) {
    uint32_t sf = w >> 31, sub = (w >> 30) & 1, rn = bits_of(w, 5, 5);
    uint64_t a = c->x[rn], b, r;
    if (imm_form) {
        uint32_t sh = bits_of(w, 22, 1);
        if (!sf && sh) return 0;
        b = (uint64_t)bits_of(w, 10, 12) << (12 * sh);
    } else {
        uint32_t rm = bits_of(w, 16, 5), type = bits_of(w, 22, 2), amount = bits_of(w, 10, 6);
        if (type == 3) return 0;  // (RRX: not the assembler's)
        if (type && amount >= (sf ? 64u : 32u)) return 0;
        b = c->x[rm] << amount;
        if (type == 2) b = ~b;
        if (!sf) b = (uint32_t)b;
    }
    if (!sf) a = (uint32_t)a;
    r = sub ? a - b : a + b;
    c->nzcv = to_nzcv(r, (int)sf, a, b, (int)sub);
    return 1;
}

// A bitmask immediate for ORR (immediate)'s MOV <reg>, #imm: a run of ones, rotated by immr and repeated across the
// register. 0: a reserved encoding.
static int bitmask(uint32_t n, uint32_t imms, uint32_t immr, int size, uint64_t *out) {
    unsigned x = (n << 6) | (~imms & 0x3F), len = 0;
    while (x >> (len + 1)) len++;
    if (len < 1) return 0;
    unsigned levels = (1u << len) - 1, s = imms & levels, r = immr & levels, esize = 1u << len;
    if (s == levels) return 0;
    uint64_t welem = (2ull << s) - 1, emask = (2ull << esize) - 1, rot;
    rot = r ? ((welem >> r) | (welem << (esize - r))) & emask : welem;
    uint64_t m = 0;
    for (unsigned i = 0; i < 64; i += esize) m |= rot << i;
    *out = size == 64 ? m : (uint32_t)m;
    return 1;
}

// The entry check's other half (tools/gen.py Sites.wrap_entry's entry_nonoriginal): the word written over a function's
// first instruction, run in place of the lifted body (which the caller returns past instead of calling). The jump is the
// last thing each branch does.
void codemod_enter(Cpu *c, uint64_t a, uint32_t w) {
    if ((w & 0x7C000000) == 0x14000000) {  // B imm26: the mod's function (x30 is the game's caller's)
        c->pc = a + sext(w & 0x03FFFFFF, 26) * 4;
    } else if ((w & 0xFF000000) == 0x58000000) {
        // The far branch LibHakkun assembles where +-128 MB is not reachable: LDR Xt, #8 ; BR Xt ; .quad target, the
        // LDR being the site's word (the rest is read live, as the mod wrote it).
        uint32_t br = *(volatile uint32_t *)(uintptr_t)(a + 4);
        if ((br & 0xFFFFFC1F) != 0xD61F0000 || ((br >> 5) & 31) != (w & 31))
            site_fatal("an unrecognised entry word", a, w);
        c->pc = *(volatile uint64_t *)(uintptr_t)(a + 8);
    } else {
        site_fatal("an unrecognised entry word", a, w);
    }
    codemod_site_tail(c);
}

// Whether a word is a CMP / CMN the runtime runs: SUBS (op 3) or ADDS (op 1), 32 or 64-bit, immediate or register, with
// Rd = zr - a word whose only effect is the flags. (op is bits 30-29: 3 is SUBS, which is what CMP / CMN are.)
static int is_compare(uint32_t w) {
    uint32_t op = (w >> 29) & 3u;
    if (op != 3u && op != 1u) return 0;
    uint32_t top5 = w & 0x1F000000u;  // (0x11000000: immediate; 0x0B000000: register - bit 21 is the shift)
    if (top5 != 0x11000000u && top5 != 0x0B000000u) return 0;
    return (w & 0x1Fu) == 0x1Fu;
}

// The word written over an instruction inside a function: 1 (and c->pc leads) if control left the lifted function, else
// 0 and it goes on with the next instruction as the original did. The runtime's declarations sit at file scope in the
// generated code (tools/gen.py), so a chunk's later functions find them. The check is one load, one compare and one
// branch on the way the game goes: only a changed word runs anything here.
int codemod_exec(Cpu *c, uint64_t a, uint32_t w) {
    uint32_t rn = (w >> 5) & 31u;
    if (is_compare(w)) {  // (the flags, and on - the lifted code's next instruction runs)
        if ((w & 0x1F000000u) == 0x11000000u) compare(c, w, 1);
        else compare(c, w, 0);
        return 0;
    }
    if (w == 0xD503201F) return 0;  // NOP
    if ((w & 0x7C000000u) == 0x14000000u) {  // B / BL: the mod's function
        uint64_t target = a + sext(w & 0x03FFFFFFu, 26) * 4;
        if ((w & 0x80000000u) == 0) {  // B: a tail call - the lifted function is done when it returns
            c->pc = target;
            codemod_site_tail(c);
            return 1;
        }
        c->x[30] = a + 4;  // BL: and on with the next instruction
        c->pc = target;
        codemod_site_tail(c);
        return 0;
    }
    if ((w & 0xFFFFFC1Fu) == 0xD65F0000u) return 1;  // RET Xn: the lifted function returns (to x30, its caller's)
    if ((w & 0xFFFFFC1Fu) == 0xD61F0000u) {  // BR Xn: into the mod's function (no return address): a tail call
        c->pc = c->x[rn];
        codemod_site_tail(c);
        return 1;
    }
    if ((w & 0xFFFFFC1Fu) == 0xD63F0000u) {  // BLR Xn: and back to the next instruction
        c->x[30] = a + 4;
        c->pc = c->x[rn];
        codemod_site_tail(c);
        return 0;
    }
    if ((w & 0x1F800000u) == 0x12800000u) {  // MOVZ / MOVN
        uint32_t hw = (w >> 21) & 3u, opc = (w >> 29) & 3u;
        if (opc == 2u || (opc == 0u && hw <= 1u)) {  // (MOVZ any halfword; MOVN 32-bit: the assembler's mov)
            uint64_t v = (uint64_t)bits_of(w, 5, 16) << (16u * hw);
            uint32_t rd = w & 31u;
            if (opc == 0u) v = ~v;  // MOVN
            if (rd) c->x[rd] = (w & 0x80000000u) ? v : (uint32_t)v;  // (Rd = zr: nowhere; 32 bits: zero-extended)
            return 0;
        }
    }
    if ((w & 0x7F800000u) == 0x32000000u) {  // ORR (immediate): MOV <reg>, #imm
        uint32_t rd = w & 31u;
        uint64_t v;
        if (rd != 31u && bitmask(bits_of(w, 22, 1), bits_of(w, 10, 6), bits_of(w, 16, 6), (w & 0x80000000u) ? 64 : 32,
                                 &v)) {
            c->x[rd] = (w & 0x80000000u) ? v : (uint32_t)v;
            return 0;
        }
    }
    site_fatal("an unhandled word", a, w);
}

// The two, for tests that hand them words the lifted code never would (tests/codemod_sites_test.c).
void codemod_site_test_enter(Cpu *c, uint64_t a, uint32_t w) { codemod_enter(c, a, w); }
int codemod_site_test_exec(Cpu *c, uint64_t a, uint32_t w) { return codemod_exec(c, a, w); }

// The forms codemod_exec runs: what tools/gen.py warns about when a manifest's words aren't these. (The other way
// round - 0 for the others - so no `||` chain, whose lowering this compiler here gets wrong on some hosts.)
int codemod_site_check_word(uint32_t w) {
    uint32_t rd = w & 31;
    if (w == 0xD503201F) return 1;                                              // NOP
    if ((w & 0x7C000000) == 0x14000000) return 1;                               // B / BL
    if ((w & 0xFFFFFC1F) == 0xD65F0000) return 1;                               // RET
    if ((w & 0xFFFFFC1F) == 0xD61F0000) return 1;                               // BR
    if ((w & 0xFFFFFC1F) == 0xD63F0000) return 1;                               // BLR
    if ((w & 0x1F800000) == 0x12800000 && (bits_of(w, 31, 1) || (w & 0x600000) == 0)) return 1;  // MOVZ / MOVN
    if ((w & 0x7F800000) == 0x32000000 && rd != 31) return 1;                   // ORR (immediate): MOV #imm
    if (((w & 0x1F000000) == 0x11000000 || (w & 0x1F200000) == 0x0B200000) && bits_of(w, 29, 2) == 2 && rd == 31)
        return 1;                                                               // CMP / CMN
    return 0;
}
