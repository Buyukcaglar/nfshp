/* Replacement for PSL1GHT's __librt_sbrk_r (newlib's heap growth on the PS3).
 *
 * The PSL1GHT version maps each growth step with sys_mmapper_search_and_map. When the new
 * chunk does not land directly above the current one, it is sized only for the part of the
 * request the old chunk could not hold, yet the whole request is carved from it: malloc
 * then hands out memory that runs past the mapped pages, and the first touch kills the
 * thread. newlib trims the heap after large frees, which unmaps pages and makes exactly
 * that non-adjacent placement likely (the frontend bundle decode triggered it).
 *
 * This version keeps one contiguous heap: it reserves an address range once and maps
 * every new 1 MB page exactly at the top of what is already mapped. Each page is its own
 * lv2 allocation, so a shrink (newlib trims the heap after large frees at its top) unmaps
 * and frees the whole pages above the new break: the memory goes back to the system for
 * the large-block allocator (ps3_large_alloc.c) and the RSX. Defining the symbol here
 * keeps librt's sbrk.o out of the link (crt1 refers to it by this name). */
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/reent.h>
#include <sys/types.h>

#include <ppu-lv2.h>
#include <lv2/memory.h> /* liblv2 wrappers: allocate, map, free */
#include <sys/memory.h>
#include <sys/thread.h>

#define HEAP_SPACE (256u * 1024u * 1024u)
#define HEAP_PAGE (1024u * 1024u)

static volatile uint32_t g_heapLock;
static uint64_t g_heapBase; /* reserved address range, 0 until first use */
static uint64_t g_heapBreak; /* current program break */
static uint64_t g_heapMapped; /* end of the mapped pages */

/* Read by the host watchdog: mapped heap bytes, failed growths and the last failed request. */
volatile uint64_t hp2HeapMappedBytes, hp2HeapFailures, hp2HeapFailedIncrement;

static void NoteFailure(ptrdiff_t increment)
{
    ++hp2HeapFailures;
    hp2HeapFailedIncrement = (uint64_t)increment;
}

caddr_t __librt_sbrk_r(struct _reent* reent, ptrdiff_t increment)
{
    while (__atomic_exchange_n(&g_heapLock, 1, __ATOMIC_ACQUIRE)) sysThreadYield();
    void* result = (void*)-1;
    if (!g_heapBase) {
        sys_mem_addr_t base = 0;
        if (sysMMapperAllocateAddress(HEAP_SPACE, SYS_MEMORY_PAGE_SIZE_1M | SYS_MEMORY_ACCESS_RIGHT_ANY, 0, &base) != 0) {
            reent->_errno = ENOMEM;
            goto done;
        }
        g_heapBase = g_heapBreak = g_heapMapped = base;
    }
    if (increment < 0) {
        const uint64_t shrink = (uint64_t)(-increment);
        if (shrink > g_heapBreak - g_heapBase) {
            reent->_errno = EINVAL;
            goto done;
        }
        result = (void*)(uintptr_t)g_heapBreak;
        g_heapBreak -= shrink;
        /* Give whole pages above the break back to the system. */
        while (g_heapMapped - HEAP_PAGE >= g_heapBreak && g_heapMapped > g_heapBase) {
            const uint64_t page = g_heapMapped - HEAP_PAGE;
            sys_mem_id_t id = 0;
            if (sysMMapperUnmapMemory(page, &id) != 0) break;
            sysMMapperFreeMemory(id);
            g_heapMapped = page;
        }
        hp2HeapMappedBytes = g_heapMapped - g_heapBase;
        goto done;
    }
    {
        const uint64_t wanted = g_heapBreak + (uint64_t)increment;
        if (wanted > g_heapBase + HEAP_SPACE) {
            NoteFailure(increment);
            reent->_errno = ENOMEM;
            goto done;
        }
        const uint64_t mappedBefore = g_heapMapped;
        while (wanted > g_heapMapped) {
            sys_mem_id_t id = 0;
            if (sysMMapperAllocateMemory(HEAP_PAGE, SYS_MEMORY_PAGE_SIZE_1M, &id) != 0 ||
                (sysMMapperMapMemory(g_heapMapped, id, SYS_MEMORY_PROT_READ_WRITE) != 0 && (sysMMapperFreeMemory(id), 1))) {
                /* Undo this call's partial growth; the break is unchanged. */
                while (g_heapMapped > mappedBefore) {
                    g_heapMapped -= HEAP_PAGE;
                    sys_mem_id_t undo = 0;
                    if (sysMMapperUnmapMemory(g_heapMapped, &undo) == 0) sysMMapperFreeMemory(undo);
                }
                hp2HeapMappedBytes = g_heapMapped - g_heapBase;
                NoteFailure(increment);
                reent->_errno = ENOMEM;
                goto done;
            }
            g_heapMapped += HEAP_PAGE;
        }
        hp2HeapMappedBytes = g_heapMapped - g_heapBase;
        result = (void*)(uintptr_t)g_heapBreak;
        g_heapBreak = wanted;
    }
done:
    __atomic_store_n(&g_heapLock, 0, __ATOMIC_RELEASE);
    return (caddr_t)result;
}
