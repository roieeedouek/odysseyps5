// HD texture packs with Extended memory (#279, #295): the whole 8 GB, shared out among the game's heaps.
//
// How the game sizes its memory: nninitStartup asks nn::os::SetMemoryHeapSize for the whole heap (3200 MB 1.0.0 /
// 3120 MB 1.4.1) and takes 36 MB of it for malloc; sead::Arena::initialize takes sead's own block, a fixed size from
// nnMain, with nn::os::AllocateMemoryBlock - RootHeap is that block. Below it, made with sead::ExpHeap::create:
//   StationedHeap          RootHeap's room - 25 MB, worked out in 32 bits (never over 4 GB)
//     StationedResourceHeap  760 MB (1.0.0: 725) - what stays loaded: Mario, menus, common objects
//     SequenceHeap           the rest
//       PlayerResource         220 MB - Mario in his outfit
//       WorldHeapResource      830 MB (1.0.0: 855) - a kingdom's files
// A texture pack's files fill the two resource heaps. HDPacks.com's comes with a code patch for the emulators' 8 GB
// option (6144 MB in all, 2627 MB for a kingdom), which its Peach's Castle still filled; players who put only the
// pack's textures in have no patch at all (#295). So, Extended memory on: the heap is as big as it may be, sead's block
// grows by as much, and the heaps get their sizes here as they are made - patched or not, and with no change to the
// game's code. Extended memory off: nothing here does anything.
#include "../hle.h"
#include "../platform.h"

uint64_t loader_find_symbol(const char *name);
bool loader_main_is_v141(void);
void guest_call(Cpu *c, uint64_t addr);

static uint64_t g_extra;  // bytes the heap grew by at this boot (0: none)
RT_ON_RESET(memory_reset) { g_extra = 0; }  // (a reboot asks again)

static void call_sdk(Cpu *c, const char *sym, uint64_t *cache) {
    if (!*cache) *cache = loader_find_symbol(sym);
    if (!*cache) FATAL("memory: no SDK implementation of %s\n", sym);
    uint64_t lr = c->x[30];
    guest_call(c, *cache);
    c->x[30] = lr;
}

// sead::ExpHeap::create and FrameHeap::create: their call of the parent heap's tryAlloc (an ExpHeap's, through the vtable), with the new heap's
// size and name in x24 and x21 - saved registers, which live in Cpu here and are read again after the call
static const struct { uint64_t try_alloc, max_size, exp_ret, frame_ret; } k_heap[2] = {
    {MAIN_ADDR(0x74077c), MAIN_ADDR(0x741d80), MAIN_ADDR(0x73f8f8), MAIN_ADDR(0x742d9c)}, {MAIN_ADDR(0x951dc0), MAIN_ADDR(0x953210), MAIN_ADDR(0x951234), MAIN_ADDR(0x953f54)}};
static GuestFn g_try_alloc, g_max_size;
static uint64_t heap_room(Cpu *c, uint64_t heap) {  // the biggest block it can give
    Cpu save = *c;
    c->x[0] = heap, c->x[1] = 8;
    g_max_size(c);
    uint64_t n = c->x[0];
    *c = save;
    return n;
}
#define MB(n) ((uint64_t)(n) << 20)
static void heap_try_alloc(Cpu *c) {
    int v = loader_main_is_v141();
    if (g_extra && (c->x[30] == k_heap[v].exp_ret || c->x[30] == k_heap[v].frame_ret) && c->x[21]) {
        const char *name = *(const char **)(uintptr_t)(c->x[21] + 8);
        uint64_t asked = c->x[1], want = asked;
        if (!strcmp(name, "StationedHeap")) want = heap_room(c, c->x[0]) - MB(25);
        else if (!strcmp(name, "StationedResourceHeap")) want = MB(760) + g_extra / 4;
        else if (!strcmp(name, "PlayerResource")) want = asked * 4;
        // (a kingdom's own part of it, "ワールド常駐[帽子]" - at a new game the Cap Kingdom's is 500 MB and the Cascade
        // Kingdom's, loaded with it, what is left; each other kingdom has all of it)
        else if (strstr(name, "[\xe5\xb8\xbd\xe5\xad\x90]")) want = heap_room(c, c->x[0]) / 2;
        else if (!strcmp(name, "WorldHeapResource")) {  // (the scenes and the rest of the sequence need some too)
            uint64_t room = heap_room(c, c->x[0]);
            if (room > MB(1024)) want = room - MB(1024);
        }
        want &= ~0xFFFull;
        if (want > asked) {
            c->x[1] = c->x[24] = want;
            g_try_alloc(c);
            if (c->x[0]) {
                LOG("[memory] %s: %llu MB instead of %llu\n", name, (unsigned long long)(want >> 20), (unsigned long long)(asked >> 20));
                return;
            }
            LOG("[memory] %s: no room for %llu MB\n", name, (unsigned long long)(want >> 20));
            FATAL("memory: %s couldn't be made\n", name);
        }
        if (getenv("ODYSSEY_LOG_HEAPS")) LOG("[memory] heap \"%s\": %.1f MB\n", name, asked / 1048576.0);
    }
    g_try_alloc(c);
}
static bool heap_hooks(void) {
    int v = loader_main_is_v141();
    if (!g_try_alloc) g_try_alloc = dispatch_lookup(k_heap[v].try_alloc), g_max_size = dispatch_lookup(k_heap[v].max_size);
    if (!g_try_alloc || !g_max_size) return false;
    hle_override(k_heap[v].try_alloc, heap_try_alloc, "memory: the heaps' sizes");
    return true;
}

