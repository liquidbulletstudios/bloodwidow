// Copyright (c) 2026-2027 LIQUIDBULLET Studios. All rights reserved.
// Source available, not open source: LICENSE.txt in the project root says what is allowed.
// Gives back memory that Blood's runtime sets aside in full but hardly touches: the table of boxes
// (4 MB), the map of its chunks of small blocks (512 KB), those chunks (1 MB each) and every
// thread's scratch area (1 MB each).
//
// Only whole pages that hold nothing but zeros are given back, and new pages are zero again, so
// what the memory holds never changes. A page that is needed after all comes back when it is
// touched. Windows itself doesn't touch pages that way (it answers with an error), so whatever may
// be handed to it is complete again after `bloodwidow_rouse`.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum { PAGE = 4096, CHUNK = 65536, AREAS = 12 };
#define SCRATCH_BLOCK (1048576u + 71u)   // a scratch area as the heap knows it
#define BOX_TABLE     (4u << 20)
#define BOX_TAG       0x484F54534C4F5453uLL
#define BLOCK_CHUNK   (1u << 20)
#define CHUNK_MAP     (512u << 10)

// The ones that stay for good come first; those that work may use are found anew for every rest.
typedef struct { uint8_t *from, *to; } Area;
static Area g_areas[AREAS];
static volatile LONG g_count;
static LONG g_lasting;
static bool g_out;

static LONG CALLBACK on_fault(EXCEPTION_POINTERS *e) {
    const EXCEPTION_RECORD *r = e->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2u || r->ExceptionInformation[0] > 1u) return EXCEPTION_CONTINUE_SEARCH;
    uint8_t *at = (uint8_t *)r->ExceptionInformation[1];
    for (LONG i = 0; i < g_count; i++) {
        const Area *a = &g_areas[i];
        if (at < a->from || at >= a->to) continue;
        uint8_t *from = (uint8_t *)((uintptr_t)at & ~(uintptr_t)(CHUNK - 1)), *to = from + CHUNK;
        if (from < a->from) from = a->from;
        if (to > a->to) to = a->to;
        // Pages that are there already keep what they hold.
        return VirtualAlloc(from, (size_t)(to - from), MEM_COMMIT, PAGE_READWRITE) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void add(uint8_t *from, uint8_t *to) {
    from = (uint8_t *)(((uintptr_t)from + PAGE - 1) & ~(uintptr_t)(PAGE - 1)); to = (uint8_t *)((uintptr_t)to & ~(uintptr_t)(PAGE - 1));
    if (from >= to || g_count >= AREAS) return;
    g_areas[g_count] = (Area){from, to};
    MemoryBarrier();
    InterlockedIncrement(&g_count);
}

static void look(void) {
    MEMORY_BASIC_INFORMATION m;
    uint8_t *chunks[4]; int n = 0;
    for (uint8_t *at = NULL; VirtualQuery(at, &m, sizeof m); at = (uint8_t *)m.BaseAddress + m.RegionSize) {
        uint8_t *b = m.BaseAddress;
        if (n < 4 && m.State == MEM_COMMIT && m.Type == MEM_PRIVATE && m.Protect == PAGE_READWRITE && m.RegionSize == BLOCK_CHUNK && ((uintptr_t)b & (BLOCK_CHUNK - 1)) == 0u
            && ((const uint64_t *)b)[1] == (uint64_t)(uintptr_t)m.AllocationBase) chunks[n++] = b;
    }
    if (g_lasting == 0) for (uint8_t *at = NULL; VirtualQuery(at, &m, sizeof m); at = (uint8_t *)m.BaseAddress + m.RegionSize) {
        if (m.State != MEM_COMMIT || m.Type != MEM_PRIVATE || m.Protect != PAGE_READWRITE || m.BaseAddress != m.AllocationBase) continue;
        uint8_t *b = m.BaseAddress;
        if (m.RegionSize == BOX_TABLE && ((const uint64_t *)b)[7] == BOX_TAG) add(b + CHUNK, b + BOX_TABLE);
        // The map of all chunks has the bit of ours.
        if (m.RegionSize == CHUNK_MAP && n > 0) { size_t c = ((uintptr_t)chunks[0] >> 20) & (CHUNK_MAP * 8u - 1u); if (b[c / 8u] & (1u << (c % 8u))) add(b, b + CHUNK_MAP); }
        g_lasting = g_count;
    }
    for (int i = 0; i < n; i++) add(chunks[i], chunks[i] + BLOCK_CHUNK);
    // Of the scratch areas the start stays (it is in use), and so does the end.
    HANDLE h = GetProcessHeap(); PROCESS_HEAP_ENTRY e; memset(&e, 0, sizeof e);
    if (!HeapLock(h)) return;
    while (HeapWalk(h, &e)) if ((e.wFlags & PROCESS_HEAP_ENTRY_BUSY) && e.cbData == SCRATCH_BLOCK) add((uint8_t *)e.lpData + 2 * CHUNK, (uint8_t *)e.lpData + e.cbData - 2 * PAGE);
    HeapUnlock(h);
}

static bool empty(const uint8_t *page) {
    const uint64_t *w = (const uint64_t *)page;
    for (size_t i = 0; i < PAGE / 8; i += 8) if (w[i] | w[i + 1] | w[i + 2] | w[i + 3] | w[i + 4] | w[i + 5] | w[i + 6] | w[i + 7]) return false;
    return true;
}

// Before work begins: what work may use is complete, at the cost of a few calls.
void bloodwidow_rouse(void) {
    if (!g_out) return;
    g_out = false;
    for (LONG i = g_lasting; i < g_count; i++) (void)VirtualAlloc(g_areas[i].from, (size_t)(g_areas[i].to - g_areas[i].from), MEM_COMMIT, PAGE_READWRITE);
    InterlockedExchange(&g_count, g_lasting);
}

// Gives the unused pages back; how many kilobytes there were. For a moment when the other threads
// have nothing to do.
uint32_t bloodwidow_doze(void) {
    static PVOID guard;
    if (g_out || (!guard && !(guard = AddVectoredExceptionHandler(1, on_fault)))) return 0;
    look();
    // The heap lets go of what it keeps for later.
    HEAP_OPTIMIZE_RESOURCES_INFORMATION all = {HEAP_OPTIMIZE_RESOURCES_CURRENT_VERSION, 0};
    (void)HeapSetInformation(NULL, HeapOptimizeResources, &all, sizeof all);
    uint32_t pages = 0;
    for (LONG i = 0; i < g_count; i++) {
        MEMORY_BASIC_INFORMATION m;
        for (uint8_t *at = g_areas[i].from; at < g_areas[i].to && VirtualQuery(at, &m, sizeof m); at = (uint8_t *)m.BaseAddress + m.RegionSize) {
            if (m.State != MEM_COMMIT) continue;
            uint8_t *to = (uint8_t *)m.BaseAddress + m.RegionSize, *run = NULL;
            if (to > g_areas[i].to) to = g_areas[i].to;
            for (uint8_t *p = at; p <= to; p += PAGE) {
                bool none = p < to && empty(p);
                if (none && !run) run = p;
                if (!none && run) { if (VirtualFree(run, (size_t)(p - run), MEM_DECOMMIT)) pages += (uint32_t)((p - run) / PAGE); run = NULL; }
            }
        }
    }
    g_out = true;
    return pages * (PAGE / 1024);
}
