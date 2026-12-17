/* ==========================================================================
 *  common/my_malloc.c
 *
 *  Low-level intrusive heap allocator.  MY_MALLOC.wrk is the sentinel node for
 *  a linked list of used blocks; each block's MALLOC_HEADER is stored directly
 *  before the pointer returned to the caller.  vac_size is the free span after
 *  a node and before the next node (or the end of the heap region).
 *
 *  PORT DEVIATION: a heap that runs out grows -- see my_mallocGrow().  Every
 *  heap in the game is one of these (heapctrl.c wraps it), so this is where
 *  the PS2's memory limits come off.
 *
 *  Reconstructed from the Feb 6 2004 prototype (SLES_523.84).
 * ======================================================================== */

#include "my_malloc.h"

#include "utility2.h"
#include "../miopan/miopan_memory.h"

#include <SDL3/SDL_log.h>

#include <mutex>
#include <stdint.h>

#define MY_MALLOC_HEADER_SIZE sizeof(MALLOC_HEADER)

/* --------------------------------------------------------------------------
 *  PORT DEVIATION -- no ROM counterpart: heaps that grow.
 *
 *  On the PS2 a heap is its region of the memory map and nothing more; a
 *  request it cannot fit fails, and the game copes as best it can -- a model
 *  waits for memory that may never come (ol_load's WAIT_MEMORY), an effect
 *  stays inert, a screen does not open.  Here such a request takes a further
 *  host block instead (MioPan_MemoryAllocateBlock), linked onto the end of the
 *  heap's list behind a sentinel node:
 *
 *      root ... last node | sentinel (use_size = one header) ... nodes
 *      \_____ the PS2 region ______/ \______ the grown block _______/
 *
 *  The sentinel's "used" bytes are its own header, so the free span after it
 *  starts in the new block, and every rule the allocator already has holds:
 *  a node's vac_size never runs past the block it is in, a freed node merges
 *  into the node before it, the queries sum and compare vac_size over the
 *  whole list.  Nothing but my_mallocMalloc() needed to change.
 *
 *  A heap keeps the blocks it grew into.  my_mallocInit() -- a heap reset,
 *  which the outgame does on every entry -- only unlinks them, and the next
 *  growth reuses one, so a heap that outgrows its PS2 size every visit does
 *  not take a new block every visit.  Nor is a block ever freed: a stale
 *  pointer the ROM still holds across a reset reads old bytes, as it would
 *  on the PS2, rather than freed memory.
 *
 *  MIOPAN_PS2_MEMORY=1 turns growth off (MioPan_MemoryPs2Limits()).
 * ------------------------------------------------------------------------ */
#define MY_MALLOC_GROW_MAX      64              /* blocks, all heaps         */
#define MY_MALLOC_GROW_ROUND    0x10000         /* 64 KB                     */

typedef struct
{
    MY_MALLOC     *owner;       /* the heap it was grown for                 */
    MALLOC_HEADER *sentinel;    /* at the block's base                       */
    int            size;        /* the whole block                           */
    int            linked;      /* in owner's list since its last Init       */
} MY_MALLOC_GROWN;

static MY_MALLOC_GROWN my_malloc_grown[MY_MALLOC_GROW_MAX];
static int             my_malloc_grown_num;
static std::mutex      my_malloc_grown_lock;  /* the table: heaps grow on
                                                 different threads          */

/* my_mallocInit()'s half: the list is about to start over, so every block
 * this heap grew into is free for its next growth. */
static void my_mallocForgetGrowth(MY_MALLOC *my_malloc)
{
    std::lock_guard<std::mutex> lock(my_malloc_grown_lock);

    for (int i = 0; i < my_malloc_grown_num; i++)
    {
        if (my_malloc_grown[i].owner == my_malloc)
        {
            my_malloc_grown[i].linked = 0;
        }
    }
}

