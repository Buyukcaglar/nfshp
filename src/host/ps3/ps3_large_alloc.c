/* Large allocations on the PS3: blocks of LARGE_THRESHOLD bytes and more get their own
 * pages from lv2 and give them back on free, like glibc's mmap threshold.
 *
 * newlib's heap (ps3_sbrk.c) never returns memory to the system, and blocks freed in the
 * middle of it only serve later requests that fit in one hole. After a race the heap held
 * 110 MB free in 710 pieces with ~8 MB of system memory left, so the frontend bundle
 * decode (one block of several MB) failed with bad_alloc. Big blocks now live outside the
 * heap; the heap keeps only small objects.
 *
 * memalign too: a texture pack's pixels (12 MB in the frontend bundle) are one aligned block.
 * In the heap they were laid over the holes of the race just left, above small blocks that
 * stay, so the heap grew with every race until loading the menus found no memory (issue 5).
 *
 * Linked with -Wl,--wrap=malloc,--wrap=free,--wrap=realloc,--wrap=calloc,--wrap=memalign (CMakeLists.txt),
 * so every reference to those names, including operator new/delete in libstdc++, lands
 * here. newlib's own internal _malloc_r calls stay on the heap, which is fine: the
 * range check in free sends each pointer back to where it came from. */
#include <malloc.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <ppu-lv2.h>
#include <lv2/memory.h>
#include <sys/memory.h>
#include <sys/thread.h>

void* __real_malloc(size_t size);
void __real_free(void* pointer);
void* __real_realloc(void* pointer, size_t size);
void* __real_calloc(size_t count, size_t size);
void* __real_memalign(size_t alignment, size_t size);

#define LARGE_SPACE (512u * 1024u * 1024u) /* reserved address range */
#define LARGE_THRESHOLD (128u * 1024u) /* 64 KB pages keep the rounding waste small */
#define LARGE_HEADER 16u /* keeps malloc's 16-byte alignment; holds the usable size */
#define LARGE_ALIGNMENT 4096u /* most that memalign takes from here (a block starts on a 64 KB page) */

static volatile uint32_t g_largeLock;
static uint64_t g_largeBase, g_largePage;
static int g_largeState; /* 0 untried, 1 ready, -1 unavailable */

/* Read by the host: bytes mapped for large blocks, live blocks, failed maps. */
volatile uint64_t hp2LargeBytes, hp2LargeBlocks, hp2LargeFailures;
/* Read by the host (profile.counts allocations): malloc, calloc and realloc calls from every
 * thread. Each one takes newlib's heap lock, a lightweight mutex (about 0.2 us a lock and
 * unlock on its own, rsx.bench in run 72), and so does each free. */
uint64_t hp2AllocationCalls;
/* Last failure: step (1 allocate, 2 map), lv2 result, size, and free user memory then. */
volatile uint64_t hp2LargeFailStep, hp2LargeFailCode, hp2LargeFailBytes, hp2LargeFailFreeKb;

/* Diagnostics: each live block's size and the code that asked for it (the caller of
 * malloc's caller, usually the function that grew a container). */
#define LARGE_TRACKED 128
static struct { uint64_t address, bytes, caller; } g_tracked[LARGE_TRACKED];

/* PPU frames keep a back chain, so reading one level up is safe here. */
#pragma GCC diagnostic ignored "-Wframe-address"
#define CallerOfCaller() ((uint64_t)(uintptr_t)__builtin_return_address(1))

static void Track(uint64_t address, uint64_t bytes, uint64_t caller)
{
    for (int i = 0; i < LARGE_TRACKED; ++i)
        if (!g_tracked[i].address) {
            g_tracked[i].address = address;
            g_tracked[i].bytes = bytes;
            g_tracked[i].caller = caller;
            return;
        }
}

static void Untrack(uint64_t address)
{
    for (int i = 0; i < LARGE_TRACKED; ++i)
        if (g_tracked[i].address == address) {
            g_tracked[i].address = 0;
            return;
        }
}