// nn::os::SetMemoryHeapSize(size_t): nninitStartup's, at boot
HLE_FUNC("_ZN2nn2os17SetMemoryHeapSizeEm", odyssey_heap_size) {
    static uint64_t a;
    uint64_t want = c->x[0], ram = plat_total_ram();
    if (rt_extended_memory() && !g_extra && want && heap_hooks()) {
        uint64_t most = ram && ram < MB(12 * 1024) ? MB(6144) : HEAP_MAX;  // (a PC with 8 GB: what the packs' patches ask)
        const char *t = getenv("ODYSSEY_TEST_HEAP_AT_MB");  // (a test: the heap starts that far up)
        if (t) most -= MB(strtoull(t, NULL, 10));
        if (most > want && most <= HEAP_MAX) {
            c->x[0] = most;
            call_sdk(c, "_ZN2nn2os17SetMemoryHeapSizeEm", &a);
            if (c->x[0] == 0) {  // (nn::Result 0: done)
                g_extra = most - want;
                LOG("[memory] Extended memory: the game's heap is %llu MB, not the %llu MB it asked for\n",
                    (unsigned long long)(most >> 20), (unsigned long long)(want >> 20));
                return;
            }
            LOG("[memory] %llu MB for the game's heap refused (%#llx): it gets the %llu MB it asked for\n",
                (unsigned long long)(most >> 20), (unsigned long long)c->x[0], (unsigned long long)(want >> 20));
            c->x[0] = want;
        }
    }
    call_sdk(c, "_ZN2nn2os17SetMemoryHeapSizeEm", &a);
}

// nn::os::AllocateMemoryBlock(uintptr_t *address, size_t size). From sead::Arena::initialize (lr: right after its call,
// where it stores the size it was asked for, x19 - registers live in Cpu here, so the caller reads the new one): sead's
// block, RootHeap, grows by the heap's extra. Other callers: as they ask.
HLE_FUNC("_ZN2nn2os19AllocateMemoryBlockEPmm", odyssey_memory_block) {
    static uint64_t a;
    uint64_t arena_ret = loader_main_is_v141() ? MAIN_ADDR(0x9566c4) : MAIN_ADDR(0x76fef0);
    if (g_extra && c->x[30] == arena_ret && c->x[19] && c->x[1] >= c->x[19]) {
        uint64_t asked = c->x[19], out = c->x[0], size = c->x[1];
        c->x[1] += g_extra;
        call_sdk(c, "_ZN2nn2os19AllocateMemoryBlockEPmm", &a);
        if (c->x[0] == 0) {
            c->x[19] = asked + g_extra;
            LOG("[memory] RootHeap: %llu MB + %llu MB\n", (unsigned long long)(asked >> 20),
                (unsigned long long)(g_extra >> 20));
            return;
        }
        LOG("[memory] RootHeap: %llu MB more refused (%#llx)\n", (unsigned long long)(g_extra >> 20),
            (unsigned long long)c->x[0]);
        c->x[0] = out, c->x[1] = size;  // (asked again as the game asked)
    }
    call_sdk(c, "_ZN2nn2os19AllocateMemoryBlockEPmm", &a);
}