/* Find room for a span of `need` bytes -- align_size, which already carries
 * the header and the alignment slack -- and link it onto the end of the list.
 * Grows by at least the heap's own size, so a heap that is a little over its
 * PS2 size is not grown one allocation at a time.  Returns 0 if it cannot. */
static int my_mallocGrow(MY_MALLOC *my_malloc, int need)
{
    MY_MALLOC_GROWN *grown = (MY_MALLOC_GROWN *)0;
    MALLOC_HEADER   *last;
    size_t           want;
    int              i;

    if (MioPan_MemoryPs2Limits() != 0)
    {
        return 0;
    }

    want = (size_t)need + MY_MALLOC_HEADER_SIZE + 64;
    if (want < (size_t)my_malloc->size)
    {
        want = (size_t)my_malloc->size;
    }
    want = (want + MY_MALLOC_GROW_ROUND - 1) & ~(size_t)(MY_MALLOC_GROW_ROUND - 1);
    if (want > 0x7fffffffu)
    {
        return 0;   /* vac_size is an int */
    }

    {
        std::lock_guard<std::mutex> lock(my_malloc_grown_lock);

        for (i = 0; i < my_malloc_grown_num; i++)
        {
            if (my_malloc_grown[i].owner == my_malloc &&
                my_malloc_grown[i].linked == 0 &&
                (size_t)my_malloc_grown[i].size >= want)
            {
                grown = &my_malloc_grown[i];
                break;
            }
        }

        if (grown == (MY_MALLOC_GROWN *)0)
        {
            void *block;

            if (my_malloc_grown_num == MY_MALLOC_GROW_MAX)
            {
                static int warned;
                if (warned == 0)
                {
                    warned = 1;
                    SDL_Log("[port] heap: all %d growth blocks are taken; "
                            "heaps stop growing", MY_MALLOC_GROW_MAX);
                }
                return 0;
            }

            block = MioPan_MemoryAllocateBlock(want);
            if (block == (void *)0)
            {
                return 0;
            }

            grown = &my_malloc_grown[my_malloc_grown_num++];
            grown->owner    = my_malloc;
            grown->sentinel = (MALLOC_HEADER *)block;
            grown->size     = (int)want;
        }

        grown->linked = 1;
    }

    for (last = &my_malloc->wrk; last->next != (MALLOC_HEADER *)0; last = last->next)
    {
    }

    grown->sentinel->pre      = last;
    grown->sentinel->next     = (MALLOC_HEADER *)0;
    grown->sentinel->use_size = (int)MY_MALLOC_HEADER_SIZE;
    grown->sentinel->vac_size = grown->size - (int)MY_MALLOC_HEADER_SIZE;
    last->next = grown->sentinel;

    SDL_Log("[port] heap at EE 0x%08x (0x%x bytes on the PS2) grew by 0x%x "
            "bytes for a 0x%x-byte request",
            (unsigned int)MioPan_GetPs2Address(my_malloc->adrs),
            (unsigned int)my_malloc->size, (unsigned int)grown->size,
            (unsigned int)need);

    return 1;
}

/* Bytes the heap has grown by since its last Init -- what it has on top of
 * the PS2's size.  mem_util.c takes it off what it reports free.
 *
 * Each block counts without its sentinel's header: that header is "used" as
 * far as the list knows, so counting it here as well left a heap that had
 * grown and given everything back reporting 0x18 bytes short of empty --
 * enough to shut the save point (which wants all 0x2b1400) for good. */
int my_mallocQueryGrownSize(MY_MALLOC *my_malloc)
{
    std::lock_guard<std::mutex> lock(my_malloc_grown_lock);
    int                         total = 0;

    for (int i = 0; i < my_malloc_grown_num; i++)
    {
        if (my_malloc_grown[i].owner == my_malloc && my_malloc_grown[i].linked != 0)
        {
            total += my_malloc_grown[i].size - (int)MY_MALLOC_HEADER_SIZE;
        }
    }

    return total;
}