/* Writes "kb@caller" for each live block, biggest first, into out. */
size_t hp2LargeDescribe(char* out, size_t size)
{
    size_t used = 0;
    if (size) out[0] = 0;
    uint8_t taken[LARGE_TRACKED] = {0};
    for (;;) {
        int best = -1;
        for (int i = 0; i < LARGE_TRACKED; ++i)
            if (g_tracked[i].address && !taken[i] && (best < 0 || g_tracked[i].bytes > g_tracked[best].bytes)) best = i;
        if (best < 0) break;
        taken[best] = 1;
        char item[40];
        const int n = snprintf(item, sizeof(item), "%s%llu@%llx", used ? " " : "",
            (unsigned long long)(g_tracked[best].bytes / 1024), (unsigned long long)g_tracked[best].caller);
        if (n <= 0 || used + (size_t)n + 1 > size) break;
        memcpy(out + used, item, (size_t)n + 1);
        used += (size_t)n;
    }
    return used;
}

static void NoteLargeFailure(uint64_t step, int code, uint64_t bytes)
{
    uint32_t info[2] = {0, 0}; /* sys_memory_get_user_memory_size: total, available */
    lv2syscall1(352, (uint64_t)(uintptr_t)info);
    hp2LargeFailStep = step;
    hp2LargeFailCode = (uint64_t)(uint32_t)code;
    hp2LargeFailBytes = bytes;
    hp2LargeFailFreeKb = info[1] / 1024u;
    ++hp2LargeFailures;
}

static int LargeReady(void)
{
    if (g_largeState) return g_largeState > 0;
    sys_mem_addr_t base = 0;
    if (sysMMapperAllocateAddress(LARGE_SPACE, SYS_MEMORY_PAGE_SIZE_64K | SYS_MEMORY_ACCESS_RIGHT_ANY, 0, &base) == 0) {
        g_largePage = 64u * 1024u;
    } else if (sysMMapperAllocateAddress(LARGE_SPACE, SYS_MEMORY_PAGE_SIZE_1M | SYS_MEMORY_ACCESS_RIGHT_ANY, 0, &base) == 0) {
        g_largePage = 1024u * 1024u;
    } else {
        g_largeState = -1;
        return 0;
    }
    g_largeBase = base;
    g_largeState = 1;
    return 1;
}

static int IsLarge(const void* pointer)
{
    const uint64_t address = (uint64_t)(uintptr_t)pointer;
    return g_largeState > 0 && address >= g_largeBase && address < g_largeBase + LARGE_SPACE;
}

static void Lock(void) { while (__atomic_exchange_n(&g_largeLock, 1, __ATOMIC_ACQUIRE)) sysThreadYield(); }
static void Unlock(void) { __atomic_store_n(&g_largeLock, 0, __ATOMIC_RELEASE); }

/* The block starts `lead` bytes into its first page (a multiple of 16, at least LARGE_HEADER), with
 * the header right before it. Returns null when lv2 has no memory or address space left; the caller
 * falls back. */
static void* LargeAllocate(size_t size, size_t lead, uint64_t caller)
{
    void* result = NULL;
    Lock();
    if (LargeReady()) {
        const uint64_t bytes = ((uint64_t)size + lead + g_largePage - 1) & ~(g_largePage - 1);
        const uint64_t pageFlag = g_largePage == 1024u * 1024u ? SYS_MEMORY_PAGE_SIZE_1M : SYS_MEMORY_PAGE_SIZE_64K;
        sys_mem_id_t id = 0;
        sys_mem_addr_t address = 0;
        const int allocated = sysMMapperAllocateMemory(bytes, pageFlag, &id);
        int mapped = -1;
        if (allocated == 0) {
            mapped = sysMMapperSearchAndMap(g_largeBase, id, SYS_MEMORY_PROT_READ_WRITE, &address);
            if (mapped == 0) {
                result = (uint8_t*)(uintptr_t)address + lead;
                uint64_t* header = (uint64_t*)((uint8_t*)result - LARGE_HEADER);
                header[0] = bytes - lead;
                header[1] = bytes;
                hp2LargeBytes += bytes;
                ++hp2LargeBlocks;
                Track((uint64_t)(uintptr_t)result, bytes, caller);
            } else {
                sysMMapperFreeMemory(id);
                NoteLargeFailure(2, mapped, bytes);
            }
        } else {
            NoteLargeFailure(1, allocated, bytes);
        }
    }
    Unlock();
    return result;
}

