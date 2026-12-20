// FILE: /home/zero_rom/zero2np/src/common/mem_util.c
//
// General-purpose scratch heap: a single HEAP_WRK (mem_util_heap_wrk) carved
// out of main memory by mem_utilInit() at boot.  Transient buffers - screen
// snapshots, UI textures, temporary decode space - are allocated here so the
// churn stays off the long-lived system heap.  Every entry point is a thin
// wrapper over the shared heap controller (heapctrl.c).
//
//   * mem_utilInit / mem_utilReset      - lay out / re-lay the region.
//   * mem_utilGetMem / mem_utilFreeMem  - allocate (SAFE_MALLOC) / free a
//                                         buffer; free is NULL-safe.
//   * mem_utiDrawMemory                 - visualise occupancy via callbacks.
//   * mem_utilQueryMaxFreeSize / ...TotalFreeSize - largest single free block /
//                                         total free bytes.
//
// Reconstructed from the Feb 6 2004 prototype (SLES_523.84).

#include "mem_util.h"               // this file's public API

#include "heapctrl.h"  // HEAP_WRK / heapCtrl* / SAFE_MALLOC / HEAPMEM_LEAVE_SIZE
#include "my_malloc.h" // my_mallocQueryGrownSize (port)

// ──────────────────────────────────────────────────────────────────────
// The one scratch heap.

static HEAP_WRK mem_util_heap_wrk;  // bss 4b5370

// PORT DEVIATION -- no ROM counterpart.  On the host this heap grows past the
// PS2's 0x2b1400 when it has to (my_malloc.c), so allocation does not fail
// where the PS2's would have.  But the game only ever asks this heap how much
// is free to decide whether a screen may OPEN: the save point wants all
// 0x2b1400 free (savepoint.c), the pause menu all but 0xf000 (ingame.c), a
// movie its buffers in one piece (movie.c, movie_room.c).  On the PS2 that
// doubled as "no other screen is holding the scratch heap" -- it is what keeps
// the pause menu shut while an event picture is up -- so both queries answer
// in the PS2's terms: what the PS2's heap would have left after what is in use
// now.  The blocks the heap grew into are taken off before anything is
// reported, so a heap that never grew answers exactly as the ROM's does.
static unsigned int mem_utilPs2Free(unsigned int host_free)
{
    unsigned int grown = (unsigned int)my_mallocQueryGrownSize(&mem_util_heap_wrk.malloc);

    return (host_free > grown) ? host_free - grown : 0;
}

// ──────────────────────────────────────────────────────────────────────
// Lay the heap out over [adrs, adrs+size).

void mem_utilInit(void *adrs, int size)
{
    heapCtrlInit(&mem_util_heap_wrk, adrs, size);
}

// ──────────────────────────────────────────────────────────────────────
// Re-lay the heap over a new region (drops every outstanding allocation).

void mem_utilReset(void *adrs, int size)
{
    heapCtrlReset(&mem_util_heap_wrk, adrs, size);
}

// ──────────────────────────────────────────────────────────────────────
// Allocate a buffer of `size` bytes from the scratch heap.

void *mem_utilGetMem(int size)
{
    return SAFE_MALLOC(&mem_util_heap_wrk, (void *)0, size);
}

// ──────────────────────────────────────────────────────────────────────
// Return a buffer to the scratch heap (NULL-safe).

void mem_utilFreeMem(void *adrs)
{
    if (adrs != (void *)0)
    {
        heapCtrlFree(&mem_util_heap_wrk, adrs);
    }
}

// ──────────────────────────────────────────────────────────────────────
// Draw the heap's occupancy map through the caller's rect / line callbacks.

void mem_utiDrawMemory(HEAP_DRAW_FUNC draw_rect_func,
                       HEAP_DRAW_FUNC draw_line_func,
                       int xx, int yy, int ww, int hh)
{
    heapCtrlDrawMemory(&mem_util_heap_wrk, draw_rect_func, draw_line_func,
                       xx, yy, ww, hh);
}

// ──────────────────────────────────────────────────────────────────────
// Largest single allocation the heap can still satisfy.
//
// PORT: in the PS2's terms -- see mem_utilPs2Free() -- by capping the largest
// free block at the PS2's total free.  It can still read higher than the PS2
// would have: the holes are the same, but the free tail past them is the
// host's, so fragmentation alone no longer turns a movie away.

unsigned int mem_utilQueryMaxFreeSize(void)
{
    unsigned int max_free = heapCtrlQueryMaxOneSize(&mem_util_heap_wrk);
    unsigned int ps2_free =
        mem_utilPs2Free(heapCtrlMemSize(&mem_util_heap_wrk, HEAPMEM_LEAVE_SIZE));

    return (max_free < ps2_free) ? max_free : ps2_free;
}

// ──────────────────────────────────────────────────────────────────────
// Total free bytes remaining in the heap.
//
// PORT: in the PS2's terms -- see mem_utilPs2Free().

unsigned int mem_utilQueryTotalFreeSize(void)
{
    return mem_utilPs2Free(heapCtrlMemSize(&mem_util_heap_wrk, HEAPMEM_LEAVE_SIZE));
}