static uintptr_t my_mallocGetAlignUp(uintptr_t a, int power)
{
    uintptr_t mask;

    if ((a >> 32) == 0)
    {
        return (uintptr_t)GetAlignUp((unsigned int)a, power);
    }

    mask = ~((uintptr_t)-1 << (power & 0x1f));
    return ((a + mask) >> (power & 0x1f)) << (power & 0x1f);
}

/* --------------------------------------------------------------------------
 *  Reset the allocator over a caller-supplied region.
 * ------------------------------------------------------------------------ */
void my_mallocInit(MY_MALLOC *my_malloc, void *adrs, int size)
{
    (my_malloc->wrk).pre = (MALLOC_HEADER *)0;
    (my_malloc->wrk).next = (MALLOC_HEADER *)0;
    (my_malloc->wrk).vac_size = size;
    (my_malloc->wrk).use_size = 0;
    my_malloc->adrs = MioPan_GetHostPointer((uintptr_t)adrs);

    if (((uintptr_t)adrs & 0xf) != 0)
    {
        printf("my_mallocInit() adrs is not aligned [%d] bit\n", 4);
        while (1)
        {
        }
    }

    my_malloc->size = size;

    my_mallocForgetGrowth(my_malloc);   /* PORT: see my_mallocGrow() */
}

/* --------------------------------------------------------------------------
 *  Allocate a block aligned to 1 << align_bit.
 * ------------------------------------------------------------------------ */
void *my_mallocMalloc(MY_MALLOC *my_malloc, int size, int align_bit)
{
    MALLOC_HEADER *wrk;
    MALLOC_HEADER *new_wrk;
    MALLOC_HEADER *next_wrk;
    uintptr_t      free_adrs;
    void          *ret;
    int            use_size;
    int            align_size;
    int            amari;
    int            grown_once = 0;      /* PORT: see my_mallocGrow() */

    if (align_bit < 4)
    {
        align_bit = 4;
    }

    use_size = size + (int)MY_MALLOC_HEADER_SIZE;
    align_size = ((use_size >> (align_bit & 0x1f)) + 2) << (align_bit & 0x1f);

retry:  /* PORT: back here once after my_mallocGrow() */
    for (wrk = &my_malloc->wrk; wrk != (MALLOC_HEADER *)0; wrk = wrk->next)
    {
        if (align_size > wrk->vac_size)
        {
            continue;
        }

        /* The root node owns the region base; every other node's free span
         * starts just past its own used bytes. */
        if (wrk->pre == (MALLOC_HEADER *)0)
        {
            free_adrs = (uintptr_t)my_malloc->adrs;
        }
        else
        {
            free_adrs = (uintptr_t)wrk + (uintptr_t)wrk->use_size;
        }

        ret = (void *)my_mallocGetAlignUp(free_adrs + MY_MALLOC_HEADER_SIZE, align_bit);
        new_wrk = (MALLOC_HEADER *)((uintptr_t)ret - MY_MALLOC_HEADER_SIZE);
        amari = (int)((uintptr_t)new_wrk - free_adrs);

        next_wrk = wrk->next;
        if (next_wrk != (MALLOC_HEADER *)0)
        {
            next_wrk->pre = new_wrk;
        }

        new_wrk->use_size = use_size;
        new_wrk->next     = next_wrk;
        new_wrk->pre      = wrk;
        new_wrk->vac_size = wrk->vac_size - amari - use_size;

        wrk->next     = new_wrk;
        wrk->vac_size = amari;

        return ret;
    }

    /* PORT DEVIATION: where the PS2 gives up, grow the heap and look again.
     * The grown span always fits the request, so one retry is enough. */
    if (grown_once == 0 && my_mallocGrow(my_malloc, align_size) != 0)
    {
        grown_once = 1;
        goto retry;
    }

    printf("my_mallocMalloc() cannot Get Memory size[%07x]\n", use_size);
    return (void *)0;
}

/* --------------------------------------------------------------------------
 *  Free a returned pointer and merge its used+vacant span into the previous
 *  node's vacant span.
 * ------------------------------------------------------------------------ */