static size_t LargeUsable(const void* pointer) { return (size_t)((const uint64_t*)((const uint8_t*)pointer - LARGE_HEADER))[0]; }

static void LargeFree(void* pointer)
{
    const uint64_t bytes = ((const uint64_t*)((uint8_t*)pointer - LARGE_HEADER))[1];
    const uint64_t block = (uint64_t)(uintptr_t)pointer & ~(g_largePage - 1);
    Lock();
    sys_mem_id_t id = 0;
    if (sysMMapperUnmapMemory((sys_mem_addr_t)block, &id) == 0) {
        sysMMapperFreeMemory(id);
        Untrack((uint64_t)(uintptr_t)pointer);
        hp2LargeBytes -= bytes;
        --hp2LargeBlocks;
    }
    Unlock();
}

/* HP2_HEAP_TRACE (bring-up): every heap block carries a 16-byte header naming its
 * caller, and a table keeps the live bytes per caller, to find what grows during a race. */
#ifndef HP2_HEAP_TRACE
#define HP2_HEAP_TRACE 0 /* 1 for a heap-by-caller table in the log (adds 16 bytes per block) */
#endif
#if HP2_HEAP_TRACE
#define TRACE_MAGIC 0x48503254u
#define TRACE_SLOTS 2048
typedef struct { uint32_t magic, slot; uint64_t size; } TraceHeader;
static struct { uint64_t first, second; int64_t bytes; int64_t blocks; } g_callers[TRACE_SLOTS];

static uint32_t CallerSlot(uint64_t first, uint64_t second)
{
    uint32_t slot = (uint32_t)((first * 0x9E3779B97F4A7C15ull) ^ (second * 0xC2B2AE3D27D4EB4Full)) >> 0;
    for (uint32_t probe = 0; probe < TRACE_SLOTS; ++probe) {
        const uint32_t at = (slot + probe) % TRACE_SLOTS;
        if (g_callers[at].first == first && g_callers[at].second == second) return at;
        if (!g_callers[at].first && !g_callers[at].second) {
            g_callers[at].first = first;
            g_callers[at].second = second;
            return at;
        }
    }
    return 0; /* table full: slot 0 collects the rest */
}

static void* TracedMalloc(size_t size, uint64_t first, uint64_t second)
{
    TraceHeader* header = (TraceHeader*)__real_malloc(size + sizeof(TraceHeader));
    if (!header) return NULL;
    Lock();
    const uint32_t slot = CallerSlot(first, second);
    g_callers[slot].bytes += (int64_t)size;
    ++g_callers[slot].blocks;
    Unlock();
    header->magic = TRACE_MAGIC;
    header->slot = slot;
    header->size = size;
    return header + 1;
}

static TraceHeader* TracedHeader(void* pointer)
{
    TraceHeader* header = (TraceHeader*)pointer - 1;
    return header->magic == TRACE_MAGIC ? header : NULL;
}

static void TracedFree(TraceHeader* header)
{
    Lock();
    g_callers[header->slot].bytes -= (int64_t)header->size;
    --g_callers[header->slot].blocks;
    Unlock();
    header->magic = 0;
    __real_free(header);
}

