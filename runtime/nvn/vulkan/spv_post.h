// SPIR-V post-processing and the shader pack's record format, shared by the runtime (shaders.c) and the host tool that
// builds cache/shaders.pack offline (ps5/offline_shader_packer.c): one definition, so the pack the tool writes holds the
// very modules - and keys - the game would have made itself. No Vulkan, no SDL: plain C.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"
#endif

// The key: the stage + GLSL source's hash.
static inline uint64_t spv_source_key(const char *src, int stage) {
    uint64_t h = (0xcbf29ce484222325ull ^ (uint64_t)stage) + 3;  // + version of the post-processing (no_contraction)
    for (const char *p = src; *p; p++) { h ^= (uint8_t)*p; h *= 0x100000001B3ull; }
    return h;
}

// The pack's record header (shaders.c: cache/shaders.pack)
typedef struct { uint32_t magic, words; uint64_t key; uint32_t packed, check; } PackRec;  // 24 bytes

static uint32_t pk_check(const void *d, size_t n) {
    const uint8_t *b = d;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i += 61) h = (h ^ b[i]) * 16777619u;  // (a sample: enough to tell a torn write)
    return h ^ (uint32_t)n;
}

// Whether words are a whole SPIR-V module: its header, then instructions whose word counts add up to exactly the end.
// (A damaged record - a crash or power loss while the pack was written - can decompress "fine" into other words: zstd
// frames written before 2026-11-27 carry no checksum. Handed to the driver, those crashed it: NVIDIA at the game's
// start, the Steam Deck's driver on a pipeline, #180. Refused here, the shader is made again: exec.c prog_modules.)
static bool spirv_whole(const uint32_t *w, size_t n) {
    if (n < 5 || w[0] != 0x07230203 || !w[3]) return false;
    size_t i = 5;
    while (i < n) {
        uint32_t wc = w[i] >> 16;
        if (!wc || wc > n - i) return false;
        i += wc;
    }
    return i == n;
}

// Vertex shaders: every float add/sub/mul/div/fma gets NoContraction, so no compiler fuses or splits them. Depth
// pre-pass and colour pass are different shaders computing the same position, and the colour pass tests EQUAL:
// any difference in fusing leaves holes (foliage flickered black). GLSL's `precise gl_Position` only covers what
// glslang traces back from the position, which the translated register code defeats.
static bool float_arith(const uint32_t *w, uint32_t wc, uint32_t op) {
    switch (op) {
    case 127: case 129: case 131: case 133: case 136:  // FNegate FAdd FSub FMul FDiv
    case 142: case 143: case 144: case 145: case 146: case 148:  // vector/matrix products, Dot
        return true;
    case 12: return wc >= 5 && w[4] == 50;  // ExtInst GLSL.std.450 Fma
    default: return false;
    }
}

static uint32_t *no_contraction(uint32_t *spv, size_t *nwords) {
    enum { OP_DECORATE = 71, DEC_NO_CONTRACTION = 42 };
    size_t n = *nwords, insert = 0, count = 0;
    uint32_t bound = spv[3];
    uint8_t *done = calloc(bound, 1);  // already decorated (glslang does it for what it traces from precise)
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc) break;
        if (!insert && op >= 19 && op <= 39) insert = i;  // first type declaration: end of the annotations
        if (op == OP_DECORATE && wc >= 3 && spv[i + 2] == DEC_NO_CONTRACTION && spv[i + 1] < bound) done[spv[i + 1]] = 1;
        i += wc;
    }
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc) break;
        if (float_arith(spv + i, wc, op) && spv[i + 2] < bound && !done[spv[i + 2]]) count++;
        i += wc;
    }
    if (!insert || !count) { free(done); return spv; }
    uint32_t *out = malloc((n + count * 3) * 4);
    memcpy(out, spv, insert * 4);
    size_t o = insert;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc) break;
        if (float_arith(spv + i, wc, op) && spv[i + 2] < bound && !done[spv[i + 2]]) {
            done[spv[i + 2]] = 1;
            out[o++] = 3u << 16 | OP_DECORATE;
            out[o++] = spv[i + 2];  // result id
            out[o++] = DEC_NO_CONTRACTION;
        }
        i += wc;
    }
    memcpy(out + o, spv + insert, (n - insert) * 4);
    *nwords = o + (n - insert);
    free(done);
    free(spv);
    return out;
}

