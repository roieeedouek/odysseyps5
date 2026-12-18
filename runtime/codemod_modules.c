// Code mods: the game files' side of runtime/codemod.h - where main's and subsdk0's images in exefs/ end, from their own
// headers (subsdk4's base: codemod.h subsdk4_base). loader.c has the two readers it uses (loader_peek_base,
// loader_nso_size); tests/codemod_test.c links this alone (with stand-ins for them), no game files.
#include "codemod.h"

#include <stdio.h>

uint64_t codemod_modules_end(const char *exefs, const char *const *names, const unsigned optional, int n, char *why,
                             size_t why_size, uint64_t *main_end, uint64_t *subsdk0_end) {
    // names: {"main", "subsdk0"} (codemod_scan); bit i of `optional`: names[i] may be absent. Ends that aren't asked for
    // (a NULL) aren't read either: up to the one the base is made of.
    uint64_t main = 0, sub0 = 0;
    for (int i = 0; i < n; i++) {
        if ((!main_end && !strcmp(names[i], "main")) || (!subsdk0_end && !strcmp(names[i], "subsdk0"))) continue;
        char path[1100];
        snprintf(path, sizeof path, "%s/%s", exefs, names[i]);
        FILE *f = fopen(path, "rb");
        bool there = f != NULL;
        if (f) fclose(f);
        if (!there && (optional & (1u << i))) continue;
        uint64_t base = loader_peek_base(names[i]), size = there ? loader_nso_size(path) : 0;
        if (!size) {
            snprintf(why, why_size, "%s %s (the base of subsdk4 needs it)\n", there ? "can't read" : "missing", path);
            return 0;
        }
        if (!strcmp(names[i], "main")) main = base + size;
        else if (!strcmp(names[i], "subsdk0")) sub0 = base + size;
    }
    if (main_end) *main_end = main;
    if (subsdk0_end) *subsdk0_end = sub0;
    return sub0 ? sub0 : main;  // (where subsdk4's base goes from: after subsdk0, or after main without one)
}