/* Writes "kb/blocks@first,second" for the callers holding the most heap, biggest first. */
size_t hp2HeapDescribe(char* out, size_t size)
{
    size_t used = 0;
    if (size) out[0] = 0;
    static uint8_t taken[TRACE_SLOTS];
    memset(taken, 0, sizeof(taken));
    for (int round = 0; round < 16; ++round) {
        int best = -1;
        for (int i = 0; i < TRACE_SLOTS; ++i)
            if (!taken[i] && g_callers[i].bytes > 0 && (best < 0 || g_callers[i].bytes > g_callers[best].bytes)) best = i;
        if (best < 0) break;
        taken[best] = 1;
        char item[64];
        const int n = snprintf(item, sizeof(item), "%s%lld/%lld@%llx,%llx", used ? " " : "",
            (long long)(g_callers[best].bytes / 1024), (long long)g_callers[best].blocks,
            (unsigned long long)g_callers[best].first, (unsigned long long)g_callers[best].second);
        if (n <= 0 || used + (size_t)n + 1 > size) break;
        memcpy(out + used, item, (size_t)n + 1);
        used += (size_t)n;
    }
    return used;
}
#define SECOND_CALLER() ((uint64_t)(uintptr_t)__builtin_return_address(2))
#else
size_t hp2HeapDescribe(char* out, size_t size)
{
    if (size) out[0] = 0;
    return 0;
}
#endif

static void* SmallAllocate(size_t size, uint64_t first, uint64_t second)
{
#if HP2_HEAP_TRACE
    return TracedMalloc(size, first, second);
#else
    (void)first;
    (void)second;
    return __real_malloc(size);
#endif
}

static void SmallFree(void* pointer)
{
#if HP2_HEAP_TRACE
    TraceHeader* header = TracedHeader(pointer);
    if (header) {
        TracedFree(header);
        return;
    }
#endif
    __real_free(pointer);
}

static size_t SmallUsable(void* pointer)
{
#if HP2_HEAP_TRACE
    TraceHeader* header = TracedHeader(pointer);
    if (header) return (size_t)header->size;
#endif
    return malloc_usable_size(pointer);
}

#if HP2_HEAP_TRACE
#define CALLERS CallerOfCaller(), SECOND_CALLER()
#else
#define CALLERS CallerOfCaller(), 0
#endif

static void* AllocateFrom(size_t size, uint64_t first, uint64_t second)
{
    __atomic_fetch_add(&hp2AllocationCalls, 1, __ATOMIC_RELAXED);
    if (size >= LARGE_THRESHOLD) {
        void* large = LargeAllocate(size, LARGE_HEADER, first);
        if (large) return large;
    }
    return SmallAllocate(size, first, second);
}

void* __wrap_malloc(size_t size)
{
    return AllocateFrom(size, CALLERS);
}

/* Small blocks, and the RSX's 1 MB aligned host buffer, stay on the heap. */
void* __wrap_memalign(size_t alignment, size_t size)
{
    __atomic_fetch_add(&hp2AllocationCalls, 1, __ATOMIC_RELAXED);
    if (size >= LARGE_THRESHOLD && alignment <= LARGE_ALIGNMENT && !(alignment & (alignment - 1))) {
        void* large = LargeAllocate(size, alignment > LARGE_HEADER ? alignment : LARGE_HEADER, CallerOfCaller());
        if (large) return large;
    }
    return __real_memalign(alignment, size);
}

void __wrap_free(void* pointer)
{
    if (!pointer) return;
    if (IsLarge(pointer)) LargeFree(pointer);
    else SmallFree(pointer);
}

void* __wrap_calloc(size_t count, size_t size)
{
    if (size && count > (size_t)-1 / size) return NULL;
    const size_t bytes = count * size;
    void* result = AllocateFrom(bytes, CALLERS);
    return result ? memset(result, 0, bytes) : NULL;
}

void* __wrap_realloc(void* pointer, size_t size)
{
    if (!pointer) return AllocateFrom(size, CALLERS);
    if (!size) {
        __wrap_free(pointer);
        return NULL;
    }
    const int large = IsLarge(pointer);
#if HP2_HEAP_TRACE
    if (!large && !TracedHeader(pointer)) return __real_realloc(pointer, size); /* memalign blocks */
#else
    if (!large && size < LARGE_THRESHOLD) return __real_realloc(pointer, size);
#endif
    const size_t old = large ? LargeUsable(pointer) : SmallUsable(pointer);
    if (large && size <= old) return pointer;
    void* moved = AllocateFrom(size, CALLERS);
    if (!moved) return NULL;
    memcpy(moved, pointer, old < size ? old : size);
    __wrap_free(pointer);
    return moved;
}