// Calls of one-instruction helpers made direct (all stages): the translated code wraps every register reinterpretation
// in as_f() / as_u() (translate.c), and glslang at -O0 makes each a call - a temporary variable, a store, the call, a
// load inside: ~1,250 calls in a median vertex shader, about half its instructions. The driver inlines and cleans them
// up for every library it builds; here the call becomes the one instruction the helper holds (its Bitcast / conversion,
// or the value itself), taking the value its argument variable was given just before. Deterministic and local: the
// depth pre-pass and colour pass shaders still compute the same position the same way. ODYSSEY_SPV_INLINE=0: off.
static bool unary_op(uint32_t op) {
    switch (op) {
    case 83: case 124:                                   // CopyObject Bitcast
    case 109: case 110: case 111: case 112: case 113: case 114: case 115:  // ConvertFToU FToS SToF UToF UConvert SConvert FConvert
        return true;
    default: return false;
    }
}
static uint32_t *inline_trivial(uint32_t *spv, size_t *nwords) {
    enum { OP_FUNCTION = 54, OP_PARAM = 55, OP_FEND = 56, OP_CALL = 57, OP_LOAD = 61, OP_STORE = 62, OP_LABEL = 248,
           OP_RETVAL = 254, OP_COPY = 83 };
    size_t n = *nwords;
    uint32_t bound = spv[3];
    uint32_t *tmpl = calloc(bound, sizeof *tmpl);  // function id -> the opcode its call becomes (0: not trivial)
    uint32_t *stored = calloc(bound, sizeof *stored);  // variable id -> the value stored in it last (this block)
    if (!tmpl || !stored) { free(tmpl); free(stored); return spv; }
    // 1. trivial helpers: one parameter; Label, Load param, [unary op on it,] ReturnValue
    size_t ntrivial = 0;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16;
        if (!wc) break;
        if ((spv[i] & 0xFFFF) == OP_FUNCTION && wc == 5 && spv[i + 2] < bound) {
            uint32_t fn = spv[i + 2];
            size_t j = i + wc;
            uint32_t w[6][8] = {{0}};
            int k = 0;
            for (; j < n && k < 6; k++) {  // (the next instructions, up to OpFunctionEnd)
                uint32_t c = spv[j] >> 16;
                if (!c || c > 8) break;
                memcpy(w[k], spv + j, c * 4);
                j += c;
                if ((w[k][0] & 0xFFFF) == OP_FEND) { k++; break; }
            }
            #define OPC(x) ((x)[0] & 0xFFFFu)
            #define WC(x) ((x)[0] >> 16)
            uint32_t param = OPC(w[0]) == OP_PARAM ? w[0][2] : 0;
            if (param && k >= 5 && OPC(w[1]) == OP_LABEL && OPC(w[2]) == OP_LOAD && WC(w[2]) == 4 && w[2][3] == param) {
                uint32_t v = w[2][2];
                if (k == 5 && OPC(w[3]) == OP_RETVAL && w[3][1] == v && OPC(w[4]) == OP_FEND) tmpl[fn] = OP_COPY;
                else if (k == 6 && unary_op(OPC(w[3])) && WC(w[3]) == 4 && w[3][3] == v && OPC(w[4]) == OP_RETVAL &&
                         w[4][1] == w[3][2] && OPC(w[5]) == OP_FEND)
                    tmpl[fn] = OPC(w[3]);
                if (tmpl[fn]) ntrivial++;
            }
            #undef OPC
            #undef WC
        }
        i += wc;
    }
    static int on = -1;
    if (on < 0) on = !getenv("ODYSSEY_SPV_INLINE") || atoi(getenv("ODYSSEY_SPV_INLINE"));
    if (!ntrivial || !on) { free(tmpl); free(stored); return spv; }
    // 2. their calls: [5 words] Call type result fn arg -> [4 words] op type result value
    uint32_t *out = malloc(n * 4);
    if (!out) { free(tmpl); free(stored); return spv; }
    memcpy(out, spv, 5 * 4);
    size_t o = 5;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc || i + wc > n) { memcpy(out + o, spv + i, (n - i) * 4); o += n - i; break; }
        if (op == OP_LABEL || op == OP_FUNCTION) memset(stored, 0, bound * sizeof *stored);  // (only this block's stores)
        if (op == OP_STORE && wc == 3 && spv[i + 1] < bound) stored[spv[i + 1]] = spv[i + 2];
        if (op == OP_CALL && wc == 5 && spv[i + 3] < bound && tmpl[spv[i + 3]] && spv[i + 4] < bound && stored[spv[i + 4]]) {
            out[o++] = 4u << 16 | tmpl[spv[i + 3]];
            out[o++] = spv[i + 1];
            out[o++] = spv[i + 2];
            out[o++] = stored[spv[i + 4]];
        } else {
            if (op == OP_CALL)  // (a variable passed to another function may be written there: not known any more)
                for (uint32_t a = 4; a < wc; a++) if (spv[i + a] < bound) stored[spv[i + a]] = 0;
            memcpy(out + o, spv + i, wc * 4);
            o += wc;
        }
        i += wc;
    }
    *nwords = o;
    free(tmpl);
    free(stored);
    free(spv);
    return out;
}

