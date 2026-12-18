// The runtime's host-provided DATA symbols: a module that imports one of these as an object gets this guest address instead
// of a host stub (a stub's address is code: a data import read through it reads host memory). runtime/loader.c's resolve
// checks the table before every module's own symbols; runtime/rtld.c's nn::ro::detail::g_pAutoLoadList is the entry. An
// address in a module of this boot is that module's storage (what fills it, a module's init, runs after the mod's
// relocation: main.c's order), or HLE_HEAP for an object the runtime makes.
//
// The table in a file of its own so the reboot's second boot can be tested with it (tests/codemod_os_test.c), and so that a
// boot's registrations never outlive it: an address is the guest memory of the boot that registered it, and a second
// registration for a name is refused - which on the second boot of an in-place reboot meant the code mod had no
// g_pAutoLoadList, and so no module list for its init (RT_ON_RESET below).
#include <string.h>

#include "codemod.h"
#include "hle.h"  // RT_ON_RESET

typedef struct { const char *name; uint64_t addr; } HostData;
static HostData g_host_data[16];
static int g_nhost_data;

// One entry per name; a second one is a mistake (false). An empty name (or NULL) is no name: nothing to do. 0 with a name
// takes that entry out again (codemod.h).
bool loader_set_host_data(const char *name, uint64_t addr) {
    if (!name || !*name) return true;
    for (int i = 0; i < g_nhost_data; i++)
        if (!strcmp(g_host_data[i].name, name)) {
            if (addr) return false;
            g_host_data[i] = g_host_data[--g_nhost_data];
            return true;
        }
    if (!addr) return true;
    if (g_nhost_data == (int)(sizeof g_host_data / sizeof g_host_data[0])) return false;
    g_host_data[g_nhost_data++] = (HostData){name, addr};
    return true;
}

// The address registered for `name` this boot, 0: none.
uint64_t loader_host_data(const char *name) {
    if (!name) return 0;
    for (int i = 0; i < g_nhost_data; i++)
        if (!strcmp(g_host_data[i].name, name)) return g_host_data[i].addr;
    return 0;
}

// A reboot: the next boot starts with no entry, as a fresh process's table does (main.c's teardown runs this through the
// RT_ON_RESET hook below; the test calls it the same way). Without it, the second boot's registration for the mod's
// g_pAutoLoadList found the first boot's entry and was refused ("[rtld] g_pAutoLoadList can't be at ..."), rtld_reset ran,
// and the mod's init got no module list: the code mod didn't run after "Restart game".
void loader_host_data_reset(void) { g_nhost_data = 0; }
RT_ON_RESET(loader_host_data_on_reset) { loader_host_data_reset(); }
