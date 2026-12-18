// SMOO-Plus (Online multiplayer) without a server (#288). Every step the mod makes a packet of where Mario is, from its
// own 512 KB heap ("SMOOPlusHeap"), and hands it to its queue: Client::sendPlayerInfPacket and the other send...Packet
// functions -> SocketClient::queuePacket. Without a connection the queue refuses it, and nobody frees it: about a
// minute of walking about filled the heap, and the game stopped ("heap has no room for 0x58 bytes"). Players met it
// with Online multiplayer on and no server set, or after the server went away.
//
// Freed here, as the mod should: the heap's own tryAlloc / free are overridden (the mod and operator delete only reach
// them through the heap's vtable) and remember what is allocated while no connection exists. At a later allocation a
// second or more after, a block that is still there is freed if
//  - it is one of the packets the mod sends (the class's own name, from its type information),
//  - no connection was made since it was allocated (runtime/services/bsd.c): so the queue can't have taken it,
//  - this is the thread that made it: the function that did has long returned.
// Anything else is forgotten, never freed. The mod's code stays as it is: no rebuild of the game code, and every build
// of the mod is covered. ODYSSEY_SMOO_LEAK=1 (testing): left alone.
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "../hle.h"
#include "../platform.h"
#include "../rt.h"
#include "../services/bsd_state.h"

#define TRY_ALLOC MAIN_ADDR(0x74077c)  // sead::ExpHeap::tryAlloc(this, size, alignment), main 1.0.0 (the mod's only version)
#define HEAP_FREE MAIN_ADDR(0x7413f0)  // sead::ExpHeap::free(this, void *)
#define AGE_NS 1000000000ull

typedef struct { uint64_t at, when, connects; pthread_t thread; } Block;
#define MAX_BLOCKS 2048
static Block g_blocks[MAX_BLOCKS];  // (under g_lock)
static int g_n;
static uint64_t g_freed;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static GuestFn g_try_alloc, g_free;

static bool mods_heap(uint64_t heap) {
    uint64_t name = heap ? LD64(heap + 0x28) : 0;  // (sead::INamable's SafeString)
    return name && !strncmp((const char *)(uintptr_t)name, "SMOOPlusHeap", 13);
}

// The class of an object of the mod's, by its vtable's type information (Itanium ABI: vtable[-1] = type_info, its name
// at +8); every step inside the mod's module, or it is no object of the mod's: NULL.
static const char *class_of(const Module *m, uint64_t object) {
#define INSIDE(a) ((a) >= m->base && (a) < m->base + m->size - 32 && !((a) & 7))
    uint64_t vtable = LD64(object);
    if (!INSIDE(vtable) || !INSIDE(vtable - 8)) return NULL;
    uint64_t type = LD64(vtable - 8);
    if (!INSIDE(type)) return NULL;
    uint64_t name = LD64(type + 8);
    return name >= m->base && name < m->base + m->size - 32 ? (const char *)(uintptr_t)name : NULL;
#undef INSIDE
}

static bool sent_packet(const Module *m, uint64_t object) {
    static const char *const k_sent[] = {"9PlayerInf", "10HackCapInf", "7GameInf", "10CostumeInf", "10CaptureInf",
        "12ShineCollect", "18CoinCollectCollect", "13CheckpointGet", "11MoonRockHit", "9GameStart"};
    const char *name = class_of(m, object);
    for (unsigned i = 0; name && i < sizeof k_sent / sizeof *k_sent; i++)
        if (!strncmp(name, k_sent[i], strlen(k_sent[i]) + 1)) return true;
    return false;
}

static void free_left_packets(Cpu *c, uint64_t heap) {
    const Module *m = loader_module("subsdk4");
    uint64_t now = plat_now_ns(), connects, left[64];
    bool offline = bsd_offline(&connects);
    int n = 0, kept = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_n; i++) {
        Block b = g_blocks[i];
        if (!offline || !m || b.connects != connects) continue;  // (a connection: what the queue took is its own)
        if (now - b.when < AGE_NS || !pthread_equal(b.thread, pthread_self()) || n == 64) {
            g_blocks[kept++] = b;
            continue;
        }
        if (sent_packet(m, b.at)) left[n++] = b.at;
    }
    g_n = kept;
    if (n && !g_freed) LOG("[smoo] not connected to a server: freeing the packets the mod makes and nobody takes\n");
    g_freed += (uint64_t)n;
    pthread_mutex_unlock(&g_lock);
    for (int i = 0; i < n; i++) {
        c->x[0] = heap, c->x[1] = left[i];
        g_free(c);
    }
}

static void try_alloc(Cpu *c) {
    uint64_t heap = c->x[0];
    if (!mods_heap(heap)) { g_try_alloc(c); return; }
    uint64_t size = c->x[1], align = c->x[2], lr = c->x[30];
    free_left_packets(c, heap);
    c->x[0] = heap, c->x[1] = size, c->x[2] = align, c->x[30] = lr;
    g_try_alloc(c);
    uint64_t connects;
    if (!c->x[0] || size < 0x20 || !bsd_offline(&connects)) return;  // (a packet is its vtable, its user and more)
    pthread_mutex_lock(&g_lock);
    if (g_n < MAX_BLOCKS) g_blocks[g_n++] = (Block){c->x[0], plat_now_ns(), connects, pthread_self()};
    pthread_mutex_unlock(&g_lock);
}

static void heap_free(Cpu *c) {
    if (mods_heap(c->x[0])) {
        pthread_mutex_lock(&g_lock);
        for (int i = g_n - 1; i >= 0; i--)  // (newest first: most are freed right away)
            if (g_blocks[i].at == c->x[1]) {
                memmove(&g_blocks[i], &g_blocks[i + 1], (size_t)(g_n - i - 1) * sizeof *g_blocks);
                g_n--;
                break;
            }
        pthread_mutex_unlock(&g_lock);
    }
    g_free(c);
}

// "Restart game" builds the heap again: nothing remembered is there any more
RT_ON_RESET(smoo_heap_reset) { g_n = 0; }

void smoo_heap_boot(void) {
    if (g_try_alloc || !loader_module("subsdk4") || loader_main_is_v141()) return;
    const char *leak = getenv("ODYSSEY_SMOO_LEAK");
    if (leak && atoi(leak)) return;
    GuestFn alloc = dispatch_lookup(TRY_ALLOC);
    g_free = dispatch_lookup(HEAP_FREE);
    if (!alloc || !g_free) { LOG("[smoo] the game's heap functions weren't found\n"); return; }
    g_try_alloc = alloc;
    hle_override(TRY_ALLOC, try_alloc, "sead::ExpHeap::tryAlloc (SMOO-Plus' packets)");
    hle_override(HEAP_FREE, heap_free, "sead::ExpHeap::free (SMOO-Plus' packets)");
}