// ... then what nothing reads: debug instructions (names, source, lines - ~1,750 names in a median vertex shader) and
// function-local variables that are only stored to (the calls' argument copies, after inline_trivial), with their
// stores and decorations. Less for the driver to read in for every library built from the module.
static uint32_t *spv_slim(uint32_t *spv, size_t *nwords) {
    enum { OP_NAME = 5, OP_MEMBER_NAME = 6, OP_STRING = 7, OP_LINE = 8, OP_SOURCE_CONT = 2, OP_SOURCE = 3,
           OP_SOURCE_EXT = 4, OP_NO_LINE = 317, OP_MODULE_PROCESSED = 330, OP_VARIABLE = 59, OP_STORE = 62,
           OP_DECORATE = 71, OP_MEMBER_DECORATE = 72, SC_FUNCTION = 7 };
    size_t n = *nwords;
    uint32_t bound = spv[3];
    uint8_t *local = calloc(bound, 1);  // 1: a function-local variable; 2: and read somewhere
    if (!local) return spv;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        if (!wc || i + wc > n) { free(local); return spv; }
        if (op == OP_VARIABLE && wc >= 4 && spv[i + 3] == SC_FUNCTION && spv[i + 2] < bound) local[spv[i + 2]] |= 1;
        i += wc;
    }
    for (size_t i = 5; i < n;) {  // (every other word that names a local counts as a read: literals too - kept then)
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        bool skip = op == OP_NAME || op == OP_MEMBER_NAME || op == OP_DECORATE || op == OP_MEMBER_DECORATE;
        for (uint32_t a = 1; a < wc && !skip; a++) {
            if (op == OP_VARIABLE && a == 2) continue;  // (its own id)
            if (op == OP_STORE && a == 1) continue;     // (stored to)
            uint32_t id = spv[i + a];
            if (id < bound && local[id]) local[id] |= 2;
        }
        i += wc;
    }
    uint32_t *out = malloc(n * 4);
    if (!out) { free(local); return spv; }
    memcpy(out, spv, 5 * 4);
    size_t o = 5;
    for (size_t i = 5; i < n;) {
        uint32_t wc = spv[i] >> 16, op = spv[i] & 0xFFFF;
        bool drop = op == OP_NAME || op == OP_MEMBER_NAME || op == OP_STRING || op == OP_LINE || op == OP_NO_LINE ||
                    op == OP_SOURCE || op == OP_SOURCE_CONT || op == OP_SOURCE_EXT || op == OP_MODULE_PROCESSED;
        uint32_t target = op == OP_VARIABLE && wc >= 3 ? spv[i + 2] : (op == OP_STORE || op == OP_DECORATE) && wc >= 2 ? spv[i + 1] : 0;
        if (target && target < bound && local[target] == 1) drop = true;  // (a local nothing reads: gone with its stores)
        if (!drop) { memcpy(out + o, spv + i, wc * 4); o += wc; }
        i += wc;
    }
    *nwords = o;
    free(local);
    free(spv);
    return out;
}
