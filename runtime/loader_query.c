// The loaded modules by name (runtime/rt.h loader_module). In a file of its own: tests/codemod_test.c stands in for it
// (the modules it makes), and loader.c's loader_load then uses that (a program has one of them).
#include <string.h>

#include "rt.h"

Module *loader_module(const char *name) {
    for (int i = 0; i < g_nmodules; i++)
        if (!strcmp(g_modules[i].name, name)) return &g_modules[i];
    return NULL;
}