void my_mallocFree(MY_MALLOC *my_malloc, void *adrs)
{
    if (adrs == (void *)nullptr)
    {
        printf("my_mallocFree() free adrs is NULL!\n");
        return;
    }

    for (MALLOC_HEADER *wrk = &my_malloc->wrk; wrk != (MALLOC_HEADER *)nullptr; wrk = wrk->next)
    {
        if ((void *)((uintptr_t)wrk + MY_MALLOC_HEADER_SIZE) != adrs)
        {
            continue;
        }

        if (wrk->next != (MALLOC_HEADER *)nullptr)
        {
            wrk->next->pre = wrk->pre;
        }

        /* Only the root has a NULL pre and it is never handed out, so the
         * original merges into pre unconditionally. */
        if (wrk->pre != (MALLOC_HEADER *)nullptr)
        {
            wrk->pre->next = wrk->next;
            wrk->pre->vac_size += wrk->use_size + wrk->vac_size;
        }

        return;
    }

    printf("my_mallocFree() there is no free_able adrs[0x%x]\n", (uintptr_t)adrs);
}

/* --------------------------------------------------------------------------
 *  Sum all vacant spans.
 * ------------------------------------------------------------------------ */
int my_mallocQueryTotalFreeMem(MY_MALLOC *my_malloc)
{
    int free_size = 0;
    MALLOC_HEADER *wrk = &my_malloc->wrk;

    while (wrk != (MALLOC_HEADER *)nullptr)
    {
        free_size += wrk->vac_size;
        wrk = wrk->next;
    }

    return free_size;
}

/* --------------------------------------------------------------------------
 *  Return the largest vacant span.
 * ------------------------------------------------------------------------ */
int my_mallocQueryMaxFreeMem(MY_MALLOC *my_malloc)
{
    int max_free_size = 0;
    MALLOC_HEADER *wrk = &my_malloc->wrk;

    while (wrk != (MALLOC_HEADER *)nullptr)
    {
        if (max_free_size < wrk->vac_size)
        {
            max_free_size = wrk->vac_size;
        }

        wrk = wrk->next;
    }

    return max_free_size;
}

/* --------------------------------------------------------------------------
 *  Draw a border and one occupied-span rectangle per used block.
 * ------------------------------------------------------------------------ */
void my_mallocDrawMemory(MY_MALLOC *my_malloc, HEAP_DRAW_FUNC draw_rect_func,
                         HEAP_DRAW_FUNC draw_line_func, int xx, int yy,
                         int ww, int hh)
{
    int ex = xx + ww + 1;
    int sx = xx - 1;
    int sy = yy - 1;
    int ey = yy + hh + 1;

    draw_line_func(sx, sy, ex, sy, 0xa0a0a0ff);
    draw_line_func(sx, ey, ex, ey, 0xa0a0a0ff);
    draw_line_func(sx, sy, sx, ey, 0xa0a0a0ff);
    draw_line_func(ex, sy, ex, ey, 0xa0a0a0ff);

    MALLOC_HEADER *wrk = &my_malloc->wrk;
    while (wrk != (MALLOC_HEADER *)nullptr)
    {
        /* PORT: the map is of the PS2 region; blocks the heap grew into
         * (my_mallocGrow) lie elsewhere and have no place on it. */
        if ((uintptr_t)wrk - (uintptr_t)my_malloc->adrs >= (uintptr_t)my_malloc->size)
        {
            wrk = wrk->next;
            continue;
        }

        if (wrk->use_size != 0)
        {
            int rect_y;
            int rect_h;

            if (my_malloc->size == 0)
            {
                trap(7);
            }

            rect_y = yy + (hh * (int)((uintptr_t)wrk - (uintptr_t)my_malloc->adrs)) /
                          my_malloc->size;
            rect_h = (hh * wrk->use_size) / my_malloc->size;
            draw_rect_func(xx, rect_y, ww, rect_h, 0xffffff20);
        }

        wrk = wrk->next;
    }
}
